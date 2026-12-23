#pragma once

// Counts the display refreshes the render loop missed. The loop calls frame()
// once per turn with its own clock; everything else is arithmetic on the gap
// since the turn before, so it costs a few nanoseconds.
//
// Late means "at least one refresh showed the old picture". A freeze is a gap
// of 25 ms or more: three refreshes at 120 Hz, two at 60 Hz.
//
// Not counted: start-up (until the caller says the engine runs, plus a second),
// gaps the engine caused on purpose (skip()), and gaps over five seconds (the
// PC slept).

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace gt {

struct LateFrameStats {
    uint64_t missed = 0;   // refreshes without a new picture
    uint64_t freezes = 0;  // gaps of kFreezeS or more
    double longest_ms = 0.0;  // longest late gap, 0 = none

    void add(uint64_t missed_refreshes, bool freeze, double gap_ms) {
        missed += missed_refreshes;
        freezes += freeze ? 1u : 0u;
        longest_ms = std::max(longest_ms, gap_ms);
    }
};

class LateFrameCounter {
public:
    static constexpr double kFreezeS = 0.025;
    static constexpr double kSettleS = 1.0;       // not counted after start-up and after a long pause
    static constexpr double kLongPauseS = 0.25;   // a skipped gap this long is followed by kSettleS
    static constexpr double kPcSleptS = 5.0;
    // "Not smooth right now", over the last kWindowSeconds: this many freezes,
    // or this share of all refreshes missed.
    static constexpr int kWindowSeconds = 5;
    static constexpr uint64_t kRoughFreezes = 3;
    static constexpr double kRoughMissedShare = 0.10;

    // The display's rate, 0 = unknown (then nothing is counted).
    void set_refresh_hz(int hz) {
        if (hz == hz_) return;
        hz_ = hz;
        settle_ = true;
    }

    // The gap up to the next frame() is deliberate. A loop that slows down on
    // purpose calls this every turn.
    void skip() { skip_ = true; }

    // running: start-up is over. Only its first true matters.
    void frame(double now_s, bool running) {
        const double gap = now_s - last_s_;
        const bool skipped = skip_ || last_s_ < 0.0;
        last_s_ = now_s;
        skip_ = false;
        if (!started_) {
            if (!running) return;
            started_ = true;
            settle_ = true;
        }
        if (settle_ || (skipped && gap >= kLongPauseS)) {
            settle_ = false;
            count_from_s_ = now_s + kSettleS;
            return;
        }
        if (skipped || now_s < count_from_s_ || hz_ <= 0 || gap > kPcSleptS) return;
        // Whole refreshes: the loop wakes a little before or after each one.
        const double refreshes = std::round(gap * hz_);
        if (refreshes < 2.0) return;
        const bool freeze = refreshes / hz_ >= kFreezeS - 0.0005;
        const auto missed = static_cast<uint64_t>(refreshes) - 1;
        second_.add(missed, freeze, gap * 1000.0);
        session_.add(missed, freeze, gap * 1000.0);
    }

    // Closes the current second and returns it. Call once a second.
    LateFrameStats take_second() {
        const LateFrameStats done = second_;
        second_ = {};
        window_[next_] = done;
        next_ = (next_ + 1) % window_.size();
        return done;
    }

    const LateFrameStats& session() const { return session_; }
    bool started() const { return started_ && hz_ > 0; }

    // Over the last kWindowSeconds closed seconds.
    bool smooth() const {
        uint64_t missed = 0;
        uint64_t freezes = 0;
        for (const LateFrameStats& second : window_) {
            missed += second.missed;
            freezes += second.freezes;
        }
        return freezes < kRoughFreezes &&
               static_cast<double>(missed) <= kRoughMissedShare * hz_ * kWindowSeconds;
    }

private:
    int hz_ = 0;
    double last_s_ = -1.0;
    double count_from_s_ = 0.0;
    bool started_ = false;
    bool settle_ = false;
    bool skip_ = false;
    LateFrameStats second_;
    LateFrameStats session_;
    std::array<LateFrameStats, kWindowSeconds> window_{};
    size_t next_ = 0;
};

}  // namespace gt
