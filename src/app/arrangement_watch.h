#pragma once

// For a while after a start, a layout change or the glasses coming back,
// Windows may put the laptop panel back or drop a virtual desktop. Looking for
// that asks Windows about every display, which took 8 to 70 ms on the laptop:
// on the render thread each look was a visible freeze, twice a second.
//
// So the housekeeping thread looks (look()), and the render thread acts only
// when that found something. The render thread checks again for itself first.

#include <mutex>
#include <vector>

namespace gt {

class ArrangementWatch {
public:
    // Render thread: which virtual displays must be there, watched until until_s.
    void expect(std::vector<int> driver_indices, double until_s) {
        const std::lock_guard<std::mutex> lock(mutex_);
        driver_indices_ = std::move(driver_indices);
        until_s_ = until_s;
    }

    bool active(double now_s) {
        const std::lock_guard<std::mutex> lock(mutex_);
        return now_s < until_s_;
    }

    // Housekeeping thread: true when something is wrong. Windows is asked
    // outside the lock, so expect() never waits for it.
    //   panel_attached()          the detached laptop panel is on again
    //   display_missing(indices)  one of these virtual displays is not on
    template <typename PanelAttached, typename DisplayMissing>
    bool look(double now_s, PanelAttached&& panel_attached, DisplayMissing&& display_missing) {
        std::vector<int> indices;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            if (now_s >= until_s_) return false;
            indices = driver_indices_;
        }
        return panel_attached() || display_missing(indices);
    }

private:
    std::mutex mutex_;
    std::vector<int> driver_indices_;
    double until_s_ = -1.0;
};

}  // namespace gt
