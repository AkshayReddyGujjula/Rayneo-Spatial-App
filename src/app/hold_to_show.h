#pragma once

#include <algorithm>

namespace gt {

// Something that is on the display while a shortcut is held down, with a short
// fade. Pure bookkeeping: the caller passes the time and whether the keys are
// down. Costs its owner one active() check per frame while nothing is shown.
class HoldToShow {
public:
    static constexpr double kFadeS = 0.1;

    // The shortcut fired. Also turns a running fade-out around.
    void press() {
        if (!active_) {
            level_ = 0.0;
            last_s_ = -1.0;
        }
        active_ = true;
        held_ = true;
    }

    // Once per frame while active(). keys_down: every key of the shortcut is
    // down right now; one release ends the hold until the next press().
    // ready: false while there is nothing to show yet.
    void update(double now_s, bool keys_down, bool ready) {
        // A stalled frame must not swallow the whole fade.
        const double dt = last_s_ < 0.0 ? 0.0 : std::clamp(now_s - last_s_, 0.0, 1.0 / 30.0);
        last_s_ = now_s;
        held_ = held_ && keys_down;
        if (!held_) {
            level_ -= dt / kFadeS;
        } else if (ready) {
            level_ += dt / kFadeS;
        }
        level_ = std::clamp(level_, 0.0, 1.0);
        active_ = held_ || level_ > 0.0;
    }

    void cancel() { *this = HoldToShow{}; }

    bool active() const { return active_; }  // held or still fading
    bool held() const { return held_; }
    float level() const {  // 0..1, eased
        return static_cast<float>(level_ * level_ * (3.0 - 2.0 * level_));
    }

private:
    bool active_ = false;
    bool held_ = false;
    double level_ = 0.0;
    double last_s_ = -1.0;
};

}  // namespace gt
