// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#include "osdep/timer.h"

struct vo_frame_recovery {
    int64_t slot;   // ideal submission time, before vsync rounding
    int64_t until;  // hard limit, never extended during recovery
};

// Require about two refreshes per frame, allowing for 1000/1001 rates.
static inline bool vo_recovery_supported(int64_t duration, double vsync)
{
    return vsync > 1 && duration >= 1.99 * vsync;
}

// An on-time draw blocked inside the driver. Only try to recover an isolated
// stall that also consumed the following frame's entire display interval.
static inline bool vo_recovery_start(struct vo_frame_recovery *r, int64_t start,
                                     int64_t pts, int64_t duration, int64_t submit)
{
    if (start > pts || duration <= 0 || submit - pts <= 2 * duration)
        return false;
    if (start < r->until || submit - pts > MP_TIME_MS_TO_NS(180)) {
        *r = (struct vo_frame_recovery){0};
        return false;
    }
    r->slot = submit;
    r->until = submit + MP_TIME_MS_TO_NS(200);
    return true;
}

// At 60 fps, even the usual 20 ms jitter tolerance exceeds a full frame.
// If a modest correction would erase it, spend spare repeats first. Leave
// the regular drop policy in force when lag builds beyond two tolerances.
static inline bool vo_recovery_can_trim(double lag, int correction, int vsyncs)
{
    return lag > 0 && lag <= 0.040 && vsyncs >= 2 && correction <= -vsyncs;
}

// Display sync already corrects A/V drift by changing repeat counts.
// During recovery, spend at most half a frame's refreshes on catch-up.
static inline int vo_recovery_drop_repeat(int correction, int vsyncs)
{
    return correction < -(vsyncs / 2) ? -(vsyncs / 2) : correction;
}

// Aim for twice the video cadence until back on schedule. Round each target
// separately so e.g. 24 fps on 60 Hz alternates one and two refresh intervals
// instead of accumulating rounding errors. Stop on a second stall.
static inline int64_t vo_recovery_delay(struct vo_frame_recovery *r,
                                        int64_t now, int64_t target,
                                        int64_t duration, double vsync)
{
    if (!r->until)
        return 0;
    int64_t next = r->slot + duration / 2;
    if (next < now)
        next = now;
    if (next > target && next <= r->until && now <= r->slot + duration &&
        vo_recovery_supported(duration, vsync))
    {
        int64_t delay = llrint(round((next - target) / vsync) * vsync);
        if (delay > 0 && target + delay <= r->until) {
            r->slot = next;
            return delay;
        }
    }
    *r = (struct vo_frame_recovery){0};
    return 0;
}
