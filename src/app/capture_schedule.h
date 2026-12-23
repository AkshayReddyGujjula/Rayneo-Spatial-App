#pragma once

#include "layout/layout.h"

#include <cmath>

namespace gt {

// When each screen's desktop capture is polled. Pure bookkeeping (no Windows),
// covered by view_selftest.
//
//  * A screen that is in view is polled at active_fps, whatever its angle.
//    The old rule used only the angle between the view and the screen's
//    centre, so the near half of a side screen could already be on the glasses
//    while it still refreshed at idle_fps (once a second).
//  * A screen that is out of view cannot be seen, so it drops to the policy's
//    mid/idle rates. Nothing is lost: the poll runs before the draw of the same
//    frame, so a screen that enters the view is refreshed in that very frame.
struct CaptureTier {
    int tier = 1;  // 0 = active_fps, 1 = mid_fps, 2 = idle_fps
    double next_poll_s = 0.0;
};

inline int capture_tier_for(const CapturePolicy& policy, bool in_view, float yaw_delta_deg,
                            int previous_tier) {
    if (in_view) return 0;
    // Hysteresis between the two cones for the out-of-view tiers.
    if (yaw_delta_deg <= policy.leave_deg) return 1;
    if (yaw_delta_deg >= policy.enter_deg) return 2;
    return previous_tier == 0 ? 1 : previous_tier;
}

inline double capture_interval_s(const CapturePolicy& policy, int tier) {
    const int fps = tier == 0 ? policy.active_fps : (tier == 1 ? policy.mid_fps : policy.idle_fps);
    return 1.0 / static_cast<double>(fps);
}

// The next time something is due that runs every interval_s. After a stall (the
// PC slept) it goes on from now instead of catching up on every missed turn.
inline double next_due_s(double due_s, double interval_s, double now_s) {
    const double next = due_s + interval_s;
    return next > now_s ? next : now_s + interval_s;
}

// Returns true when the screen should be polled in this frame, and schedules
// the next poll. frame_s is the display's frame period. The due time advances
// by whole intervals and is met with half a frame of tolerance: with the plain
// "now >= last + interval" rule a 120 fps policy on a 120 Hz display missed its
// deadline by microseconds of jitter and skipped every other frame.
inline bool capture_due(CaptureTier& state, const CapturePolicy& policy, bool in_view,
                        float yaw_delta_deg, double now_s, double frame_s) {
    const int tier = capture_tier_for(policy, in_view, yaw_delta_deg, state.tier);
    if (tier < state.tier) {
        // Promoted: the pending due time belongs to the slower rate.
        state.next_poll_s = now_s;
    }
    state.tier = tier;
    if (now_s + 0.5 * frame_s < state.next_poll_s) return false;
    const double interval = capture_interval_s(policy, tier);
    state.next_poll_s += interval;
    // After a stall, or on the first poll, restart the cadence from now.
    if (state.next_poll_s < now_s + 0.5 * interval || state.next_poll_s > now_s + interval + frame_s) {
        state.next_poll_s = now_s + interval;
    }
    return true;
}

}  // namespace gt
