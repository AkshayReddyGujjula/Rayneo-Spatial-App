#pragma once

// Everything the window needs in one place: resolved paths, preferences, the
// edited layout, the engine owner, the health report and the small amount of
// interaction state (focus, hover, drag). ui_paint.cpp reads it, app_window.cpp
// mutates it.

#include "app_shell/app_config.h"
#include "app_shell/app_layout.h"
#include "app_shell/calibration_progress.h"
#include "app_shell/diagnostics.h"
#include "app_shell/engine_client.h"
#include "app_shell/engine_commands.h"
#include "app_shell/onboarding.h"
#include "app_shell/paths.h"
#include "app_shell/telemetry.h"
#include "app_shell/ui_anim.h"
#include "app_shell/ui_model.h"

#include <windows.h>

#include <ctime>
#include <string>
#include <vector>

namespace gt {

// Stable element ids. They are the keyboard focus identity, so they must not be
// renumbered once shipped.
enum UiId : int {
    kUiNone = 0,
    kUiStartWorkspace = 1,
    kUiStartPreview = 2,
    kUiStopEngine = 3,
    kUiRecenter = 4,
    kUiToggleYaw = 5,
    kUiTogglePitch = 6,
    kUiReloadLayout = 7,
    kUiSaveLayout = 8,
    kUiRevertLayout = 9,
    kUiAddScreen = 10,
    kUiRemoveScreen = 11,
    kUiRefresh = 12,
    kUiLaunchCalibration = 13,
    kUiOpenLogs = 14,
    kUiOpenEngineLog = 15,
    kUiCloseToTray = 16,
    kUiPreviewWithoutHeadTracking = 17,
    kUiQuit = 18,
    kUiRecoverDisplays = 19,
    kUiPresetSave = 20,
    kUiPresetDelete = 21,
    kUiEditorFullscreen = 22,
    kUiEditorDimToggle = 23,
    kUiScreenPortrait = 24,  // selected screen's Portrait switch (Layout inspector)
    kUiPresetBase = 100,
    kUiFieldBase = 200,
    kUiScreenBase = 300,
    kUiEditorCanvas = 400,
    kUiScrollBase = 500,
    kUiUserPresetBase = 600,
    kUiHelpBase = 700,
    // Help ids run to kUiHelpBase + 7 * 64; splitters live above that range:
    // 0/1 = left-column gaps, 2/3 = right-column gaps, 4 = column divider.
    kUiSplitBase = 1200,
    kUiSplitCount = 5,
    // View comfort section of the engine panel.
    kUiStabiliseBase = 1300,  // + level 0..4
    kUiDimModeBase = 1310,    // + DimMode 0..2
    kUiBrightnessBase = 1320,  // + screen index 0..7 (manual dimming sliders)
    kUiFocusDim = 1330,
    kUiNightTint = 1331,
    kUiNightTintStrength = 1332,
    kUiCursorToCenter = 1333,
    kUiSharpText = 1334,
    kUiRestOnTable = 1340,
    kUiSharpStrength = 1335,
    kUiZoomBase = 1336,  // + index into kZoomPctChoices
    // Redesigned shell (sidebar pages, setup guide, in-app calibration).
    kUiNavBase = 1400,    // + AppPage: sidebar navigation
    kUiGoBase = 1410,     // + AppPage: in-page "go to" links
    kUiThemeBase = 1420,  // + ThemeMode
    kUiRunSetupGuide = 1430,
    kUiBannerDismiss = 1431,
    kUiEditor2D = 1432,
    kUiEditor3D = 1433,
    kUiMotionPrediction = 1434,
    kUiStatusCard = 1435,
    kUiCalHeadStart = 1440,   // in-app head calibration (--progress-json)
    kUiCalMagStart = 1441,    // in-app compass calibration (--mag)
    kUiCalMagConsole = 1442,  // compass calibration in a console window
    kUiCalContinue = 1443,    // answer the tool's "press ENTER when ready"
    kUiCalCancel = 1444,
    kUiCalRetry = 1445,
    kUiCalDismiss = 1446,
    kUiWizardNext = 1450,
    kUiWizardBack = 1451,
    kUiWizardSkipStep = 1452,
    kUiWizardSkipAll = 1453,
    kUiWizardRecheck = 1454,
    kUiWizardPresetKeep = 1459,
    kUiWizardPresetBase = 1460,  // + LayoutPreset (ui_is_wizard covers up to 1475)
    // Integration of the engine options and calibration flags.
    kUiPredictBase = 1480,       // + index into kPredictMsChoices (Off/20/35/50 ms)
    kUiMagTrackHardIron = 1484,  // earbud magnet compensation (--mag-track-hard-iron)
    kUiCalEarbuds = 1485,        // compass calibration "earbuds in" (--earbuds)
    kUiDisplayScaleBase = 1490,  // + index into kDisplayScaleChoices (Windows default/100..175%)
    kUiRefreshHzBase = 1500,     // + index into kRefreshHzChoices (120/60 Hz)
    kUiExactRefreshOn = 1504,    // register the driver's exact 120 Hz mode (elevated helper)
    kUiExactRefreshOff = 1505,   // ... and its undo
};

inline bool ui_is_wizard(int id) {
    return id >= kUiWizardNext && id < kUiWizardPresetBase + 16;
}

inline bool ui_is_comfort_slider(int id) {
    return (id >= kUiBrightnessBase && id < kUiBrightnessBase + kComfortMaxScreens) ||
           id == kUiFocusDim || id == kUiNightTintStrength || id == kUiSharpStrength;
}

inline int ui_user_preset_id(size_t index) {
    return kUiUserPresetBase + static_cast<int>(index);
}

inline int ui_help_id(int panel, int row) {
    return kUiHelpBase + panel * 64 + row;
}

inline int ui_preset_id(LayoutPreset preset) {
    return kUiPresetBase + static_cast<int>(preset);
}

inline int ui_field_id(LayoutField field) {
    return kUiFieldBase + static_cast<int>(field);
}

inline int ui_screen_id(size_t index) {
    return kUiScreenBase + static_cast<int>(index);
}

enum class Severity {
    Neutral = 0,
    Ok = 1,
    Warning = 2,
    Error = 3,
};

inline COLORREF severity_color(Severity severity) {
    switch (severity) {
        case Severity::Ok:
            return RGB(63, 178, 127);
        case Severity::Warning:
            return RGB(224, 169, 59);
        case Severity::Error:
            return RGB(224, 96, 94);
        case Severity::Neutral:
        default:
            return RGB(107, 118, 136);
    }
}

// Scrollable content panels. Each portal paints its content clipped to its
// view rect at (content_y - offset); the paint pass refreshes the geometry
// cache below every frame, and input (wheel, thumb drag, focus reveal) works
// off that cache.
enum ScrollPanel : int {
    kScrollPage = 0,       // the current page's content column
    kScrollInspector = 1,  // the Layout page's selected-screen inspector
    kScrollWizard = 2,     // the setup guide's step body
    kScrollPanelCount = 3,
};

// Splitter drag geometry, refreshed by the paint pass (same cache pattern as
// ScrollPortal). Fractions live in AppConfig::splits; the track carries the
// pixel limits derived from the live layout and panel minimums.
struct SplitterTrack {
    RECT zone{};
    int origin_px = 0;  // boundary position when the drag starts
    int min_px = 0;     // drag limits in client px
    int max_px = 0;
    int span_px = 1;  // content px the fractions divide
    int first_px = 0;   // adjacent sizes at drag start (rows) or unused (column)
    int second_px = 0;
    int span_start_px = 0;  // content start in client px (column divider)
    int column = 0;         // 0 = left gaps, 1 = right gaps, 2 = column divider
    int index = 0;          // gap index within the column (rows) or 0
    // Column divider measured from the right: the fraction is the share of
    // the row right of the divider ((span_start_px - x) / span_px).
    bool from_right = false;
    bool valid = false;
};

struct ScrollPortal {
    // Target scroll position: input (wheel, keys, focus) moves this.
    int offset = 0;
    // Drawn position: eases toward `offset` (smooth scrolling). shown_s < 0
    // means "snap to offset on the next paint" (page switch, thumb drag).
    float shown = 0.0f;
    double shown_s = -1.0;
    RECT panel{};
    RECT view{};
    RECT scrollbar{};
    RECT thumb{};
    int content_h = 0;
    int max_offset = 0;
    int last_max = 0;
    bool visible = false;
};

inline const wchar_t* severity_text(Severity severity) {
    switch (severity) {
        case Severity::Ok:
            return L"OK";
        case Severity::Warning:
            return L"Warning";
        case Severity::Error:
            return L"Error";
        case Severity::Neutral:
        default:
            return L"Unknown";
    }
}

inline constexpr double kFileCheckIntervalS = 2.0;
// Sensor and display-driver enumeration opens every HID device, the streaming
// glasses included. Windows announces device changes (WM_DEVICECHANGE), so the
// timed check only covers a missed announcement.
inline constexpr double kDeviceCheckIntervalS = 30.0;

struct AppState {
    Paths paths;
    AppConfig config;
    // False when config/app.json failed to load: the running config is then
    // defaults, and automatic saves must not overwrite the user's file until
    // it reloads cleanly or the user changes a setting on purpose.
    bool config_valid = true;
    Layout layout;
    bool layout_dirty = false;
    size_t selected_screen = 0;
    std::vector<std::string> preset_names;
    std::string loaded_preset;
    bool editor_fullscreen = false;
    bool editor_3d = false;
    float orbit_yaw_deg = -30.0f;
    float orbit_pitch_deg = 18.0f;
    float orbit_distance_m = 6.5f;
    bool orbiting = false;
    POINT orbit_origin{};
    float drag_start_yaw = 0.0f;
    float drag_start_distance = 0.0f;

    EngineClient engine;
    EngineStatusFile engine_status;
    double engine_status_read_s = -1.0;  // now_s of the last status-file read
    DiagnosticsReport diagnostics;

    double now_s = 0.0;
    double next_expensive_check_s = 0.0;
    double next_device_check_s = 0.0;  // backstop; device changes check at once
    bool starting = false;
    // Taskbar auto-hide lifecycle: captured at engine start, re-applied
    // after every display recovery and engine exit. The engine restores it
    // too, but a forced kill after the 45 s stop grace can still cut a slow
    // restore short, so the controller owns the last word. -1 = none.
    int taskbar_state_at_engine_start = -1;
    // Poll deadline for the sticky re-check: Explorer flips the tray
    // seconds after churn, so each poll re-asserts until this passes.
    double taskbar_restore_until_s = 0.0;
    // The engine session this controller launched, for the per-session log
    // archive: open from launch until the process is gone.
    bool session_open = false;
    // Latched when the open session shows Failed at any point: a start
    // timeout that then stops cleanly still counts as a failed session.
    bool session_failed = false;
    double session_started_s = 0.0;
    std::time_t session_started_at = 0;
    // Deferred display recovery: set when the engine fails while still
    // alive (foreign timeout); the recovery runs once the process is gone.
    bool display_recovery_pending = false;

    std::wstring banner;
    Severity banner_severity = Severity::Neutral;
    std::wstring toast;
    double toast_expiry_s = 0.0;
    std::vector<std::wstring> events;

    int hover_id = 0;
    int focus_id = 0;
    int drag_field = -1;    // LayoutField while a slider is dragged
    int drag_comfort = -1;  // view-comfort slider UiId while dragged
    int drag_screen = -1;   // screen index while the editor canvas is dragged
    POINT drag_origin{};
    float drag_start_value = 0.0f;
    float drag_start_pitch = 0.0f;
    bool drag_active = false;

    bool quit_requested = false;
    bool quitting = false;
    bool tray_notified = false;
    HWND hwnd = nullptr;

    ScrollPortal scroll[kScrollPanelCount];
    int drag_scroll_panel = -1;
    int drag_scroll_grab = 0;
    SplitterTrack split_track[kUiSplitCount];
    int drag_splitter = -1;

    // Redesigned shell.
    AppPage page = AppPage::Home;
    anim::Transition page_transition;
    anim::Animator anim;
    int press_id = 0;            // element under a held mouse button
    bool focus_visible = false;  // focus rings only after keyboard navigation
    bool dark = true;            // resolved theme (config.theme + Windows setting)
    bool system_light = false;   // Windows "apps use light theme"
    bool repaint_requested = false;  // a paint clamped a scroll offset
    OnboardingFlow onboarding;
    CalRunState cal_run;             // the in-app calibration run, if any
    bool cal_in_wizard = false;      // the run was started from the setup guide
    bool cal_earbuds = false;        // compass calibration recorded with earbuds in
    // Magnetic heading lock as reported by the engine status file ("mag"),
    // refreshed by poll_engine(); Unknown while no fresh status exists.
    HeadingLockState heading_lock = HeadingLockState::Unknown;
    // The engine's late-frame numbers; kept after it stops, until the next start.
    SmoothnessStatus smoothness;
    // Exact 120 Hz mode of the virtual-display driver (Settings page); the
    // registry half is refreshed with the expensive checks.
    ExactRefreshState exact_refresh;

    void add_event(const std::wstring& text);
    void set_banner(const std::wstring& text, Severity severity);
    void show_toast(const std::wstring& text);
    void clear_banner();
};

// Shared actions used by the window, the tray menu and the keyboard. They return
// false with a human-readable reason instead of failing silently.
bool start_engine(AppState& state, LaunchMode mode, std::wstring& error);
// Keeps the text logs of a session that ended while no controller was there to
// see it (app_shell/recent_sessions.h). At controller start and before the logs
// are cleared.
void file_unfinished_session_logs(AppState& state);
void stop_engine(AppState& state);
bool save_layout_to_disk(AppState& state, std::wstring& error);
bool revert_layout_from_disk(AppState& state, std::wstring& error);
std::string layout_presets_dir(const AppState& state);
void refresh_layout_presets(AppState& state);
// Sends the view-comfort setting behind a UiId (stabilise, dim mode, one
// brightness slider, night tint) to a running engine. No engine: nothing to
// do, the next launch passes the saved settings on its command line.
void push_comfort_setting(AppState& state, int ui_id);
bool save_config_to_disk(AppState& state, std::wstring& error);
bool reload_app_config(AppState& state, std::wstring& error);
void stop_engine_for_quit(AppState& state);
bool recover_display_topology(AppState& state);
// Re-applies the taskbar state captured at engine start after display
// churn (recovery, engine exit), and arms a sticky poll window that keeps
// re-asserting it while Explorer settles. No-op when nothing was captured.
void restore_taskbar_after_churn(AppState& state);
std::wstring start_block_reason(const AppState& state, LaunchMode mode);
void poll_engine(AppState& state);
// Re-reads the engine status file only (part of poll_engine; also run by the
// faster startup timer while the wearer warms up or holds still; that timer
// skips the read when the last one is under 0.5 s old, keeping the status
// file contract's 2 Hz cap).
void refresh_engine_status(AppState& state);
// The startup steps to show on Home: visible only while the engine starts or
// runs and its fresh status reports a startup phase this controller knows.
StartupView engine_startup_view(const AppState& state);
// True while the startup timer should run (warm-up or hold still).
bool engine_startup_fast_poll(const AppState& state);
void run_expensive_diagnostics(AppState& state);
void ensure_log_directory(const AppState& state);

}  // namespace gt
