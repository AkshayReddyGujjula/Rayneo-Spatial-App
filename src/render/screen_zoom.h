#pragma once

#include "layout/layout.h"

#include <algorithm>

namespace gt {

// The zoom shortcut: one screen comes closer and goes back. A view effect
// only: nothing here reaches the saved layout, Windows or the mouse.

inline constexpr float kZoomMoveS = 0.2f;

// The screen as it is drawn at this zoom. It keeps its direction (so it stays
// world-locked where it was) and moves towards the wearer, which magnifies it
// around its own centre; it already faces the wearer there.
inline ScreenLayout zoomed_screen(ScreenLayout screen, float factor) {
    screen.distance_m /= (std::max)(factor, 1.0f);
    return screen;
}

class ScreenZoom {
public:
    // One press: brings the looked-at screen closer, or puts the zoomed one
    // back, wherever the wearer looks by then. A press during the way back
    // turns the movement around.
    void toggle(int looked_at) {
        if (screen_ >= 0 && opening_) {
            opening_ = false;
            return;
        }
        if (looked_at < 0) return;
        if (looked_at != screen_) progress_ = 0.0f;
        screen_ = looked_at;
        opening_ = true;
    }

    // Back to normal at once (the layout changed under it).
    void cancel() { *this = ScreenZoom{}; }

    void update(float dt_s) {
        if (screen_ < 0) return;
        // A stalled frame must not swallow the whole movement.
        const float step = std::clamp(dt_s, 0.0f, 0.05f) / kZoomMoveS;
        progress_ = std::clamp(progress_ + (opening_ ? step : -step), 0.0f, 1.0f);
        if (!opening_ && progress_ <= 0.0f) cancel();
    }

    int screen() const { return screen_; }  // -1: nothing is zoomed

    // Eased between 1 and full.
    float factor(float full) const {
        const float eased = progress_ * progress_ * (3.0f - 2.0f * progress_);
        return 1.0f + (full - 1.0f) * eased;
    }

private:
    int screen_ = -1;
    float progress_ = 0.0f;
    bool opening_ = false;
};

}  // namespace gt
