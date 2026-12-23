#include "app_shell/ui_model.h"

#include <cctype>

namespace gt {
namespace {

std::string lower_ascii(const std::string& text) {
    std::string out = text;
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

}  // namespace

const char* app_page_key(AppPage page) {
    switch (page) {
        case AppPage::Home:
            return "home";
        case AppPage::Layout:
            return "layout";
        case AppPage::Comfort:
            return "comfort";
        case AppPage::Tracking:
            return "tracking";
        case AppPage::Diagnostics:
            return "diagnostics";
        case AppPage::Settings:
            return "settings";
        case AppPage::Count:
        default:
            return "home";
    }
}

bool parse_app_page(const std::string& text, AppPage& page) {
    const std::string key = lower_ascii(text);
    for (int i = 0; i < kAppPageCount; ++i) {
        if (key == app_page_key(static_cast<AppPage>(i))) {
            page = static_cast<AppPage>(i);
            return true;
        }
    }
    return false;
}

const wchar_t* app_page_label(AppPage page) {
    switch (page) {
        case AppPage::Home:
            return L"Home";
        case AppPage::Layout:
            return L"Layout";
        case AppPage::Comfort:
            return L"Comfort";
        case AppPage::Tracking:
            return L"Tracking";
        case AppPage::Diagnostics:
            return L"Diagnostics";
        case AppPage::Settings:
            return L"Settings";
        case AppPage::Count:
        default:
            return L"";
    }
}

const wchar_t* app_page_title(AppPage page) {
    switch (page) {
        case AppPage::Home:
            return L"Spatial workspace";
        case AppPage::Layout:
            return L"Workspace layout";
        case AppPage::Comfort:
            return L"View comfort";
        case AppPage::Tracking:
            return L"Tracking and calibration";
        case AppPage::Diagnostics:
            return L"Diagnostics";
        case AppPage::Settings:
            return L"Settings";
        case AppPage::Count:
        default:
            return L"";
    }
}

const wchar_t* app_page_subtitle(AppPage page) {
    switch (page) {
        case AppPage::Home:
            return L"Start, steer and check your glasses workspace.";
        case AppPage::Layout:
            return L"Arrange the virtual screens around you, then save to apply.";
        case AppPage::Comfort:
            return L"Steadier text, softer screens and a warmer evening tint.";
        case AppPage::Tracking:
            return L"Head tracking behaviour and the sensor calibrations it relies on.";
        case AppPage::Diagnostics:
            return L"Every health check, the controller event log and recovery tools.";
        case AppPage::Settings:
            return L"Appearance, refresh rate, window behaviour, the setup guide and version details.";
        case AppPage::Count:
        default:
            return L"";
    }
}

const char* theme_mode_name(ThemeMode mode) {
    switch (mode) {
        case ThemeMode::Light:
            return "light";
        case ThemeMode::System:
            return "system";
        case ThemeMode::Dark:
        case ThemeMode::Count:
        default:
            return "dark";
    }
}

const wchar_t* theme_mode_label(ThemeMode mode) {
    switch (mode) {
        case ThemeMode::Light:
            return L"Light";
        case ThemeMode::System:
            return L"Match Windows";
        case ThemeMode::Dark:
        case ThemeMode::Count:
        default:
            return L"Dark";
    }
}

bool parse_theme_mode(const std::string& text, ThemeMode& mode) {
    const std::string key = lower_ascii(text);
    for (int i = 0; i < kThemeModeCount; ++i) {
        if (key == theme_mode_name(static_cast<ThemeMode>(i))) {
            mode = static_cast<ThemeMode>(i);
            return true;
        }
    }
    return false;
}

bool theme_is_dark(ThemeMode mode, bool system_uses_light_theme) {
    switch (mode) {
        case ThemeMode::Light:
            return false;
        case ThemeMode::System:
            return !system_uses_light_theme;
        case ThemeMode::Dark:
        case ThemeMode::Count:
        default:
            return true;
    }
}

bool parse_heading_lock_state(const std::string& text, HeadingLockState& state) {
    const std::string key = lower_ascii(text);
    if (key == "off") {
        state = HeadingLockState::Off;
    } else if (key == "locked") {
        state = HeadingLockState::Locked;
    } else if (key == "disturbed") {
        state = HeadingLockState::Disturbed;
    } else if (key == "relearning" || key == "re-learning") {
        state = HeadingLockState::Relearning;
    } else if (key == "acquiring") {
        state = HeadingLockState::Acquiring;
    } else if (key == "unknown" || key.empty()) {
        state = HeadingLockState::Unknown;
    } else {
        return false;
    }
    return true;
}

const wchar_t* heading_lock_label(HeadingLockState state) {
    switch (state) {
        case HeadingLockState::Off:
            return L"Gyro only";
        case HeadingLockState::Locked:
            return L"Locked";
        case HeadingLockState::Disturbed:
            return L"Interference";
        case HeadingLockState::Relearning:
            return L"Checking";
        case HeadingLockState::Acquiring:
            return L"Finding north";
        case HeadingLockState::Unknown:
        default:
            return L"Not reported";
    }
}

const wchar_t* heading_lock_detail(HeadingLockState state) {
    switch (state) {
        case HeadingLockState::Off:
            return L"Heading uses the gyro only. Calibrate the compass below to stop slow sideways drift.";
        case HeadingLockState::Locked:
            return L"Heading locked to the magnetic field, so the centre screen cannot slowly drift sideways.";
        case HeadingLockState::Disturbed:
            return L"Magnetic interference nearby: holding the current heading until the field settles.";
        case HeadingLockState::Relearning:
            return L"Checking a magnetic change (earbuds put in or taken out?) before trusting it again.";
        case HeadingLockState::Acquiring:
            return L"Finding magnetic north; this takes a few seconds after the start.";
        case HeadingLockState::Unknown:
        default:
            return L"Shown while the engine runs with head tracking and reports the heading lock.";
    }
}

EnginePhase parse_engine_phase(const std::string& text) {
    const std::string key = lower_ascii(text);
    if (key == "preparing") return EnginePhase::Preparing;
    if (key == "takeover") return EnginePhase::Takeover;
    if (key == "waiting_display") return EnginePhase::WaitingDisplay;
    if (key == "connecting") return EnginePhase::Connecting;
    if (key == "imu_warmup") return EnginePhase::ImuWarmup;
    if (key == "hold_still") return EnginePhase::HoldStill;
    if (key == "tracking") return EnginePhase::Tracking;
    if (key == "running") return EnginePhase::Running;
    if (key == "restoring") return EnginePhase::Restoring;
    return EnginePhase::Unknown;
}

StartupView startup_view(EnginePhase phase, double phase_progress, bool head_tracking) {
    StartupView view;
    const double progress = phase_progress < 0.0 ? -1.0 : (phase_progress > 1.0 ? 1.0 : phase_progress);
    switch (phase) {
        case EnginePhase::Preparing:
            view.active_step = 0;
            view.headline = L"Starting the engine";
            view.detail = L"Loading your layout and calibration.";
            break;
        case EnginePhase::Takeover:
            view.active_step = 0;
            view.headline = L"Setting up your screens";
            view.detail = L"Creating the virtual screens and arranging your displays. This can take up to "
                          L"half a minute, and the screens may flicker.";
            break;
        case EnginePhase::WaitingDisplay:
            view.active_step = 0;
            view.headline = L"Waiting for the glasses display";
            view.detail = L"The glasses display dropped out while the screens were arranged. Waiting up to "
                          L"15 seconds for it to come back.";
            break;
        case EnginePhase::Connecting:
            view.active_step = 1;
            view.headline = L"Connecting to the glasses sensor";
            view.detail = L"Waiting for the head-tracking sensor in the glasses to start. If this takes "
                          L"long, check the glasses cable.";
            break;
        case EnginePhase::ImuWarmup:
            view.active_step = 2;
            view.progress = progress;
            view.get_ready = progress >= kStartupGetReadyAt;
            if (view.get_ready) {
                view.headline = L"Get ready to hold still";
                view.detail = L"Look straight ahead. In a moment, keep your head still for about two "
                              L"seconds.";
            } else {
                view.headline = L"Warming up the sensor";
                view.detail = L"Put the glasses on and look straight ahead. You will be asked to keep "
                              L"still in a few seconds.";
            }
            break;
        case EnginePhase::HoldStill:
            view.active_step = 3;
            view.progress = progress < 0.0 ? 0.0 : progress;
            view.hold_still = true;
            view.headline = L"Hold your head still";
            view.detail = view.progress > 0.0
                              ? L"Measuring the sensor while you keep still. Any movement starts it again."
                              : L"Keep looking straight ahead without moving. Measuring starts as soon as "
                                L"your head is steady.";
            break;
        case EnginePhase::Tracking:
        case EnginePhase::Running:
        case EnginePhase::Restoring:
        case EnginePhase::Unknown:
        default:
            return view;
    }
    if (!head_tracking) {
        // Without head tracking only the screen setup is waited for; the
        // sensor steps never happen, so a sensor phase shows nothing.
        if (view.active_step > 0) {
            return StartupView{};
        }
        view.step_count = 0;
    } else {
        view.step_count = kStartupStepCount;
    }
    view.visible = true;
    return view;
}

int display_scale_choice_index(int display_scale_pct) {
    for (int i = 0; i < kDisplayScaleChoiceCount; ++i) {
        if (kDisplayScaleChoices[i] == display_scale_pct) {
            return i;
        }
    }
    return -1;
}

ExactRefreshView exact_refresh_view(const ExactRefreshState& state) {
    ExactRefreshView view;
    view.enabled = state.driver_ready && !state.engine_busy && !state.working;
    if (state.registered && !state.restart_needed) {
        view.tone = ExactRefreshView::Tone::Ok;
        view.badge = L"On";
        view.detail = L"The virtual screens update in step with the glasses: the smoothest motion for the "
                      L"least work.";
        view.removes = true;
        view.action = state.ours ? L"Turn off" : L"";
    } else if (state.restart_needed) {
        view.tone = ExactRefreshView::Tone::Warning;
        view.badge = L"Restart Windows";
        if (state.registered) {
            view.detail = L"Saved, but the display driver has not picked it up yet. Restart Windows once, or "
                          L"stop everything that uses virtual displays and try again.";
            view.action = L"Try again";
        } else {
            view.detail = L"Turned off. The display driver keeps the mode until Windows restarts.";
        }
    } else if (!state.driver_ready) {
        view.badge = L"Off";
        view.detail = L"Needs the Parsec virtual display driver, which is not ready on this PC.";
    } else {
        view.badge = L"Off";
        view.detail = L"The display driver has no 120 Hz mode of its own, so the virtual screens run at 144 Hz: "
                      L"more work, and slightly uneven on 120 Hz glasses. This adds the missing mode. Windows "
                      L"asks for administrator permission once.";
        view.action = L"Enable exact 120 Hz";
    }
    if (state.working) {
        view.action = L"Working...";
    } else if (state.engine_busy && !view.action.empty()) {
        view.detail += L" Stop the engine first to change this.";
    }
    return view;
}

int refresh_hz_choice_index(int refresh_hz) {
    for (int i = 0; i < kRefreshHzChoiceCount; ++i) {
        if (kRefreshHzChoices[i] == refresh_hz) {
            return i;
        }
    }
    return -1;
}

int predict_ms_choice_index(int predict_ms) {
    for (int i = 0; i < kPredictMsChoiceCount; ++i) {
        if (kPredictMsChoices[i] == predict_ms) {
            return i;
        }
    }
    return -1;
}

HealthPlan health_plan(const HealthInputs& inputs) {
    HealthPlan plan;
    if (!inputs.window_shown) {
        return plan;
    }
    const bool diagnostics_page = inputs.page == AppPage::Diagnostics;
    plan.displays_and_files = inputs.files_due;
    plan.devices = inputs.devices_due;
    plan.telemetry = diagnostics_page || (inputs.page == AppPage::Home && inputs.engine_busy);
    plan.engine_log = diagnostics_page;
    return plan;
}

}  // namespace gt
