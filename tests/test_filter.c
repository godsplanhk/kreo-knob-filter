#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "filter.h"

static Config default_cfg(void) {
    Config c = {
        .lock_ms = 1000,
        .bounce_ms = 30,
        .rev_ticks = 3,
        .rev_gap_ms = 450,
        .release_timeout_ms = 120,
    };
    return c;
}

static void test_single_bounce_dropped_with_paired_release(void) {
    Config cfg = default_cfg();
    FilterState st = {0};
    FilterDecision dec;
    bool logged = false;

    /* Initial VOL_UP press + release -> allowed */
    assert(filter_handle_vol_key(&st, +1, 1, 1000, &cfg, &dec, &logged) == true);
    assert(logged && dec.allow && strcmp(dec.reason, "init") == 0);
    assert(filter_handle_vol_key(&st, +1, 0, 1020, &cfg, &dec, &logged) == true);
    assert(!logged);

    /* Next VOL_UP -> same_dir allowed */
    assert(filter_handle_vol_key(&st, +1, 1, 1080, &cfg, &dec, &logged) == true);
    assert(logged && dec.allow && strcmp(dec.reason, "same_dir") == 0);
    assert(filter_handle_vol_key(&st, +1, 0, 1100, &cfg, &dec, &logged) == true);

    /* Stray VOL_DOWN bounce at +22ms -> press dropped, matching release ALSO dropped */
    assert(filter_handle_vol_key(&st, -1, 1, 1102, &cfg, &dec, &logged) == false);
    assert(logged && !dec.allow && strcmp(dec.reason, "rev_drop") == 0);
    assert(filter_handle_vol_key(&st, -1, 0, 1122, &cfg, &dec, &logged) == false);

    /* Rapid second VOL_DOWN bounce 22ms later (<30ms bounce_ms) -> bounce_drop, rev_count stays 1 */
    assert(filter_handle_vol_key(&st, -1, 1, 1124, &cfg, &dec, &logged) == false);
    assert(logged && !dec.allow && strcmp(dec.reason, "bounce_drop") == 0);
    assert(st.rev_count == 1);
    assert(filter_handle_vol_key(&st, -1, 0, 1144, &cfg, &dec, &logged) == false);

    /* Resume VOL_UP -> allowed and resets rev_count */
    assert(filter_handle_vol_key(&st, +1, 1, 1180, &cfg, &dec, &logged) == true);
    assert(logged && dec.allow && st.rev_count == 0);
    assert(filter_handle_vol_key(&st, +1, 0, 1200, &cfg, &dec, &logged) == true);
}

static void test_intentional_reversal_after_3_ticks(void) {
    Config cfg = default_cfg();
    FilterState st = {0};
    FilterDecision dec;
    bool logged = false;

    assert(filter_handle_vol_key(&st, +1, 1, 1000, &cfg, &dec, &logged) == true);
    assert(filter_handle_vol_key(&st, +1, 0, 1020, &cfg, &dec, &logged) == true);

    /* 3 intentional VOL_DOWN ticks spaced 80ms apart (>= 30ms bounce_ms, <= 450ms rev_gap_ms) */
    assert(filter_handle_vol_key(&st, -1, 1, 1100, &cfg, &dec, &logged) == false);
    assert(filter_handle_vol_key(&st, -1, 0, 1120, &cfg, &dec, &logged) == false);

    assert(filter_handle_vol_key(&st, -1, 1, 1180, &cfg, &dec, &logged) == false);
    assert(filter_handle_vol_key(&st, -1, 0, 1200, &cfg, &dec, &logged) == false);

    assert(filter_handle_vol_key(&st, -1, 1, 1260, &cfg, &dec, &logged) == true);
    assert(logged && dec.allow && strcmp(dec.reason, "rev_accept") == 0);
    assert(st.cur_dir == -1);
    assert(filter_handle_vol_key(&st, -1, 0, 1280, &cfg, &dec, &logged) == true);
}

static void test_lock_expiry_and_mute_reset(void) {
    Config cfg = default_cfg();
    FilterState st = {0};
    FilterDecision dec;
    bool logged = false;

    assert(filter_handle_vol_key(&st, +1, 1, 1000, &cfg, &dec, &logged) == true);
    assert(filter_handle_vol_key(&st, +1, 0, 1020, &cfg, &dec, &logged) == true);

    /* > 1000ms later -> immediate reversal allowed */
    assert(filter_handle_vol_key(&st, -1, 1, 2100, &cfg, &dec, &logged) == true);
    assert(logged && dec.allow && strcmp(dec.reason, "lock_expired") == 0);
    assert(filter_handle_vol_key(&st, -1, 0, 2120, &cfg, &dec, &logged) == true);

    /* Mute resets direction lock -> immediate opposite turn allowed even 100ms later */
    filter_reset_direction(&st);
    assert(filter_handle_vol_key(&st, +1, 1, 2200, &cfg, &dec, &logged) == true);
    assert(logged && dec.allow && strcmp(dec.reason, "init") == 0);
    assert(filter_handle_vol_key(&st, +1, 0, 2220, &cfg, &dec, &logged) == true);
}

static void test_watchdog_synthesizes_missing_release(void) {
    Config cfg = default_cfg();
    FilterState st = {0};
    FilterDecision dec;
    bool logged = false;

    /* Press VOL_UP, never release */
    assert(filter_handle_vol_key(&st, +1, 1, 5000, &cfg, &dec, &logged) == true);
    assert(filter_check_watchdog(&st, +1, 5080, &cfg) == false);
    assert(filter_check_watchdog(&st, +1, 5120, &cfg) == true);

    /* Watchdog cleared state; late stray release from hardware must be dropped */
    assert(filter_check_watchdog(&st, +1, 5200, &cfg) == false);
    assert(filter_handle_vol_key(&st, +1, 0, 5250, &cfg, &dec, &logged) == false);
}

int main(void) {
    test_single_bounce_dropped_with_paired_release();
    test_intentional_reversal_after_3_ticks();
    test_lock_expiry_and_mute_reset();
    test_watchdog_synthesizes_missing_release();
    printf("All kreo-knob-filter unit tests passed.\n");
    return 0;
}
