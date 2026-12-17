#import <ApplicationServices/ApplicationServices.h>
#import <Cocoa/Cocoa.h>
#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOKit/hidsystem/IOLLEvent.h>
#import <IOKit/hidsystem/ev_keymap.h>

#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "filter.h"

#ifndef NX_SYSDEFINED
#define NX_SYSDEFINED 14
#endif

#ifndef NX_SUBTYPE_AUX_CONTROL_BUTTONS
#define NX_SUBTYPE_AUX_CONTROL_BUTTONS 8
#endif

#define AUX_KEYSTATE_DOWN 0x0A
#define AUX_KEYSTATE_UP   0x0B

static volatile sig_atomic_t g_stop = 0;

static void handle_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

typedef struct {
    FILE *fp;
    const char *path;
    size_t max_bytes;
    size_t cur_bytes;
} KnobLogger;

typedef struct {
    Config cfg;
    FilterState st;
    KnobLogger logger;
    CFMachPortRef tap;
    bool allow_mute_repeat;
} Context;

static const char *CSV_HEADER =
    "wall_ts,mono_ms,dt_prev_ms,dt_good_ms,dt_rev_ms,key_code,dir,decision,reason,cur_dir,rev_count\n";

static int logger_open(KnobLogger *lg, const char *path, size_t max_bytes) {
    memset(lg, 0, sizeof(*lg));
    if (!path || path[0] == '\0') {
        return 0;
    }
    lg->path = path;
    lg->max_bytes = max_bytes > 0 ? max_bytes : (2 * 1024 * 1024);

    struct stat st;
    bool need_header = (stat(path, &st) != 0 || st.st_size == 0);
    lg->fp = fopen(path, "a");
    if (!lg->fp) {
        fprintf(stderr, "Warning: failed to open log file %s: %s\n", path, strerror(errno));
        return -1;
    }
    chmod(path, 0644);
    lg->cur_bytes = need_header ? 0 : (size_t)st.st_size;
    if (need_header) {
        int n = fprintf(lg->fp, "%s", CSV_HEADER);
        if (n > 0) lg->cur_bytes += (size_t)n;
        fflush(lg->fp);
    }
    return 0;
}

static void logger_close(KnobLogger *lg) {
    if (lg->fp) {
        fclose(lg->fp);
        lg->fp = NULL;
    }
}

static void logger_rotate_if_needed(KnobLogger *lg) {
    if (!lg->fp || lg->cur_bytes < lg->max_bytes) {
        return;
    }
    fclose(lg->fp);
    lg->fp = NULL;

    char backup[1024];
    int written = snprintf(backup, sizeof(backup), "%s.1", lg->path);
    if (written > 0 && (size_t)written < sizeof(backup)) {
        rename(lg->path, backup);
    }

    lg->fp = fopen(lg->path, "a");
    if (!lg->fp) {
        return;
    }
    chmod(lg->path, 0644);
    lg->cur_bytes = 0;
    int n = fprintf(lg->fp, "%s", CSV_HEADER);
    if (n > 0) lg->cur_bytes += (size_t)n;
    fflush(lg->fp);
}

static void logger_write(KnobLogger *lg,
                         int64_t mono_ms,
                         int key_code,
                         int dir,
                         const char *decision,
                         const char *reason,
                         int64_t dt_prev_ms,
                         int64_t dt_good_ms,
                         int64_t dt_rev_ms,
                         const FilterState *st) {
    if (!lg->fp) {
        return;
    }
    logger_rotate_if_needed(lg);
    if (!lg->fp) {
        return;
    }

    struct timespec wall;
    clock_gettime(CLOCK_REALTIME, &wall);
    struct tm tm_now;
    localtime_r(&wall.tv_sec, &tm_now);
    char ts_buf[32];
    strftime(ts_buf, sizeof(ts_buf), "%Y-%m-%dT%H:%M:%S", &tm_now);

    int n = fprintf(lg->fp,
                    "%s.%03ld,%lld,%lld,%lld,%lld,%d,%+d,%s,%s,%+d,%d\n",
                    ts_buf,
                    wall.tv_nsec / 1000000L,
                    (long long)mono_ms,
                    (long long)dt_prev_ms,
                    (long long)dt_good_ms,
                    (long long)dt_rev_ms,
                    key_code,
                    dir,
                    decision,
                    reason,
                    st->cur_dir,
                    st->rev_count);
    if (n > 0) {
        lg->cur_bytes += (size_t)n;
    }
    fflush(lg->fp);
}

static int64_t now_monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static void stop_timer_callback(CFRunLoopTimerRef timer, void *info) {
    (void)timer;
    (void)info;
    if (g_stop) {
        CFRunLoopStop(CFRunLoopGetCurrent());
    }
}

static CGEventRef knob_callback(CGEventTapProxy proxy,
                                CGEventType type,
                                CGEventRef event,
                                void *user_info) {
    (void)proxy;
    Context *ctx = (Context *)user_info;

    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        if (ctx->tap) {
            CGEventTapEnable(ctx->tap, true);
        }
        return event;
    }

    if (type != (CGEventType)NX_SYSDEFINED) {
        return event;
    }

    CGEventRef result = event;

    @autoreleasepool {
        NSEvent *nse = [NSEvent eventWithCGEvent:event];
        if (!nse || [nse subtype] != NX_SUBTYPE_AUX_CONTROL_BUTTONS) {
            return event;
        }

        uint64_t data1 = (uint64_t)[nse data1];
        int key_code = (int)((data1 & 0xFFFF0000ULL) >> 16);
        int key_flags = (int)(data1 & 0x0000FFFFULL);
        int key_state = (key_flags & 0xFF00) >> 8;
        bool is_repeat = (key_flags & 0x0001) != 0;

        if (key_code == NX_KEYTYPE_SOUND_UP || key_code == NX_KEYTYPE_SOUND_DOWN) {
            int dir = (key_code == NX_KEYTYPE_SOUND_UP) ? +1 : -1;
            int value = -1;
            if (key_state == AUX_KEYSTATE_DOWN) {
                value = is_repeat ? 2 : 1;
            } else if (key_state == AUX_KEYSTATE_UP) {
                value = 0;
            } else {
                return event;
            }

            int64_t now_ms = now_monotonic_ms();
            FilterDecision dec;
            bool logged = false;
            bool forward = filter_handle_vol_key(&ctx->st, dir, value, now_ms, &ctx->cfg, &dec, &logged);

            if (logged) {
                logger_write(&ctx->logger,
                             now_ms,
                             key_code,
                             dir,
                             dec.allow ? "ALLOW" : "DROP",
                             dec.reason,
                             dec.dt_prev_ms,
                             dec.dt_good_ms,
                             dec.dt_rev_ms,
                             &ctx->st);
                if (ctx->cfg.verbose) {
                    fprintf(stderr,
                            "[%lld ms] %s (dt=%lldms) -> %s (%s, cur=%+d rev=%d)\n",
                            (long long)now_ms,
                            dir > 0 ? "VOL_UP  " : "VOL_DOWN",
                            (long long)dec.dt_prev_ms,
                            dec.allow ? "ALLOW" : "DROP",
                            dec.reason,
                            ctx->st.cur_dir,
                            ctx->st.rev_count);
                }
            }

            result = forward ? event : NULL;
        } else if (key_code == NX_KEYTYPE_MUTE) {
            if (key_state == AUX_KEYSTATE_DOWN) {
                int64_t now_ms = now_monotonic_ms();
                if (is_repeat && !ctx->allow_mute_repeat) {
                    logger_write(&ctx->logger, now_ms, key_code, 0, "DROP", "mute_repeat_drop", -1, -1, -1, &ctx->st);
                    if (ctx->cfg.verbose) {
                        fprintf(stderr, "[%lld ms] MUTE     -> DROP (mute_repeat_drop)\n", (long long)now_ms);
                    }
                    result = NULL;
                } else if (!is_repeat) {
                    int64_t dt_prev = ctx->st.last_event_ms > 0 ? (now_ms - ctx->st.last_event_ms) : -1;
                    int64_t dt_good = ctx->st.last_good_ms > 0 ? (now_ms - ctx->st.last_good_ms) : -1;
                    filter_reset_direction(&ctx->st);
                    logger_write(&ctx->logger, now_ms, key_code, 0, "ALLOW", "mute_reset", dt_prev, dt_good, -1, &ctx->st);
                    if (ctx->cfg.verbose) {
                        fprintf(stderr,
                                "[%lld ms] MUTE     (dt_good=%lldms) -> ALLOW (mute_reset)\n",
                                (long long)now_ms,
                                (long long)dt_good);
                    }
                }
            }
        }
    }

    return result;
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [options]\n"
            "  -l, --lock-ms N        Direction lock window in ms (default: 1000)\n"
            "  -b, --bounce-ms N      Min ms between opposite ticks to ignore bounce bursts (default: 30)\n"
            "  -r, --rev-ticks N      Opposite ticks needed to reverse within lock window (default: 3)\n"
            "  -g, --rev-gap-ms N     Max ms between reversal ticks before reset (default: 450)\n"
            "  --allow-mute-repeat    Allow held mute key to auto-repeat (default: suppressed)\n"
            "  -L, --log-file PATH    Write CSV telemetry log to PATH (auto-rotates)\n"
            "  -M, --log-max-kb N     Max log file size in KB before rotating to .1 (default: 2048)\n"
            "  -v, --verbose          Log allowed/dropped knob events to stderr\n"
            "  -h, --help             Show this help\n",
            prog);
}

int main(int argc, char **argv) {
    Context ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.cfg.lock_ms = 1000;
    ctx.cfg.bounce_ms = 30;
    ctx.cfg.rev_ticks = 3;
    ctx.cfg.rev_gap_ms = 450;
    ctx.cfg.log_max_bytes = 2 * 1024 * 1024;
    ctx.allow_mute_repeat = false;

    for (int i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "-l") == 0 || strcmp(argv[i], "--lock-ms") == 0) && i + 1 < argc) {
            ctx.cfg.lock_ms = atoi(argv[++i]);
        } else if ((strcmp(argv[i], "-b") == 0 || strcmp(argv[i], "--bounce-ms") == 0) && i + 1 < argc) {
            ctx.cfg.bounce_ms = atoi(argv[++i]);
        } else if ((strcmp(argv[i], "-r") == 0 || strcmp(argv[i], "--rev-ticks") == 0) && i + 1 < argc) {
            ctx.cfg.rev_ticks = atoi(argv[++i]);
        } else if ((strcmp(argv[i], "-g") == 0 || strcmp(argv[i], "--rev-gap-ms") == 0) && i + 1 < argc) {
            ctx.cfg.rev_gap_ms = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--allow-mute-repeat") == 0) {
            ctx.allow_mute_repeat = true;
        } else if ((strcmp(argv[i], "-L") == 0 || strcmp(argv[i], "--log-file") == 0) && i + 1 < argc) {
            ctx.cfg.log_path = argv[++i];
        } else if ((strcmp(argv[i], "-M") == 0 || strcmp(argv[i], "--log-max-kb") == 0) && i + 1 < argc) {
            long kb = atol(argv[++i]);
            if (kb > 0) ctx.cfg.log_max_bytes = (size_t)kb * 1024;
        } else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--verbose") == 0) {
            ctx.cfg.verbose = true;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            usage(argv[0]);
            return 1;
        }
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    CGEventMask mask = CGEventMaskBit(NX_SYSDEFINED);
    ctx.tap = CGEventTapCreate(kCGSessionEventTap,
                               kCGHeadInsertEventTap,
                               kCGEventTapOptionDefault,
                               mask,
                               knob_callback,
                               &ctx);
    if (!ctx.tap) {
        fprintf(stderr,
                "Failed to create CGEventTap.\n"
                "Grant Accessibility permission in:\n"
                "  System Settings -> Privacy & Security -> Accessibility\n"
                "(add Terminal.app or /usr/local/bin/kreo-knob-filter, then restart it).\n");
        return 1;
    }

    logger_open(&ctx.logger, ctx.cfg.log_path, ctx.cfg.log_max_bytes);

    CFRunLoopSourceRef source = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, ctx.tap, 0);
    CFRunLoopAddSource(CFRunLoopGetCurrent(), source, kCFRunLoopCommonModes);
    CGEventTapEnable(ctx.tap, true);

    CFRunLoopTimerRef stop_timer = CFRunLoopTimerCreate(kCFAllocatorDefault,
                                                        CFAbsoluteTimeGetCurrent() + 0.25,
                                                        0.25,
                                                        0,
                                                        0,
                                                        stop_timer_callback,
                                                        NULL);
    CFRunLoopAddTimer(CFRunLoopGetCurrent(), stop_timer, kCFRunLoopCommonModes);

    fprintf(stderr,
            "Active on macOS [lock=%dms bounce=%dms rev_ticks=%d rev_gap=%dms mute_repeat=%s log=%s]\n",
            ctx.cfg.lock_ms,
            ctx.cfg.bounce_ms,
            ctx.cfg.rev_ticks,
            ctx.cfg.rev_gap_ms,
            ctx.allow_mute_repeat ? "allow" : "suppress",
            ctx.cfg.log_path ? ctx.cfg.log_path : "off");

    CFRunLoopRun();

    CFRunLoopTimerInvalidate(stop_timer);
    CFRelease(stop_timer);
    logger_close(&ctx.logger);
    CFRelease(source);
    CFRelease(ctx.tap);
    fprintf(stderr, "Stopped.\n");
    return 0;
}
