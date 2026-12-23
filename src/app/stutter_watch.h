#pragma once

// The engine's stutter report: counts late frames on the render thread and,
// only while the picture is not smooth, looks up on the housekeeping thread
// which other program is using the graphics chip.
//
// It lives in the engine, not in the controller: the engine knows at once when
// frames are late, the answer lands in engine.log next to the numbers (so it
// survives in the kept logs), and it works while the controller is hidden,
// asleep or gone.

#include "app/gpu_usage.h"
#include "app/late_frames.h"
#include "app/smoothness_status.h"

#include <atomic>
#include <mutex>
#include <string>

struct ID3D11Device;

namespace gt {

// When to look: at once when it stops being smooth, then every kEveryS while it
// lasts. A look measures kMeasureS.
class GpuLookSchedule {
public:
    static constexpr double kMeasureS = 1.0;
    static constexpr double kEveryS = 15.0;
    enum class Step { Nothing, Begin, Finish };

    Step step(double now_s, bool smooth) {
        if (measuring_) {
            if (now_s - begun_s_ < kMeasureS) return Step::Nothing;
            measuring_ = false;
            return Step::Finish;
        }
        if (smooth || now_s < next_s_) return Step::Nothing;
        measuring_ = true;
        begun_s_ = now_s;
        next_s_ = now_s + kEveryS;
        return Step::Begin;
    }

private:
    bool measuring_ = false;
    double begun_s_ = 0.0;
    double next_s_ = 0.0;
};

// "waiting for the display 3, drawing 1": what held up the freezes. Empty
// without freezes.
std::string held_up_text(const LateFrameStats& stats);

class StutterWatch {
public:
    // device: the renderer's, to look at the right graphics chip.
    StutterWatch(ID3D11Device* device, int refresh_hz);

    // Render thread.
    void frame(double now_s, bool running) {
        counter_.set_refresh_hz(refresh_hz_.load(std::memory_order_relaxed));
        counter_.frame(now_s, running, steps_.take_longest());
    }
    // A part of the turn just ended (LoopStepTimes).
    void done(LoopStep step, double now_s) { steps_.done(step, now_s); }
    void skip() { counter_.skip(); }
    // Once a second: a log line, empty when no frame was late.
    std::string second();
    SmoothnessStatus status();
    // For the end of the log, empty when no frame was late.
    std::string session_line() const;

    // Housekeeping thread. look() returns a log line when a look is complete.
    void set_refresh_hz(int hz) { refresh_hz_.store(hz, std::memory_order_relaxed); }
    std::string look(double now_s);

private:
    LateFrameCounter counter_;  // render thread only
    LoopStepTimes steps_;       // render thread only
    std::atomic<int> refresh_hz_{0};
    std::atomic<bool> smooth_{true};
    uint64_t adapter_ = 0;

    GpuLookSchedule schedule_;  // housekeeping thread only
    GpuUsageReader reader_;
    bool no_numbers_ = false;

    std::mutex user_mutex_;  // held for a copy only
    bool looked_ = false;
    GpuUser user_;
};

}  // namespace gt
