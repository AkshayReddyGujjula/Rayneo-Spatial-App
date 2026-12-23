#pragma once

#include <algorithm>
#include <array>
#include <cstddef>

namespace gt {

// When the engine rests while the glasses lie on a table: picture off, no
// desktop capture, a few loop turns per second. Pure bookkeeping (no Windows),
// covered by rest_selftest. TableDetector says whether the glasses lie still.
//
// Keyboard and mouse: recent input keeps the engine from going to rest, because
// the laptop panel is off while the workspace runs and somebody may be looking
// at the glasses on the table. Input does not wake a resting engine: a mouse on
// a shaking table reports movement all night, and whoever wants the picture
// back touches the glasses or presses a hotkey.
class RestMode {
public:
    struct Config {
        bool enabled = true;
        double input_idle_s = 120.0;  // no keyboard or mouse for this long
        double awake_s = 50.0;        // at least this long after a wake-up
        double fade_out_s = 1.5;
        double fade_in_s = 0.1;
    };
    enum class Event { None, Resting, Awake };

    RestMode() = default;
    explicit RestMode(const Config& config) : config_(config) {}

    void set_enabled(bool enabled) { config_.enabled = enabled; }

    // Once per loop turn. on_table: TableDetector::on_table() of a live sensor.
    Event update(double now_s, bool on_table, double input_idle_s) {
        // A loop turn after a rest is up to a quarter second long; the fade
        // starts with that frame, it does not skip ahead.
        const double dt = std::clamp(now_s - last_s_, 0.0, 1.0 / 30.0);
        last_s_ = now_s;
        Event event = Event::None;
        if (resting_ && (!config_.enabled || !on_table)) {
            wake(now_s, config_.enabled ? "the glasses moved" : "switched off");
        }
        if (woken_) {
            woken_ = false;
            event = Event::Awake;
        } else if (!resting_ && config_.enabled && on_table &&
                   input_idle_s >= config_.input_idle_s && now_s >= awake_until_s_) {
            resting_ = true;
            since_s_ = now_s;
            event = Event::Resting;
        }
        // The frame that wakes only captures; the picture comes back from the
        // next one on, so an old desktop image is never shown.
        const double step = event == Event::Awake ? 0.0
                            : resting_            ? -dt / config_.fade_out_s
                                                  : dt / config_.fade_in_s;
        level_ = std::clamp(level_ + step, 0.0, 1.0);
        return event;
    }

    // A hotkey, a recenter, a changed setting or layout: awake at once, and
    // not back to rest for a while.
    void wake(double now_s, const char* reason) {
        awake_until_s_ = now_s + config_.awake_s;
        if (!resting_) return;
        resting_ = false;
        woken_ = true;
        reason_ = reason;
        rested_s_ = now_s - since_s_;
    }

    bool resting() const { return resting_; }
    // Resting and the picture is off: nothing to capture, slow loop.
    bool dark() const { return resting_ && level_ <= 0.0; }
    // Brightness of the picture, 0..1.
    float level() const { return static_cast<float>(level_); }
    // Of the last wake-up, for the log.
    const char* wake_reason() const { return reason_; }
    double rested_s() const { return rested_s_; }

private:
    Config config_;
    bool resting_ = false;
    bool woken_ = false;
    double level_ = 1.0;
    double last_s_ = 0.0;
    double since_s_ = 0.0;
    double rested_s_ = 0.0;
    double awake_until_s_ = 0.0;
    const char* reason_ = "";
};

// After a rest every screen still holds the picture from before it. A screen is
// shown once its capture has answered: with a new picture, or with "nothing
// changed". A capture that had to start again cannot know what changed, so it
// has to deliver a picture first.
class OldPictures {
public:
    // A capture that cannot deliver must not hide its screen for good.
    static constexpr double kLongestHiddenS = 2.0;

    // While the picture is off; the last call counts.
    void darken(double now_s) {
        screens_.fill(State::Unknown);
        until_s_ = now_s + kLongestHiddenS;
    }
    // The two seconds start here: a layout change or the PC's sleep can lie
    // between the last dark turn and this one. What the captures said stays.
    void awake(double now_s) { until_s_ = now_s + kLongestHiddenS; }
    void updated(std::size_t screen) { set(screen, State::Current); }
    void unchanged(std::size_t screen) {
        if (screen < screens_.size() && screens_[screen] == State::Unknown) set(screen, State::Current);
    }
    void capture_restarted(std::size_t screen) {
        if (screen < screens_.size() && screens_[screen] == State::Unknown) set(screen, State::NeedsPicture);
    }
    bool hidden(std::size_t screen, double now_s) const {
        return screen < screens_.size() && screens_[screen] != State::Current && now_s < until_s_;
    }

private:
    enum class State { Current, Unknown, NeedsPicture };
    void set(std::size_t screen, State state) {
        if (screen < screens_.size()) screens_[screen] = state;
    }
    std::array<State, 16> screens_{};
    double until_s_ = 0.0;
};

}  // namespace gt
