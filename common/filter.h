#ifndef KREO_KNOB_FILTER_H
#define KREO_KNOB_FILTER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    int lock_ms;
    int bounce_ms;
    int rev_ticks;
    int rev_gap_ms;
    int release_timeout_ms;
    bool verbose;
    bool hidraw_monitor;
    bool hidraw_recover;
    const char *device_path;
    const char *log_path;
    size_t log_max_bytes;
} Config;

typedef enum {
    VOL_KEY_IDLE = 0,
    VOL_KEY_EMITTED = 1,
    VOL_KEY_SUPPRESSED = 2,
} VolKeyState;

typedef struct {
    int cur_dir; /* -1 (down), 0 (unset), +1 (up) */
    int64_t last_event_ms;
    int64_t last_good_ms;
    int rev_count;
    int64_t last_rev_ms;

    /* Index 0 = KEY_VOLUMEDOWN, Index 1 = KEY_VOLUMEUP */
    VolKeyState key_state[2];
    int64_t key_down_ms[2];
} FilterState;

typedef struct {
    bool allow;
    const char *reason;
    int64_t dt_prev_ms;
    int64_t dt_good_ms;
    int64_t dt_rev_ms;
} FilterDecision;

static inline int vol_dir_to_idx(int dir) {
    return (dir > 0) ? 1 : 0;
}

static inline void filter_reset_direction(FilterState *st) {
    st->cur_dir = 0;
    st->rev_count = 0;
    st->last_rev_ms = 0;
}

static inline FilterDecision filter_knob_press(FilterState *st, int dir, int64_t now_ms, const Config *cfg) {
    FilterDecision dec = {
        .allow = false,
        .reason = "unknown",
        .dt_prev_ms = st->last_event_ms > 0 ? (now_ms - st->last_event_ms) : -1,
        .dt_good_ms = st->last_good_ms > 0 ? (now_ms - st->last_good_ms) : -1,
        .dt_rev_ms = st->last_rev_ms > 0 ? (now_ms - st->last_rev_ms) : -1,
    };
    st->last_event_ms = now_ms;

    if (st->cur_dir == 0) {
        st->cur_dir = dir;
        st->last_good_ms = now_ms;
        st->rev_count = 0;
        dec.allow = true;
        dec.reason = "init";
        return dec;
    }

    if (dir == st->cur_dir) {
        st->rev_count = 0;
        st->last_good_ms = now_ms;
        dec.allow = true;
        dec.reason = "same_dir";
        return dec;
    }

    /* Opposite direction */
    if (now_ms - st->last_good_ms > cfg->lock_ms) {
        st->cur_dir = dir;
        st->rev_count = 0;
        st->last_good_ms = now_ms;
        dec.allow = true;
        dec.reason = "lock_expired";
        return dec;
    }

    int64_t dt_rev = now_ms - st->last_rev_ms;
    bool bounced = false;
    if (st->rev_count == 0 || dt_rev > cfg->rev_gap_ms) {
        st->rev_count = 1;
        st->last_rev_ms = now_ms;
    } else if (dt_rev >= cfg->bounce_ms) {
        st->rev_count++;
        st->last_rev_ms = now_ms;
    } else {
        bounced = true;
    }

    if (st->rev_count >= cfg->rev_ticks) {
        st->cur_dir = dir;
        st->rev_count = 0;
        st->last_good_ms = now_ms;
        dec.allow = true;
        dec.reason = "rev_accept";
        return dec;
    }

    dec.allow = false;
    dec.reason = bounced ? "bounce_drop" : "rev_drop";
    return dec;
}

/*
 * Handles a volume key event (value: 1=press, 0=release, 2=repeat).
 * Returns true if the event should be forwarded to uinput.
 * Sets *out_dec and *out_logged=true when a press decision was evaluated.
 */
static inline bool filter_handle_vol_key(FilterState *st,
                                         int dir,
                                         int value,
                                         int64_t now_ms,
                                         const Config *cfg,
                                         FilterDecision *out_dec,
                                         bool *out_logged) {
    int idx = vol_dir_to_idx(dir);
    *out_logged = false;

    if (value == 1) {
        FilterDecision dec = filter_knob_press(st, dir, now_ms, cfg);
        *out_dec = dec;
        *out_logged = true;
        if (dec.allow) {
            st->key_state[idx] = VOL_KEY_EMITTED;
            st->key_down_ms[idx] = now_ms;
            return true;
        }
        st->key_state[idx] = VOL_KEY_SUPPRESSED;
        return false;
    }

    if (value == 2) {
        if (st->key_state[idx] == VOL_KEY_EMITTED) {
            st->key_down_ms[idx] = now_ms;
            return true;
        }
        return false;
    }

    /* value == 0 (release) */
    if (st->key_state[idx] == VOL_KEY_EMITTED) {
        st->key_state[idx] = VOL_KEY_IDLE;
        st->key_down_ms[idx] = 0;
        return true;
    }
    st->key_state[idx] = VOL_KEY_IDLE;
    st->key_down_ms[idx] = 0;
    return false;
}

/*
 * Checks whether an emitted volume key has exceeded release_timeout_ms without
 * receiving a hardware release. If so, clears its state and returns true.
 */
static inline bool filter_check_watchdog(FilterState *st, int dir, int64_t now_ms, const Config *cfg) {
    if (cfg->release_timeout_ms <= 0) {
        return false;
    }
    int idx = vol_dir_to_idx(dir);
    if (st->key_state[idx] == VOL_KEY_EMITTED &&
        st->key_down_ms[idx] > 0 &&
        (now_ms - st->key_down_ms[idx]) >= cfg->release_timeout_ms) {
        st->key_state[idx] = VOL_KEY_IDLE;
        st->key_down_ms[idx] = 0;
        return true;
    }
    return false;
}

#endif /* KREO_KNOB_FILTER_H */
