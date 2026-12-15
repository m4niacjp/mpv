// SPDX-License-Identifier: LGPL-2.1-or-later

#include <math.h>
#include <stdlib.h>

#include "test_utils.h"
#include "video/out/frame_recovery.h"

static void check_cadence(double fps, double hz)
{
    int64_t duration = llrint(1e9 / fps);
    double vsync = 1e9 / hz;
    int64_t pts = MP_TIME_S_TO_NS(1);
    int64_t submit = pts + MP_TIME_MS_TO_NS(150);
    int64_t now = submit;
    struct vo_frame_recovery r = {0};
    assert_true(vo_recovery_supported(duration, vsync));
    assert_true(vo_recovery_start(&r, pts - duration, pts, duration, submit));
    int count = 0;
    for (int i = 1; i < 32; i++) {
        int64_t target = pts + llrint(round(i * duration / vsync) * vsync);
        int64_t delay = vo_recovery_delay(&r, now, target, duration, vsync);
        if (!delay)
            break;
        int64_t next = target + delay;
        assert_true(next > now);
        assert_true(next <= submit + MP_TIME_MS_TO_NS(200));
        assert_true(llabs(next - (submit + i * (duration / 2))) <= vsync / 2 + 1);
        assert_true(fabs(delay - round(delay / vsync) * vsync) <= 1);
        count++;
        now = next;
    }
    assert_true(count > 0);
    assert_true(now >= submit + MP_TIME_MS_TO_NS(150) - duration);
    assert_int_equal(r.until, 0);
}

int main(void)
{
    check_cadence(60, 240);
    check_cadence(60, 144);
    check_cadence(60000.0 / 1001, 144);
    check_cadence(60, 120000.0 / 1001);
    check_cadence(24, 60);
    check_cadence(50, 120);

    int64_t ms = MP_TIME_MS_TO_NS(1);
    int64_t pts = 1000 * ms;
    int64_t duration = 20 * ms;
    int64_t submit = pts + 100 * ms;
    struct vo_frame_recovery r = {0};
    assert_false(vo_recovery_supported(duration, 0));
    assert_false(vo_recovery_supported(duration, 1));
    assert_false(vo_recovery_supported(duration, duration));
    assert_false(vo_recovery_supported(duration, 1e9 / 60));
    assert_false(vo_recovery_supported(-1, 1e9 / 240));
    assert_false(vo_recovery_start(&r, pts + 1, pts, duration, submit));
    assert_false(vo_recovery_start(&r, pts, pts, duration, pts + 2 * duration));
    assert_false(vo_recovery_start(&r, pts, pts, duration, pts + 181 * ms));
    assert_int_equal(vo_recovery_delay(&r, submit, pts, duration, 5 * ms), 0);

    // Keep the content frame on screen while using spare display repeats.
    // Smaller corrections and positive repeats must pass through unchanged.
    assert_int_equal(vo_recovery_drop_repeat(-4, 4), -2);
    assert_int_equal(vo_recovery_drop_repeat(-1, 4), -1);
    assert_int_equal(vo_recovery_drop_repeat(-3, 3), -1);
    assert_int_equal(vo_recovery_drop_repeat(-2, 2), -1);
    assert_int_equal(vo_recovery_drop_repeat(0, 4), 0);
    assert_int_equal(vo_recovery_drop_repeat(2, 4), 2);

    // Modest display-sync drift can otherwise skip a content frame even
    // when the driver stall was fully buffered on the VPP worker.
    assert_true(vo_recovery_can_trim(0.021835, -4, 4));
    assert_true(vo_recovery_can_trim(0.023509, -3, 3));
    assert_true(vo_recovery_can_trim(0.040, -2, 2));
    assert_false(vo_recovery_can_trim(0.0401, -4, 4));
    assert_false(vo_recovery_can_trim(0.023, -1, 1));
    assert_false(vo_recovery_can_trim(0.023, -3, 4));
    assert_false(vo_recovery_can_trim(-0.023, 4, 4));
    assert_false(vo_recovery_can_trim(0.023, 0, 4));
    // Overload exceeding the available refreshes must resume full drops.
    double lag = 0.023;
    for (int i = 0; i < 10; i++) {
        if (!vo_recovery_can_trim(lag, -4, 4))
            break;
        lag += 0.012 + vo_recovery_drop_repeat(-4, 4) / 240.0;
    }
    assert_true(lag > 0.040 && lag < 0.045);

    // A second stall, lost refresh headroom, or the hard deadline restores
    // the normal expiry policy, even with a backlog of late frames.
    assert_true(vo_recovery_start(&r, pts, pts, duration, submit));
    assert_false(vo_recovery_start(&r, submit, submit, duration, submit + 100 * ms));
    assert_int_equal(r.until, 0);
    assert_true(vo_recovery_start(&r, pts, pts, duration, submit));
    assert_int_equal(vo_recovery_delay(&r, submit + duration + 1, pts, duration, 5 * ms), 0);
    assert_int_equal(r.until, 0);
    assert_true(vo_recovery_start(&r, pts, pts, duration, submit));
    assert_int_equal(vo_recovery_delay(&r, submit, pts, duration, duration), 0);
    assert_int_equal(r.until, 0);
    assert_true(vo_recovery_start(&r, pts, pts, duration, submit));
    int64_t until = r.until;
    for (int i = 0; i < 20; i++) {
        assert_true(vo_recovery_delay(&r, r.slot, pts, duration, 5 * ms) > 0);
        assert_int_equal(r.until, until);
    }
    assert_int_equal(vo_recovery_delay(&r, r.slot, pts, duration, 5 * ms), 0);
    assert_int_equal(r.until, 0);
    return 0;
}
