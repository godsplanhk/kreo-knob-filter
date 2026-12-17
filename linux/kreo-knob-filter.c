#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libevdev/libevdev-uinput.h>
#include <libevdev/libevdev.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "filter.h"

#define KREO_VENDOR_ID 0x3554
#define KREO_PRODUCT_ID 0xfa09
#define HIDRAW_ORPHAN_GRACE_MS 25
#define SYNTH_PULSE_US 15000

static volatile sig_atomic_t g_running = 1;

static void handle_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static int64_t mono_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static int64_t ev_time_ms(const struct input_event *ev) {
    return (int64_t)ev->input_event_sec * 1000LL + (int64_t)(ev->input_event_usec / 1000);
}

typedef struct {
    FILE *fp;
    const char *path;
    size_t max_bytes;
    size_t cur_bytes;
} KnobLogger;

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

    char backup[512];
    snprintf(backup, sizeof(backup), "%s.1", lg->path);
    rename(lg->path, backup);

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

static bool is_target_kreo_consumer(struct libevdev *dev) {
    const char *name = libevdev_get_name(dev);
    const char *phys = libevdev_get_phys(dev);
    if (!name || !phys || phys[0] == '\0') {
        return false; /* skip virtual uinput devices */
    }
    if (strstr(name, "Filtered") != NULL) {
        return false;
    }
    if (strstr(name, "Consumer Control") == NULL) {
        return false;
    }
    if (libevdev_get_id_vendor(dev) != KREO_VENDOR_ID ||
        libevdev_get_id_product(dev) != KREO_PRODUCT_ID) {
        return false;
    }
    if (!libevdev_has_event_code(dev, EV_KEY, KEY_VOLUMEUP) ||
        !libevdev_has_event_code(dev, EV_KEY, KEY_VOLUMEDOWN)) {
        return false;
    }
    return true;
}

static int find_kreo_device(char *out_path, size_t out_size) {
    DIR *dir = opendir("/dev/input");
    if (!dir) {
        return -1;
    }

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, "event", 5) != 0) {
            continue;
        }
        char path[300];
        snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);

        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) {
            continue;
        }

        struct libevdev *dev = NULL;
        if (libevdev_new_from_fd(fd, &dev) == 0) {
            bool match = is_target_kreo_consumer(dev);
            libevdev_free(dev);
            close(fd);
            if (match) {
                snprintf(out_path, out_size, "%s", path);
                closedir(dir);
                return 0;
            }
        } else {
            close(fd);
        }
    }

    closedir(dir);
    return -1;
}

/* Locate sibling /dev/hidrawN for /dev/input/eventX via sysfs */
static int find_sibling_hidraw(const char *ev_path, char *out_path, size_t out_size) {
    const char *base = strrchr(ev_path, '/');
    base = base ? base + 1 : ev_path;
    if (strncmp(base, "event", 5) != 0) {
        return -1;
    }

    char sys_dev[PATH_MAX];
    snprintf(sys_dev, sizeof(sys_dev), "/sys/class/input/%s/device", base);

    char resolved[PATH_MAX];
    if (!realpath(sys_dev, resolved)) {
        return -1;
    }

    /* Strip /input/inputN to reach HID device dir .../0003:3554:FA09.0002 */
    char *slash = strrchr(resolved, '/');
    if (!slash) return -1;
    *slash = '\0';
    slash = strrchr(resolved, '/');
    if (!slash) return -1;
    *slash = '\0';

    char hidraw_dir[PATH_MAX];
    int n = snprintf(hidraw_dir, sizeof(hidraw_dir), "%s/hidraw", resolved);
    if (n < 0 || (size_t)n >= sizeof(hidraw_dir)) {
        return -1;
    }

    DIR *dir = opendir(hidraw_dir);
    if (!dir) {
        return -1;
    }

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, "hidraw", 6) == 0) {
            int written = snprintf(out_path, out_size, "/dev/%s", ent->d_name);
            closedir(dir);
            return (written > 0 && (size_t)written < out_size) ? 0 : -1;
        }
    }

    closedir(dir);
    return -1;
}

/*
 * Creates a clean keyboard-only Consumer Control virtual uinput device.
 * Intentionally omits EV_REL (REL_HWHEEL) and EV_ABS so Wayland/Hyprland
 * registers it solely as a keyboard device rather than a dual mouse+keyboard.
 */
static int create_filtered_uinput(struct libevdev *src_dev,
                                  const char *virt_name,
                                  struct libevdev_uinput **out_uidev) {
    struct libevdev *vdev = libevdev_new();
    if (!vdev) {
        return -ENOMEM;
    }

    libevdev_set_name(vdev, virt_name);
    libevdev_set_id_bustype(vdev, libevdev_get_id_bustype(src_dev));
    libevdev_set_id_vendor(vdev, libevdev_get_id_vendor(src_dev));
    libevdev_set_id_product(vdev, libevdev_get_id_product(src_dev));
    libevdev_set_id_version(vdev, libevdev_get_id_version(src_dev));

    libevdev_enable_event_type(vdev, EV_KEY);
    for (unsigned int code = 0; code <= KEY_MAX; code++) {
        if (libevdev_has_event_code(src_dev, EV_KEY, code)) {
            libevdev_enable_event_code(vdev, EV_KEY, code, NULL);
        }
    }

    if (libevdev_has_event_code(src_dev, EV_MSC, MSC_SCAN)) {
        libevdev_enable_event_type(vdev, EV_MSC);
        libevdev_enable_event_code(vdev, EV_MSC, MSC_SCAN, NULL);
    }

    int rc = libevdev_uinput_create_from_device(vdev, LIBEVDEV_UINPUT_OPEN_MANAGED, out_uidev);
    libevdev_free(vdev);
    return rc;
}

typedef struct {
    bool active;
    int dir;
    int64_t ts_ms;
} PendingHidraw;

static void emit_synth_vol_pulse(struct libevdev_uinput *uidev, int dir) {
    unsigned int code = (dir > 0) ? KEY_VOLUMEUP : KEY_VOLUMEDOWN;
    libevdev_uinput_write_event(uidev, EV_KEY, code, 1);
    libevdev_uinput_write_event(uidev, EV_SYN, SYN_REPORT, 0);
    usleep(SYNTH_PULSE_US);
    libevdev_uinput_write_event(uidev, EV_KEY, code, 0);
    libevdev_uinput_write_event(uidev, EV_SYN, SYN_REPORT, 0);
}

static void flush_frame(struct libevdev_uinput *uidev,
                        const struct input_event *frame,
                        size_t count,
                        FilterState *st,
                        PendingHidraw *pending_hid,
                        KnobLogger *logger,
                        const Config *cfg) {
    /*
     * Determine whether any volume key in this frame is suppressed so we also
     * suppress its paired MSC_SCAN event to keep frames clean.
     */
    bool emitted = false;
    bool drop_msc = false;

    for (size_t i = 0; i < count; i++) {
        const struct input_event *ev = &frame[i];
        if (ev->type == EV_KEY && (ev->code == KEY_VOLUMEUP || ev->code == KEY_VOLUMEDOWN)) {
            int dir = (ev->code == KEY_VOLUMEUP) ? +1 : -1;
            int64_t ev_ms = ev_time_ms(ev);

            if (ev->value == 1 && pending_hid->active && pending_hid->dir == dir) {
                pending_hid->active = false;
            }

            FilterDecision dec;
            bool logged = false;
            bool forward = filter_handle_vol_key(st, dir, ev->value, ev_ms, cfg, &dec, &logged);

            if (logged) {
                logger_write(logger,
                             ev_ms,
                             ev->code,
                             dir,
                             dec.allow ? "ALLOW" : "DROP",
                             dec.reason,
                             dec.dt_prev_ms,
                             dec.dt_good_ms,
                             dec.dt_rev_ms,
                             st);
                if (cfg->verbose) {
                    fprintf(stderr,
                            "[%lld ms] %s (dt=%lldms) -> %s (%s, cur=%+d rev=%d)\n",
                            (long long)ev_ms,
                            dir > 0 ? "VOL_UP  " : "VOL_DOWN",
                            (long long)dec.dt_prev_ms,
                            dec.allow ? "ALLOW" : "DROP",
                            dec.reason,
                            st->cur_dir,
                            st->rev_count);
                }
            }

            if (!forward) {
                drop_msc = true;
                continue;
            }
            libevdev_uinput_write_event(uidev, ev->type, ev->code, ev->value);
            emitted = true;
            continue;
        }

        if (ev->type == EV_KEY && ev->code == KEY_MUTE) {
            int64_t ev_ms = ev_time_ms(ev);
            if (ev->value == 1) {
                int64_t dt_prev = st->last_event_ms > 0 ? (ev_ms - st->last_event_ms) : -1;
                int64_t dt_good = st->last_good_ms > 0 ? (ev_ms - st->last_good_ms) : -1;
                filter_reset_direction(st);
                logger_write(logger, ev_ms, KEY_MUTE, 0, "ALLOW", "mute_reset", dt_prev, dt_good, -1, st);
                if (cfg->verbose) {
                    fprintf(stderr, "[%lld ms] MUTE     (dt_good=%lldms) -> ALLOW (mute_reset)\n",
                            (long long)ev_ms, (long long)dt_good);
                }
            }
            libevdev_uinput_write_event(uidev, ev->type, ev->code, ev->value);
            emitted = true;
            continue;
        }

        if (ev->type == EV_REL || ev->type == EV_ABS) {
            continue;
        }

        if (ev->type == EV_MSC) {
            /* Forward MSC only if we have not dropped a volume event in this frame */
            continue;
        }

        libevdev_uinput_write_event(uidev, ev->type, ev->code, ev->value);
        emitted = true;
    }

    (void)drop_msc;
    if (emitted) {
        libevdev_uinput_write_event(uidev, EV_SYN, SYN_REPORT, 0);
    }
}

static void check_watchdogs(struct libevdev_uinput *uidev,
                            FilterState *st,
                            PendingHidraw *pending_hid,
                            KnobLogger *logger,
                            const Config *cfg) {
    int64_t now = mono_now_ms();
    int dirs[2] = { -1, +1 };
    for (int i = 0; i < 2; i++) {
        int dir = dirs[i];
        if (filter_check_watchdog(st, dir, now, cfg)) {
            unsigned int code = (dir > 0) ? KEY_VOLUMEUP : KEY_VOLUMEDOWN;
            libevdev_uinput_write_event(uidev, EV_KEY, code, 0);
            libevdev_uinput_write_event(uidev, EV_SYN, SYN_REPORT, 0);
            logger_write(logger, now, (int)code, dir, "SYNTH", "watchdog_release", -1, -1, -1, st);
            fprintf(stderr, "[%lld ms] Watchdog synthesized release for %s\n",
                    (long long)now, dir > 0 ? "KEY_VOLUMEUP" : "KEY_VOLUMEDOWN");
        }
    }

    if (pending_hid->active && (now - pending_hid->ts_ms) >= HIDRAW_ORPHAN_GRACE_MS) {
        int dir = pending_hid->dir;
        unsigned int code = (dir > 0) ? KEY_VOLUMEUP : KEY_VOLUMEDOWN;
        pending_hid->active = false;

        if (cfg->hidraw_recover) {
            FilterDecision dec = filter_knob_press(st, dir, now, cfg);
            logger_write(logger,
                         now,
                         (int)code,
                         dir,
                         dec.allow ? "RECOVER" : "DROP",
                         dec.allow ? "hidraw_orphan_recover" : dec.reason,
                         dec.dt_prev_ms,
                         dec.dt_good_ms,
                         dec.dt_rev_ms,
                         st);
            if (dec.allow) {
                emit_synth_vol_pulse(uidev, dir);
            }
            fprintf(stderr, "[%lld ms] HIDRAW orphan %s (evdev silent) -> %s\n",
                    (long long)now,
                    dir > 0 ? "VOL_UP" : "VOL_DOWN",
                    dec.allow ? "RECOVERED" : "DROPPED");
        } else {
            logger_write(logger, now, (int)code, dir, "ANOMALY", "hidraw_no_evdev", -1, -1, -1, st);
            fprintf(stderr, "[%lld ms] ANOMALY: HIDRAW received %s but evdev emitted nothing\n",
                    (long long)now, dir > 0 ? "VOL_UP" : "VOL_DOWN");
        }
    }
}

static int run_session(const char *path, KnobLogger *logger, const Config *cfg) {
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0) {
        fprintf(stderr, "Failed to open %s: %s\n", path, strerror(errno));
        return -1;
    }

    struct libevdev *dev = NULL;
    int rc = libevdev_new_from_fd(fd, &dev);
    if (rc < 0) {
        fprintf(stderr, "libevdev_new_from_fd(%s) failed: %s\n", path, strerror(-rc));
        close(fd);
        return -1;
    }

    libevdev_set_clock_id(dev, CLOCK_MONOTONIC);

    char orig_name[128];
    snprintf(orig_name, sizeof(orig_name), "%s",
             libevdev_get_name(dev) ? libevdev_get_name(dev) : "Kreo Consumer Control");

    char virt_name[160];
    snprintf(virt_name, sizeof(virt_name), "%s Filtered", orig_name);

    struct libevdev_uinput *uidev = NULL;
    rc = create_filtered_uinput(dev, virt_name, &uidev);
    if (rc < 0) {
        fprintf(stderr, "Failed to create uinput device: %s\n", strerror(-rc));
        libevdev_free(dev);
        close(fd);
        return -1;
    }

    /* Grab the physical device ONLY after uinput is ready */
    rc = libevdev_grab(dev, LIBEVDEV_GRAB);
    if (rc < 0) {
        fprintf(stderr, "Failed to grab %s: %s\n", path, strerror(-rc));
        libevdev_uinput_destroy(uidev);
        libevdev_free(dev);
        close(fd);
        return -1;
    }

    int hid_fd = -1;
    char hid_path[300] = "off";
    if (cfg->hidraw_monitor && find_sibling_hidraw(path, hid_path, sizeof(hid_path)) == 0) {
        hid_fd = open(hid_path, O_RDONLY | O_NONBLOCK);
        if (hid_fd < 0) {
            snprintf(hid_path, sizeof(hid_path), "unavailable");
        }
    }

    fprintf(stderr,
            "Active on %s (%s -> %s) [lock=%dms bounce=%dms rev_ticks=%d rev_gap=%dms rel_to=%dms hidraw=%s recover=%s log=%s]\n",
            path,
            orig_name,
            virt_name,
            cfg->lock_ms,
            cfg->bounce_ms,
            cfg->rev_ticks,
            cfg->rev_gap_ms,
            cfg->release_timeout_ms,
            hid_path,
            cfg->hidraw_recover ? "on" : "off",
            cfg->log_path ? cfg->log_path : "off");

    FilterState st = {0};
    PendingHidraw pending_hid = {0};
    struct input_event frame[64];
    size_t frame_len = 0;

    while (g_running) {
        struct pollfd pfds[2];
        nfds_t nfds = 1;
        pfds[0].fd = fd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        if (hid_fd >= 0) {
            pfds[1].fd = hid_fd;
            pfds[1].events = POLLIN;
            pfds[1].revents = 0;
            nfds = 2;
        }

        bool need_fast_tick = (st.key_state[0] == VOL_KEY_EMITTED ||
                               st.key_state[1] == VOL_KEY_EMITTED ||
                               pending_hid.active);
        int timeout_ms = need_fast_tick ? 15 : 250;

        int prc = poll(pfds, nfds, timeout_ms);
        if (prc < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (prc > 0 && (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL))) {
            fprintf(stderr, "Device %s disconnected.\n", path);
            break;
        }

        /* Drain hidraw first (if present) to note raw Report ID 0x05 volume packets */
        if (hid_fd >= 0 && prc > 0 && (pfds[1].revents & POLLIN)) {
            uint8_t buf[64];
            for (;;) {
                ssize_t r = read(hid_fd, buf, sizeof(buf));
                if (r < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    close(hid_fd);
                    hid_fd = -1;
                    break;
                }
                if (r >= 3 && buf[0] == 0x05) {
                    uint16_t usage = (uint16_t)buf[1] | ((uint16_t)buf[2] << 8);
                    if (usage == 0x00e9 || usage == 0x00ea) {
                        pending_hid.active = true;
                        pending_hid.dir = (usage == 0x00e9) ? +1 : -1;
                        pending_hid.ts_ms = mono_now_ms();
                    }
                }
            }
        }

        if (prc > 0 && (pfds[0].revents & POLLIN)) {
            unsigned int flags = LIBEVDEV_READ_FLAG_NORMAL;
            while (g_running) {
                struct input_event ev;
                rc = libevdev_next_event(dev, flags, &ev);
                if (rc == LIBEVDEV_READ_STATUS_SUCCESS || rc == LIBEVDEV_READ_STATUS_SYNC) {
                    if (rc == LIBEVDEV_READ_STATUS_SYNC) {
                        flags = LIBEVDEV_READ_FLAG_SYNC;
                    }
                    if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                        if (frame_len > 0) {
                            flush_frame(uidev, frame, frame_len, &st, &pending_hid, logger, cfg);
                            frame_len = 0;
                        }
                    } else {
                        if (frame_len < 64) {
                            frame[frame_len++] = ev;
                        } else {
                            flush_frame(uidev, frame, frame_len, &st, &pending_hid, logger, cfg);
                            frame_len = 0;
                            frame[frame_len++] = ev;
                        }
                    }
                } else if (rc == -EAGAIN) {
                    flags = LIBEVDEV_READ_FLAG_NORMAL;
                    break;
                } else {
                    fprintf(stderr, "Read error on %s: %s\n", path, strerror(-rc));
                    goto cleanup;
                }
            }
        }

        check_watchdogs(uidev, &st, &pending_hid, logger, cfg);
    }

cleanup:
    if (hid_fd >= 0) {
        close(hid_fd);
    }
    libevdev_grab(dev, LIBEVDEV_UNGRAB);
    libevdev_uinput_destroy(uidev);
    libevdev_free(dev);
    close(fd);
    return 0;
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [options]\n"
            "  -d, --device PATH           Input device path (default: auto-detect Kreo 3554:fa09)\n"
            "  -l, --lock-ms N             Direction lock window in ms (default: 1000)\n"
            "  -b, --bounce-ms N           Min ms between opposite ticks to ignore bounce bursts (default: 30)\n"
            "  -r, --rev-ticks N           Opposite ticks needed to reverse within lock window (default: 3)\n"
            "  -g, --rev-gap-ms N          Max ms between reversal ticks before reset (default: 450)\n"
            "  -t, --release-timeout-ms N  Synthesize key release if stuck past N ms, 0=off (default: 120)\n"
            "  --no-hidraw                 Disable passive sibling hidraw anomaly monitor\n"
            "  --hidraw-recover            Recover swallowed hid-input ticks from hidraw (default: on)\n"
            "  --no-hidraw-recover         Log hidraw anomalies without injecting recovered ticks\n"
            "  -L, --log-file PATH         Write CSV telemetry log to PATH (auto-rotates)\n"
            "  -M, --log-max-kb N          Max log file size in KB before rotating to .1 (default: 2048)\n"
            "  -v, --verbose               Log allowed/dropped knob events to stderr\n"
            "  -h, --help                  Show this help\n",
            prog);
}

int main(int argc, char **argv) {
    Config cfg = {
        .lock_ms = 1000,
        .bounce_ms = 30,
        .rev_ticks = 3,
        .rev_gap_ms = 450,
        .release_timeout_ms = 120,
        .verbose = false,
        .hidraw_monitor = true,
        .hidraw_recover = true,
        .device_path = NULL,
        .log_path = NULL,
        .log_max_bytes = 2 * 1024 * 1024,
    };

    for (int i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "-d") == 0 || strcmp(argv[i], "--device") == 0) && i + 1 < argc) {
            cfg.device_path = argv[++i];
        } else if ((strcmp(argv[i], "-l") == 0 || strcmp(argv[i], "--lock-ms") == 0) && i + 1 < argc) {
            cfg.lock_ms = atoi(argv[++i]);
        } else if ((strcmp(argv[i], "-b") == 0 || strcmp(argv[i], "--bounce-ms") == 0) && i + 1 < argc) {
            cfg.bounce_ms = atoi(argv[++i]);
        } else if ((strcmp(argv[i], "-r") == 0 || strcmp(argv[i], "--rev-ticks") == 0) && i + 1 < argc) {
            cfg.rev_ticks = atoi(argv[++i]);
        } else if ((strcmp(argv[i], "-g") == 0 || strcmp(argv[i], "--rev-gap-ms") == 0) && i + 1 < argc) {
            cfg.rev_gap_ms = atoi(argv[++i]);
        } else if ((strcmp(argv[i], "-t") == 0 || strcmp(argv[i], "--release-timeout-ms") == 0) && i + 1 < argc) {
            cfg.release_timeout_ms = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--no-hidraw") == 0) {
            cfg.hidraw_monitor = false;
            cfg.hidraw_recover = false;
        } else if (strcmp(argv[i], "--hidraw-recover") == 0) {
            cfg.hidraw_monitor = true;
            cfg.hidraw_recover = true;
        } else if (strcmp(argv[i], "--no-hidraw-recover") == 0) {
            cfg.hidraw_recover = false;
        } else if ((strcmp(argv[i], "-L") == 0 || strcmp(argv[i], "--log-file") == 0) && i + 1 < argc) {
            cfg.log_path = argv[++i];
        } else if ((strcmp(argv[i], "-M") == 0 || strcmp(argv[i], "--log-max-kb") == 0) && i + 1 < argc) {
            long kb = atol(argv[++i]);
            if (kb > 0) cfg.log_max_bytes = (size_t)kb * 1024;
        } else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--verbose") == 0) {
            cfg.verbose = true;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            usage(argv[0]);
            return 1;
        }
    }

    struct sigaction sa = {0};
    sa.sa_handler = handle_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    KnobLogger logger;
    logger_open(&logger, cfg.log_path, cfg.log_max_bytes);

    while (g_running) {
        char path[300];
        if (cfg.device_path) {
            snprintf(path, sizeof(path), "%s", cfg.device_path);
        } else if (find_kreo_device(path, sizeof(path)) != 0) {
            fprintf(stderr, "Waiting for Kreo 2.4G Consumer Control (3554:fa09)...\n");
            for (int i = 0; i < 20 && g_running; i++) {
                usleep(100000);
            }
            continue;
        }

        run_session(path, &logger, &cfg);
        if (g_running) {
            for (int i = 0; i < 10 && g_running; i++) {
                usleep(100000);
            }
        }
    }

    logger_close(&logger);
    fprintf(stderr, "Stopped.\n");
    return 0;
}
