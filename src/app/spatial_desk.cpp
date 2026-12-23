#include "app/arrangement_watch.h"
#include "app/capture_schedule.h"
#include "app/display_check.h"
#include "app/engine_protocol.h"
#include "app/housekeeping.h"
#include "app/rest_mode.h"
#include "app/stutter_watch.h"
#include "app/view_comfort.h"
#include "capture/desktop_duplication.h"
#include "imu/imu_source.h"
#include "imu/pose_smoother.h"
#include "imu/orientation_calibration.h"
#include "layout/layout.h"
#include "render/renderer.h"
#include "render/screen_geometry.h"
#include "render/screen_visibility.h"
#include "render/screen_zoom.h"
#include "vdd/display_config.h"
#include "vdd/display_scale.h"
#include "vdd/refresh_rate.h"
#include "vdd/vdd_client.h"
#include "vdd/workspace_reload.h"
#include "util/deadline_thread.h"
#include "util/utf8_path.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <condition_variable>
#include <cwctype>
#include <cstring>
#include <limits>
#include <fstream>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using SteadyClock = std::chrono::steady_clock;

struct MonitorEntry {
    HMONITOR handle = nullptr;
    RECT rect{};
    bool primary = false;
    std::wstring name;
    std::wstring description;
    bool glasses = false;
    bool virtual_display = false;
};

constexpr int kFatalCaptureFailures = 120;

// Machine-readable engine status, rewritten once per second and at every state
// change. The controller reads it at up to 2 Hz (see app/engine_protocol.h), and
// it is the only channel that survives the engine being launched by hand.
struct StatusReport {
    std::string path;
    std::string state = gt::kStatusStarting;
    std::string mode = gt::kModePreview;
    std::string error;
    int screens = 0;
    double fps = 0.0;
    int monitor = -1;
    int monitor_width = 0;
    int monitor_height = 0;
    bool vdd = false;
    bool imu = false;
    bool detached = false;
    double elapsed_s = 0.0;
    std::string mag = "off";
    float mag_error_deg = 0.0f;
    float mag_offset_ut = 0.0f;
    // Startup phase (gt::kPhase*) and its progress, see engine_protocol.h.
    std::string phase = gt::kPhasePreparing;
    float phase_progress = 0.0f;
    gt::SmoothnessStatus smoothness;
    bool resting = false;
};

StatusReport g_status;

// Mirrors the armed topology guard for the query reply: set once the takeover
// commits, cleared once the pre-workspace arrangement is restored.
bool g_topology_takeover = false;

struct Options {
    int monitor = -1;
    bool monitor_explicit = false;
    float fov = 46.0f;
    bool fov_explicit = false;
    bool no_imu = false;
    bool smoothing = true;
    float predict_ms = -1.0f;  // < 0: PoseSmoother::Config default
    gt::ViewComfort comfort;
    bool mag = true;
    bool mag_track_hard_iron = false;
    double seconds = 0.0;
    std::string log_path;
    std::string calibration_path;
    std::string layout_path;
    std::string status_path;
    bool virtual_displays = true;
    int display_scale = 0;  // --display-scale: Windows scale % on the virtual displays; 0 = untouched
    int refresh_hz = gt::kDefaultRefreshHz;  // --refresh-hz: target for the glasses and the desktops
};

enum HotkeyId : int {
    kHotkeyRecenter = 1,
    kHotkeyToggleYaw = 2,
    kHotkeyTogglePitch = 3,
    kHotkeyQuit = 4,
    kHotkeyExitWorkspace = 5,
    kHotkeyCycleStabilise = 6,
    kHotkeyCursorToCenter = 7,
    kHotkeyZoom = 8,
    kHotkeyCursorToLookedAt = 9,
};

struct AppState {
    bool quit = false;
    bool reload_layout = false;
    bool virtual_displays = true;
    int screen_count = 0;
    gt::ImuSource* imu = nullptr;
    gt::PoseSmoother view_smoother;
    gt::PoseSmoother::Config view_smoother_config;
    // View comfort (stabilisation level, dimming, night tint): set from the
    // command line, then live from the controller and the hotkeys.
    gt::ViewComfort comfort;
    std::array<float, gt::kComfortMaxScreens> shown_brightness{1.0f, 1.0f, 1.0f, 1.0f,
                                                                1.0f, 1.0f, 1.0f, 1.0f};
    bool cursor_to_center = false;
    // Set by hotkeys and controller messages: ends a rest (app/rest_mode.h).
    const char* wake_reason = nullptr;
    bool cursor_to_looked_at = false;
    bool toggle_zoom = false;
    bool yaw_tracking = true;
    bool pitch_tracking = true;
    bool capture_yaw_hold = false;
    bool capture_pitch_hold = false;
    gt::Quat held_yaw_twist{};
    gt::Quat held_pitch_twist{};
    // Set by WM_DISPLAYCHANGE, consumed by the housekeeping thread.
    std::atomic<bool> display_changed{false};
};

AppState* g_app = nullptr;

static_assert(gt::kComfortStabiliseLevels == gt::kReadingHoldLevels,
              "controller and smoother must agree on the stabilisation levels");

// One place for every stabilisation change (command line, Ctrl+Alt+S, the
// controller), so the smoother config and the reported level never diverge.
void set_stabilise_level(AppState& app, int level, const char* source) {
    app.comfort.stabilise_level = level;
    gt::apply_reading_hold(level, app.view_smoother_config);
    app.view_smoother.configure(app.view_smoother_config);
    std::printf("  reading stabilisation %s (%s)\n", gt::reading_hold_name(level), source);
}

// Serialises the file write between the main thread and the startup
// heartbeat, and keeps the last published report for the heartbeat to repeat.
std::mutex g_status_write_mutex;
StatusReport g_status_last;
// Orders the synchronous writes against the render loop's background ones: a
// queued report never overwrites a newer one (a final "stopped" above all).
std::atomic<uint64_t> g_status_sequence{0};
uint64_t g_status_written = 0;  // guarded by g_status_write_mutex

void write_status_file(const StatusReport& report) {
    if (report.path.empty()) {
        return;
    }
    std::string text;
    text += std::string(gt::kStatusKeyState) + "=" + report.state + "\n";
    text += std::string(gt::kStatusKeyMode) + "=" + report.mode + "\n";
    text += std::string(gt::kStatusKeyScreens) + "=" + std::to_string(report.screens) + "\n";
    char fps[64];
    std::snprintf(fps, sizeof(fps), "%.2f", report.fps);
    text += std::string(gt::kStatusKeyFps) + "=" + fps + "\n";
    text += std::string(gt::kStatusKeyMonitor) + "=" + std::to_string(report.monitor) + "\n";
    text += std::string(gt::kStatusKeyMonitorWidth) + "=" + std::to_string(report.monitor_width) + "\n";
    text += std::string(gt::kStatusKeyMonitorHeight) + "=" + std::to_string(report.monitor_height) + "\n";
    text += std::string(gt::kStatusKeyVdd) + "=" + (report.vdd ? "1" : "0") + "\n";
    text += std::string(gt::kStatusKeyImu) + "=" + (report.imu ? "1" : "0") + "\n";
    text += std::string(gt::kStatusKeyDetached) + "=" + (report.detached ? "1" : "0") + "\n";
    text += std::string(gt::kStatusKeyMag) + "=" + report.mag + "\n";
    char mag_numbers[64];
    std::snprintf(mag_numbers, sizeof(mag_numbers), "%.2f", report.mag_error_deg);
    text += std::string(gt::kStatusKeyMagError) + "=" + mag_numbers + "\n";
    std::snprintf(mag_numbers, sizeof(mag_numbers), "%.2f", report.mag_offset_ut);
    text += std::string(gt::kStatusKeyMagOffset) + "=" + mag_numbers + "\n";
    char elapsed[64];
    std::snprintf(elapsed, sizeof(elapsed), "%.2f", report.elapsed_s);
    text += std::string(gt::kStatusKeyElapsed) + "=" + elapsed + "\n";
    text += std::string(gt::kStatusKeyUpdated) + "=" +
            std::to_string(static_cast<long long>(std::time(nullptr))) + "\n";
    text += std::string(gt::kStatusKeyError) + "=" + gt::engine_status_sanitize(report.error) + "\n";
    text += std::string(gt::kStatusKeyPhase) + "=" + report.phase + "\n";
    char progress[32];
    std::snprintf(progress, sizeof(progress), "%.2f",
                  static_cast<double>(std::clamp(report.phase_progress, 0.0f, 1.0f)));
    text += std::string(gt::kStatusKeyPhaseProgress) + "=" + progress + "\n";
    text += gt::smoothness_status_lines(report.smoothness);
    text += std::string(gt::kStatusKeyResting) + "=" + (report.resting ? "1" : "0") + "\n";

    // UTF-8 in, wide API out: the status path may live under a non-ASCII
    // profile directory, where the ANSI file APIs silently fail.
    const std::filesystem::path destination = gt::path_from_utf8(report.path);
    std::filesystem::path temporary = destination;
    temporary += ".tmp";
    std::ofstream output(temporary, std::ios::out | std::ios::trunc);
    if (!output) {
        return;
    }
    output << text;
    output.flush();
    if (!output) {
        output.close();
        std::error_code remove_error;
        std::filesystem::remove(temporary, remove_error);
        return;
    }
    output.close();
    // This is an ephemeral one-second heartbeat. Atomic replacement keeps
    // readers from seeing partial reports; forcing every rename to stable
    // storage only adds a disk sync to the render loop.
    if (!MoveFileExW(temporary.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        std::error_code remove_error;
        std::filesystem::remove(temporary, remove_error);
    }
}

void publish_status_as(const StatusReport& report, uint64_t sequence) {
    std::lock_guard<std::mutex> lock(g_status_write_mutex);
    if (sequence < g_status_written) {
        return;
    }
    g_status_written = sequence;
    g_status_last = report;
    write_status_file(report);
}

void publish_status(const StatusReport& report) {
    publish_status_as(report, ++g_status_sequence);
}

// The render loop's variant: creating, writing and renaming a file can take
// a large part of a 120 Hz frame, so the housekeeping thread does it.
void publish_status_async(gt::Housekeeper& housekeeper, const StatusReport& report) {
    housekeeper.post([report, sequence = ++g_status_sequence] {
        publish_status_as(report, sequence);
    });
}

// Keeps the status file fresh while the main thread is blocked in the startup
// sequence (the display takeover takes 13-35 s, the glasses-display wait up
// to 15 s): the controller discards a status older than 3 s, so without this
// it would lose the phase exactly when startup is slowest. It only repeats
// the last report published by the main thread (with a new timestamp) and
// never touches g_status; it stops before the render loop, whose own
// cadence takes over. Destruction stops it on every early return.
class StatusHeartbeat {
public:
    StatusHeartbeat() = default;
    ~StatusHeartbeat() { stop(); }
    StatusHeartbeat(const StatusHeartbeat&) = delete;
    StatusHeartbeat& operator=(const StatusHeartbeat&) = delete;

    void start() {
        if (thread_.joinable()) {
            return;
        }
        stop_ = false;
        thread_ = std::thread([this] {
            std::unique_lock<std::mutex> lock(mutex_);
            while (!cv_.wait_for(lock, std::chrono::seconds(1), [this] { return stop_; })) {
                std::lock_guard<std::mutex> write_lock(g_status_write_mutex);
                write_status_file(g_status_last);
            }
        });
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) {
            thread_.join();
        }
    }

private:
    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool stop_ = false;
};

const char* imu_phase_name(gt::ImuStartPhase phase) {
    switch (phase) {
        case gt::ImuStartPhase::warmup:
            return gt::kPhaseImuWarmup;
        case gt::ImuStartPhase::hold_still:
            return gt::kPhaseHoldStill;
        case gt::ImuStartPhase::tracking:
            return gt::kPhaseTracking;
        case gt::ImuStartPhase::connecting:
        default:
            return gt::kPhaseConnecting;
    }
}

class UniqueHandle {
public:
    explicit UniqueHandle(HANDLE handle = nullptr) : handle_(handle) {}
    ~UniqueHandle() {
        if (handle_ != nullptr) CloseHandle(handle_);
    }
    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;
    HANDLE get() const { return handle_; }

private:
    HANDLE handle_ = nullptr;
};

BOOL CALLBACK monitor_enum_proc(HMONITOR handle, HDC, LPRECT, LPARAM data) {
    auto* list = reinterpret_cast<std::vector<MonitorEntry>*>(data);
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(handle, &info)) {
        MonitorEntry entry;
        entry.handle = handle;
        entry.rect = info.rcMonitor;
        entry.primary = (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
        entry.name = info.szDevice;
        DISPLAY_DEVICEW monitor{};
        monitor.cb = sizeof(monitor);
        if (EnumDisplayDevicesW(info.szDevice, 0, &monitor, 0)) {
            entry.description = monitor.DeviceString;
            // Single matcher (unit-tested in vdd_selftest): the detached-
            // glasses recovery below must agree with the active scan.
            entry.glasses = gt::is_glasses_display(monitor.DeviceString, monitor.DeviceID,
                                                   entry.primary);
            std::wstring searchable = entry.description + L" " + monitor.DeviceID;
            for (wchar_t& character : searchable) {
                character = static_cast<wchar_t>(std::towlower(character));
            }
            entry.virtual_display = searchable.find(L"parsec") != std::wstring::npos ||
                                    searchable.find(L"psccdd") != std::wstring::npos ||
                                    searchable.find(L"vda") != std::wstring::npos;
        }
        list->push_back(entry);
    }
    return TRUE;
}

LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    // The controller asks for the state (Query) all the time; everything else
    // is something a person just did.
    if (g_app != nullptr && message == WM_HOTKEY) {
        g_app->wake_reason = "a hotkey";
    } else if (g_app != nullptr && message >= gt::kEngineMessageBase &&
               gt::engine_message_is_user_action(message)) {
        g_app->wake_reason = "the controller";
    }
    switch (message) {
        case WM_CLOSE:
        case WM_DESTROY:
            if (g_app != nullptr) {
                g_app->quit = true;
            }
            return 0;
        case WM_DISPLAYCHANGE:
            if (g_app != nullptr) {
                g_app->display_changed.store(true, std::memory_order_relaxed);
            }
            break;
        case WM_KEYDOWN:
            // No ESC quit or plain-R recenter here: both fired while typing
            // or escaping other apps. Quit is Ctrl+Alt+Q / Ctrl+Shift+\ only
            // (see register_global_hotkeys).
            return 0;
        case WM_HOTKEY:
            if (g_app != nullptr) {
                switch (static_cast<int>(wparam)) {
                    case kHotkeyRecenter:
                        if (g_app->imu != nullptr) {
                            g_app->imu->recenter();
                            g_app->view_smoother.reset();
                            std::printf("  recentered\n");
                        }
                        break;
                    case kHotkeyToggleYaw:
                        g_app->yaw_tracking = !g_app->yaw_tracking;
                        g_app->capture_yaw_hold = !g_app->yaw_tracking;
                        g_app->view_smoother.restart_prediction();  // the view steps; not a turn
                        std::printf("  yaw tracking %s\n",
                                    g_app->yaw_tracking ? "on" : "off (view holds yaw)");
                        break;
                    case kHotkeyTogglePitch:
                        g_app->pitch_tracking = !g_app->pitch_tracking;
                        g_app->capture_pitch_hold = !g_app->pitch_tracking;
                        g_app->view_smoother.restart_prediction();
                        std::printf("  pitch tracking %s\n",
                                    g_app->pitch_tracking ? "on" : "off (view holds pitch)");
                        break;
                    case kHotkeyCycleStabilise:
                        set_stabilise_level(
                            *g_app, (g_app->comfort.stabilise_level + 1) % gt::kReadingHoldLevels,
                            "hotkey");
                        break;
                    case kHotkeyCursorToCenter:
                        g_app->cursor_to_center = true;
                        break;
                    case kHotkeyZoom:
                        g_app->toggle_zoom = true;
                        break;
                    case kHotkeyCursorToLookedAt:
                        g_app->cursor_to_looked_at = true;
                        break;
                    case kHotkeyQuit:
                        g_app->quit = true;
                        break;
                    case kHotkeyExitWorkspace:
                        g_app->quit = true;
                        break;
                    default:
                        break;
                }
            }
            return 0;
        // Private controller messages (app/engine_protocol.h). They are sent by
        // "RayNeo Spatial.exe" with SendMessageTimeout, so every handler must
        // return promptly and must never block on the render loop.
        case gt::kEngineMessageRecenter:
            if (g_app != nullptr && g_app->imu != nullptr) {
                g_app->imu->recenter();
                g_app->view_smoother.reset();
                std::printf("  recentered (controller)\n");
            }
            return 0;
        case gt::kEngineMessageToggleYaw:
            if (g_app != nullptr) {
                g_app->yaw_tracking = !g_app->yaw_tracking;
                g_app->capture_yaw_hold = !g_app->yaw_tracking;
                g_app->view_smoother.restart_prediction();
                std::printf("  yaw tracking %s (controller)\n",
                            g_app->yaw_tracking ? "on" : "off (view holds yaw)");
            }
            return 0;
        case gt::kEngineMessageTogglePitch:
            if (g_app != nullptr) {
                g_app->pitch_tracking = !g_app->pitch_tracking;
                g_app->capture_pitch_hold = !g_app->pitch_tracking;
                g_app->view_smoother.restart_prediction();
                std::printf("  pitch tracking %s (controller)\n",
                            g_app->pitch_tracking ? "on" : "off (view holds pitch)");
            }
            return 0;
        case gt::kEngineMessageReloadLayout:
            if (g_app != nullptr) {
                g_app->reload_layout = true;
                std::printf("  layout reload requested (controller)\n");
            }
            return 0;
        case gt::kEngineMessageSetStabilise:
            if (g_app != nullptr && wparam < static_cast<WPARAM>(gt::kComfortStabiliseLevels)) {
                set_stabilise_level(*g_app, static_cast<int>(wparam), "controller");
            }
            return 0;
        case gt::kEngineMessageSetDimMode:
            if (g_app != nullptr && wparam < static_cast<WPARAM>(gt::kDimModeCount) &&
                lparam >= gt::kComfortMinBrightnessPct && lparam <= 100) {
                g_app->comfort.dim_mode = static_cast<gt::DimMode>(wparam);
                g_app->comfort.focus_dim_pct = static_cast<int>(lparam);
                std::printf("  screen dimming %s (focus dim %d%%)\n",
                            gt::dim_mode_name(g_app->comfort.dim_mode),
                            g_app->comfort.focus_dim_pct);
            }
            return 0;
        case gt::kEngineMessageSetScreenBrightness:
            if (g_app != nullptr && wparam < static_cast<WPARAM>(gt::kComfortMaxScreens) &&
                lparam >= gt::kComfortMinBrightnessPct && lparam <= 100) {
                g_app->comfort.screen_brightness_pct[wparam] = static_cast<int>(lparam);
            }
            return 0;
        case gt::kEngineMessageSetNightTint:
            if (g_app != nullptr && wparam <= 100) {
                g_app->comfort.night_tint = wparam > 0;
                if (wparam > 0) {
                    g_app->comfort.night_tint_pct = static_cast<int>(wparam);
                }
            }
            return 0;
        case gt::kEngineMessageSetSharpText:
            if (g_app != nullptr && wparam <= 1) {
                g_app->comfort.sharp_text = wparam == 1;
                g_app->comfort.sharp_text_pct =
                    lparam >= 1 && lparam <= 101 ? static_cast<int>(lparam) - 1
                                                 : gt::kSharpnessDefaultPct;
                std::printf("  sharper text %s (%d%%)\n", g_app->comfort.sharp_text ? "on" : "off",
                            g_app->comfort.sharp_text_pct);
            }
            return 0;
        case gt::kEngineMessageSetZoom:
            if (g_app != nullptr && wparam >= static_cast<WPARAM>(gt::kZoomPctMin) &&
                wparam <= static_cast<WPARAM>(gt::kZoomPctMax)) {
                g_app->comfort.zoom_pct = static_cast<int>(wparam);
            }
            return 0;
        case gt::kEngineMessageSetRestOnTable:
            if (g_app != nullptr && wparam <= 1) {
                g_app->comfort.rest_on_table = wparam == 1;
                std::printf("  rest on the table %s\n", g_app->comfort.rest_on_table ? "on" : "off");
            }
            return 0;
        case gt::kEngineMessageCursorToCenter:
            if (g_app != nullptr) {
                g_app->cursor_to_center = true;
            }
            return 0;
        case gt::kEngineMessageQuit:
            if (g_app != nullptr) {
                g_app->quit = true;
                std::printf("  graceful quit requested (controller)\n");
            }
            return 0;
        case gt::kEngineMessageQuery: {
            if (g_app == nullptr) {
                return 0;
            }
            unsigned flags = 0;
            if (g_app->yaw_tracking) {
                flags |= gt::kEngineFlagYawTracking;
            }
            if (g_app->pitch_tracking) {
                flags |= gt::kEngineFlagPitchTracking;
            }
            if (g_app->virtual_displays) {
                flags |= gt::kEngineFlagVirtualDisplays;
            }
            if (g_app->imu != nullptr) {
                flags |= gt::kEngineFlagHeadTracking;
            }
            if (g_topology_takeover) {
                flags |= gt::kEngineFlagTopologyTakeover;
            }
            flags |= (static_cast<unsigned>(g_app->screen_count) << gt::kEngineScreenCountShift) &
                     gt::kEngineScreenCountMask;
            flags |= (static_cast<unsigned>(g_app->comfort.stabilise_level + 1)
                      << gt::kEngineStabiliseShift) &
                     gt::kEngineStabiliseMask;
            return static_cast<LRESULT>(flags);
        }
        case WM_SETCURSOR:
            if (LOWORD(lparam) == HTCLIENT) {
                SetCursor(nullptr);
                return TRUE;
            }
            break;
        default:
            break;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

void print_usage() {
    std::printf(
        "spatial_desk - head-tracked spatial view on the RayNeo GT\n"
        "  --monitor N   display index to render on (default: first non-primary)\n"
        "  --fov DEG     virtual horizontal field of view (default 46)\n"
        "  --seconds N   exit after N seconds (0 = run until quit)\n"
        "  --no-imu      run without head tracking (fixed camera)\n"
        "  --no-smoothing  disable 1-euro view smoothing (raw pose to renderer)\n"
        "  --predict-ms N  motion-to-photon prediction horizon during head turns (default 35,\n"
        "                0 = off; inactive below 10 deg/s head speed, so reading is unaffected)\n"
        "  --stabilise L   reading stabilisation off|low|medium|high|ultra (default medium);\n"
        "                Ctrl+Alt+S cycles it live\n"
        "  --dim-mode M    screen dimming off|manual|focus (default off)\n"
        "  --screen-brightness a,b,..  manual brightness %% per screen (10..100)\n"
        "  --focus-dim P   focus mode: brightness %% of screens you are not looking at\n"
        "  --night-tint P  warm night tint strength %% (0 = off)\n"
        "  --sharp-text S  sharper filter for the screens on|off (default off)\n"
        "  --rest S        picture off while the glasses lie still on a table on|off (default on)\n"
        "  --sharp-strength P  its strength %% (0 = plain, 50 = default, 100 = sharpest)\n"
        "  --zoom P        size of the zoomed screen %% (110..300, default 150)\n"
        "  --no-mag        disable the magnetometer heading lock even if calibrated\n"
        "  --mag-track-hard-iron  (experimental) follow head-worn magnets such as earbuds\n"
        "                  going in or out, instead of letting them rotate the workspace\n"
        "  --freeze-still / --no-freeze-still  obsolete, accepted and ignored (the pose path\n"
        "                is always live; the gyro bias owns steady error)\n"
        "  --log FILE     append a diagnostic CSV (elapsed, gyro, bias, view pose, rest,\n"
        "                adaptation state, corrected rate, escape rollbacks)\n"
        "  --calibration FILE  sensor-to-head calibration (default config/orientation.json)\n"
        "  --layout FILE  screen layout (default config/layouts/default.json)\n"
        "  --no-virtual-displays  render labelled test screens without Parsec VDD\n"
        "  --display-scale P  Windows display scale %% on the virtual displays while the\n"
        "                workspace runs (100,125,150,175,...; clamped to the display's\n"
        "                maximum); each display's own scale is restored on exit (0 = untouched)\n"
        "  --refresh-hz N  target refresh rate of the glasses and the virtual displays\n"
        "                (30..240, default 120); the glasses' own rate is restored on exit\n"
        "  --status FILE  write a key=value engine status file for the controller\n"
        "  workspace mode detaches the laptop panel until exit (its windows move to\n"
        "                the center desktop); Ctrl+Shift+\\ exits the engine\n"
        "  global hotkeys: Ctrl+Shift+R recenter, Ctrl+Alt+Y yaw tracking, "
        "Ctrl+Alt+P pitch tracking, Ctrl+Alt+S reading stabilisation, Ctrl+Alt+F cursor to centre, "
        "Ctrl+Alt+H cursor to the screen you look at, Ctrl+Alt+X zoom that screen, "
        "Ctrl+Alt+Q quit, "
        "Ctrl+Shift:\\ exit workspace\n");
}

bool parse_args(int argc, char** argv, Options& opt, bool& show_help) {
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        bool comfort_arg = false;
        std::string comfort_error;
        if (!gt::parse_view_comfort_arg(argc, argv, i, opt.comfort, comfort_arg, comfort_error)) {
            std::printf("%s\n", comfort_error.c_str());
            return false;
        }
        if (comfort_arg) {
            continue;
        }
        if (std::strcmp(a, "--monitor") == 0 && i + 1 < argc) {
            opt.monitor = std::atoi(argv[++i]);
            opt.monitor_explicit = true;
        } else if (std::strcmp(a, "--fov") == 0 && i + 1 < argc) {
            opt.fov = static_cast<float>(std::atof(argv[++i]));
            opt.fov_explicit = true;
        } else if (std::strcmp(a, "--no-imu") == 0) {
            opt.no_imu = true;
        } else if (std::strcmp(a, "--no-smoothing") == 0) {
            opt.smoothing = false;
        } else if (std::strcmp(a, gt::kEngineArgPredictMs) == 0 && i + 1 < argc) {
            opt.predict_ms = std::max(0.0f, std::min(100.0f, static_cast<float>(std::atof(argv[++i]))));
        } else if (std::strcmp(a, "--no-mag") == 0) {
            opt.mag = false;
        } else if (std::strcmp(a, gt::kEngineArgMagTrackHardIron) == 0) {
            opt.mag_track_hard_iron = true;
        } else if (std::strcmp(a, "--freeze-still") == 0 ||
                   std::strcmp(a, "--no-freeze-still") == 0) {
            std::printf("note: %s is obsolete and ignored; the pose path is always live\n", a);
        } else if (std::strcmp(a, "--seconds") == 0 && i + 1 < argc) {
            opt.seconds = std::atof(argv[++i]);
        } else if (std::strcmp(a, "--log") == 0 && i + 1 < argc) {
            opt.log_path = argv[++i];
        } else if (std::strcmp(a, "--calibration") == 0 && i + 1 < argc) {
            opt.calibration_path = argv[++i];
        } else if (std::strcmp(a, "--layout") == 0 && i + 1 < argc) {
            opt.layout_path = argv[++i];
        } else if (std::strcmp(a, "--status") == 0 && i + 1 < argc) {
            opt.status_path = argv[++i];
        } else if (std::strcmp(a, "--no-virtual-displays") == 0) {
            opt.virtual_displays = false;
        } else if (std::strcmp(a, gt::kEngineArgDisplayScale) == 0 && i + 1 < argc) {
            // Strict: atoi would turn "150%" or "abc" into 0 (silently off).
            const char* text = argv[++i];
            char* end = nullptr;
            const long value = std::strtol(text, &end, 10);
            if (end == text || *end != '\0' ||
                (value != 0 && gt::display_scale_step_index(static_cast<int>(value)) < 0)) {
                std::printf("invalid --display-scale '%s': use 0 (leave Windows alone) or one of "
                            "100, 125, 150, 175, 200, 225, 250, 300, 350, 400, 450, 500\n",
                            text);
                return false;
            }
            opt.display_scale = static_cast<int>(value);
        } else if (std::strcmp(a, gt::kEngineArgRefreshHz) == 0 && i + 1 < argc) {
            if (!gt::parse_engine_refresh_hz(argv[++i], opt.refresh_hz)) {
                std::printf("invalid --refresh-hz '%s': use a whole number from %d to %d\n", argv[i],
                            gt::kEngineRefreshHzMin, gt::kEngineRefreshHzMax);
                return false;
            }
        } else if (std::strcmp(a, "--help") == 0 || std::strcmp(a, "-h") == 0) {
            print_usage();
            show_help = true;
            return false;
        } else {
            std::printf("unknown option: %s\n", a);
            print_usage();
            return false;
        }
    }
    return true;
}

void register_global_hotkeys(HWND hwnd) {
    struct Binding {
        int id;
        UINT modifiers;
        UINT virtual_key;
        const wchar_t* label;
    };
    const Binding bindings[] = {
        {kHotkeyRecenter, MOD_CONTROL | MOD_SHIFT, 'R', L"Ctrl+Shift+R (recenter)"},
        {kHotkeyToggleYaw, MOD_CONTROL | MOD_ALT, 'Y', L"Ctrl+Alt+Y (yaw tracking)"},
        {kHotkeyTogglePitch, MOD_CONTROL | MOD_ALT, 'P', L"Ctrl+Alt+P (pitch tracking)"},
        {kHotkeyCycleStabilise, MOD_CONTROL | MOD_ALT, 'S', L"Ctrl+Alt+S (reading stabilisation)"},
        {kHotkeyCursorToCenter, MOD_CONTROL | MOD_ALT, 'F', L"Ctrl+Alt+F (cursor to centre)"},
        {kHotkeyCursorToLookedAt, MOD_CONTROL | MOD_ALT, 'H', L"Ctrl+Alt+H (cursor to looked-at screen)"},
        {kHotkeyZoom, MOD_CONTROL | MOD_ALT, 'X', L"Ctrl+Alt+X (zoom looked-at screen)"},
        {kHotkeyQuit, MOD_CONTROL | MOD_ALT, 'Q', L"Ctrl+Alt+Q (quit)"},
        {kHotkeyExitWorkspace, MOD_CONTROL | MOD_SHIFT, VK_OEM_5,
         L"Ctrl+Shift+\\ (exit workspace)"},
    };
    for (const Binding& binding : bindings) {
        if (!RegisterHotKey(hwnd, binding.id, binding.modifiers | MOD_NOREPEAT,
                            binding.virtual_key)) {
            std::printf("  hotkey %ls unavailable (already in use by another app)\n", binding.label);
        }
    }
}

void enable_dpi_awareness() {
    using SetDpiFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32 != nullptr) {
        auto fn = reinterpret_cast<SetDpiFn>(GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
        if (fn != nullptr && fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
            return;
        }
    }
    SetProcessDPIAware();
}

// Seconds since the last keyboard or mouse input of any program.
double input_idle_s() {
    LASTINPUTINFO info{};
    info.cbSize = sizeof(info);
    if (!GetLastInputInfo(&info)) {
        return 0.0;  // unknown: never go to rest on it
    }
    return static_cast<double>(static_cast<DWORD>(GetTickCount64()) - info.dwTime) * 1e-3;
}

float wrap_deg(float degrees) {
    while (degrees > 180.0f) {
        degrees -= 360.0f;
    }
    while (degrees < -180.0f) {
        degrees += 360.0f;
    }
    return degrees;
}

// Locate the repository root by walking up from the executable until a config
// directory is found, so nested build directories keep working. Falls back to
// the historical "two levels below the root" assumption if no marker is found.
std::filesystem::path repo_root_from_executable() {
    std::wstring executable(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, executable.data(),
                                            static_cast<DWORD>(executable.size()));
    if (length == 0 || length >= executable.size()) {
        return {};
    }
    executable.resize(length);
    const std::filesystem::path executable_directory =
        std::filesystem::path(executable).parent_path();
    for (std::filesystem::path candidate = executable_directory;; candidate = candidate.parent_path()) {
        std::error_code exists_error;
        if (std::filesystem::exists(candidate / "config" / "layouts" / "default.json",
                                    exists_error)) {
            return candidate;
        }
        exists_error.clear();
        if (std::filesystem::exists(candidate / "config", exists_error)) {
            return candidate;
        }
        if (candidate == candidate.parent_path()) {
            break;
        }
    }
    return executable_directory.parent_path();
}

std::string default_repo_path(const std::filesystem::path& relative) {
    const std::filesystem::path root = repo_root_from_executable();
    if (root.empty()) {
        return gt::utf8_from_path(relative);
    }
    return gt::utf8_from_path(root / relative);
}

// Restores the pre-workspace display topology (laptop panel back, original
// primary) on every exit path once armed: normal shutdown restores explicitly
// and disarms, while early returns and failures restore here.
struct TopologyGuard {
    gt::WorkspaceTopology topo;
    gt::VddClient* vdd = nullptr;
    gt::DisplayScaleSession* scale = nullptr;
    bool armed = false;
    ~TopologyGuard() {
        try {
            // Scales first, while the virtual displays still exist.
            if (scale != nullptr) {
                scale->restore_all();
            }
            if (armed && topo.active && vdd != nullptr) {
                std::string error;
                if (!gt::restore_display_topology(topo, *vdd, error)) {
                    std::printf("display topology restore failed: %s\n", error.c_str());
                } else {
                    // The failing path already published; re-publish so the
                    // status file stops claiming the panel is detached.
                    g_topology_takeover = false;
                    g_status.detached = false;
                    publish_status(g_status);
                    if (topo.taskbar_state >= 0) {
                        std::printf("  taskbar auto-hide: captured=%d before-restore=%d "
                                    "after=%d%s\n",
                                    topo.taskbar_state, topo.taskbar_before,
                                    topo.taskbar_after,
                                    topo.taskbar_reapplied ? " (re-applied)"
                                                           : " (already correct)");
                    }
                }
            }
        } catch (...) {
        }
    }
    void arm(gt::WorkspaceTopology&& snapshot) {
        topo = std::move(snapshot);
        armed = true;
    }
    void disarm() {
        armed = false;
    }
};

struct ScreenCapture {
    gt::ConfiguredDisplay display;
    std::unique_ptr<gt::DesktopDuplicator> duplicator;
    bool output_removed = false;
};

bool bind_desktop_captures(
    gt::Renderer& renderer, const gt::Layout& layout,
    const std::vector<gt::ConfiguredDisplay>& displays,
    std::vector<ScreenCapture>& captures, std::string& error, bool update_layout = false) {
    if (layout.screens.size() != displays.size()) {
        error = "capture binding requires one virtual display per layout screen";
        return false;
    }
    const auto next = gt::bind_displays_to_screens(layout, displays);
    std::vector<gt::ConfiguredDisplay> previous;
    previous.reserve(captures.size());
    for (const auto& capture : captures) {
        previous.push_back(capture.duplicator && !capture.output_removed
                               ? capture.display : gt::ConfiguredDisplay{});
    }
    const auto sources = gt::reusable_capture_sources(previous, next);

    std::vector<ScreenCapture> candidate(next.size());
    for (size_t screen_index = 0; screen_index < next.size(); ++screen_index) {
        const auto& display = next[screen_index];
        candidate[screen_index].display = display;
        if (sources[screen_index]) continue;

        // This output changed mode or identity. DXGI permits one duplication
        // per output here. Release only the conflicting capture, which the
        // workspace rollback will rebind if preparation or layout setup fails.
        for (auto& capture : captures) {
            if (capture.duplicator &&
                _wcsicmp(capture.display.device_name.c_str(), display.device_name.c_str()) == 0) {
                capture.duplicator.reset();
            }
        }
        auto duplicator = std::make_unique<gt::DesktopDuplicator>();
        if (!duplicator->initialize(renderer.device(), renderer.context(),
                                    display.device_name, error)) {
            error = "capture binding for screen '" + layout.screens[screen_index].id +
                    "' failed: " + error;
            return false;
        }
        if (duplicator->backend() == gt::CaptureBackend::GdiFallback) {
            std::printf("  screen '%s': DXGI unavailable, using CPU GDI capture fallback\n",
                        layout.screens[screen_index].id.c_str());
        }
        // Diagnostic for a screen that shows stale patches: start the
        // controller (or the engine) with RAYNEO_FULL_CAPTURE_COPIES=1 set and
        // every frame is copied whole instead of only its changed areas.
        wchar_t full_copies[4]{};
        if (GetEnvironmentVariableW(L"RAYNEO_FULL_CAPTURE_COPIES", full_copies, 4) == 1 &&
            full_copies[0] == L'1') {
            std::printf("  screen '%s': full capture copies (RAYNEO_FULL_CAPTURE_COPIES)\n",
                        layout.screens[screen_index].id.c_str());
            duplicator->set_full_copies(true);
        }
        candidate[screen_index].duplicator = std::move(duplicator);
    }
    if (update_layout && !renderer.set_layout(layout, error, sources)) return false;
    for (size_t i = 0; i < sources.size(); ++i) {
        if (sources[i]) candidate[i].duplicator = std::move(captures[*sources[i]].duplicator);
    }
    captures = std::move(candidate);
    return true;
}

// Keeps the borderless render window exactly on its display after a
// mid-session reposition moved that display (aside move or primary re-base).
// Same resolution, so only the position changes and the swapchain is kept.
// GDI names renumber across display churn (bug 15), so the display is found
// by its monitor id; when the id is known but no longer enumerates, the
// window stays put rather than follow a stale name onto another display
// (possibly a captured virtual one: invariant 8).
//
// Live GDI name and rectangle of the display with this monitor id. False when
// it is not part of the desktop now (unplugged, or known to Windows but
// disconnected). Reads only (safe on any thread).
bool find_display_by_id(const std::wstring& monitor_id, std::wstring& device_name, RECT& rect) {
    if (monitor_id.empty()) {
        return false;
    }
    device_name.clear();
    for (const auto& [name, id] : gt::live_device_identities()) {
        if (id == monitor_id) {
            device_name = name;
            break;
        }
    }
    if (device_name.empty()) {
        return false;
    }
    struct Search {
        const std::wstring* name;
        RECT rect;
        bool found;
    } search{&device_name, RECT{}, false};
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR monitor, HDC, LPRECT, LPARAM data) -> BOOL {
            auto* state = reinterpret_cast<Search*>(data);
            MONITORINFOEXW info{};
            info.cbSize = sizeof(info);
            if (GetMonitorInfoW(monitor, &info) &&
                _wcsicmp(info.szDevice, state->name->c_str()) == 0) {
                state->rect = info.rcMonitor;
                state->found = true;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&search));
    rect = search.rect;
    return search.found;
}

// Reads only (safe on any thread): true, with the display's rectangle, when
// the window is not exactly on its display. `attached` (optional) tells whether
// that display is there at all, `name` (optional) its device name if so.
bool window_off_display(HWND hwnd, const std::wstring& monitor_id, RECT& target,
                        bool* attached = nullptr, std::wstring* name = nullptr) {
    if (attached != nullptr) {
        *attached = true;
    }
    if (monitor_id.empty()) {
        return false;  // no verified identity: never trust a possibly renumbered name
    }
    std::wstring device_name;
    RECT rect{};
    if (!find_display_by_id(monitor_id, device_name, rect)) {
        // Gone, or still listed by Windows but not part of the desktop.
        if (attached != nullptr) {
            *attached = false;
        }
        return false;
    }
    if (name != nullptr) {
        *name = device_name;
    }
    RECT current{};
    if (!GetWindowRect(hwnd, &current) || EqualRect(&current, &rect)) {
        return false;
    }
    target = rect;
    return true;
}

void fit_window_to_display(HWND hwnd, const std::wstring& monitor_id) {
    RECT target{};
    if (!window_off_display(hwnd, monitor_id, target)) {
        return;
    }
    if (!SetWindowPos(hwnd, HWND_TOPMOST, target.left, target.top, target.right - target.left,
                      target.bottom - target.top, SWP_NOACTIVATE)) {
        std::printf("  warning: could not move the render window to (%ld,%ld) (error %lu)\n",
                    target.left, target.top, GetLastError());
        return;
    }
    std::printf("  render window follows its display to (%ld,%ld)\n", target.left, target.top);
}

// Moves the pointer to the middle of one screen's desktop. Its monitor is
// re-resolved by device name at use time, because display churn can move
// desktops after binding.
void move_cursor_to_screen(const gt::Layout& layout, const std::vector<ScreenCapture>& captures,
                           size_t index, const char* what) {
    if (captures.empty() || captures.size() != layout.screens.size() || index >= captures.size()) {
        std::printf("  %s: no captured desktops in this mode\n", what);
        return;
    }
    if (!captures[index].duplicator) {
        std::printf("  %s: that screen has no capture\n", what);
        return;
    }
    struct Search {
        const std::wstring* name;
        RECT rect;
        bool found;
    } search{&captures[index].display.device_name, RECT{}, false};
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR monitor, HDC, LPRECT, LPARAM data) -> BOOL {
            auto* found = reinterpret_cast<Search*>(data);
            MONITORINFOEXW info{};
            info.cbSize = sizeof(info);
            if (GetMonitorInfoW(monitor, &info) && *found->name == info.szDevice) {
                found->rect = info.rcMonitor;
                found->found = true;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&search));
    if (!search.found) {
        std::printf("  %s: display %ls is not active\n", what, search.name->c_str());
        return;
    }
    const int x = (search.rect.left + search.rect.right) / 2;
    const int y = (search.rect.top + search.rect.bottom) / 2;
    SetCursorPos(x, y);
    std::printf("  %s: screen '%s' at (%d, %d)\n", what, layout.screens[index].id.c_str(), x, y);
}

// Ctrl+Alt+F / the controller's "Cursor to centre": the middle screen is the
// layout screen nearest straight ahead.
void move_cursor_to_center_screen(const gt::Layout& layout,
                                  const std::vector<ScreenCapture>& captures) {
    size_t best = 0;
    float best_offset = 1e9f;
    for (size_t i = 0; i < layout.screens.size(); ++i) {
        const float offset = std::fabs(layout.screens[i].yaw_deg) + std::fabs(layout.screens[i].pitch_deg);
        if (offset < best_offset) {
            best_offset = offset;
            best = i;
        }
    }
    move_cursor_to_screen(layout, captures, best, "cursor to centre");
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    // The controller redirects stdout/stderr to engine.log. Disable stdio
    // buffering so a crash still leaves the last diagnostic line on disk.
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    // First: per-monitor DPI awareness, before the takeover moves any window.
    // A DPI-unaware process reads virtualized window rects on a stale scale
    // that lags primary-display changes, while the display APIs speak
    // physical pixels; the migration must compare and set one frame only.
    enable_dpi_awareness();
    // Wide entry point: argv stays exact for non-ASCII paths, then narrows to
    // UTF-8 once. All file IO below decodes UTF-8 (see util/utf8_path.h).
    std::vector<std::string> utf8_args;
    utf8_args.reserve(static_cast<size_t>(argc < 0 ? 0 : argc));
    for (int i = 0; i < argc; ++i) {
        const std::wstring wide = argv[i] != nullptr ? argv[i] : L"";
        const std::string narrow = gt::utf8_from_wide_text(wide);
        if (!wide.empty() && narrow.empty()) {
            std::printf("invalid command line argument %d: not representable in UTF-8\n", i);
            return 2;
        }
        utf8_args.push_back(narrow);
    }
    std::vector<char*> narrow_argv;
    narrow_argv.reserve(utf8_args.size());
    for (std::string& arg : utf8_args) {
        narrow_argv.push_back(arg.data());
    }
    Options opt;
    bool show_help = false;
    if (!parse_args(argc, narrow_argv.data(), opt, show_help)) {
        if (show_help) {
            return 0;
        }
        g_status.path = opt.status_path;
        g_status.state = gt::kStatusFailed;
        g_status.error = "invalid command line (see --help)";
        publish_status(g_status);
        return 2;
    }
    if (opt.calibration_path.empty()) {
        opt.calibration_path = default_repo_path(std::filesystem::path("config") / "orientation.json");
    }
    if (opt.layout_path.empty()) {
        opt.layout_path =
            default_repo_path(std::filesystem::path("config") / "layouts" / "default.json");
    }
    g_status.path = opt.status_path;
    g_status.mode = opt.virtual_displays ? gt::kModeWorkspace : gt::kModePreview;
    g_status.vdd = opt.virtual_displays;
    g_status.imu = !opt.no_imu;
    publish_status(g_status);
    StatusHeartbeat status_heartbeat;
    status_heartbeat.start();

    if (!std::isfinite(opt.fov) || opt.fov < 20.0f || opt.fov > 150.0f ||
        !std::isfinite(opt.seconds) || opt.seconds < 0.0) {
        std::printf("invalid arguments: fov must be 20..150 degrees and seconds must be non-negative\n");
        g_status.state = gt::kStatusFailed;
        g_status.error = "invalid arguments: fov must be 20..150 degrees and seconds must be non-negative";
        publish_status(g_status);
        return 2;
    }

    UniqueHandle instance(CreateMutexW(nullptr, FALSE, L"Local\\RayNeoSpatialDesk"));
    if (instance.get() == nullptr) {
        std::printf("could not create the single-instance guard (Windows error %lu)\n",
                    GetLastError());
        g_status.state = gt::kStatusFailed;
        g_status.error = "could not create the single-instance guard";
        publish_status(g_status);
        return 1;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        std::printf("spatial_desk is already running\n");
        // The running engine rewrites this file every second, so the stale
        // "failed" marker self-heals within one status interval.
        g_status.state = gt::kStatusFailed;
        g_status.error = "spatial_desk is already running";
        publish_status(g_status);
        return 1;
    }

    std::array<float, 9> sensor_to_head;
    gt::MagCalibration mag_calibration;
    if (!opt.no_imu) {
        std::string calibration_error;
        if (!gt::load_orientation_calibration(opt.calibration_path, sensor_to_head, calibration_error)) {
            std::printf("orientation calibration required: %s (%s)\n", opt.calibration_path.c_str(),
                        calibration_error.c_str());
            std::printf("run orientation_calibrate.exe while wearing the glasses, then start spatial_desk again\n");
            g_status.state = gt::kStatusFailed;
            g_status.error =
                gt::engine_status_sanitize("orientation calibration required: " + calibration_error);
            publish_status(g_status);
            return 1;
        }
        std::string mag_error;
        if (!gt::load_mag_calibration(opt.calibration_path, mag_calibration, mag_error)) {
            // A malformed optional key must not stop the app: run gyro-only.
            std::printf("magnetometer calibration ignored: %s\n", mag_error.c_str());
            mag_calibration = gt::MagCalibration{};
        }
    }
    gt::Layout layout;
    std::string layout_error;
    if (!gt::load_layout(opt.layout_path, layout, layout_error)) {
        std::printf("layout load failed: %s (%s)\n", opt.layout_path.c_str(), layout_error.c_str());
        g_status.state = gt::kStatusFailed;
        g_status.error = gt::engine_status_sanitize("layout load failed: " + layout_error);
        publish_status(g_status);
        return 1;
    }
    if (!opt.fov_explicit) {
        opt.fov = layout.fov_deg;
    }

    // Set on the sensor thread when resting glasses are picked up. Declared
    // before the sensor, which uses it until it is stopped.
    const UniqueHandle glasses_moved(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    gt::ImuSource imu;
    imu.set_picked_up_callback([event = glasses_moved.get()] { SetEvent(event); });
    if (!opt.no_imu) {
        imu.set_sensor_to_head(sensor_to_head);
        std::printf("loaded orientation calibration: %s\n", opt.calibration_path.c_str());
        if (opt.mag && mag_calibration.valid) {
            imu.set_mag_calibration(mag_calibration);
            imu.set_mag_hard_iron_tracking(opt.mag_track_hard_iron);
            std::printf("magnetometer heading lock: on (hard iron %.2f, %.2f, %.2f uT)\n",
                        mag_calibration.hard_iron_ut.x, mag_calibration.hard_iron_ut.y,
                        mag_calibration.hard_iron_ut.z);
        } else {
            std::printf("magnetometer heading lock: off (%s) - yaw is gyro-only and can drift\n",
                        opt.mag ? "no magnetometer calibration; run orientation_calibrate --mag" : "--no-mag");
        }
        if (!opt.log_path.empty()) {
            const std::string raw_path =
                gt::utf8_from_path(gt::path_from_utf8(opt.log_path).parent_path() / "imu_raw.csv");
            imu.set_raw_log_path(raw_path);
            std::printf("raw IMU log: %s\n", raw_path.c_str());
        }
    }

    gt::VddClient vdd;
    std::vector<gt::ConfiguredDisplay> virtual_displays;
    if (opt.display_scale > 0 && !opt.virtual_displays) {
        std::printf("display scale: --display-scale ignored without virtual displays\n");
    }
    // Crash-safe originals live in config/, not logs/: the controller clears
    // logs/ at every engine start, which is exactly when an unclean exit's
    // backup is needed.
    gt::DisplayScaleSession display_scale(
        opt.virtual_displays ? opt.display_scale : 0, gt::win32_display_scale_ops(),
        opt.virtual_displays ? gt::file_display_scale_backup(gt::path_from_utf8(default_repo_path(
                                   std::filesystem::path("config") / "display-scale-backup.json")))
                             : gt::DisplayScaleBackupStore{});
    const auto apply_display_scale = [&]() {
        if (!display_scale.active()) {
            return;
        }
        // Driver indices only: the session resolves live names itself.
        std::vector<int> targets;
        for (const gt::ConfiguredDisplay& display : virtual_displays) {
            targets.push_back(display.driver_index);
        }
        display_scale.apply(targets);
    };
    // Declared before the topology guard, so on every early return the glasses
    // get their own rate back after the topology restore's last commit.
    gt::GlassesRateSession glasses_rate(gt::win32_glasses_rate_ops());
    // The one target every virtual-display mode set of this session uses.
    // Settled once the render display is known, below.
    int session_hz = opt.refresh_hz;
    TopologyGuard topology_guard;
    topology_guard.scale = &display_scale;
    gt::WorkspaceTopology workspace_topo;
    if (opt.virtual_displays) {
        g_status.phase = gt::kPhaseTakeover;
        publish_status(g_status);
        std::string vdd_error;
        std::wstring internal_display;
        gt::WorkspacePlan plan;
        // The pristine arrangement is captured before the VDDs exist:
        // connecting reshuffles it, and the restore pins exactly this back.
        std::vector<gt::DisplayModeSnapshot> pristine;
        // Refuse an arrangement the planner cannot tile before any display
        // is touched (pure check: no VDD is added and nothing moves).
        bool started = gt::workspace_layout_is_arrangeable(layout, vdd_error);
        started = started && gt::snapshot_attached_displays(pristine, vdd_error);
        if (started) {
            // The laptop panel (if any) is detached by the takeover below, so
            // it must be identified on the pristine topology: connecting the
            // VDDs reshuffles GDI device names, and a post-connect name may
            // not match these snapshots (the window record then finds nothing).
            started = gt::find_internal_display(internal_display, vdd_error);
        }
        gt::MigrationSeed seed;
        if (started && !internal_display.empty()) {
            for (const gt::DisplayModeSnapshot& snapshot : pristine) {
                if (snapshot.device_name != internal_display) {
                    continue;
                }
                seed.laptop_home.left = snapshot.mode.dmPosition.x;
                seed.laptop_home.top = snapshot.mode.dmPosition.y;
                seed.laptop_home.right =
                    seed.laptop_home.left + static_cast<LONG>(snapshot.mode.dmPelsWidth);
                seed.laptop_home.bottom =
                    seed.laptop_home.top + static_cast<LONG>(snapshot.mode.dmPelsHeight);
                seed.have_laptop_home = true;
                gt::snapshot_laptop_windows(seed.laptop_home, seed.windows);
                break;
            }
        }
        if (started && !opt.monitor_explicit) {
            // Fail fast before touching anything: starting a takeover without
            // the glasses just churns the topology and exits at monitor
            // selection.
            std::vector<MonitorEntry> preflight;
            EnumDisplayMonitors(nullptr, nullptr, monitor_enum_proc,
                                reinterpret_cast<LPARAM>(&preflight));
            bool glasses_present = false;
            for (const MonitorEntry& monitor : preflight) {
                if (monitor.glasses) {
                    glasses_present = true;
                    break;
                }
            }
            if (!glasses_present) {
                // Connected but detached ("Disconnect this display"
                // persists): GDI re-attach first, CCD path reactivation for
                // the deeper disconnect (GDI loses the EDID while the target
                // persists), then one rescan before failing.
                std::wstring detached;
                bool recovered = false;
                if (gt::find_detached_glasses_display(detached)) {
                    std::printf("found the disconnected glasses display (%ls); re-attaching\n",
                                detached.c_str());
                    std::string recover_error;
                    recovered = gt::reattach_detached_glasses(recover_error);
                    if (!recovered) {
                        std::printf("glasses re-attach failed: %s\n", recover_error.c_str());
                    }
                }
                if (!recovered) {
                    // Silent unless it works; the failure dump below covers
                    // the rest (same rule as the wait loop).
                    std::string path_error;
                    if (gt::reactivate_glasses_path(path_error)) {
                        std::printf("re-activated the glasses display path\n");
                    }
                }
                preflight.clear();
                EnumDisplayMonitors(nullptr, nullptr, monitor_enum_proc,
                                    reinterpret_cast<LPARAM>(&preflight));
                for (const MonitorEntry& monitor : preflight) {
                    if (monitor.glasses) {
                        glasses_present = true;
                        break;
                    }
                }
            }
            if (!glasses_present) {
                std::printf("the RayNeo glasses display was not found; connect it and use "
                            "Extend mode (Win+P), then start again\n");
                std::printf("display landscape at failure:\n%s",
                            gt::describe_display_landscape().c_str());
                g_status.state = gt::kStatusFailed;
                g_status.error = "the RayNeo glasses display was not found";
                publish_status(g_status);
                return 1;
            }
        }
        if (started && !opt.monitor_explicit) {
            // Read-only: the glasses are switched after the takeover, but the
            // desktops are created at the rate the pair will end up with.
            session_hz = gt::session_refresh_target(opt.refresh_hz, glasses_rate.plan(opt.refresh_hz));
        }
        if (started && !opt.no_imu) {
            // The takeover takes about 12 s and the sensor needs 4 s to settle:
            // both at once. Head tracking still starts after the takeover.
            imu.hold_startup(true);
            imu.start();
        }
        if (started && !gt::wait_for_no_virtual_displays(10000)) {
            std::printf("warning: stale virtual displays are still attached; continuing\n");
        }
        if (started) {
            started = vdd.connect(layout.screens.size(), vdd_error);
        }
        if (started) {
            started = gt::plan_workspace_for_layout(layout, vdd.display_indices(), plan, vdd_error);
        }
        if (started) {
            started = gt::apply_workspace_topology(
                pristine, plan.desktops, plan.center_driver, 1920, 1080, session_hz,
                internal_display, seed, vdd, workspace_topo, virtual_displays, vdd_error);
        }
        if (!started) {
            std::printf("virtual display startup failed: %s\n", vdd_error.c_str());
            std::printf("display landscape at failure:\n%s",
                        gt::describe_display_landscape().c_str());
            if (vdd.connected()) {
                std::printf("if the laptop display looks wrong, use the controller's Recover "
                            "displays or press Win+P (Extend)\n");
            } else {
                std::printf("install the signed Parsec VDD, use Windows Extend mode, or pass "
                            "--no-virtual-displays for the renderer-only diagnostic\n");
            }
            g_status.state = gt::kStatusFailed;
            g_status.error = gt::engine_status_sanitize("virtual display startup failed: " + vdd_error);
            publish_status(g_status);
            vdd.disconnect();
            return 1;
        }
        topology_guard.vdd = &vdd;
        const int placed_windows = workspace_topo.windows_placed;
        const int repaired_takeover = workspace_topo.windows_repaired;
        topology_guard.arm(std::move(workspace_topo));
        g_topology_takeover = true;
        // The takeover is complete and its restore is armed. A mode set can
        // blink the glasses' link, and the monitor scan below waits for them.
        if (!opt.monitor_explicit) {
            glasses_rate.apply(opt.refresh_hz);
        }
        // The takeover has created and positioned the virtual displays (its
        // window migration already ran inside apply_workspace_topology).
        apply_display_scale();
        g_status.detached = !internal_display.empty();
        std::printf("created %zu virtual displays (Parsec VDD version %d)\n",
                    virtual_displays.size(), vdd.driver_version());
        for (const auto& display : virtual_displays) {
            std::printf("  VDD[%d] %dx%d@%dHz at (%d,%d)%s%s\n", display.driver_index,
                        display.width, display.height, display.refresh_hz, display.x, display.y,
                        display.orientation == DMDO_90 ? " portrait" : "",
                        display.driver_index == plan.center_driver ? " (primary)" : "");
        }
        if (!internal_display.empty()) {
            std::printf("  detached the laptop display; moved %d windows to the center desktop\n",
                        placed_windows);
            if (repaired_takeover > 0) {
                std::printf("  unminimized %d windows after the detach\n", repaired_takeover);
            }
        }
    }

    std::vector<MonitorEntry> monitors;
    EnumDisplayMonitors(nullptr, nullptr, monitor_enum_proc, reinterpret_cast<LPARAM>(&monitors));
    std::printf("monitors:\n");
    int selected = -1;
    for (size_t i = 0; i < monitors.size(); ++i) {
        const auto& m = monitors[i];
        std::printf("  [%zu] %ls %ls %dx%d%s%s\n", i, m.name.c_str(), m.description.c_str(),
                    m.rect.right - m.rect.left, m.rect.bottom - m.rect.top,
                    m.primary ? " (primary)" : "", m.glasses ? " (RayNeo)" : "");
    }
    if (opt.monitor_explicit) {
        if (opt.monitor < 0 || opt.monitor >= static_cast<int>(monitors.size())) {
            std::printf("invalid monitor index %d; choose one of the indices listed above\n",
                        opt.monitor);
            g_status.state = gt::kStatusFailed;
            g_status.error = "invalid monitor index";
            publish_status(g_status);
            return 2;
        }
        selected = opt.monitor;
    } else {
        for (size_t i = 0; i < monitors.size(); ++i) {
            if (monitors[i].glasses) {
                selected = static_cast<int>(i);
                break;
            }
        }
    }
    if (selected < 0) {
        for (size_t i = 0; i < monitors.size(); ++i) {
            if (!monitors[i].primary && !monitors[i].virtual_display) {
                selected = static_cast<int>(i);
                break;
            }
        }
    }
    if (selected < 0) {
        for (size_t i = 0; i < monitors.size(); ++i) {
            if (!monitors[i].virtual_display) {
                selected = static_cast<int>(i);
                break;
            }
        }
    }
    if (selected < 0 && !opt.monitor_explicit) {
        // The glasses link flaps under topology churn, and a recalled
        // "Disconnect this display" can land asynchronously after the
        // takeover; give it a bounded window to come back before failing
        // (the takeover already ran, so waiting costs nothing but time).
        // The recovery runs on every pass, not just once: a single shot can
        // fire while the adapter is still flagged attached.
        std::printf("waiting for the glasses display to reappear...\n");
        g_status.phase = gt::kPhaseWaitingDisplay;
        publish_status(g_status);
        for (int wait_s = 0; wait_s < 15 && selected < 0; ++wait_s) {
            std::wstring detached;
            bool recovered = false;
            if (gt::find_detached_glasses_display(detached)) {
                std::printf("the glasses display is disconnected; re-attaching...\n");
                std::string recover_error;
                recovered = gt::reattach_detached_glasses(recover_error);
                if (!recovered) {
                    std::printf("glasses re-attach failed: %s\n", recover_error.c_str());
                }
            }
            if (!recovered) {
                // Deeper disconnect (EDID gone, CCD target persists):
                // silent unless it works; the failure dump covers the rest.
                std::string path_error;
                if (gt::reactivate_glasses_path(path_error)) {
                    std::printf("re-activated the glasses display path\n");
                }
            }
            std::this_thread::sleep_for(std::chrono::seconds(1));
            monitors.clear();
            EnumDisplayMonitors(nullptr, nullptr, monitor_enum_proc,
                                reinterpret_cast<LPARAM>(&monitors));
            for (size_t i = 0; i < monitors.size(); ++i) {
                if (monitors[i].glasses) {
                    selected = static_cast<int>(i);
                    break;
                }
            }
            // No fallback inside the loop: keep every pass for the glasses
            // (a non-glasses appearance must not preempt a recovery that
            // lands a pass later).
        }
        if (selected < 0) {
            // One fallback pass after the wait: a non-glasses display that
            // appeared mid-wait is better than nothing.
            for (size_t i = 0; i < monitors.size(); ++i) {
                if (!monitors[i].virtual_display) {
                    selected = static_cast<int>(i);
                    break;
                }
            }
        }
        if (selected >= 0) {
            if (monitors[static_cast<size_t>(selected)].glasses) {
                std::printf("glasses display reappeared, continuing\n");
            } else {
                std::printf("glasses display not found; continuing on non-glasses "
                            "fallback [%d]\n",
                            selected);
            }
        } else {
            // Diagnostic, not noise: distinguishes a physical link flap
            // (nothing enumerates) from a deactivation the recovery missed.
            std::printf("display landscape at failure:\n%s",
                        gt::describe_display_landscape().c_str());
        }
    }
    if (selected < 0) {
        if (monitors.empty()) {
            std::printf("no monitors found\n");
            g_status.state = gt::kStatusFailed;
            g_status.error = "no monitors found";
            publish_status(g_status);
        } else {
            std::printf("the RayNeo glasses display was not found; check Extend mode (Win+P), "
                        "or pass --monitor N to choose one explicitly\n");
            g_status.state = gt::kStatusFailed;
            g_status.error = "the RayNeo glasses display was not found";
            publish_status(g_status);
        }
        return 1;
    }
    MonitorEntry target = monitors[selected];
    // Stable identity of the render target, taken before any further mode
    // change: GDI names renumber (bug 15), and a renumbered one can belong to
    // a virtual display.
    std::wstring render_monitor_id;
    for (const auto& [name, id] : gt::live_device_identities()) {
        if (_wcsicmp(name.c_str(), target.name.c_str()) == 0) {
            render_monitor_id = id;
            break;
        }
    }
    if (render_monitor_id.empty()) {
        std::printf("warning: the render display has no monitor id; the render window will not "
                    "follow it if Windows moves it\n");
    }
    // Name and rectangle again after something that can change them. Keeps the
    // old ones while the display is away.
    const auto refresh_target = [&] {
        std::wstring name;
        RECT rect{};
        if (find_display_by_id(render_monitor_id, name, rect)) {
            target.name = name;
            target.rect = rect;
        }
    };
    // The switch can blink the link: the window needs a display to open on.
    const auto wait_for_target = [&] {
        for (int waited = 0; waited < 50 && !render_monitor_id.empty(); ++waited) {
            std::wstring name;
            RECT rect{};
            if (find_display_by_id(render_monitor_id, name, rect)) break;
            Sleep(100);
        }
        refresh_target();
    };
    if (target.glasses && !opt.monitor_explicit) {
        if (!glasses_rate.attempted()) {
            // Preview mode, or glasses that only came back during the wait.
            glasses_rate.apply(opt.refresh_hz);
        } else {
            // They dropped out during the switch and came back at Windows'
            // stored rate: ask again before the rate decides the desktops'.
            glasses_rate.reassert();
        }
        wait_for_target();
    }
    // The laptop panel the takeover detached: its live GDI name (empty when it
    // no longer enumerates; its old name may then belong to another panel, bug
    // 15) and its home rectangle.
    const auto find_detached_panel = [&](std::wstring& panel_name, RECT& home) {
        if (!topology_guard.armed || topology_guard.topo.detached_device.empty()) {
            return false;
        }
        for (const auto& entry : topology_guard.topo.snapshots) {
            if (entry.device_name != topology_guard.topo.detached_device) continue;
            home.left = entry.mode.dmPosition.x;
            home.top = entry.mode.dmPosition.y;
            home.right = home.left + static_cast<LONG>(entry.mode.dmPelsWidth);
            home.bottom = home.top + static_cast<LONG>(entry.mode.dmPelsHeight);
            panel_name = entry.monitor_id.empty() ? entry.device_name : std::wstring{};
            for (const auto& [name, id] : gt::live_device_identities()) {
                if (!entry.monitor_id.empty() && id == entry.monitor_id) {
                    panel_name = name;
                    break;
                }
            }
            return true;
        }
        return false;
    };
    // Puts dropped virtual desktops back and re-pins all of them, the centre as
    // the primary. A panel that Windows brought back moves aside.
    const auto repin_desktops = [&](std::string& detail) {
        std::vector<gt::VirtualDisplayInfo> live;
        gt::WorkspacePlan plan;
        std::vector<gt::ConfiguredDisplay> pinned;
        if (!gt::wait_for_virtual_displays(vdd.display_indices(), 2000, "re-pin", live, detail) ||
            !gt::plan_workspace_for_layout(layout, vdd.display_indices(), plan, detail) ||
            !gt::reposition_virtual_displays(plan.desktops, gt::active_virtual_display_names(live),
                                             plan.center_driver, 1920, 1080, session_hz, pinned,
                                             detail)) {
            return false;
        }
        virtual_displays = std::move(pinned);
        return true;
    };
    if (opt.virtual_displays) {
        int center_driver = -1;
        for (const auto& display : virtual_displays) {
            if (display.x == 0 && display.y == 0) center_driver = display.driver_index;
        }
        gt::ArrangementRepairOps repair;
        repair.holds = [&] {
            int steady = 0;
            for (int waited = 0; waited < 10 && steady < 3; ++waited) {
                if (waited > 0) Sleep(100);
                std::wstring panel;  // every time: it can come back under another name
                RECT home{};
                find_detached_panel(panel, home);
                steady = gt::workspace_arrangement_holds(virtual_displays, center_driver, panel)
                             ? steady + 1
                             : 0;
            }
            return steady == 3;
        };
        repair.reattach = [&](std::string& detail) {
            return gt::reattach_virtual_displays(virtual_displays, detail);
        };
        repair.reposition = repin_desktops;
        repair.redetach = [&](std::string& detail) {
            std::wstring panel;
            RECT home{};
            if (find_detached_panel(panel, home)) {
                gt::redetach_internal_display(panel, home, gt::center_desktop_rect(virtual_displays),
                                              topology_guard.topo.migrated_windows, detail);
            }
            glasses_rate.reassert();
            return detail.empty();
        };
        repair.stop_rate_requests = [&] { glasses_rate.accept_current(); };
        repair.pause = [](int ms) { Sleep(static_cast<DWORD>(ms)); };
        repair.now_ms = [] {
            return std::chrono::duration<double, std::milli>(SteadyClock::now().time_since_epoch()).count();
        };
        std::string repair_error;
        const auto held = gt::hold_workspace_arrangement(repair, 3, repair_error);
        if (held == gt::ArrangementResult::Failed) {
            std::printf("display landscape at failure:\n%s", gt::describe_display_landscape().c_str());
            g_status.state = gt::kStatusFailed;
            g_status.error = gt::engine_status_sanitize(
                "the workspace displays did not stay in place: " + repair_error);
            publish_status(g_status);
            return 1;
        }
        if (held == gt::ArrangementResult::Repaired) {
            std::printf("the workspace arrangement is back in place\n");
            wait_for_target();
        }
    }
    const int render_hz = gt::current_refresh_rate(target.name);
    const int planned_hz = session_hz;
    session_hz = gt::session_refresh_target(opt.refresh_hz, render_hz);
    // Every later mode set of the virtual displays goes through here: the same
    // target, and the glasses' rate set again if the commit dropped it.
    const auto reposition_desktops = [&](const gt::WorkspacePlan& plan,
                                         const std::map<int, std::wstring>& names,
                                         std::vector<gt::ConfiguredDisplay>& displays,
                                         std::string& detail) {
        const bool ok = gt::reposition_virtual_displays(plan.desktops, names, plan.center_driver,
                                                        1920, 1080, session_hz, displays, detail);
        glasses_rate.reassert();
        return ok;
    };
    if (opt.virtual_displays && session_hz != planned_hz) {
        // The glasses ended up at another rate than planned: desktops faster
        // than the glasses only cost power.
        std::printf("refresh: the render display runs at %d Hz, not the planned %d; "
                    "setting the virtual displays to match\n",
                    render_hz, planned_hz);
        glasses_rate.accept_current();  // decided: the re-pin must not switch them again
        // Live names: a glasses link that dropped out meanwhile renumbers them.
        std::map<int, std::wstring> names;
        std::vector<gt::VirtualDisplayInfo> live_vdds;
        gt::WorkspacePlan plan;
        std::vector<gt::ConfiguredDisplay> matched;
        std::string rate_error;
        const bool ready = gt::wait_for_virtual_displays(vdd.display_indices(), 2000,
                                                         "refresh match", live_vdds, rate_error);
        for (const gt::VirtualDisplayInfo& display : live_vdds) {
            if (display.active) names[display.driver_index] = display.device_name;
        }
        if (ready &&
            gt::plan_workspace_for_layout(layout, vdd.display_indices(), plan, rate_error) &&
            reposition_desktops(plan, names, matched, rate_error)) {
            virtual_displays = std::move(matched);
        } else {
            std::printf("warning: the virtual displays keep their rate: %s\n", rate_error.c_str());
        }
        refresh_target();  // the commit can rename or move the glasses
    }
    std::printf("refresh: target %d Hz, render display %d Hz, virtual displays target %d Hz\n",
                opt.refresh_hz, render_hz, session_hz);
    const int width = target.rect.right - target.rect.left;
    const int height = target.rect.bottom - target.rect.top;
    std::printf("rendering on [%d] %dx%d\n", selected, width, height);
    std::printf("controls: Ctrl+Alt+Q quit, Ctrl+Shift+R recenter head tracking\n");

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = window_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = gt::kEngineWindowClass;
    if (RegisterClassExW(&wc) == 0) {
        std::printf("RegisterClassExW failed (%lu)\n", GetLastError());
        g_status.state = gt::kStatusFailed;
        g_status.error = "RegisterClassExW failed";
        publish_status(g_status);
        return 1;
    }

    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST, gt::kEngineWindowClass, gt::kEngineWindowTitle,
                                WS_POPUP, target.rect.left, target.rect.top, width, height,
                                nullptr, nullptr, wc.hInstance, nullptr);
    if (hwnd == nullptr) {
        std::printf("CreateWindowExW failed (%lu)\n", GetLastError());
        g_status.state = gt::kStatusFailed;
        g_status.error = "CreateWindowExW failed";
        publish_status(g_status);
        return 1;
    }
    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
    std::printf("global hotkeys: Ctrl+Shift+R recenter, Ctrl+Alt+Y yaw tracking, "
                "Ctrl+Alt+P pitch tracking, Ctrl+Alt+S reading stabilisation, Ctrl+Alt+F cursor to centre, "
                "Ctrl+Alt+H cursor to the screen you look at, Ctrl+Alt+X zoom that screen, "
                "Ctrl+Alt+Q quit, "
                "Ctrl+Shift:\\ exit workspace\n");
    register_global_hotkeys(hwnd);

    gt::Renderer renderer;
    std::string error;
    if (!renderer.init(hwnd, static_cast<uint32_t>(width), static_cast<uint32_t>(height), error)) {
        std::printf("renderer init failed: %s\n", error.c_str());
        g_status.state = gt::kStatusFailed;
        g_status.error = gt::engine_status_sanitize("renderer init failed: " + error);
        publish_status(g_status);
        DestroyWindow(hwnd);
        return 1;
    }
    if (!renderer.set_layout(layout, error)) {
        std::printf("renderer layout failed: %s\n", error.c_str());
        g_status.state = gt::kStatusFailed;
        g_status.error = gt::engine_status_sanitize("renderer layout failed: " + error);
        publish_status(g_status);
        renderer.shutdown();
        DestroyWindow(hwnd);
        return 1;
    }
    std::printf("loaded layout: %s (%zu screens)\n", opt.layout_path.c_str(), layout.screens.size());
    std::printf("capture policy: active %dfps (|yaw delta| <= %.0f deg), mid %dfps, "
                "idle %dfps (|yaw delta| >= %.0f deg)\n",
                layout.capture_policy.active_fps, layout.capture_policy.leave_deg,
                layout.capture_policy.mid_fps, layout.capture_policy.idle_fps,
                layout.capture_policy.enter_deg);
    g_status.state = gt::kStatusReady;
    g_status.screens = static_cast<int>(layout.screens.size());
    g_status.monitor = selected;
    g_status.monitor_width = width;
    g_status.monitor_height = height;
    g_status.error.clear();
    g_status.phase = opt.no_imu ? gt::kPhaseRunning : gt::kPhaseConnecting;
    g_status.phase_progress = opt.no_imu ? 1.0f : 0.0f;
    publish_status(g_status);

    std::vector<ScreenCapture> captures;
    if (opt.virtual_displays &&
        !bind_desktop_captures(renderer, layout, virtual_displays, captures, error)) {
        std::printf("desktop capture startup failed: %s\n", error.c_str());
        std::printf("display landscape at failure:\n%s", gt::describe_display_landscape().c_str());
        g_status.state = gt::kStatusFailed;
        g_status.error = gt::engine_status_sanitize("desktop capture startup failed: " + error);
        publish_status(g_status);
        renderer.shutdown();
        DestroyWindow(hwnd);
        return 1;
    }
    std::vector<gt::CaptureTier> capture_states(captures.size());

    AppState state;
    state.imu = opt.no_imu ? nullptr : &imu;
    g_app = &state;
    state.screen_count = static_cast<int>(layout.screens.size());
    state.virtual_displays = opt.virtual_displays;
    state.comfort = opt.comfort;
    if (opt.predict_ms >= 0.0f) {
        state.view_smoother_config.predict_s = opt.predict_ms * 1e-3f;
    }
    gt::apply_reading_hold(state.comfort.stabilise_level, state.view_smoother_config);
    state.view_smoother.configure(state.view_smoother_config);
    if (opt.smoothing) {
        std::printf("reading stabilisation: %s (Ctrl+Alt+S cycles off/low/medium/high/ultra)\n",
                    gt::reading_hold_name(state.comfort.stabilise_level));
    }
    std::printf("view comfort: dimming %s (focus dim %d%%), night tint %s (%d%%); "
                "Ctrl+Alt+F moves the cursor to the centre screen, Ctrl+Alt+H to the one you look at, "
                "Ctrl+Alt+X zooms that one\n",
                gt::dim_mode_name(state.comfort.dim_mode), state.comfort.focus_dim_pct,
                state.comfort.night_tint ? "on" : "off", state.comfort.night_tint_pct);
    if (!opt.no_imu) {
        imu.hold_startup(false);
        imu.start();
    }

    const auto start = SteadyClock::now();
    uint64_t frames = 0;
    uint64_t frames_at_stat = 0;
    double next_stat = 1.0;
    double last_stat = 0.0;
    const gt::CameraSigns signs;

    std::error_code layout_time_error;
    auto layout_write_time =
        std::filesystem::last_write_time(gt::path_from_utf8(opt.layout_path), layout_time_error);
    // What the housekeeping thread watches while the render loop draws. It only
    // reads and raises `attention`; every change (moving the window, reloading
    // the layout) still happens on this thread, which re-checks for itself.
    constexpr long long kNoLayoutTime = (std::numeric_limits<long long>::min)();
    struct {
        std::atomic<bool> attention{false};
        std::atomic<long long> layout_time{0};  // the write time already handled
        std::atomic<double> notices_until{0.0};
        std::atomic<double> fast_until{30.0};
        std::atomic<bool> glasses_returned{false};  // were unplugged, are back
    } watch;
    watch.layout_time = layout_time_error
                            ? kNoLayoutTime
                            : static_cast<long long>(layout_write_time.time_since_epoch().count());
    gt::StutterWatch stutter(renderer.device(), render_hz);
    gt::ArrangementWatch arrangement_watch;
    // Declared after everything its thread reads: destroyed (and joined) first.
    gt::Housekeeper housekeeper;
    if (!opt.log_path.empty()) {
        housekeeper.open_log(gt::path_from_utf8(opt.log_path),
                             "elapsed_s,tick_100us,gx_raw,gy_raw,gz_raw,bias_x,bias_y,bias_z,"
                             "view_yaw_deg,view_pitch_deg,view_roll_deg,still,"
                             "rest,adapt_state,corrected_rate_degs,stillness_degs,"
                             "accel_dev_mps2,escape_rollbacks\n");
    }
    // Windows re-attaches the detached laptop panel whenever a reload adds or
    // removes a virtual display (measured live 2026-11-18: it lands right of
    // the workspace and shoves the glasses further right), sometimes a moment
    // after the reload returns. For a while after any screen-count change the
    // layout tick detaches it again, exactly as the takeover did.
    // The glasses' rate change at startup is no change of the monitor set, but
    // a link that dropped out meanwhile is: watch once after it as well.
    double redetach_watch_until = -1.0;
    const auto watch_arrangement_until = [&](double until_s) {
        redetach_watch_until = until_s;
        if (topology_guard.armed) arrangement_watch.expect(vdd.display_indices(), until_s);
    };
    if (glasses_rate.changed()) watch_arrangement_until(15.0);
    // Explorer's auto-hide notice follows a display change by up to a few
    // seconds; the takeover and every reload open a 20 s sweep window.
    watch.notices_until = 20.0;
    // A transient failure (the returning panel's mode not readable yet) gets
    // retried on later ticks; a detach that keeps failing stops after three.
    int redetach_failures = 0;
    // Set when the panel went but the virtual desktops could not be re-pinned
    // yet (a VDD slow to re-appear): retried on later ticks of the watch even
    // though the panel is gone by then.
    bool repin_pending = false;
    double next_repin_try = 0.0;
    // Returns a fatal error only when the capture rebind failed: the bindings
    // may then hold released duplicators, so the engine must leave through the
    // normal display restore before the next capture poll.
    //
    // Puts dropped virtual desktops back, re-pins all of them and rebinds the
    // captures whose output changed. False with `detail` set: try again later.
    const auto repin_and_rebind = [&](const char* phase, std::string& detail, std::string& fatal) {
        gt::WorkspacePlan replan;
        std::vector<gt::VirtualDisplayInfo> live;
        std::vector<gt::ConfiguredDisplay> pinned;
        // Names come fresh from the driver index: GDI names renumber across
        // churn (bug 15).
        if (!gt::reattach_virtual_displays(virtual_displays, detail) ||
            !gt::wait_for_virtual_displays(vdd.display_indices(), 2000, phase, live, detail) ||
            !gt::plan_workspace_for_layout(layout, vdd.display_indices(), replan, detail) ||
            !reposition_desktops(replan, gt::active_virtual_display_names(live), pinned, detail)) {
            return false;
        }
        if (pinned != virtual_displays) {
            // Same reuse rule as a reload: unchanged outputs keep their capture.
            if (!bind_desktop_captures(renderer, layout, pinned, captures, detail)) {
                fatal = "capture rebind after the laptop re-detach failed: " + detail;
                return false;
            }
            virtual_displays = std::move(pinned);
            capture_states.assign(captures.size(), gt::CaptureTier{});
        }
        fit_window_to_display(hwnd, render_monitor_id);
        return true;
    };
    const auto reassert_laptop_detach = [&]() -> std::string {
        if (!topology_guard.armed) {
            return {};
        }
        const auto elapsed_now = [&] {
            return std::chrono::duration<double>(SteadyClock::now() - start).count();
        };
        // Blocking waits are spaced out so frames keep rendering between
        // retries: a last retry still lands inside the watch, but never sooner
        // than 0.5 s.
        const auto retry_later = [&](const std::string& why) {
            std::printf("warning: could not put the virtual desktops back yet; retrying: %s\n",
                        why.c_str());
            const double now_s = elapsed_now();
            next_repin_try =
                std::max(now_s + 0.5, std::min(now_s + 3.0, redetach_watch_until - 0.75));
        };
        std::string detail;
        std::string fatal;
        std::wstring panel_name;
        RECT pristine_rect{};
        find_detached_panel(panel_name, pristine_rect);
        // When Windows also dropped a virtual desktop, or made the panel the
        // primary, the desktops go first: a primary display cannot be detached
        // and its windows would be moved onto itself.
        if (gt::virtual_display_missing(vdd.display_indices()) ||
            (!panel_name.empty() && gt::is_primary_display(panel_name))) {
            if (elapsed_now() < next_repin_try) {
                return {};
            }
            std::printf("Windows replaced the workspace arrangement; setting it again\n");
            if (!repin_and_rebind("re-pin", detail, fatal)) {
                if (fatal.empty()) retry_later(detail);
                return fatal;
            }
            repin_pending = false;
            panel_name.clear();
            find_detached_panel(panel_name, pristine_rect);
        }
        if (!panel_name.empty()) {
            // The centre desktop's own extent (1080 x 1920 when it is portrait).
            const RECT center_rect = gt::center_desktop_rect(virtual_displays);
            const size_t known_windows = topology_guard.topo.migrated_windows.size();
            std::string redetach_error;
            if (gt::redetach_internal_display(panel_name, pristine_rect, center_rect,
                                              topology_guard.topo.migrated_windows,
                                              redetach_error)) {
                std::printf("Windows re-attached the laptop display; detached it again "
                            "(%zu more windows recorded for the restore)\n",
                            topology_guard.topo.migrated_windows.size() - known_windows);
                repin_pending = true;
            } else if (!redetach_error.empty()) {
                ++redetach_failures;
                std::printf("warning: could not detach the re-attached laptop display "
                            "(attempt %d of 3): %s\n",
                            redetach_failures, redetach_error.c_str());
                if (redetach_failures >= 3) {
                    watch_arrangement_until(-1.0);  // leave it attached; the restore still works
                }
            }
        }
        if (!repin_pending || elapsed_now() < next_repin_try) {
            return {};
        }
        // The detach can make Windows compact the arrangement or recall a
        // saved one: re-pin the desktops (a no-op when nothing moved).
        repin_pending = !repin_and_rebind("re-detach", detail, fatal);
        if (repin_pending && fatal.empty()) {
            retry_later(detail);
        }
        return fatal;
    };
    double next_capture_error_log = 0.0;
    int consecutive_capture_failures = 0;
    // Mid-run fatalities must surface as a failed exit, not a clean stop:
    // the controller maps exit 0 to "exited normally" without consulting the
    // status file.
    bool engine_failed = false;
    std::string fatal_detail;

    double prev_elapsed = -1.0;
    // Late-pose telemetry (1 Hz line): how old the frame-start pose would
    // have been at render time, and how far the view moved in that interval.
    double late_gap_ms_sum = 0.0;
    double late_diff_deg_sum = 0.0;
    int late_samples = 0;
    uint32_t logged_reseeds = 0;
    uint32_t logged_reverts = 0;
    // The render loop rewrites the status itself from here on.
    status_heartbeat.stop();
    double next_phase_publish = 0.0;
    housekeeper.start(
        [&, layout_path = gt::path_from_utf8(opt.layout_path), display_check_countdown = 0,
         glasses_missing = false, window_check = gt::DisplayCheck{},
         arrangement_check = gt::DisplayCheck{}]() mutable {
            const double now_s = std::chrono::duration<double>(SteadyClock::now() - start).count();
            if (opt.virtual_displays) {
                // Explorer's "toolbar already hidden on this side" notice
                // appears after primary-display changes; it is clutter only.
                // Swept only for a while after the workspace changed the
                // displays, so a warning the user raises later stays put.
                if (now_s < watch.notices_until.load()) {
                    if (const int dismissed = gt::dismiss_taskbar_autohide_notices();
                        dismissed > 0) {
                        std::printf("dismissed %d Explorer auto-hide taskbar notice(s)\n",
                                    dismissed);
                    }
                }
                // Windows can still move the glasses after a commit (it can
                // re-attach the laptop panel and shove them right), so keep
                // checking that the render window sits on its display: twice a
                // second around display changes, every 3 s otherwise. Most
                // turns only compare a cheap signature (DisplayCheck).
                if (state.display_changed.exchange(false)) {
                    watch.fast_until = now_s + 30.0;
                    window_check.reset();
                    arrangement_check.reset();
                }
                const bool fast = now_s < watch.fast_until.load();
                const bool window_turn = fast || --display_check_countdown <= 0;
                const bool arrangement_turn = arrangement_watch.active(now_s);
                std::wstring signature;
                if (window_turn || arrangement_turn) {
                    RECT window{};
                    GetWindowRect(hwnd, &window);
                    signature = gt::active_display_signature() + std::to_wstring(window.left) + L"," +
                                std::to_wstring(window.top) + L"," + std::to_wstring(window.right) +
                                L"," + std::to_wstring(window.bottom);
                }
                if (window_turn) display_check_countdown = 6;
                if (window_turn) window_check.run(now_s, signature, fast ? 10.0 : 30.0, [&] {
                    RECT target{};
                    bool attached = true;
                    std::wstring name;
                    const bool off =
                        window_off_display(hwnd, render_monitor_id, target, &attached, &name);
                    if (off) {
                        watch.attention = true;
                    }
                    if (attached && glasses_missing) {
                        // Reconnected glasses come back at Windows' stored rate.
                        watch.glasses_returned = true;
                        watch.attention = true;
                    }
                    glasses_missing = !attached;
                    // Late frames are not counted while the glasses are unplugged.
                    if (!render_monitor_id.empty()) {
                        stutter.set_refresh_hz(attached ? gt::current_refresh_rate(name) : 0);
                    }
                    return attached && !off;
                });
                if (arrangement_turn) arrangement_check.run(now_s, signature, 5.0, [&] {
                    const bool wrong = arrangement_watch.look(
                        now_s,
                        [&] {
                            std::wstring panel;
                            RECT home{};
                            return find_detached_panel(panel, home) && !panel.empty() &&
                                   gt::is_display_attached(panel);
                        },
                        [](const std::vector<int>& indices) { return gt::virtual_display_missing(indices); });
                    if (wrong) {
                        watch.attention = true;
                    }
                    return !wrong;
                });
            }
            if (const std::string line = stutter.look(now_s); !line.empty()) {
                std::printf("%s", line.c_str());
            }
            std::error_code time_error;
            const auto write_time = std::filesystem::last_write_time(layout_path, time_error);
            if (!time_error && static_cast<long long>(write_time.time_since_epoch().count()) !=
                                   watch.layout_time.load()) {
                watch.attention = true;
            }
        },
        0.5);
    // World-space quads as they are drawn (zoom included), for the in-view test.
    std::vector<std::array<gt::ScreenGeometryVertex, 6>> screen_quads;
    gt::ScreenZoom zoom;
    const auto rebuild_screen_quads = [&] {
        screen_quads.clear();
        for (const gt::ScreenLayout& screen : layout.screens) {
            const bool zoomed = static_cast<int>(screen_quads.size()) == zoom.screen();
            screen_quads.push_back(gt::make_screen_quad(
                zoomed ? gt::zoomed_screen(screen, zoom.factor(static_cast<float>(state.comfort.zoom_pct) / 100.0f))
                       : screen));
        }
    };
    rebuild_screen_quads();
    const auto show_zoom = [&] {
        if (renderer.set_zoom(zoom.screen(), zoom.factor(static_cast<float>(state.comfort.zoom_pct) / 100.0f))) {
            rebuild_screen_quads();
        }
    };
    // The pose the previous frame was drawn with, and the last frame period.
    gt::Quat drawn_head{};
    bool have_drawn_head = false;
    // A frame is drawn this often even if nothing changed: it repairs whatever
    // a display event did to the picture without telling the engine.
    constexpr double kLongestUndrawnS = 0.25;
    double last_drawn_s = -1.0;
    uint64_t drawn_frames = 0;
    uint64_t drawn_at_stat = 0;
    renderer.refresh_output();
    double frame_period_s = 1.0 / 60.0;
    // This thread and the IMU thread sleep almost all the time but have a
    // deadline every frame; under load they must run before batch work.
    gt::set_deadline_thread(true);
    gt::CapturedDesktop captured;  // reused: keeps its cursor buffer
    gt::RestMode rest;
    gt::OldPictures old_pictures;
    constexpr DWORD kRestTickMs = 250;  // keeps the once-a-second status fresh
    const auto step_done = [&](gt::LoopStep step) {
        stutter.done(step, std::chrono::duration<double>(SteadyClock::now() - start).count());
    };
    while (!state.quit) {
        if (rest.dark()) {
            const HANDLE moved = glasses_moved.get();
            MsgWaitForMultipleObjects(1, &moved, FALSE, kRestTickMs, QS_ALLINPUT);
        }
        // Wait for the swapchain first: everything after this line (messages,
        // desktop capture, head pose) is then as fresh as it can be when the
        // frame is drawn. The capture used to run before the wait, so the
        // desktop image was up to one whole frame older than necessary.
        renderer.wait_for_frame();
        step_done(gt::LoopStep::Wait);
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        step_done(gt::LoopStep::Other);
        // Deliberately no GetAsyncKeyState(VK_ESCAPE) poll: it is
        // process-global and quit the workspace while escaping other apps.
        const double elapsed = std::chrono::duration<double>(SteadyClock::now() - start).count();
        if (opt.seconds > 0.0 && elapsed >= opt.seconds) {
            state.quit = true;
        }
        stutter.frame(elapsed, opt.no_imu || g_status.phase == gt::kPhaseTracking);

        rest.set_enabled(state.comfort.rest_on_table);
        if (state.wake_reason != nullptr) {
            rest.wake(elapsed, state.wake_reason);
            state.wake_reason = nullptr;
        }
        const bool was_dark = rest.level() <= 0.0f;
        const bool on_table = imu.on_table();
        const auto rest_event = rest.update(elapsed, on_table, on_table ? input_idle_s() : 0.0);
        if (rest_event == gt::RestMode::Event::Awake) {
            // Every screen is captured again in this very frame, and the view
            // starts at the pose of now instead of gliding there.
            std::fill(capture_states.begin(), capture_states.end(), gt::CaptureTier{});
            if (was_dark) {
                state.view_smoother.reset();
                old_pictures.awake(elapsed);
            }
            std::printf("[%.1fs] rest: awake after %.0f s (%s)\n", elapsed, rest.rested_s(),
                        rest.wake_reason());
        } else if (rest_event == gt::RestMode::Event::Resting) {
            std::printf("[%.1fs] rest: the glasses lie still, picture off\n", elapsed);
        }
        // Every dark turn: something further down can still end the rest in this
        // very turn, and the screens are then captured before the next one.
        if (rest.dark()) old_pictures.darken(elapsed);
        if (rest_event != gt::RestMode::Event::None) {
            g_status.resting = rest.resting();
            g_status.elapsed_s = elapsed;
            publish_status_async(housekeeper, g_status);
        }

        if (rest.resting() || rest_event != gt::RestMode::Event::None) {
            stutter.skip();  // resting slows the loop on purpose
        }

        const bool force_layout_reload = state.reload_layout;
        state.reload_layout = false;
        // Asking Windows about its displays blocks for up to 70 ms, so this
        // thread does it only when the housekeeping thread saw something
        // (ArrangementWatch), or to finish a repair it had to put off.
        const bool repin_tick =
            repin_pending && elapsed < redetach_watch_until && elapsed >= next_repin_try;
        if (watch.attention.exchange(false) || repin_tick || force_layout_reload) {
            stutter.skip();  // display checks and reloads hold up the next frame
            if (opt.virtual_displays) {
                if (elapsed < redetach_watch_until) {
                    // It can block for seconds when there is something to do;
                    // the controller drops a status older than 3 s.
                    status_heartbeat.start();
                    const std::string redetach_fatal = reassert_laptop_detach();
                    status_heartbeat.stop();
                    if (!redetach_fatal.empty()) {
                        std::printf("%s\n", redetach_fatal.c_str());
                        engine_failed = true;
                        fatal_detail = redetach_fatal;
                        state.quit = true;
                        break;  // before the capture poll; restore runs below
                    }
                }
                if (watch.glasses_returned.exchange(false)) {
                    status_heartbeat.start();  // a mode set can take seconds
                    glasses_rate.reassert();
                    status_heartbeat.stop();
                    // Glasses that went away and came back can have brought
                    // the laptop panel with them.
                    watch_arrangement_until(std::max(redetach_watch_until, elapsed + 15.0));
                    redetach_failures = 0;
                }
                fit_window_to_display(hwnd, render_monitor_id);
            }
            std::error_code time_error;
            const auto write_time =
                std::filesystem::last_write_time(gt::path_from_utf8(opt.layout_path), time_error);
            const bool mtime_changed =
                !time_error && (layout_time_error || write_time != layout_write_time);
            if (mtime_changed || force_layout_reload) {
                rest.wake(elapsed, "the layout changed");
                zoom.cancel();  // the screens can change under it
                show_zoom();
                gt::Layout candidate;
                std::string reload_error;
                std::string rollback_error;
                const bool loaded = gt::load_layout(opt.layout_path, candidate, reload_error);
                bool reload_ok = loaded;
                // Refused before resize/reposition: an unarrangeable file
                // never churns the displays.
                if (reload_ok && opt.virtual_displays &&
                    !gt::workspace_layout_is_arrangeable(candidate, reload_error)) {
                    reload_ok = false;
                }
                if (reload_ok && opt.virtual_displays) {
                    const gt::WorkspaceReloadOps ops{
                        [&]() -> const std::vector<int>& { return vdd.display_indices(); },
                        [&](size_t count, std::string& detail) {
                            // resize removes from the back: restore those
                            // displays' own scale while they still exist.
                            const auto& current = vdd.display_indices();
                            bool rescaled = false;
                            for (size_t i = count; i < current.size(); ++i) {
                                rescaled = display_scale.restore_driver(current[i]) || rescaled;
                            }
                            // Measured live: removing a VDD right after a scale
                            // change made the remaining VDDs report no modes,
                            // so the shrink rolled back every time. 750 ms of
                            // settle made it succeed.
                            if (rescaled) {
                                Sleep(750);
                            }
                            const bool resized = vdd.resize(count, detail);
                            const auto& indices = vdd.display_indices();
                            for (auto& capture : captures) {
                                if (std::find(indices.begin(), indices.end(),
                                              capture.display.driver_index) == indices.end()) {
                                    capture.output_removed = true;
                                }
                            }
                            return resized;
                        },
                        [](const std::vector<int>& indices, int timeout_ms, const char* phase,
                           std::vector<gt::VirtualDisplayInfo>& displays, std::string& detail) {
                            // Not for displays a rollback is about to remove.
                            return std::string_view(phase) == "reload rollback settle"
                                       ? gt::wait_for_virtual_displays(indices, timeout_ms, phase,
                                                                       displays, detail)
                                       : gt::wait_for_added_virtual_displays(
                                             indices, timeout_ms, phase, displays, detail);
                        },
                        reposition_desktops,
                        [&](const auto& displays, std::string& detail) {
                            return bind_desktop_captures(renderer, candidate, displays, captures,
                                                         detail, true);
                        },
                        [&](const auto& displays, std::string& detail) {
                            return bind_desktop_captures(renderer, layout, displays, captures, detail);
                        },
                    };
                    status_heartbeat.start();
                    reload_ok = gt::reload_workspace(layout, candidate, virtual_displays, ops,
                                                     reload_error, rollback_error);
                    status_heartbeat.stop();
                    // Added displays (or a rollback's re-added ones) get the
                    // scale; displays already scaled are left alone.
                    if (rollback_error.empty()) {
                        apply_display_scale();
                    }
                    // A reposition can move the glasses aside (a stacked
                    // screen takes their home slot) or re-base every desktop.
                    fit_window_to_display(hwnd, render_monitor_id);
                    const double reloaded_s =
                        std::chrono::duration<double>(SteadyClock::now() - start).count();
                    watch.notices_until = reloaded_s + 20.0;
                    watch.fast_until = reloaded_s + 30.0;
                    // Any add or remove (a rollback included) can re-attach
                    // the laptop panel; a fatal rollback quits below anyway.
                    // So can the glasses' rate, set again after any reload.
                    if (rollback_error.empty()) {
                        // From now, not from the tick: the reload blocks for seconds.
                        watch_arrangement_until(
                            std::chrono::duration<double>(SteadyClock::now() - start).count() + 15.0);
                        redetach_failures = 0;
                        repin_pending = false;
                        next_repin_try = 0.0;
                    }
                } else if (reload_ok) {
                    reload_ok = renderer.set_layout(candidate, reload_error);
                }
                // Retry a torn read, but don't keep resizing for the same
                // valid, rejected file. A new save or explicit request retries.
                if (loaded && !time_error) {
                    layout_write_time = write_time;
                    layout_time_error.clear();
                    watch.layout_time =
                        static_cast<long long>(write_time.time_since_epoch().count());
                }
                if (reload_ok) {
                    layout = std::move(candidate);
                    rebuild_screen_quads();
                    if (opt.virtual_displays) {
                        capture_states.assign(captures.size(), gt::CaptureTier{});
                    }
                    if (!opt.fov_explicit) {
                        opt.fov = layout.fov_deg;
                    }
                    std::printf("reloaded layout (%zu screens)\n", layout.screens.size());
                    if (opt.virtual_displays) {
                        for (const auto& display : virtual_displays) {
                            std::printf("  VDD[%d] %dx%d@%dHz at (%d,%d)%s\n",
                                        display.driver_index, display.width, display.height,
                                        display.refresh_hz, display.x, display.y,
                                        display.orientation == DMDO_90 ? " portrait" : "");
                        }
                    }
                    state.screen_count = static_cast<int>(layout.screens.size());
                    g_status.screens = state.screen_count;
                    publish_status(g_status);
                } else {
                    if (!rollback_error.empty()) {
                        std::printf("layout reload failed: %s\n", reload_error.c_str());
                        std::printf("%s\n", rollback_error.c_str());
                        std::printf("display landscape at failure:\n%s",
                                    gt::describe_display_landscape().c_str());
                        engine_failed = true;
                        fatal_detail = rollback_error;
                        state.quit = true;
                        break;
                    }
                    std::printf("layout reload ignored: %s\n", reload_error.c_str());
                }
            }
        }

        if (opt.virtual_displays && vdd.consecutive_keepalive_failures() >= 5) {
            std::printf("Parsec VDD keepalive failed repeatedly; exiting before its watchdog "
                        "removes the desktops\n");
            engine_failed = true;
            fatal_detail = "Parsec VDD keepalive failed repeatedly";
            state.quit = true;
        }

        // Yaw/pitch holds applied to a raw pose. Called twice per frame: once
        // here for capture tiering and again after wait_for_frame() with a
        // fresh pose for rendering (see below).
        const auto apply_view_holds = [&state](gt::Quat pose) {
            if (!state.yaw_tracking) {
                const gt::Quat twist = gt::quat_twist_about(pose, 0.0f, 0.0f, 1.0f);
                const gt::Quat swing = gt::quat_multiply(gt::quat_conjugate(twist), pose);
                pose = gt::quat_multiply(state.held_yaw_twist, swing);
            }
            if (!state.pitch_tracking) {
                const gt::Quat twist = gt::quat_twist_about(pose, 1.0f, 0.0f, 0.0f);
                const gt::Quat swing = gt::quat_multiply(gt::quat_conjugate(twist), pose);
                pose = gt::quat_multiply(state.held_pitch_twist, swing);
            }
            return pose;
        };
        gt::Quat head = opt.no_imu ? gt::Quat{} : imu.orientation();
        const SteadyClock::time_point early_pose_time = SteadyClock::now();
        if (state.capture_yaw_hold) {
            state.held_yaw_twist = gt::quat_twist_about(head, 0.0f, 0.0f, 1.0f);
            state.capture_yaw_hold = false;
        }
        if (state.capture_pitch_hold) {
            // Nod (pitch) is about head X (right); head Y (forward) is the tilt
            // axis. Twisting about Y here used to freeze tilt instead of pitch.
            state.held_pitch_twist = gt::quat_twist_about(head, 1.0f, 0.0f, 0.0f);
            state.capture_pitch_hold = false;
        }
        head = apply_view_holds(head);

        const float view_yaw_deg = gt::camera_applied_euler(head, signs).yaw_deg;
        const gt::CapturePolicy& capture_policy = layout.capture_policy;
        // In view = inside the rendered field of view plus a margin. The frame
        // is drawn from a newer, smoothed and predicted pose, so the margin
        // also covers how far the drawn view last was from the raw pose.
        const float drawn_offset_deg =
            have_drawn_head
                ? gt::quat_angle_deg(gt::quat_multiply(gt::quat_conjugate(drawn_head), head))
                : 0.0f;
        const gt::ViewCone view_cone =
            gt::make_view_cone(opt.fov, static_cast<float>(width) / static_cast<float>(height),
                               4.0f + 2.0f * drawn_offset_deg);

        step_done(gt::LoopStep::Other);
        bool frame_capture_failed = false;
        for (size_t screen_index = 0; !rest.dark() && screen_index < captures.size();
             ++screen_index) {
            const float yaw_delta = std::fabs(
                wrap_deg(view_yaw_deg - layout.screens[screen_index].yaw_deg));
            const bool in_view =
                gt::screen_in_view(screen_quads[screen_index], head, signs, view_cone);
            if (!gt::capture_due(capture_states[screen_index], capture_policy, in_view, yaw_delta,
                                 elapsed, frame_period_s)) {
                continue;
            }

            std::string capture_error;
            const gt::CapturePollResult result =
                captures[screen_index].duplicator->poll(captured, capture_error);
            if (result == gt::CapturePollResult::Failed) {
                if (elapsed >= next_capture_error_log) {
                    std::printf("desktop capture failed for screen '%s': %s\n",
                                layout.screens[screen_index].id.c_str(), capture_error.c_str());
                    next_capture_error_log = elapsed + 1.0;
                }
                old_pictures.capture_restarted(screen_index);
                continue;
            }
            if (result == gt::CapturePollResult::Reinitialized) {
                old_pictures.capture_restarted(screen_index);
                continue;
            }
            if (result != gt::CapturePollResult::Frame) {
                old_pictures.unchanged(screen_index);
                continue;
            }
            if (captured.desktop_updated || captured.protected_content_masked) {
                old_pictures.updated(screen_index);
            } else {
                old_pictures.unchanged(screen_index);
            }
            if (captured.protected_content_masked) {
                // The driver masks protected content to black; blank the screen
                // (drop the live texture) instead of painting that black frame.
                if (!renderer.set_screen_texture(screen_index, nullptr, capture_error)) {
                    if (elapsed >= next_capture_error_log) {
                        std::printf("desktop texture update failed for screen '%s': %s\n",
                                    layout.screens[screen_index].id.c_str(), capture_error.c_str());
                        next_capture_error_log = elapsed + 1.0;
                    }
                    frame_capture_failed = true;
                    if (++consecutive_capture_failures >= kFatalCaptureFailures) {
                        std::printf("desktop capture kept failing; exiting\n");
                        engine_failed = true;
                        fatal_detail = "desktop capture kept failing";
                        state.quit = true;
                    }
                }
                continue;
            }
            if (captured.desktop_updated &&
                !renderer.set_screen_texture(screen_index, captured.texture.Get(), capture_error,
                                             captured.rotation)) {
                if (elapsed >= next_capture_error_log) {
                    std::printf("desktop texture update failed for screen '%s': %s\n",
                                layout.screens[screen_index].id.c_str(), capture_error.c_str());
                    next_capture_error_log = elapsed + 1.0;
                }
                frame_capture_failed = true;
                if (++consecutive_capture_failures >= kFatalCaptureFailures) {
                    std::printf("desktop capture kept failing; exiting\n");
                    engine_failed = true;
                    fatal_detail = "desktop capture kept failing";
                    state.quit = true;
                }
                continue;
            }
            gt::CursorUpdate cursor;
            cursor.position_updated = captured.pointer.position_updated;
            cursor.visible = captured.pointer.visible;
            cursor.x = captured.pointer.x;
            cursor.y = captured.pointer.y;
            cursor.desktop_width = captured.width;
            cursor.desktop_height = captured.height;
            cursor.shape_updated = captured.pointer.shape_updated;
            cursor.shape_width = captured.pointer.shape.Width;
            cursor.shape_height = captured.pointer.shape.Height;
            cursor.shape_pitch = captured.pointer.shape.Pitch;
            cursor.shape_pixels = captured.pointer.pixels.data();
            cursor.shape_bytes = captured.pointer.pixels.size();
            switch (captured.pointer.shape.Type) {
                case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR:
                    cursor.mode = gt::CursorShapeMode::Color;
                    break;
                case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR:
                    cursor.mode = gt::CursorShapeMode::MaskedColor;
                    break;
                case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME:
                    cursor.mode = gt::CursorShapeMode::Monochrome;
                    break;
                default:
                    cursor.shape_updated = false;
                    break;
            }
            if ((cursor.position_updated || cursor.shape_updated) &&
                !renderer.update_screen_cursor(screen_index, cursor, capture_error)) {
                if (elapsed >= next_capture_error_log) {
                    std::printf("desktop cursor update failed for screen '%s': %s\n",
                                layout.screens[screen_index].id.c_str(), capture_error.c_str());
                    next_capture_error_log = elapsed + 1.0;
                }
                frame_capture_failed = true;
                if (++consecutive_capture_failures >= kFatalCaptureFailures) {
                    std::printf("desktop cursor update kept failing; exiting\n");
                    engine_failed = true;
                    fatal_detail = "desktop cursor update kept failing";
                    state.quit = true;
                }
            }
        }
        if (!frame_capture_failed) {
            consecutive_capture_failures = 0;
        }
        step_done(gt::LoopStep::Capture);

        renderer.set_signs(signs);
        // Late pose sample: the pose read above is older by the whole capture
        // pass (a re-duplication can take milliseconds). World-locked text
        // swims by head speed x that age, so render from the newest pose.
        uint32_t pose_epoch = 0;
        if (!opt.no_imu) {
            const gt::Quat late = apply_view_holds(imu.orientation(pose_epoch));
            late_gap_ms_sum +=
                std::chrono::duration<double, std::milli>(SteadyClock::now() - early_pose_time).count();
            late_diff_deg_sum += gt::quat_angle_deg(gt::quat_multiply(gt::quat_conjugate(head), late));
            ++late_samples;
            head = late;
        }
        if (!opt.no_imu && opt.smoothing) {
            const float frame_dt =
                (prev_elapsed < 0.0) ? (1.0f / 60.0f) : static_cast<float>(elapsed - prev_elapsed);
            // A reconnect's first pose steps the view straight ahead; not a turn.
            state.view_smoother.note_source_epoch(pose_epoch);
            head = state.view_smoother.update(head, frame_dt);
        }
        // View comfort: per-screen brightness (manual, or focus with a short
        // fade) times the night tint, recomputed every frame so controller
        // changes apply immediately.
        {
            const float comfort_dt =
                (prev_elapsed < 0.0) ? (1.0f / 60.0f) : static_cast<float>(elapsed - prev_elapsed);
            const int focused = gt::looked_at_screen(zoom.screen(), screen_quads, head, signs);
            if (state.toggle_zoom) {
                state.toggle_zoom = false;
                zoom.toggle(focused);
            }
            zoom.update(comfort_dt);
            show_zoom();
            if (state.cursor_to_looked_at) {
                state.cursor_to_looked_at = false;
                move_cursor_to_screen(layout, captures, static_cast<size_t>(std::max(focused, 0)),
                                      "cursor to the looked-at screen");
            }
            const gt::Rgb tint = gt::comfort_tint(state.comfort);
            const size_t count = std::min(renderer.screen_count(), state.shown_brightness.size());
            for (size_t i = 0; i < count; ++i) {
                const float goal = gt::comfort_target_brightness(state.comfort, i, focused);
                state.shown_brightness[i] = gt::comfort_fade(state.shown_brightness[i], goal, comfort_dt);
                const float b = old_pictures.hidden(i, elapsed) ? 0.0f : state.shown_brightness[i];
                renderer.set_screen_color(i, b * tint.r, b * tint.g, b * tint.b);
            }
        }
        if (state.cursor_to_center) {
            state.cursor_to_center = false;
            move_cursor_to_center_screen(layout, captures);
        }
        if (prev_elapsed >= 0.0) {
            frame_period_s = std::clamp(elapsed - prev_elapsed, 1.0 / 240.0, 1.0 / 30.0);
        }
        prev_elapsed = elapsed;
        drawn_head = head;
        have_drawn_head = true;
        // Most frames of a reading wearer would repeat the picture on the
        // display. The pose is still checked at every refresh, so the first
        // movement is drawn as soon as before.
        ++frames;
        renderer.set_output_level(rest.level());
        renderer.set_sharp_text(state.comfort.sharp_text, state.comfort.sharp_text_pct);
        const bool draw = renderer.needs_render(head, opt.fov) ||
                          elapsed - last_drawn_s >= (rest.dark() ? 1.0 : kLongestUndrawnS);
        if (draw) {
            last_drawn_s = elapsed;
            ++drawn_frames;
            renderer.render(head, opt.fov, static_cast<float>(elapsed));
        }
        step_done(gt::LoopStep::Draw);
        if (draw && !renderer.present()) {
            std::printf("present failed, exiting\n");
            engine_failed = true;
            fatal_detail = "present failed";
            g_status.state = gt::kStatusFailed;
            g_status.error = "present failed";
            publish_status(g_status);
            break;
        }

        step_done(gt::LoopStep::Present);

        if (housekeeper.log_open()) {
            const gt::Euler le = gt::camera_applied_euler(head, signs);
            const gt::Vec3 g = imu.last_gyro_degs();
            const gt::Vec3 b = imu.gyro_bias_degs();
            char row[256];
            std::snprintf(row, sizeof(row),
                          "%.3f,%u,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%d,%d,%d,%.3f,%.3f,%.3f,%u\n",
                          elapsed, imu.last_tick(), g.x, g.y, g.z, b.x, b.y, b.z, le.yaw_deg,
                          le.pitch_deg, le.roll_deg, imu.still() ? 1 : 0, imu.rest() ? 1 : 0,
                          imu.adapt_state(), imu.corrected_rate_degs(), imu.stillness_degs(),
                          imu.accel_dev_mps2(),
                          static_cast<unsigned>(imu.escape_rollbacks()));
            housekeeper.append_log(row);
        }

        // Startup phase: published on every change, and every 0.25 s while
        // the wearer is warming up or holding still (the hold-still window is
        // only ~1.3 s, too short for the 1 s cadence below).
        if (!opt.no_imu) {
            const gt::ImuStartPhase imu_phase = imu.start_phase();
            const char* phase = imu_phase_name(imu_phase);
            const bool fast = imu_phase == gt::ImuStartPhase::warmup || imu_phase == gt::ImuStartPhase::hold_still;
            if (g_status.phase != phase || (fast && elapsed >= next_phase_publish)) {
                if (g_status.phase != phase) {
                    std::printf("[%.1fs] startup phase: %s\n", elapsed, phase);
                }
                g_status.phase = phase;
                g_status.phase_progress = imu.start_progress();
                g_status.elapsed_s = elapsed;
                publish_status_async(housekeeper, g_status);
                next_phase_publish = elapsed + 0.25;
            }
        }

        if (elapsed >= next_stat) {
            const gt::Euler e = gt::camera_applied_euler(head, signs);
            const double fps = static_cast<double>(frames - frames_at_stat) / std::max(elapsed - last_stat, 1e-3);
            if (opt.no_imu) {
                std::printf("[%.0fs] fps=%.1f  no-imu\n", elapsed, fps);
            } else {
                const gt::Vec3 bias = imu.gyro_bias_degs();
                std::printf(
                    "[%.0fs] fps=%.1f  imu=%.1fHz (%s)  bias=(%+.2f,%+.2f,%+.2f) drift=%.2f  "
                    "rest=%d adapt=%d corr=%.2f dev=(%.2f,%.2f) rollbacks=%u  "
                    "yaw=%7.2f pitch=%6.2f roll=%6.2f\n",
                    elapsed, fps, imu.sample_rate_hz(), imu.status().c_str(), bias.x, bias.y, bias.z,
                    imu.drift_correction_degs(), imu.rest() ? 1 : 0, imu.adapt_state(),
                    imu.corrected_rate_degs(), imu.stillness_degs(), imu.accel_dev_mps2(),
                    static_cast<unsigned>(imu.escape_rollbacks()),
                    e.yaw_deg, e.pitch_deg, e.roll_deg);
                const uint32_t reseeds = imu.startup_reseeds();
                const uint32_t reverts = imu.startup_reverts();
                if (reseeds != logged_reseeds || reverts != logged_reverts) {
                    std::printf("  startup confirmation: reseeds=%u (single-episode %u) reverts=%u "
                                "bias=(%+.3f,%+.3f,%+.3f)\n",
                                static_cast<unsigned>(reseeds),
                                static_cast<unsigned>(imu.startup_episode_reseeds()),
                                static_cast<unsigned>(reverts), bias.x, bias.y, bias.z);
                    logged_reseeds = reseeds;
                    logged_reverts = reverts;
                }
                if (imu.mag_lock_active()) {
                    const int ms = imu.mag_state();
                    std::printf("  mag_heading: state=%s err=%+.2fdeg int=%+.3fdeg/s |B|=%.1f/%.1fuT "
                                "dip=%.1f/%.1fdeg corr_total=%+.2fdeg reacq=%u returned=%u hard_iron_moved=%.2fuT temp=%.1fC\n",
                                gt::mag_state_name(static_cast<gt::MagHeadingLock::State>(ms)), imu.mag_error_deg(),
                                imu.mag_integral_degs(), imu.mag_field_ut(), imu.mag_reference_field_ut(),
                                imu.mag_dip_deg(), imu.mag_reference_dip_deg(), imu.mag_total_correction_deg(),
                                static_cast<unsigned>(imu.mag_reacquisitions()),
                                static_cast<unsigned>(imu.mag_home_returns()), imu.mag_hard_iron_offset_ut(),
                                imu.temperature_c());
                }
                if (late_samples > 0) {
                    std::printf("  view: stabilise=%s late-pose gain %.1f ms, %.3f deg/frame drawn=%llu\n",
                                opt.smoothing ? gt::reading_hold_name(state.comfort.stabilise_level) : "raw",
                                late_gap_ms_sum / late_samples, late_diff_deg_sum / late_samples,
                                static_cast<unsigned long long>(drawn_frames - drawn_at_stat));
                    late_gap_ms_sum = 0.0;
                    late_diff_deg_sum = 0.0;
                    late_samples = 0;
                }
            }
            if (const std::string late = stutter.second(); !late.empty()) {
                std::printf("%s", late.c_str());
            }
            g_status.smoothness = stutter.status();
            frames_at_stat = frames;
            drawn_at_stat = drawn_frames;
            renderer.refresh_output();
            g_status.fps = fps;
            g_status.elapsed_s = elapsed;
            if (!opt.no_imu && imu.mag_lock_active()) {
                g_status.mag = gt::mag_state_name(static_cast<gt::MagHeadingLock::State>(imu.mag_state()));
                g_status.mag_error_deg = imu.mag_error_deg();
                g_status.mag_offset_ut = imu.mag_hard_iron_offset_ut();
            } else {
                g_status.mag = "off";
                g_status.mag_error_deg = 0.0f;
                g_status.mag_offset_ut = 0.0f;
            }
            g_status.screens = state.screen_count;
            if (!opt.no_imu) {
                g_status.phase_progress = imu.start_progress();
            }
            publish_status_async(housekeeper, g_status);
            last_stat = elapsed;
            next_stat = gt::next_due_s(next_stat, 1.0, elapsed);
        }
    }
    // The display restore below is long, ordered work: back to normal
    // priority, and nothing polls the displays while it runs.
    gt::set_deadline_thread(false);
    housekeeper.stop();

    std::printf("shutting down\n%s", stutter.session_line().c_str());
    captures.clear();
    // Before the restore removes the virtual displays.
    display_scale.restore_all();
    if (topology_guard.armed) {
        g_status.phase = gt::kPhaseRestoring;
        publish_status(g_status);
        std::printf("restoring the laptop display (removing virtual desktops)...\n");
        std::string topo_error;
        if (!gt::restore_display_topology(topology_guard.topo, vdd, topo_error)) {
            std::printf("display topology restore failed: %s\n", topo_error.c_str());
            engine_failed = true;
            fatal_detail = "display topology restore failed: " + topo_error;
        } else {
            g_topology_takeover = false;
            g_status.detached = false;
            if (topology_guard.topo.windows_restored > 0) {
                std::printf("  moved %d windows back to the laptop display\n",
                            topology_guard.topo.windows_restored);
            }
            if (topology_guard.topo.windows_repaired > 0) {
                std::printf("  unminimized %d windows after the restore\n",
                            topology_guard.topo.windows_repaired);
            }
            if (topology_guard.topo.taskbar_state >= 0) {
                std::printf("  taskbar auto-hide: captured=%d before-restore=%d after=%d%s\n",
                            topology_guard.topo.taskbar_state,
                            topology_guard.topo.taskbar_before,
                            topology_guard.topo.taskbar_after,
                            topology_guard.topo.taskbar_reapplied ? " (re-applied)"
                                                                  : " (already correct)");
            }
        }
        topology_guard.disarm();
    }
    glasses_rate.restore();
    if (engine_failed) {
        g_status.state = gt::kStatusFailed;
        g_status.error = gt::engine_status_sanitize(fatal_detail);
    } else if (g_status.state != gt::kStatusFailed) {
        g_status.state = gt::kStatusStopped;
    }
    g_status.elapsed_s = 0.0;
    publish_status(g_status);
    UnregisterHotKey(hwnd, kHotkeyRecenter);
    UnregisterHotKey(hwnd, kHotkeyToggleYaw);
    UnregisterHotKey(hwnd, kHotkeyTogglePitch);
    UnregisterHotKey(hwnd, kHotkeyCycleStabilise);
    UnregisterHotKey(hwnd, kHotkeyCursorToCenter);
    UnregisterHotKey(hwnd, kHotkeyCursorToLookedAt);
    UnregisterHotKey(hwnd, kHotkeyZoom);
    UnregisterHotKey(hwnd, kHotkeyQuit);
    UnregisterHotKey(hwnd, kHotkeyExitWorkspace);
    if (!opt.no_imu) {
        imu.stop();
    }
    g_app = nullptr;
    renderer.shutdown();
    DestroyWindow(hwnd);
    return engine_failed ? 1 : 0;
}
