#include "app_shell/app_window.h"

#include "app_shell/process_power.h"
#include "app_shell/recent_sessions.h"

#include "app/engine_protocol.h"
#include "app_shell/clock.h"
#include "app_shell/refresh_setup.h"
#include "app_shell/ui_input.h"
#include "app_shell/ui_orbit.h"
#include "app_shell/ui_paint.h"

#include <shellapi.h>
#include <dbt.h>
#include <windowsx.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>

namespace gt::ui {
namespace {

using GetDpiForWindowFn = UINT(WINAPI*)(HWND);

UINT window_dpi(HWND hwnd) {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32 != nullptr) {
        auto fn = reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(user32, "GetDpiForWindow"));
        if (fn != nullptr) {
            const UINT dpi = fn(hwnd);
            if (dpi >= 72 && dpi <= 480) {
                return dpi;
            }
        }
    }
    HDC dc = GetDC(hwnd);
    if (dc == nullptr) {
        return 96;
    }
    const int dpi = GetDeviceCaps(dc, LOGPIXELSX);
    ReleaseDC(hwnd, dc);
    return dpi > 0 ? static_cast<UINT>(dpi) : 96;
}

// Windows "apps use light theme" (Settings > Personalisation > Colours).
bool system_uses_light_theme() {
    DWORD value = 0;
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &value, &size) != ERROR_SUCCESS) {
        return false;
    }
    return value != 0;
}

// Windows "Show animations in Windows" (Accessibility > Visual effects).
bool system_animations_enabled() {
    BOOL enabled = TRUE;
    if (!SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0)) {
        return true;
    }
    return enabled != FALSE;
}

void set_title_bar_theme(HWND hwnd, bool dark) {
    using DwmSetWindowAttributeFn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
    if (dwm == nullptr) {
        return;
    }
    auto fn = reinterpret_cast<DwmSetWindowAttributeFn>(
        GetProcAddress(dwm, "DwmSetWindowAttribute"));
    if (fn != nullptr) {
        const BOOL enabled = dark ? TRUE : FALSE;
        // DWMWA_USE_IMMERSIVE_DARK_MODE (20 on current builds, 19 before 20H1).
        if (FAILED(fn(hwnd, 20, &enabled, sizeof(enabled)))) {
            fn(hwnd, 19, &enabled, sizeof(enabled));
        }
    }
    FreeLibrary(dwm);
}

bool open_path(const std::filesystem::path& path, std::wstring& error) {
    std::error_code exists_error;
    if (!std::filesystem::exists(path, exists_error)) {
        error = L"'" + path.wstring() + L"' does not exist yet";
        return false;
    }
    const HINSTANCE launched =
        ShellExecuteW(nullptr, L"open", path.wstring().c_str(), nullptr,
                      path.parent_path().wstring().c_str(), SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(launched) <= 32) {
        error = L"Windows could not open '" + path.wstring() + L"'";
        return false;
    }
    return true;
}

// The setting a view-comfort slider edits, and its lower bound (the upper
// bound is always 100 %).
int* comfort_slider_target(ViewComfort& comfort, int id, int& minimum) {
    minimum = kComfortMinBrightnessPct;
    if (id >= kUiBrightnessBase && id < kUiBrightnessBase + kComfortMaxScreens) {
        return &comfort.screen_brightness_pct[static_cast<size_t>(id - kUiBrightnessBase)];
    }
    if (id == kUiFocusDim) {
        return &comfort.focus_dim_pct;
    }
    if (id == kUiNightTintStrength) {
        minimum = 0;
        return &comfort.night_tint_pct;
    }
    if (id == kUiSharpStrength) {
        minimum = 0;
        return &comfort.sharp_text_pct;
    }
    return nullptr;
}

// Applies a comfort slider value live; persist writes app.json (on release
// or a key press, not on every drag step).
void set_comfort_value(AppState& state, int id, int value, bool persist) {
    int minimum = 0;
    int* target = comfort_slider_target(state.config.comfort, id, minimum);
    if (target == nullptr) {
        return;
    }
    const int clamped = std::clamp(value, minimum, 100);
    if (clamped != *target) {
        *target = clamped;
        push_comfort_setting(state, id);
    }
    if (persist && state.config_valid) {
        std::wstring error;
        if (!save_config_to_disk(state, error)) {
            state.set_banner(error, Severity::Warning);
        }
    }
}

void save_comfort(AppState& state) {
    std::wstring error;
    if (state.config_valid && !save_config_to_disk(state, error)) {
        state.set_banner(error, Severity::Warning);
    }
}

}  // namespace

AppWindow::~AppWindow() {
    if (refresh_helper_ != nullptr) {
        CloseHandle(refresh_helper_);  // it finishes on its own
    }
    release_back_buffer();
    release_fade_buffer();
    fonts_.destroy();
    if (icon_ != nullptr) {
        DestroyIcon(icon_);
        icon_ = nullptr;
    }
    if (big_icon_ != nullptr) {
        DestroyIcon(big_icon_);
        big_icon_ = nullptr;
    }
    if (small_icon_ != nullptr) {
        DestroyIcon(small_icon_);
        small_icon_ = nullptr;
    }
}

bool AppWindow::create(HINSTANCE instance, std::string& error) {
    instance_ = instance;
    tray_message_ = WM_APP + 0x200;
    calibration_message_ = WM_APP + 0x201;
    state_.system_light = system_uses_light_theme();
    state_.dark = theme_is_dark(state_.config.theme, state_.system_light);
    state_.anim.set_reduce_motion(!system_animations_enabled());
    state_.page = state_.config.last_page;
    if (onboarding_should_show(state_.config)) {
        state_.onboarding.start();
    }
    taskbar_created_message_ = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW window_class{};
    window_class.cbSize = sizeof(window_class);
    window_class.style = CS_HREDRAW | CS_VREDRAW;
    window_class.lpfnWndProc = &AppWindow::window_proc;
    window_class.hInstance = instance;
    window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    window_class.hbrBackground = nullptr;
    window_class.lpszClassName = kAppWindowClass;
    window_class.hIcon = create_app_icon(32);
    // No class small icon: the window small icon is set explicitly through
    // WM_SETICON (small_icon_), which owns its HICON lifetime.
    window_class.hIconSm = nullptr;
    if (RegisterClassExW(&window_class) == 0) {
        error = "RegisterClassExW failed";
        return false;
    }
    icon_ = window_class.hIcon;

    const WindowPlacement& placement = state_.config.window;
    int x = placement.x;
    int y = placement.y;
    int width = placement.width;
    int height = placement.height;
    RECT work_area{0, 0, 1280, 800};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work_area, 0);
    const int work_width = work_area.right - work_area.left;
    const int work_height = work_area.bottom - work_area.top;
    width = std::clamp(width, 760, std::max(760, work_width));
    height = std::clamp(height, 560, std::max(560, work_height));
    const int work_left = static_cast<int>(work_area.left);
    const int work_top = static_cast<int>(work_area.top);
    const int work_right = static_cast<int>(work_area.right);
    const int work_bottom = static_cast<int>(work_area.bottom);
    x = std::clamp(x, work_left - 40, std::max(work_left, work_right - 200));
    y = std::clamp(y, work_top, std::max(work_top, work_bottom - 120));

    hwnd_ = CreateWindowExW(0, kAppWindowClass, L"RayNeo Spatial", WS_OVERLAPPEDWINDOW, x, y, width,
                            height, nullptr, nullptr, instance, this);
    if (hwnd_ == nullptr) {
        error = "CreateWindowExW failed";
        return false;
    }
    big_icon_ = create_app_icon(32);
    small_icon_ = create_app_icon(16);
    SendMessageW(hwnd_, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(big_icon_));
    SendMessageW(hwnd_, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(small_icon_));
    set_title_bar_theme(hwnd_, state_.dark);
    if (placement.maximized) {
        ShowWindow(hwnd_, SW_SHOWMAXIMIZED);
    } else {
        ShowWindow(hwnd_, SW_SHOWNORMAL);
    }
    UpdateWindow(hwnd_);
    return true;
}

void AppWindow::run() {
    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

void AppWindow::shutdown() {
    if (hwnd_ != nullptr) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

LRESULT CALLBACK AppWindow::window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    AppWindow* self = reinterpret_cast<AppWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        auto* create_struct = reinterpret_cast<CREATESTRUCTW*>(lparam);
        self = static_cast<AppWindow*>(create_struct->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        if (self != nullptr) {
            self->hwnd_ = hwnd;
        }
    }
    if (self == nullptr) {
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }
    return self->dispatch(message, wparam, lparam);
}

LRESULT AppWindow::dispatch(UINT message, WPARAM wparam, LPARAM lparam) {
    if (taskbar_created_message_ != 0 && message == taskbar_created_message_) {
        std::string tray_error;
        if (tray_.add(hwnd_, tray_message_, icon_, L"RayNeo Spatial", tray_error)) {
            add_event(L"notification-area icon re-added after an Explorer restart");
        }
        return 0;
    }
    switch (message) {
        case WM_CREATE:
            on_create();
            return 0;
        case WM_PAINT:
            on_paint();
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_SIZE:
            if (IsWindowVisible(hwnd_) != FALSE) {
                set_window_shown(wparam != SIZE_MINIMIZED);
            }
            on_size();
            return 0;
        case WM_SHOWWINDOW:
            // Sent before the window appears, so its first frame is current.
            set_window_shown(wparam != FALSE && IsIconic(hwnd_) == FALSE);
            break;
        case WM_DEVICECHANGE:
            if (wparam == DBT_DEVNODES_CHANGED) {
                // Sent to every top-level window, often several times and
                // before the new device's interfaces are up: look again on
                // the next few ticks.
                device_checks_left_ = 3;
            }
            return TRUE;
        case WM_DPICHANGED:
            on_dpi_changed(wparam, lparam);
            return 0;
        case WM_TIMER:
            on_timer(wparam);
            return 0;
        case WM_CLOSE:
            on_close();
            return 0;
        case WM_DISPLAYCHANGE:
            on_display_change();
            return 0;
        case WM_QUERYENDSESSION:
            return TRUE;
        case WM_ENDSESSION:
            on_end_session(wparam != 0);
            return 0;
        case WM_DESTROY:
            on_destroy();
            return 0;
        case WM_MOUSEMOVE:
            on_mouse_move(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
            return 0;
        case WM_MOUSELEAVE:
            on_mouse_leave();
            return 0;
        case WM_SETTINGCHANGE:
        case WM_THEMECHANGED:
            on_settings_change();
            break;
        case WM_LBUTTONDOWN:
            on_lbutton_down(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
            return 0;
        case WM_LBUTTONUP:
            on_lbutton_up(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
            return 0;
        case WM_CAPTURECHANGED:
            on_capture_changed();
            return 0;
        case WM_MOUSEWHEEL:
            on_mouse_wheel(GET_WHEEL_DELTA_WPARAM(wparam));
            return 0;
        case WM_KEYDOWN:
            on_key_down(wparam, (GetKeyState(VK_SHIFT) & 0x8000) != 0);
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(lparam) == HTCLIENT) {
                on_set_cursor();
                return TRUE;
            }
            break;
        case WM_GETMINMAXINFO: {
            auto* info = reinterpret_cast<MINMAXINFO*>(lparam);
            RECT work_area{0, 0, 1280, 800};
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &work_area, 0);
            const LONG min_width = static_cast<LONG>(scale_px(760, dpi_));
            const LONG min_height = static_cast<LONG>(scale_px(560, dpi_));
            info->ptMinTrackSize.x = std::min(min_width, work_area.right - work_area.left);
            info->ptMinTrackSize.y = std::min(min_height, work_area.bottom - work_area.top);
            return 0;
        }
        default:
            break;
    }
    if (message == tray_message_) {
        on_tray_message(lparam);
        return 0;
    }
    if (message == calibration_message_) {
        on_calibration_output();
        return 0;
    }
    return DefWindowProcW(hwnd_, message, wparam, lparam);
}

void AppWindow::on_create() {
    dpi_ = window_dpi(hwnd_);
    fonts_.create(dpi_);
    state_.hwnd = hwnd_;

    std::string tray_error;
    if (!tray_.add(hwnd_, tray_message_, icon_, L"RayNeo Spatial", tray_error)) {
        state_.set_banner(L"the notification-area icon could not be created; the window will "
                          L"still work",
                          Severity::Warning);
    }
    SetTimer(hwnd_, kTimerHealth, static_cast<UINT>(state_.config.health_poll_ms), nullptr);
    refresh_health(true);
    update_tooltip();
    add_event(L"controller ready; paths root: " + state_.paths.root.wstring());
    if (!state_.config.last_engine_error.empty()) {
        state_.set_banner(L"the previous engine run failed: " +
                              wide_from_utf8(state_.config.last_engine_error) +
                              L"  (open the engine log for the full output)",
                          Severity::Warning);
    }
}

void AppWindow::on_size() {
    invalidate();
}

void AppWindow::on_dpi_changed(WPARAM wparam, LPARAM lparam) {
    dpi_ = LOWORD(wparam);
    fonts_.create(dpi_);
    frame_.invalidate();  // a new font may reuse an old handle value
    const RECT* suggested = reinterpret_cast<const RECT*>(lparam);
    if (suggested != nullptr) {
        SetWindowPos(hwnd_, nullptr, suggested->left, suggested->top,
                     suggested->right - suggested->left, suggested->bottom - suggested->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
    invalidate();
}

void AppWindow::on_display_change() {
    // A monitor may have vanished (unplugged glasses): re-clamp into the
    // current work area and re-run the expensive checks immediately instead
    // of waiting for the 2 s cadence.
    RECT work_area{0, 0, 1280, 800};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work_area, 0);
    RECT window_rect{};
    if (GetWindowRect(hwnd_, &window_rect)) {
        const int width = window_rect.right - window_rect.left;
        const int height = window_rect.bottom - window_rect.top;
        int x = window_rect.left;
        int y = window_rect.top;
        x = std::clamp(x, static_cast<int>(work_area.left) - 40,
                       std::max(static_cast<int>(work_area.left),
                                static_cast<int>(work_area.right) - 200));
        y = std::clamp(y, static_cast<int>(work_area.top),
                       std::max(static_cast<int>(work_area.top),
                                static_cast<int>(work_area.bottom) - 120));
        if (x != window_rect.left || y != window_rect.top) {
            SetWindowPos(hwnd_, nullptr, x, y, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }
    refresh_health(true);
    update_tooltip();
    invalidate();
}

void AppWindow::on_settings_change() {
    const bool light = system_uses_light_theme();
    const bool reduce = !system_animations_enabled();
    if (light != state_.system_light || reduce != state_.anim.reduce_motion()) {
        state_.system_light = light;
        state_.anim.set_reduce_motion(reduce);
        apply_theme();
    }
}

void AppWindow::apply_theme() {
    const bool dark = theme_is_dark(state_.config.theme, state_.system_light);
    if (dark != state_.dark) {
        state_.dark = dark;
        set_title_bar_theme(hwnd_, dark);
        // Repaint the non-client area so the title bar follows immediately.
        SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
    invalidate();
}

void AppWindow::navigate(AppPage page) {
    if (page == AppPage::Count) {
        return;
    }
    if (page == state_.page && !state_.editor_fullscreen) {
        return;
    }
    // A captured drag (Ctrl+digit with the button held) ends here like a
    // button-up, normal save included: its control is about to disappear.
    const PointerDragEnd drag_end = pointer_on_page_change(state_, pending_click_id_);
    if (drag_end.ended) {
        ReleaseCapture();
        finish_drag(drag_end);
    }
    capture_fade_snapshot();
    state_.page = page;
    refresh_health(false);  // the new page may show files the old one did not
    state_.editor_fullscreen = false;
    state_.page_transition.begin(state_.now_s, kPageTransitionS);
    state_.scroll[kScrollPage].offset = 0;
    state_.scroll[kScrollPage].shown_s = -1.0;  // a new page starts at the top, no glide
    state_.hover_id = kUiNone;
    // Persisted with the rest of the preferences on close (no disk write per click).
    state_.config.last_page = page;
    invalidate();
    update_animation_timer();
}

void AppWindow::on_end_session(bool ending) {
    if (!ending) {
        return;
    }
    // System shutdown/logoff: ask the engine to quit. No bounded wait here;
    // blocking the session teardown would risk the watchdog. A still
    // starting (windowless) owned engine is terminated outright.
    // An in-app calibration first gets its graceful cancel (the tool turns
    // the IMU stream off), bounded well inside the end-session allowance.
    cal_guide_window_.close();
    stop_calibration_gracefully(calibration_, kEndSessionCalibrationWaitMs);
    if (state_.engine.busy()) {
        note_windows_ending(state_.paths.log_dir);
        state_.engine.abort_for_session_end();
    }
}

void AppWindow::on_timer(UINT_PTR timer_id) {
    state_.now_s = steady_now_s();
    if (timer_id == kTimerHealth) {
        poll_exact_refresh_helper();
        // Backstop: Windows does not announce every visibility change.
        set_window_shown(IsWindowVisible(hwnd_) != FALSE && IsIconic(hwnd_) == FALSE);
        refresh_health(false);
        update_power_mode();
        update_tooltip();
        // A cancelled calibration gets a grace period to turn the IMU stream
        // off itself; after that it is terminated.
        if (calibration_.active() && calibration_.cancel_requested_at() >= 0.0 &&
            state_.now_s - calibration_.cancel_requested_at() > 4.0) {
            calibration_.terminate();
        }
        // Backstop: closes the glasses guide if the run ended without output.
        update_cal_guide_window();
        invalidate();
    } else if (timer_id == kTimerStartup) {
        // Status file only, and never sooner than 0.5 s after the last read.
        if (state_.engine_status_read_s < 0.0 || state_.now_s - state_.engine_status_read_s >= 0.49) {
            refresh_engine_status(state_);
            invalidate();
        }
    } else if (timer_id == kTimerToast) {
        KillTimer(hwnd_, kTimerToast);
        toast_timer_s_ = 0.0;
        invalidate();
    } else if (timer_id == kTimerAnimation) {
        const double dt = last_animation_s_ > 0.0 ? state_.now_s - last_animation_s_ : 0.016;
        last_animation_s_ = state_.now_s;
        state_.anim.step(dt);
        invalidate();
    }
    update_animation_timer();
    update_startup_timer();
}

void AppWindow::update_startup_timer() {
    if (hwnd_ == nullptr) {
        return;
    }
    const bool wanted = engine_startup_fast_poll(state_) && IsWindowVisible(hwnd_) != FALSE &&
                        IsIconic(hwnd_) == FALSE;
    if (wanted == startup_timer_) {
        return;
    }
    startup_timer_ = wanted;
    if (wanted) {
        SetTimer(hwnd_, kTimerStartup, kStartupPollMs, nullptr);
    } else {
        KillTimer(hwnd_, kTimerStartup);
    }
}

void AppWindow::on_close() {
    if (state_.quitting) {
        return;
    }
    if (state_.config.close_to_tray && !state_.quit_requested && tray_.added()) {
        ShowWindow(hwnd_, SW_HIDE);
        if (!state_.tray_notified) {
            tray_.notify(L"RayNeo Spatial is still running",
                         L"Use the tray icon to show the window, start or stop the engine, "
                         L"recenter, or quit.");
            state_.tray_notified = true;
        }
        add_event(L"window hidden to the notification area");
        return;
    }
    state_.quit_requested = true;
    capture_placement();
    if (state_.config_valid) {
        std::wstring error;
        if (!save_config_to_disk(state_, error)) {
            // The window is going away: a banner would never be seen, so record
            // the failure in the event log instead of showing anything.
            add_event(L"preferences were not saved: " + error);
        }
    }
    stop_engine_for_quit(state_);
    DestroyWindow(hwnd_);
}

void AppWindow::on_destroy() {
    // Backstop for paths that destroy the window without going through
    // on_close: never orphan the engine. Best effort only; the bounded wait
    // lives in on_close.
    if (state_.engine.busy()) {
        state_.engine.request_stop();
    }
    KillTimer(hwnd_, kTimerHealth);
    KillTimer(hwnd_, kTimerAnimation);
    KillTimer(hwnd_, kTimerStartup);
    KillTimer(hwnd_, kTimerToast);
    startup_timer_ = false;
    animation_timer_ = false;
    cal_guide_window_.close();
    // Graceful first: the tool turns the IMU stream off on "q"/EOF within a
    // few hundred ms; terminate only if it does not exit.
    stop_calibration_gracefully(calibration_, 3000);
    tray_.remove();
    release_back_buffer();
    release_fade_buffer();
    state_.hwnd = nullptr;
    PostQuitMessage(0);
}

void AppWindow::capture_placement() {
    if (hwnd_ == nullptr) {
        return;
    }
    WINDOWPLACEMENT placement{};
    placement.length = sizeof(placement);
    if (GetWindowPlacement(hwnd_, &placement)) {
        const bool maximized = placement.showCmd == SW_SHOWMAXIMIZED;
        RECT rect = placement.rcNormalPosition;
        state_.config.window.maximized = maximized;
        state_.config.window.x = rect.left;
        state_.config.window.y = rect.top;
        state_.config.window.width = rect.right - rect.left;
        state_.config.window.height = rect.bottom - rect.top;
    }
}

void AppWindow::set_window_shown(bool shown) {
    if (shown == window_shown_) {
        return;
    }
    window_shown_ = shown;
    update_power_mode();
    if (!shown) {
        // About 20 MB at 2880x1760, rebuilt by the first paint.
        release_back_buffer();
        release_fade_buffer();
        frame_ = RetainedFrame{};
        return;
    }
    // Nothing was collected while hidden: catch up before the first paint.
    state_.now_s = steady_now_s();
    refresh_health(true);
    update_tooltip();
    invalidate();
    update_animation_timer();
    update_startup_timer();
}

void AppWindow::update_power_mode() {
    const EngineProcessState engine = state_.engine.snapshot().state;
    // Full speed for whatever the wearer waits for or sees on the glasses:
    // engine start and stop, a calibration and its guide, quitting.
    const bool eco = !window_shown_ && !state_.quit_requested && !calibration_.active() &&
                     engine != EngineProcessState::Starting && engine != EngineProcessState::Stopping;
    if (eco != eco_) {
        eco_ = eco;
        set_process_eco(eco);
    }
}

void AppWindow::invalidate() {
    if (hwnd_ != nullptr && window_shown_) {
        // Asks for a WM_PAINT without marking any pixel: on_paint finds out
        // what changed, and an unchanged window is neither drawn nor copied.
        RedrawWindow(hwnd_, nullptr, nullptr, RDW_INTERNALPAINT);
    }
}

void AppWindow::ensure_back_buffer(int width, int height) {
    if (back_dc_ != nullptr && back_width_ == width && back_height_ == height) {
        return;
    }
    release_back_buffer();
    if (width <= 0 || height <= 0) {
        return;
    }
    HDC screen = GetDC(hwnd_);
    back_dc_ = CreateCompatibleDC(screen);
    back_bitmap_ = ui::create_paint_bitmap(screen, width, height);
    ReleaseDC(hwnd_, screen);
    if (back_dc_ == nullptr || back_bitmap_ == nullptr) {
        release_back_buffer();
        return;
    }
    back_previous_ = SelectObject(back_dc_, back_bitmap_);
    back_width_ = width;
    back_height_ = height;
    frame_.invalidate();
}

void AppWindow::release_back_buffer() {
    if (back_dc_ != nullptr) {
        if (back_previous_ != nullptr) {
            SelectObject(back_dc_, back_previous_);
            back_previous_ = nullptr;
        }
        DeleteDC(back_dc_);
        back_dc_ = nullptr;
    }
    if (back_bitmap_ != nullptr) {
        DeleteObject(back_bitmap_);
        back_bitmap_ = nullptr;
    }
    back_width_ = 0;
    back_height_ = 0;
}

void AppWindow::on_paint() {
    RECT client{};
    GetClientRect(hwnd_, &client);
    const int width = client.right - client.left;
    const int height = client.bottom - client.top;
    ensure_back_buffer(width, height);
    if (back_dc_ != nullptr) {
        state_.now_s = steady_now_s();
        PaintContext context;
        context.state = &state_;
        context.fonts = &fonts_;
        context.dpi = dpi_;
        context.client = client;
        const Theme& theme = current_theme(state_);
        Canvas canvas(back_dc_, client, theme, dpi_, &frame_.begin(client));
        paint_window(canvas, context, hotspots_);
        for (const RECT& changed : frame_.present(back_dc_, theme, dpi_)) {
            InvalidateRect(hwnd_, &changed, FALSE);
        }
        // Page transition: the previous frame fades out over the new page.
        const float progress = state_.page_transition.progress(state_.now_s);
        if (fade_dc_ != nullptr) {
            if (progress < 1.0f && !state_.anim.reduce_motion()) {
                BLENDFUNCTION blend{};
                blend.BlendOp = AC_SRC_OVER;
                blend.SourceConstantAlpha =
                    static_cast<BYTE>(std::lround((1.0f - anim::ease_out_cubic(progress)) * 255.0f));
                const int fade_w = std::min(width, back_width_) - fade_left_;
                if (fade_w > 0) {
                    GdiAlphaBlend(back_dc_, fade_left_, 0, fade_w, height, fade_dc_, fade_left_, 0, fade_w,
                                  height, blend);
                    // The bitmap is no longer the plain page: draw it all
                    // again next time.
                    frame_.invalidate();
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
            } else {
                release_fade_buffer();
            }
        }
    }
    // The update region is now what changed plus what Windows uncovered.
    PAINTSTRUCT paint{};
    HDC dc = BeginPaint(hwnd_, &paint);
    const RECT& update = paint.rcPaint;
    if (back_dc_ != nullptr && update.right > update.left && update.bottom > update.top) {
        BitBlt(dc, update.left, update.top, update.right - update.left, update.bottom - update.top, back_dc_,
               update.left, update.top, SRCCOPY);
    }
    EndPaint(hwnd_, &paint);
    if (state_.repaint_requested) {
        invalidate();
    }
    update_animation_timer();
}

void AppWindow::capture_fade_snapshot() {
    release_fade_buffer();
    if (back_dc_ == nullptr || back_width_ <= 0 || back_height_ <= 0 || state_.anim.reduce_motion()) {
        return;
    }
    HDC screen = GetDC(hwnd_);
    fade_dc_ = CreateCompatibleDC(screen);
    fade_bitmap_ = ui::create_paint_bitmap(screen, back_width_, back_height_);
    ReleaseDC(hwnd_, screen);
    if (fade_dc_ == nullptr || fade_bitmap_ == nullptr) {
        release_fade_buffer();
        return;
    }
    fade_previous_ = SelectObject(fade_dc_, fade_bitmap_);
    BitBlt(fade_dc_, 0, 0, back_width_, back_height_, back_dc_, 0, 0, SRCCOPY);
    // Only the content area cross-fades; the sidebar animates on its own.
    fade_left_ = sidebar_width(back_width_, dpi_);
}

void AppWindow::release_fade_buffer() {
    if (fade_dc_ != nullptr) {
        if (fade_previous_ != nullptr) {
            SelectObject(fade_dc_, fade_previous_);
            fade_previous_ = nullptr;
        }
        DeleteDC(fade_dc_);
        fade_dc_ = nullptr;
    }
    if (fade_bitmap_ != nullptr) {
        DeleteObject(fade_bitmap_);
        fade_bitmap_ = nullptr;
    }
}

int AppWindow::hit_test(int x, int y) const {
    for (const Hotspot& spot : hotspots_) {
        if (x >= spot.rect.left && x < spot.rect.right && y >= spot.rect.top &&
            y < spot.rect.bottom) {
            return spot.id;
        }
    }
    return kUiNone;
}

const Hotspot* AppWindow::hotspot_at(int x, int y) const {
    for (const Hotspot& spot : hotspots_) {
        if (x >= spot.rect.left && x < spot.rect.right && y >= spot.rect.top &&
            y < spot.rect.bottom) {
            return &spot;
        }
    }
    return nullptr;
}

const Hotspot* AppWindow::hotspot(int id, int arg) const {
    for (const Hotspot& spot : hotspots_) {
        if (spot.id == id && (arg < 0 || spot.arg == arg)) {
            return &spot;
        }
    }
    return nullptr;
}

int AppWindow::panel_at(int x, int y) const {
    for (int panel = 0; panel < kScrollPanelCount; ++panel) {
        if (state_.onboarding.active != (panel == kScrollWizard)) {
            continue;  // the setup guide is modal for scrolling too
        }
        const RECT& panel_rect = state_.scroll[panel].panel;
        if (panel_rect.right > panel_rect.left && panel_rect.bottom > panel_rect.top &&
            x >= panel_rect.left && x < panel_rect.right && y >= panel_rect.top &&
            y < panel_rect.bottom) {
            return panel;
        }
    }
    return -1;
}

void AppWindow::set_panel_offset(int panel, int offset) {
    if (panel < 0 || panel >= kScrollPanelCount) {
        return;
    }
    ScrollPortal& portal = state_.scroll[panel];
    const int clamped = std::clamp(offset, 0, portal.max_offset);
    if (clamped == portal.offset) {
        return;
    }
    portal.offset = clamped;
    state_.hover_id = kUiNone;
    pending_click_id_ = kUiNone;
    invalidate();
}

void AppWindow::ensure_focus_visible() {
    const Hotspot* spot = hotspot(state_.focus_id, -1);
    if (spot == nullptr || spot->panel < 0 || spot->panel >= kScrollPanelCount) {
        return;
    }
    const ScrollPortal& portal = state_.scroll[spot->panel];
    if (!portal.visible) {
        return;
    }
    if (spot->full.top < portal.view.top) {
        set_panel_offset(spot->panel, portal.offset - (portal.view.top - spot->full.top));
    } else if (spot->full.bottom > portal.view.bottom) {
        set_panel_offset(spot->panel, portal.offset + (spot->full.bottom - portal.view.bottom));
    }
}

void AppWindow::on_mouse_move(int x, int y) {
    state_.now_s = steady_now_s();
    if (state_.drag_active && state_.drag_comfort >= 0) {
        const Hotspot* spot = hotspot(state_.drag_comfort, -1);
        int minimum = 0;
        if (spot != nullptr && spot->full.right > spot->full.left &&
            comfort_slider_target(state_.config.comfort, state_.drag_comfort, minimum) != nullptr) {
            const float fraction = std::clamp(static_cast<float>(x - spot->full.left) /
                                                  static_cast<float>(spot->full.right - spot->full.left),
                                              0.0f, 1.0f);
            const int value = static_cast<int>(
                std::lround(static_cast<float>(minimum) + fraction * static_cast<float>(100 - minimum)));
            set_comfort_value(state_, state_.drag_comfort, value, false);
        }
        invalidate();
        return;
    }
    if (state_.drag_active) {
        if (state_.drag_splitter >= 0 && state_.drag_splitter < kUiSplitCount) {
            SplitterTrack& track = state_.split_track[state_.drag_splitter];
            if (track.valid) {
                const int pos = track.column == 2 ? x : y;
                const int at = std::clamp(pos, track.min_px, track.max_px);
                if (track.column == 2) {
                    const int share = track.from_right ? track.span_start_px - at
                                                       : at - track.span_start_px;
                    state_.config.splits.column = std::clamp(
                        static_cast<float>(share) / static_cast<float>(track.span_px), 0.0f, 1.0f);
                } else {
                    const int delta = at - track.origin_px;
                    const int h0 = track.first_px + delta;
                    const int h1 = track.second_px - delta;
                    const int h2 = track.span_px - track.first_px - track.second_px;
                    float* fracs = track.column == 0 ? state_.config.splits.left
                                                     : state_.config.splits.right;
                    fracs[track.index] = static_cast<float>(h0) / track.span_px;
                    fracs[track.index + 1] = static_cast<float>(h1) / track.span_px;
                    fracs[track.index == 0 ? 2 : 0] = static_cast<float>(h2) / track.span_px;
                }
                invalidate();
            }
            return;
        }
        if (state_.drag_scroll_panel >= 0 &&
            state_.drag_scroll_panel < kScrollPanelCount) {
            const ScrollPortal& portal = state_.scroll[state_.drag_scroll_panel];
            const int track_h = portal.scrollbar.bottom - portal.scrollbar.top;
            const int thumb_h = portal.thumb.bottom - portal.thumb.top;
            const int travel = std::max(1, track_h - thumb_h);
            const LONG raw_position =
                static_cast<LONG>(y - state_.drag_scroll_grab) - portal.scrollbar.top;
            const int position =
                static_cast<int>(std::clamp(raw_position, 0L, static_cast<LONG>(travel)));
            set_panel_offset(state_.drag_scroll_panel,
                             portal.max_offset > 0 ? position * portal.max_offset / travel : 0);
            // The thumb follows the pointer exactly: no easing while dragging.
            state_.scroll[state_.drag_scroll_panel].shown_s = -1.0;
            return;
        }
        if (state_.drag_field >= 0) {
            const Hotspot* spot = hotspot(kUiFieldBase + state_.drag_field, -1);
            if (spot != nullptr && spot->full.right > spot->full.left) {
                const auto field = static_cast<LayoutField>(state_.drag_field);
                const float fraction = static_cast<float>(x - spot->full.left) /
                                       static_cast<float>(spot->full.right - spot->full.left);
                const float value = layout_slider_value(field, fraction);
                if (!state_.layout.screens.empty() &&
                    state_.selected_screen < state_.layout.screens.size()) {
                    std::string error;
                    set_layout_field(state_.layout, state_.layout.screens[state_.selected_screen],
                                     field, value, error);
                    state_.layout_dirty = true;
                }
            }
        } else if (state_.orbiting) {
            state_.orbit_yaw_deg += static_cast<float>(x - state_.orbit_origin.x) * 0.4f;
            state_.orbit_pitch_deg =
                std::clamp(state_.orbit_pitch_deg +
                                static_cast<float>(y - state_.orbit_origin.y) * 0.4f,
                            -80.0f, 80.0f);
            while (state_.orbit_yaw_deg > 180.0f) {
                state_.orbit_yaw_deg -= 360.0f;
            }
            while (state_.orbit_yaw_deg < -180.0f) {
                state_.orbit_yaw_deg += 360.0f;
            }
            state_.orbit_origin = POINT{x, y};
            invalidate();
        } else if (state_.drag_screen >= 0) {
            const Hotspot* editor_spot = hotspot(kUiEditorCanvas, -1);
            if (editor_spot == nullptr) {
                return;
            }
            if (static_cast<size_t>(state_.drag_screen) < state_.layout.screens.size()) {
                ScreenLayout& screen = state_.layout.screens[static_cast<size_t>(state_.drag_screen)];
                std::string error;
                float yaw = screen.yaw_deg;
                float pitch = screen.pitch_deg;
                if (state_.editor_3d) {
                    ScreenLayout start_screen = screen;
                    start_screen.yaw_deg = state_.drag_start_yaw;
                    start_screen.pitch_deg = state_.drag_start_pitch;
                    start_screen.distance_m = state_.drag_start_distance;
                    OrbitView orbit;
                    orbit.yaw_deg = state_.orbit_yaw_deg;
                    orbit.pitch_deg = state_.orbit_pitch_deg;
                    orbit.distance_m = state_.orbit_distance_m;
                    const OrbitDragAngles angles = orbit_drag_angles(
                        start_screen, orbit, orbit_camera(orbit), editor_spot->rect,
                        x - state_.drag_origin.x, y - state_.drag_origin.y);
                    yaw = angles.yaw_deg;
                    pitch = angles.pitch_deg;
                    set_layout_field(state_.layout, screen, LayoutField::Distance,
                                     angles.distance_m, error);
                } else {
                    const EditorGeometry geometry = editor_geometry(state_.layout, editor_spot->rect, dpi_);
                    yaw = editor_yaw_from_point(geometry, POINT{x, y});
                    pitch = state_.drag_start_pitch +
                            static_cast<float>(state_.drag_origin.y - y) * 0.25f;
                }
                set_layout_field(state_.layout, screen, LayoutField::Yaw, yaw, error);
                set_layout_field(state_.layout, screen, LayoutField::Pitch, pitch, error);
                state_.layout_dirty = true;
            }
        }
        invalidate();
        return;
    }
    if (!tracking_mouse_) {
        TRACKMOUSEEVENT track{};
        track.cbSize = sizeof(track);
        track.dwFlags = TME_LEAVE;
        track.hwndTrack = hwnd_;
        tracking_mouse_ = TrackMouseEvent(&track) != FALSE;
    }
    int hover = hit_test(x, y);
    const Hotspot* spot = hotspot_at(x, y);
    if (spot != nullptr && !spot->enabled) {
        hover = kUiNone;
    }
    if (hover != state_.hover_id) {
        state_.hover_id = hover;
        invalidate();
    }
    on_set_cursor();
}

void AppWindow::on_mouse_leave() {
    tracking_mouse_ = false;
    if (pointer_on_mouse_leave(state_)) {
        invalidate();
    }
}

void AppWindow::on_lbutton_down(int x, int y) {
    SetFocus(hwnd_);
    state_.now_s = steady_now_s();
    if (state_.focus_visible) {
        state_.focus_visible = false;
        invalidate();
    }
    const Hotspot* spot = hotspot_at(x, y);
    if (spot == nullptr || !spot->enabled) {
        pending_click_id_ = kUiNone;
        return;
    }
    state_.press_id = spot->id;
    invalidate();
    if (spot->id >= static_cast<int>(kUiScrollBase) &&
        spot->id < static_cast<int>(kUiScrollBase) + static_cast<int>(kScrollPanelCount)) {
        pending_click_id_ = kUiNone;
        const int panel = spot->arg;
        if (panel >= 0 && panel < kScrollPanelCount) {
            const ScrollPortal& portal = state_.scroll[panel];
            if (y >= portal.thumb.top && y < portal.thumb.bottom) {
                state_.drag_scroll_panel = panel;
                state_.drag_scroll_grab = y - portal.thumb.top;
                state_.drag_active = true;
                SetCapture(hwnd_);
            } else {
                const int view_h = portal.view.bottom - portal.view.top;
                const int direction = y < portal.thumb.top ? -1 : 1;
                set_panel_offset(panel, portal.offset + direction * view_h * 9 / 10);
            }
        }
        invalidate();
        return;
    }
    if (spot->id >= kUiSplitBase && spot->id < kUiSplitBase + kUiSplitCount) {
        const int index = spot->id - kUiSplitBase;
        if (state_.split_track[index].valid) {
            state_.drag_splitter = index;
            state_.drag_active = true;
            pending_click_id_ = kUiNone;
            SetCapture(hwnd_);
            on_mouse_move(x, y);
        }
        invalidate();
        return;
    }
    if (ui_is_comfort_slider(spot->id)) {
        pending_click_id_ = kUiNone;
        set_focus(spot->id);
        state_.drag_comfort = spot->id;
        state_.drag_active = true;
        SetCapture(hwnd_);
        on_mouse_move(x, y);
        return;
    }
    pending_click_id_ = spot->id;
    pending_click_arg_ = spot->arg;
    set_focus(spot->id);
    if (spot->id == kUiEditorCanvas) {
        int screen = -1;
        if (state_.editor_3d) {
            OrbitView orbit;
            orbit.yaw_deg = state_.orbit_yaw_deg;
            orbit.pitch_deg = state_.orbit_pitch_deg;
            orbit.distance_m = state_.orbit_distance_m;
            screen = orbit_hit_test(state_.layout, orbit, orbit_camera(orbit), spot->rect, x, y,
                                    scale_px(14, dpi_));
        } else {
            const EditorGeometry geometry = editor_geometry(state_.layout, spot->rect, dpi_);
            screen = editor_screen_hit_test(state_.layout, geometry, POINT{x, y},
                                            scale_px(14, dpi_));
        }
        if (screen >= 0) {
            state_.selected_screen = static_cast<size_t>(screen);
            state_.drag_screen = screen;
            state_.drag_origin = POINT{x, y};
            state_.drag_start_pitch = state_.layout.screens[static_cast<size_t>(screen)].pitch_deg;
            state_.drag_start_yaw = state_.layout.screens[static_cast<size_t>(screen)].yaw_deg;
            state_.drag_start_distance =
                state_.layout.screens[static_cast<size_t>(screen)].distance_m;
            state_.drag_active = true;
            SetCapture(hwnd_);
        } else if (state_.editor_3d) {
            state_.orbiting = true;
            state_.orbit_origin = POINT{x, y};
            state_.drag_active = true;
            SetCapture(hwnd_);
        }
        invalidate();
        return;
    }
    if (spot->id >= kUiFieldBase && spot->id < kUiFieldBase + static_cast<int>(LayoutField::Count)) {
        state_.drag_field = spot->arg;
        state_.drag_active = true;
        SetCapture(hwnd_);
        on_mouse_move(x, y);
        return;
    }
    invalidate();
}

void AppWindow::on_lbutton_up(int x, int y) {
    if (state_.press_id != kUiNone) {
        state_.press_id = kUiNone;
        invalidate();
    }
    const PointerDragEnd drag_end = pointer_end_drag(state_, pending_click_id_);
    if (drag_end.ended) {
        ReleaseCapture();
        finish_drag(drag_end);
        return;
    }
    if (pending_click_id_ != kUiNone) {
        const Hotspot* spot = hotspot_at(x, y);
        const int id = pending_click_id_;
        const int arg = pending_click_arg_;
        pending_click_id_ = kUiNone;
        if (spot != nullptr && spot->id == id && spot->enabled) {
            execute(id, arg);
        }
    }
}

void AppWindow::finish_drag(const PointerDragEnd& drag_end) {
    if (drag_end.save_splitter && state_.config_valid) {
        std::wstring ignored;
        save_config_to_disk(state_, ignored);
    }
    if (drag_end.save_comfort) {
        save_comfort(state_);
    }
    invalidate();
}

void AppWindow::on_capture_changed() {
    // Capture went elsewhere mid-drag (Alt+Tab, another window): the
    // button-up will not arrive here, so end the drag now, without a click.
    const bool was_pressed = state_.press_id != kUiNone;
    const PointerDragEnd drag_end = pointer_on_capture_lost(state_, pending_click_id_);
    if (drag_end.ended) {
        finish_drag(drag_end);
    } else if (was_pressed) {
        invalidate();
    }
}

void AppWindow::on_mouse_wheel(int delta) {
    state_.now_s = steady_now_s();
    if (state_.drag_active) {
        return;
    }
    POINT cursor{};
    GetCursorPos(&cursor);
    ScreenToClient(hwnd_, &cursor);
    const Hotspot* canvas_spot = hotspot_at(cursor.x, cursor.y);
    if (canvas_spot != nullptr && canvas_spot->id == kUiEditorCanvas && state_.editor_3d) {
        const float factor = delta > 0 ? 0.9f : 1.1f;
        state_.orbit_distance_m = std::clamp(state_.orbit_distance_m * factor, 2.5f, 20.0f);
        invalidate();
        return;
    }
    const int panel = panel_at(cursor.x, cursor.y);
    if (panel >= 0 && state_.scroll[panel].visible) {
        const ScrollPortal& portal = state_.scroll[panel];
        const int view_h =
            static_cast<int>(std::max(1L, portal.view.bottom - portal.view.top));
        const int step = std::max(30, view_h / 6);
        const int notches = delta / WHEEL_DELTA;
        const int amount = notches != 0 ? -notches * step : (delta > 0 ? -step : step);
        set_panel_offset(panel, portal.offset + amount);
        return;
    }
    const Hotspot* spot = hotspot_at(cursor.x, cursor.y);
    if (spot == nullptr || spot->id < kUiFieldBase ||
        spot->id >= kUiFieldBase + static_cast<int>(LayoutField::Count)) {
        return;
    }
    const auto field = static_cast<LayoutField>(spot->arg);
    float minimum = 0.0f;
    float maximum = 0.0f;
    float step = 0.0f;
    layout_field_range(field, minimum, maximum, step);
    if (state_.layout.screens.empty() || state_.selected_screen >= state_.layout.screens.size()) {
        return;
    }
    const float current = layout_field_value(state_.layout, state_.layout.screens[state_.selected_screen],
                                            field);
    const float direction = delta > 0 ? 1.0f : -1.0f;
    std::string error;
    if (set_layout_field(state_.layout, state_.layout.screens[state_.selected_screen], field,
                         current + direction * step, error)) {
        state_.layout_dirty = true;
    }
    invalidate();
}

void AppWindow::on_key_down(WPARAM key, bool shift) {
    state_.now_s = steady_now_s();
    const bool control = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    switch (key) {
        case VK_TAB:
            state_.focus_visible = true;
            cycle_focus(shift);
            return;
        case VK_LEFT:
        case VK_RIGHT:
        case VK_UP:
        case VK_DOWN:
        case VK_PRIOR:
        case VK_NEXT:
        case VK_HOME:
        case VK_END:
            if (!state_.focus_visible) {
                state_.focus_visible = true;
                invalidate();
            }
            adjust_focused(key);
            return;
        case VK_SPACE:
        case VK_RETURN:
            state_.focus_visible = true;
            activate_focused();
            return;
        case VK_ESCAPE:
            if (state_.onboarding.active) {
                return;  // the guide closes only through its own buttons
            }
            if (state_.editor_fullscreen) {
                state_.editor_fullscreen = false;
                invalidate();
                return;
            }
            on_close();
            return;
        case 'S':
            if (control && !state_.onboarding.active) {
                execute(kUiSaveLayout, 0);
            }
            return;
        default:
            break;
    }
    if (control && key >= '1' && key < '1' + kAppPageCount && !state_.onboarding.active) {
        navigate(static_cast<AppPage>(key - '1'));
    }
}

void AppWindow::on_set_cursor() {
    POINT cursor{};
    GetCursorPos(&cursor);
    ScreenToClient(hwnd_, &cursor);
    const Hotspot* spot = hotspot_at(cursor.x, cursor.y);
    if (spot == nullptr || !spot->enabled) {
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        return;
    }
    if (spot->id >= kUiFieldBase && spot->id < kUiFieldBase + static_cast<int>(LayoutField::Count)) {
        SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
        return;
    }
    if (spot->id == kUiEditorCanvas) {
        SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
        return;
    }
    if (spot->id >= kUiSplitBase && spot->id < kUiSplitBase + kUiSplitCount) {
        SetCursor(LoadCursorW(nullptr, spot->id == kUiSplitBase + 4 ? IDC_SIZEWE : IDC_SIZENS));
        return;
    }
    if (spot->id >= static_cast<int>(kUiScrollBase) &&
        spot->id < static_cast<int>(kUiScrollBase) + static_cast<int>(kScrollPanelCount)) {
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        return;
    }
    SetCursor(LoadCursorW(nullptr, IDC_HAND));
}

void AppWindow::set_focus(int id) {
    if (state_.focus_id != id) {
        state_.focus_id = id;
        invalidate();
    }
}

void AppWindow::cycle_focus(bool backwards) {
    std::vector<int> ids;
    for (const Hotspot& spot : hotspots_) {
        const bool scrollbar = spot.id >= static_cast<int>(kUiScrollBase) &&
                                 spot.id < static_cast<int>(kUiScrollBase) +
                                             static_cast<int>(kScrollPanelCount);
        if (spot.enabled && !scrollbar) {
            ids.push_back(spot.id);
        }
    }
    if (ids.empty()) {
        return;
    }
    auto current = std::find(ids.begin(), ids.end(), state_.focus_id);
    size_t index = 0;
    if (current != ids.end()) {
        const size_t position = static_cast<size_t>(std::distance(ids.begin(), current));
        index = backwards ? (position + ids.size() - 1) % ids.size() : (position + 1) % ids.size();
    }
    state_.focus_id = ids[index];
    ensure_focus_visible();
    invalidate();
}

void AppWindow::adjust_focused(WPARAM key) {
    const Hotspot* live = hotspot(state_.focus_id, -1);
    if (live == nullptr || !live->enabled) {
        return;
    }
    const int focus = state_.focus_id;
    if (focus >= kUiNavBase && focus < kUiNavBase + kAppPageCount && (key == VK_UP || key == VK_DOWN)) {
        const int index = focus - kUiNavBase + (key == VK_DOWN ? 1 : -1);
        if (index >= 0 && index < kAppPageCount) {
            navigate(static_cast<AppPage>(index));
            set_focus(kUiNavBase + index);
        }
        return;
    }
    // Segmented controls: left/right moves the selection like a radio group.
    struct Group {
        int base;
        int count;
    };
    const Group groups[] = {{kUiStabiliseBase, kComfortStabiliseLevels},
                            {kUiDimModeBase, kDimModeCount},
                            {kUiZoomBase, static_cast<int>(kZoomPctChoices.size())},
                            {kUiThemeBase, kThemeModeCount},
                            {kUiPredictBase, kPredictMsChoiceCount},
                            {kUiDisplayScaleBase, kDisplayScaleChoiceCount},
                            {kUiRefreshHzBase, kRefreshHzChoiceCount},
                            {kUiEditor2D, 2}};
    for (const Group& group : groups) {
        if (focus >= group.base && focus < group.base + group.count && (key == VK_LEFT || key == VK_RIGHT)) {
            const int index = focus - group.base + (key == VK_RIGHT ? 1 : -1);
            if (index >= 0 && index < group.count) {
                set_focus(group.base + index);
                execute(group.base + index, index);
            }
            return;
        }
    }
    if (ui_is_comfort_slider(state_.focus_id)) {
        int minimum = 0;
        const int* current = comfort_slider_target(state_.config.comfort, state_.focus_id, minimum);
        if (current != nullptr) {
            int value = *current;
            if (key == VK_LEFT || key == VK_DOWN) {
                value -= 5;
            } else if (key == VK_RIGHT || key == VK_UP) {
                value += 5;
            } else if (key == VK_PRIOR) {
                value += 20;
            } else if (key == VK_NEXT) {
                value -= 20;
            } else if (key == VK_HOME) {
                value = minimum;
            } else if (key == VK_END) {
                value = 100;
            }
            set_comfort_value(state_, state_.focus_id, value, true);
            invalidate();
        }
        return;
    }
    if (state_.focus_id >= kUiFieldBase &&
        state_.focus_id < kUiFieldBase + static_cast<int>(LayoutField::Count)) {
        const auto field = static_cast<LayoutField>(state_.focus_id - kUiFieldBase);
        float minimum = 0.0f;
        float maximum = 0.0f;
        float step = 0.0f;
        layout_field_range(field, minimum, maximum, step);
        if (state_.layout.screens.empty() ||
            state_.selected_screen >= state_.layout.screens.size()) {
            return;
        }
        ScreenLayout& screen = state_.layout.screens[state_.selected_screen];
        const float current = layout_field_value(state_.layout, screen, field);
        float delta = step;
        if (key == VK_UP) {
            delta = step * 5.0f;
        } else if (key == VK_PRIOR) {
            delta = step * 10.0f;
        } else if (key == VK_NEXT) {
            delta = -step * 10.0f;
        } else if (key == VK_DOWN) {
            delta = -step * 5.0f;
        } else if (key == VK_LEFT) {
            delta = -step;
        } else if (key == VK_RIGHT) {
            delta = step;
        }
        float value = current + delta;
        if (key == VK_HOME) {
            value = minimum;
        } else if (key == VK_END) {
            value = maximum;
        }
        std::string error;
        if (set_layout_field(state_.layout, screen, field, value, error)) {
            state_.layout_dirty = true;
            invalidate();
        }
        return;
    }
    if (state_.focus_id == kUiEditorCanvas && !state_.layout.screens.empty() &&
        state_.selected_screen < state_.layout.screens.size()) {
        ScreenLayout& screen = state_.layout.screens[state_.selected_screen];
        const bool horizontal = key == VK_LEFT || key == VK_RIGHT || key == VK_HOME || key == VK_END;
        const LayoutField field = horizontal ? LayoutField::Yaw : LayoutField::Pitch;
        float minimum = 0.0f;
        float maximum = 0.0f;
        float step = 0.0f;
        layout_field_range(field, minimum, maximum, step);
        const float current = layout_field_value(state_.layout, screen, field);
        float value = current;
        if (key == VK_LEFT) {
            value = current - step;
        } else if (key == VK_RIGHT) {
            value = current + step;
        } else if (key == VK_UP) {
            value = current + step;
        } else if (key == VK_DOWN) {
            value = current - step;
        } else if (key == VK_HOME) {
            value = minimum;
        } else if (key == VK_END) {
            value = maximum;
        }
        std::string error;
        if (set_layout_field(state_.layout, screen, field, value, error)) {
            state_.layout_dirty = true;
            invalidate();
        }
    }
    if (state_.focus_id == kUiEditorCanvas ||
        (state_.focus_id >= kUiFieldBase &&
         state_.focus_id < kUiFieldBase + static_cast<int>(LayoutField::Count))) {
        return;
    }
    scroll_focused_panel(key);
}

void AppWindow::scroll_focused_panel(WPARAM key) {
    const Hotspot* spot = hotspot(state_.focus_id, -1);
    if (spot == nullptr || spot->panel < 0 || spot->panel >= kScrollPanelCount) {
        return;
    }
    const ScrollPortal& portal = state_.scroll[spot->panel];
    if (!portal.visible) {
        return;
    }
    const int view_h =
        static_cast<int>(std::max(1L, portal.view.bottom - portal.view.top));
    if (key == VK_PRIOR) {
        set_panel_offset(spot->panel, portal.offset - view_h * 9 / 10);
    } else if (key == VK_NEXT) {
        set_panel_offset(spot->panel, portal.offset + view_h * 9 / 10);
    } else if (key == VK_HOME) {
        set_panel_offset(spot->panel, 0);
    } else if (key == VK_END) {
        set_panel_offset(spot->panel, portal.max_offset);
    } else if (key == VK_UP) {
        set_panel_offset(spot->panel, portal.offset - 30);
    } else if (key == VK_DOWN) {
        set_panel_offset(spot->panel, portal.offset + 30);
    }
}

void AppWindow::activate_focused() {
    if (state_.focus_id == kUiNone) {
        cycle_focus(false);
        return;
    }
    const Hotspot* spot = hotspot(state_.focus_id, -1);
    if (spot == nullptr || !spot->enabled) {
        cycle_focus(false);
        return;
    }
    if (state_.focus_id >= kUiFieldBase && state_.focus_id < kUiFieldBase + static_cast<int>(LayoutField::Count)) {
        return;
    }
    if (ui_is_comfort_slider(state_.focus_id) || state_.focus_id == kUiEditorCanvas ||
        (state_.focus_id >= kUiHelpBase && state_.focus_id < kUiHelpBase + 7 * 64) ||
        (state_.focus_id >= kUiSplitBase && state_.focus_id < kUiSplitBase + kUiSplitCount)) {
        return;
    }
    execute(state_.focus_id, spot->arg);
}

void AppWindow::execute(int id, int arg) {
    (void)arg;
    if (state_.quitting) {
        return;
    }
    state_.now_s = steady_now_s();
    std::wstring error;
    std::string engine_error;
    std::string layout_error;
    std::string tool_error;
    if (id >= kUiNavBase && id < kUiNavBase + kAppPageCount) {
        navigate(static_cast<AppPage>(id - kUiNavBase));
        return;
    }
    if (id >= kUiGoBase && id < kUiGoBase + kAppPageCount) {
        navigate(static_cast<AppPage>(id - kUiGoBase));
        return;
    }
    if (id >= kUiThemeBase && id < kUiThemeBase + kThemeModeCount) {
        state_.config.theme = static_cast<ThemeMode>(id - kUiThemeBase);
        save_comfort(state_);
        apply_theme();
        return;
    }
    if (ui_is_wizard(id)) {
        if (!state_.onboarding.active) {
            return;
        }
        if (id == kUiWizardNext) {
            if (state_.onboarding.on_last_step()) {
                finish_onboarding(false);
                return;
            }
            state_.onboarding.next();
        } else if (id == kUiWizardBack) {
            state_.onboarding.back();
        } else if (id == kUiWizardSkipStep) {
            state_.onboarding.skip_step();
        } else if (id == kUiWizardSkipAll) {
            finish_onboarding(true);
            return;
        } else if (id == kUiWizardRecheck) {
            refresh_health(true);
            state_.show_toast(L"Checked again");
        } else if (id == kUiWizardPresetKeep) {
            state_.onboarding.preset_choice = -1;
        } else if (id >= kUiWizardPresetBase) {
            state_.onboarding.preset_choice = id - kUiWizardPresetBase;
        }
        // A finished calibration result belongs to its step only.
        if (!state_.cal_run.running() && id != kUiWizardRecheck && id != kUiWizardPresetKeep &&
            id < kUiWizardPresetBase) {
            state_.cal_run = CalRunState{};
        }
        state_.scroll[kScrollWizard].offset = 0;
        state_.scroll[kScrollWizard].shown_s = -1.0;
        invalidate();
        return;
    }
    switch (id) {
        case kUiRunSetupGuide:
            // Refused while a calibration runs (R6-C); open_setup_guide only
            // clears a finished result, never a running one (R6-B's
            // CalRunState::clear_unless_running covers the same contract).
            if (!open_setup_guide(state_, calibration_.active())) {
                state_.show_toast(L"Finish or cancel the calibration first");
                invalidate();
                update_animation_timer();
                return;
            }
            state_.scroll[kScrollWizard].offset = 0;
        state_.scroll[kScrollWizard].shown_s = -1.0;
            refresh_health(true);
            invalidate();
            return;
        case kUiBannerDismiss:
            state_.clear_banner();
            invalidate();
            return;
        case kUiStatusCard:
            navigate(AppPage::Home);
            return;
        case kUiEditor2D:
        case kUiEditor3D:
            state_.editor_3d = id == kUiEditor3D;
            invalidate();
            return;
        case kUiMagTrackHardIron:
            state_.config.engine.mag_track_hard_iron = !state_.config.engine.mag_track_hard_iron;
            save_comfort(state_);
            state_.show_toast(state_.config.engine.mag_track_hard_iron
                                  ? L"Earbud magnet compensation on; applies the next time the engine starts"
                                  : L"Earbud magnet compensation off; applies the next time the engine starts");
            invalidate();
            return;
        case kUiExactRefreshOn:
        case kUiExactRefreshOff:
            start_exact_refresh_helper(id == kUiExactRefreshOn);
            return;
        case kUiCalEarbuds:
            state_.cal_earbuds = !state_.cal_earbuds;
            invalidate();
            return;
        case kUiCalHeadStart:
            start_calibration(CalFlow::Orientation);
            return;
        case kUiCalMagStart:
            start_calibration(CalFlow::Mag);
            return;
        case kUiCalRetry:
            start_calibration(state_.cal_run.flow);
            return;
        case kUiCalContinue:
            if (calibration_.active()) {
                calibration_.send_line("");
            }
            return;
        case kUiCalCancel:
            cancel_calibration();
            return;
        case kUiCalDismiss:
            if (!state_.cal_run.running()) {
                state_.cal_run = CalRunState{};
            }
            invalidate();
            return;
        case kUiCalMagConsole:
            if (const std::wstring block = console_calibration_block(state_.engine.busy(), calibration_.active());
                !block.empty()) {
                state_.set_banner(block, Severity::Warning);
            } else if (!state_.paths.calibration_tool_found) {
                state_.set_banner(L"orientation_calibrate.exe was not found next to this app",
                                  Severity::Error);
            } else if (state_.engine.launch_tool(
                           state_.paths.calibration_executable,
                           state_.cal_earbuds
                               ? std::vector<std::string>{"--mag", "--earbuds", "--output",
                                                          narrow_utf8(state_.paths.calibration_path)}
                               : std::vector<std::string>{"--mag", "--output",
                                                          narrow_utf8(state_.paths.calibration_path)},
                           tool_error)) {
                state_.show_toast(L"Compass calibration started in its own console window");
                add_event(L"launched orientation_calibrate.exe --mag in a console window");
            } else {
                state_.set_banner(L"Could not start the calibration tool: " + wide_from_utf8(tool_error),
                                  Severity::Error);
            }
            invalidate();
            return;
        default:
            break;
    }
    if (id >= kUiPredictBase && id < kUiPredictBase + kPredictMsChoiceCount) {
        state_.config.engine.predict_ms = kPredictMsChoices[id - kUiPredictBase];
        save_comfort(state_);
        state_.show_toast(state_.config.engine.predict_ms == 0
                              ? std::wstring(L"Turn prediction off; applies the next time the engine starts")
                              : L"Turn prediction " + std::to_wstring(state_.config.engine.predict_ms) +
                                    L" ms; applies the next time the engine starts");
        invalidate();
        return;
    }
    if (id >= kUiDisplayScaleBase && id < kUiDisplayScaleBase + kDisplayScaleChoiceCount) {
        state_.config.engine.display_scale_pct = kDisplayScaleChoices[id - kUiDisplayScaleBase];
        save_comfort(state_);
        state_.show_toast(state_.config.engine.display_scale_pct == 0
                              ? std::wstring(L"Screen scaling: Windows default; applies the next time the "
                                             L"workspace starts")
                              : L"Screen scaling " + std::to_wstring(state_.config.engine.display_scale_pct) +
                                    L"%; applies the next time the workspace starts");
        invalidate();
        return;
    }
    if (id >= kUiRefreshHzBase && id < kUiRefreshHzBase + kRefreshHzChoiceCount) {
        state_.config.engine.refresh_hz = kRefreshHzChoices[id - kUiRefreshHzBase];
        save_comfort(state_);
        state_.show_toast(L"Refresh rate " + std::to_wstring(state_.config.engine.refresh_hz) +
                          L" Hz; applies the next time the engine starts");
        invalidate();
        return;
    }
    if (id >= kUiStabiliseBase && id < kUiStabiliseBase + kComfortStabiliseLevels) {
        state_.config.comfort.stabilise_level = id - kUiStabiliseBase;
        save_comfort(state_);
        push_comfort_setting(state_, id);
        state_.show_toast(L"Reading stabilisation: " +
                          wide_from_utf8(stabilise_level_name(state_.config.comfort.stabilise_level)));
        invalidate();
        return;
    }
    if (id >= kUiZoomBase && id < kUiZoomBase + static_cast<int>(kZoomPctChoices.size())) {
        state_.config.comfort.zoom_pct = kZoomPctChoices[static_cast<size_t>(id - kUiZoomBase)];
        save_comfort(state_);
        push_comfort_setting(state_, kUiZoomBase);
        invalidate();
        return;
    }
    if (id >= kUiDimModeBase && id < kUiDimModeBase + kDimModeCount) {
        state_.config.comfort.dim_mode = static_cast<DimMode>(id - kUiDimModeBase);
        save_comfort(state_);
        push_comfort_setting(state_, id);
        state_.show_toast(L"Screen dimming: " +
                          wide_from_utf8(dim_mode_name(state_.config.comfort.dim_mode)));
        invalidate();
        return;
    }
    switch (id) {
        case kUiStartWorkspace:
        case kUiStartPreview: {
            const LaunchMode mode = id == kUiStartWorkspace ? LaunchMode::Workspace
                                                            : LaunchMode::Preview;
            const std::wstring guide_block = engine_start_guide_block(state_.onboarding.active);
            const std::wstring calibration_block =
                engine_start_calibration_block(calibration_.active());
            if (!guide_block.empty()) {
                // Shown as a toast: the banner is painted under the modal guide.
                state_.show_toast(guide_block);
                add_event(L"start refused: " + guide_block);
            } else if (!calibration_block.empty()) {
                state_.set_banner(calibration_block, Severity::Warning);
                add_event(L"start refused: " + calibration_block);
            } else if (!start_engine(state_, mode, error)) {
                state_.set_banner(error, Severity::Error);
                add_event(L"start refused: " + error);
            } else {
                state_.show_toast(mode == LaunchMode::Workspace ? L"Starting full workspace..."
                                                                : L"Starting preview...");
            }
            break;
        }
        case kUiStopEngine:
            stop_engine(state_);
            state_.show_toast(L"Stop requested; the engine will quit gracefully");
            break;
        case kUiRecenter:
            if (state_.engine.send_command(kEngineMessageRecenter, engine_error)) {
                state_.show_toast(L"Recenter sent to the engine");
            } else {
                state_.set_banner(L"Recenter failed: " + wide_from_utf8(engine_error), Severity::Warning);
            }
            break;
        case kUiToggleYaw:
            if (!state_.engine.send_command(kEngineMessageToggleYaw, engine_error)) {
                state_.set_banner(L"Yaw toggle failed: " + wide_from_utf8(engine_error), Severity::Warning);
            } else {
                state_.show_toast(L"Yaw tracking toggled (Ctrl+Alt+Y also works)");
            }
            break;
        case kUiTogglePitch:
            if (!state_.engine.send_command(kEngineMessageTogglePitch, engine_error)) {
                state_.set_banner(L"Pitch toggle failed: " + wide_from_utf8(engine_error),
                                  Severity::Warning);
            } else {
                state_.show_toast(L"Pitch tracking toggled (Ctrl+Alt+P also works)");
            }
            break;
        case kUiReloadLayout:
            if (!state_.engine.send_command(kEngineMessageReloadLayout, engine_error)) {
                state_.set_banner(L"Layout reload failed: " + wide_from_utf8(engine_error),
                                  Severity::Warning);
            } else if (state_.layout_dirty) {
                state_.set_banner(L"Reload requested, but the editor has unsaved changes: press "
                                  L"Save to apply them or Revert to discard them",
                                  Severity::Warning);
            } else {
                state_.show_toast(L"Layout reload requested; the engine confirms by screen count");
            }
            break;
        case kUiSaveLayout:
            if (!save_layout_to_disk(state_, error)) {
                state_.set_banner(error, Severity::Error);
            } else {
                state_.show_toast(L"Layout saved; reload requested (watch the screen count)");
                refresh_health(true);
            }
            break;
        case kUiRevertLayout:
            if (!revert_layout_from_disk(state_, error)) {
                state_.set_banner(error, Severity::Error);
            } else {
                state_.show_toast(L"Layout reloaded from disk");
            }
            break;
        case kUiAddScreen:
            if (!add_screen(state_.layout, layout_error)) {
                state_.set_banner(L"Could not add a screen: " + wide_from_utf8(layout_error),
                                  Severity::Error);
            } else {
                state_.selected_screen = state_.layout.screens.size() - 1;
                state_.layout_dirty = true;
                state_.show_toast(L"Screen added (" +
                                  std::to_wstring(state_.layout.screens.size()) +
                                  L" of 8); Save and apply to use it");
            }
            break;
        case kUiScreenPortrait:
            if (state_.selected_screen < state_.layout.screens.size()) {
                ScreenLayout& screen = state_.layout.screens[state_.selected_screen];
                const bool portrait = !screen.portrait;
                if (!set_screen_portrait(state_.layout, screen, portrait, layout_error)) {
                    state_.set_banner(L"Could not turn the screen: " + wide_from_utf8(layout_error),
                                      Severity::Error);
                } else {
                    state_.layout_dirty = true;
                    state_.show_toast(portrait ? L"Portrait (1080 x 1920); Save and apply to use it"
                                               : L"Landscape (1920 x 1080); Save and apply to use it");
                }
            }
            break;
        case kUiRemoveScreen:
            if (!remove_screen(state_.layout, state_.selected_screen, layout_error)) {
                state_.set_banner(L"Could not remove the screen: " + wide_from_utf8(layout_error),
                                  Severity::Error);
            } else {
                if (state_.selected_screen >= state_.layout.screens.size()) {
                    state_.selected_screen = state_.layout.screens.size() - 1;
                }
                state_.layout_dirty = true;
                state_.show_toast(L"Screen removed; Save and apply to use it");
            }
            break;
        case kUiRefresh:
            if (!reload_app_config(state_, error)) {
                state_.set_banner(error, Severity::Warning);
            } else {
                // The poll cadence is a live setting: re-arm the timer so an
                // edited health_poll_ms takes effect immediately.
                KillTimer(hwnd_, kTimerHealth);
                SetTimer(hwnd_, kTimerHealth, static_cast<UINT>(state_.config.health_poll_ms),
                         nullptr);
                apply_theme();  // a hand-edited theme takes effect too
                state_.show_toast(L"Diagnostics and preferences refreshed");
            }
            refresh_health(true);
            break;
        case kUiLaunchCalibration:
            if (const std::wstring block = console_calibration_block(state_.engine.busy(), calibration_.active());
                !block.empty()) {
                state_.set_banner(block, Severity::Warning);
            } else if (!state_.paths.calibration_tool_found) {
                state_.set_banner(L"orientation_calibrate.exe was not found next to this app",
                                  Severity::Error);
            } else if (state_.engine.launch_tool(
                           state_.paths.calibration_executable,
                           {"--output", narrow_utf8(state_.paths.calibration_path)}, tool_error)) {
                state_.show_toast(L"Calibration started in its own console window");
                add_event(L"launched orientation_calibrate.exe; it overwrites the calibration "
                          L"file when it succeeds");
            } else {
                state_.set_banner(L"Could not start the calibration tool: " +
                                      wide_from_utf8(tool_error),
                                  Severity::Error);
            }
            break;
        case kUiOpenLogs: {
            ensure_log_directory(state_);
            std::wstring open_error;
            if (!open_path(state_.paths.log_dir, open_error)) {
                state_.set_banner(L"Could not open the logs folder: " + open_error,
                                  Severity::Warning);
            }
            break;
        }
        case kUiOpenEngineLog: {
            std::wstring open_error;
            if (!open_path(state_.paths.engine_log, open_error)) {
                state_.set_banner(L"Could not open the engine log: " + open_error,
                                  Severity::Warning);
            }
            break;
        }
        case kUiEditorFullscreen:
            state_.editor_fullscreen = !state_.editor_fullscreen;
            break;
        case kUiPresetSave: {
            std::string preset_name;
            if (!prompt_preset_name(preset_name)) {
                break;
            }
            std::string preset_error;
            if (!save_layout_preset(layout_presets_dir(state_), preset_name, state_.layout,
                                    preset_error)) {
                state_.set_banner(wide_from_utf8(preset_error), Severity::Error);
                break;
            }
            refresh_layout_presets(state_);
            state_.loaded_preset = preset_name;
            state_.config.active_preset = preset_name;
            if (state_.config_valid && !save_config_to_disk(state_, error)) {
                state_.set_banner(error, Severity::Warning);
                break;
            }
            state_.show_toast(L"Preset '" + wide_from_utf8(preset_name) + L"' saved");
            break;
        }
        case kUiPresetDelete: {
            if (state_.loaded_preset.empty()) {
                break;
            }
            const std::string doomed = state_.loaded_preset;
            std::string preset_error;
            if (!delete_layout_preset(layout_presets_dir(state_), doomed, preset_error)) {
                state_.set_banner(wide_from_utf8(preset_error), Severity::Error);
                break;
            }
            refresh_layout_presets(state_);
            state_.show_toast(L"Preset '" + wide_from_utf8(doomed) + L"' deleted");
            break;
        }
        case kUiNightTint:
            state_.config.comfort.night_tint = !state_.config.comfort.night_tint;
            save_comfort(state_);
            push_comfort_setting(state_, kUiNightTint);
            break;
        case kUiSharpText:
            state_.config.comfort.sharp_text = !state_.config.comfort.sharp_text;
            save_comfort(state_);
            push_comfort_setting(state_, kUiSharpText);
            break;
        case kUiRestOnTable:
            state_.config.comfort.rest_on_table = !state_.config.comfort.rest_on_table;
            save_comfort(state_);
            push_comfort_setting(state_, kUiRestOnTable);
            break;
        case kUiCursorToCenter:
            if (!state_.engine.send_command(kEngineMessageCursorToCenter, engine_error)) {
                state_.set_banner(L"Cursor to centre needs a running workspace: " +
                                      wide_from_utf8(engine_error),
                                  Severity::Warning);
            } else {
                state_.show_toast(L"Cursor moved to the centre screen (Ctrl+Alt+F also works)");
            }
            break;
        case kUiCloseToTray:
            state_.config.close_to_tray = !state_.config.close_to_tray;
            if (!save_config_to_disk(state_, error)) {
                state_.set_banner(error, Severity::Warning);
            }
            break;
        case kUiPreviewWithoutHeadTracking:
            state_.config.preview_without_head_tracking =
                !state_.config.preview_without_head_tracking;
            if (!save_config_to_disk(state_, error)) {
                state_.set_banner(error, Severity::Warning);
            }
            break;
        case kUiRecoverDisplays:
            if (recover_display_topology(state_)) {
                state_.show_toast(
                    L"Display recovery applied; use Win+P if the laptop display stays off");
            } else {
                state_.show_toast(L"Display recovery failed; use Win+P to restore the display");
            }
            refresh_health(true);
            break;
        case kUiQuit:
            state_.quit_requested = true;
            on_close();
            break;
        default:
            if (id >= kUiPresetBase && id < kUiPresetBase + 32) {
                const auto preset = static_cast<LayoutPreset>(id - kUiPresetBase);
                state_.layout = preset_layout(preset);
                state_.selected_screen = 0;
                state_.layout_dirty = true;
                state_.show_toast(L"Preset '" + wide_from_utf8(layout_preset_name(preset)) +
                                  L"' loaded; Save and apply to write it");
            } else if (id >= kUiScreenBase && id < kUiScreenBase + 8) {
                state_.selected_screen = static_cast<size_t>(id - kUiScreenBase);
                state_.focus_id = id;
            } else if (id >= kUiUserPresetBase && id < kUiUserPresetBase + 32) {
                const size_t index = static_cast<size_t>(id - kUiUserPresetBase);
                if (index < state_.preset_names.size()) {
                    const std::string& name = state_.preset_names[index];
                    Layout preset;
                    std::string preset_error;
                    if (!load_layout_preset(layout_presets_dir(state_), name, preset,
                                            preset_error)) {
                        state_.set_banner(wide_from_utf8(preset_error), Severity::Error);
                    } else {
                        state_.layout = std::move(preset);
                        state_.selected_screen = 0;
                        state_.layout_dirty = true;
                        state_.loaded_preset = name;
                        state_.config.active_preset = name;
                        if (state_.config_valid) {
                            std::wstring config_error;
                            if (!save_config_to_disk(state_, config_error)) {
                                state_.set_banner(config_error, Severity::Warning);
                            }
                        }
                        state_.show_toast(L"Preset '" + wide_from_utf8(name) +
                                          L"' loaded; Save and apply to write it");
                    }
                }
            } else if (id == kUiEditorCanvas) {
                state_.focus_id = id;
            }
            break;
    }
    invalidate();
}

void AppWindow::start_calibration(CalFlow flow) {
    if (const std::wstring block = calibration_start_block(calibration_.active(), state_.cal_run.running());
        !block.empty()) {
        state_.show_toast(block);
        invalidate();
        update_animation_timer();
        return;
    }
    if (!state_.paths.calibration_tool_found) {
        state_.cal_run.start_failed("orientation_calibrate.exe was not found next to this app.");
        state_.cal_run.flow = flow;
        state_.cal_in_wizard = state_.onboarding.active;
        invalidate();
        return;
    }
    if (state_.engine.busy()) {
        state_.set_banner(L"Stop the engine before calibrating: the calibration needs the glasses' sensor "
                          L"to itself.",
                          Severity::Warning);
        invalidate();
        return;
    }
    const std::vector<std::string> arguments =
        calibration_tool_arguments(flow, narrow_utf8(state_.paths.calibration_path), state_.cal_earbuds);
    state_.cal_in_wizard = state_.onboarding.active;
    state_.cal_run.begin(flow, true, static_cast<double>(kCalAutoDelayS));
    state_.cal_run.state_since_s = state_.now_s;
    std::string error;
    if (!calibration_.start(state_.paths.calibration_executable, arguments, hwnd_, calibration_message_, error)) {
        state_.cal_run.start_failed(error);
        state_.cal_run.flow = flow;
        add_event(L"calibration could not start: " + wide_from_utf8(error));
    } else {
        add_event(flow == CalFlow::Mag ? L"compass calibration started in-app"
                                       : L"head calibration started in-app");
    }
    invalidate();
    update_animation_timer();
}

void AppWindow::cancel_calibration() {
    if (!calibration_.active()) {
        state_.cal_run.cancel();
        invalidate();
        return;
    }
    state_.cal_run.cancel();
    calibration_.cancel();
    calibration_.set_cancel_time(state_.now_s);
    add_event(L"calibration cancelled");
    update_cal_guide_window();
    invalidate();
}

void AppWindow::update_cal_guide_window() {
    const float fov = state_.layout.fov_deg > 5.0f ? state_.layout.fov_deg : kCalGuideDefaultFovDeg;
    cal_guide_window_.update(state_.cal_run, state_.now_s, fov);
}

void AppWindow::on_calibration_output() {
    state_.now_s = steady_now_s();
    CalibrationRunner::Drain drain = calibration_.take();
    for (const std::string& line : drain.lines) {
        state_.cal_run.consume_line(line, state_.now_s);
    }
    if (drain.exited) {
        state_.cal_run.process_exited(drain.exit_code);
        const bool succeeded = state_.cal_run.phase == CalRunState::Phase::Succeeded;
        const std::wstring which = state_.cal_run.flow == CalFlow::Mag ? L"compass" : L"head";
        // The tool's raw detail (axis metrics, field figures) is kept on the
        // Diagnostics activity log, on its own line so it is not cut short;
        // the calibration panel shows plain words.
        const std::string& raw = state_.cal_run.detail;
        if (!raw.empty() && raw != state_.cal_run.failure && raw != "cancelled") {
            add_event(which + L" calibration detail: " + wide_from_utf8(raw));
        }
        add_event(which + L" calibration finished: " +
                  (succeeded ? L"saved" : wide_from_utf8(state_.cal_run.failure)));
        if (succeeded) {
            if (state_.onboarding.active) {
                if (state_.cal_run.flow == CalFlow::Mag) {
                    state_.onboarding.mark_mag_calibrated();
                } else {
                    state_.onboarding.mark_head_calibrated();
                }
            }
            state_.show_toast(state_.cal_run.flow == CalFlow::Mag ? L"Compass calibration saved"
                                                                  : L"Head calibration saved");
        }
        // The calibration file may have changed: re-read it now.
        refresh_health(true);
    }
    update_cal_guide_window();
    invalidate();
}

void AppWindow::finish_onboarding(bool skipped) {
    if (state_.cal_run.running()) {
        return;
    }
    const int preset = state_.onboarding.preset_choice;
    const bool save_config = onboarding_close(state_.onboarding, state_.config, state_.config_valid);
    state_.cal_run = CalRunState{};
    std::wstring error;
    if (!skipped && preset >= 0) {
        state_.layout = preset_layout(static_cast<LayoutPreset>(preset));
        state_.selected_screen = 0;
        state_.layout_dirty = true;
        if (!save_layout_to_disk(state_, error)) {
            state_.set_banner(error, Severity::Error);
        }
    }
    // An app.json that failed to load is still on disk, unchanged, and the
    // banner asks the user to fix or delete it: writing the in-memory
    // defaults here would silently discard every preference in it. The guide
    // then closes for this session only.
    if (save_config && !save_config_to_disk(state_, error)) {
        state_.set_banner(error, Severity::Warning);
    }
    state_.show_toast(skipped ? L"Setup guide skipped; run it again from Settings any time"
                              : L"Setup complete. Start the workspace when you are ready");
    capture_fade_snapshot();
    state_.page = AppPage::Home;
    state_.page_transition.begin(state_.now_s, kPageTransitionS);
    refresh_health(true);
    invalidate();
}

void AppWindow::handle_tray_command(TrayCommand command) {
    if (!window_shown_ && command != TrayCommand::None && command != TrayCommand::Show) {
        // The checks behind these commands (glasses present, driver ready,
        // calibration valid) were not kept up to date while hidden.
        state_.now_s = steady_now_s();
        run_expensive_diagnostics(state_);
        // Run the command itself at full speed; the next tick decides again.
        if (eco_) {
            eco_ = false;
            set_process_eco(false);
        }
    }
    switch (command) {
        case TrayCommand::Show:
            ShowWindow(hwnd_, SW_SHOW);
            ShowWindow(hwnd_, SW_RESTORE);
            SetForegroundWindow(hwnd_);
            break;
        case TrayCommand::StartWorkspace:
            execute(kUiStartWorkspace, 0);
            break;
        case TrayCommand::StartPreview:
            execute(kUiStartPreview, 0);
            break;
        case TrayCommand::Stop:
            execute(kUiStopEngine, 0);
            break;
        case TrayCommand::Recenter:
            execute(kUiRecenter, 0);
            break;
        case TrayCommand::ReloadLayout:
            execute(kUiReloadLayout, 0);
            break;
        case TrayCommand::Quit:
            state_.quit_requested = true;
            on_close();
            break;
        case TrayCommand::None:
        default:
            break;
    }
}

void AppWindow::on_tray_message(LPARAM lparam) {
    switch (static_cast<UINT>(lparam)) {
        case WM_LBUTTONUP:
        case WM_LBUTTONDBLCLK:
            handle_tray_command(TrayCommand::Show);
            break;
        case WM_RBUTTONUP:
        case WM_CONTEXTMENU: {
            POINT point{};
            GetCursorPos(&point);
            const TrayCommand command =
                tray_.show_menu(hwnd_, point, state_.engine.busy());
            handle_tray_command(command);
            break;
        }
        default:
            break;
    }
}

void AppWindow::start_exact_refresh_helper(bool enable) {
    if (refresh_helper_ != nullptr || state_.engine.busy()) {
        return;
    }
    switch (launch_refresh_helper(hwnd_, enable, refresh_helper_)) {
        case HelperLaunch::Started:
            refresh_helper_enables_ = enable;
            refresh_helper_since_ms_ = GetTickCount64();
            state_.exact_refresh.working = true;
            break;
        case HelperLaunch::Declined:
            state_.show_toast(L"Permission was not given; nothing changed");
            break;
        case HelperLaunch::Failed:
            state_.set_banner(L"Could not start the display driver setup", Severity::Error);
            break;
    }
    invalidate();
    update_animation_timer();
}

void AppWindow::poll_exact_refresh_helper() {
    if (refresh_helper_ == nullptr) {
        return;
    }
    if (WaitForSingleObject(refresh_helper_, 0) == WAIT_TIMEOUT) {
        if (GetTickCount64() - refresh_helper_since_ms_ < 90000) {
            return;
        }
        // A driver restart takes seconds. A stuck helper must not keep the
        // workspace from starting until this app is restarted.
        CloseHandle(refresh_helper_);
        refresh_helper_ = nullptr;
        state_.exact_refresh.working = false;
        state_.set_banner(L"The display driver setup did not finish. Restart Windows before you try it again.",
                          Severity::Warning);
        state_.next_expensive_check_s = 0.0;
        return;
    }
    DWORD code = 1;
    GetExitCodeProcess(refresh_helper_, &code);
    CloseHandle(refresh_helper_);
    refresh_helper_ = nullptr;
    ExactRefreshState& exact = state_.exact_refresh;
    exact.working = false;
    const wchar_t* const action = refresh_helper_enables_ ? L"exact 120 Hz on" : L"exact 120 Hz off";
    add_event(std::wstring(L"display driver setup (") + action + L") finished with code " + std::to_wstring(code));
    switch (custom_mode_result_from_exit_code(code)) {
        case CustomModeResult::Done:
            exact.restart_needed = false;
            state_.show_toast(refresh_helper_enables_
                                  ? L"Exact 120 Hz is on; the next workspace start uses it"
                                  : L"Exact 120 Hz is off; the virtual screens use 144 Hz again");
            break;
        case CustomModeResult::RestartNeeded:
            exact.restart_needed = true;
            state_.show_toast(L"Saved. Restart Windows once to finish");
            break;
        case CustomModeResult::NoFreeSlot:
            state_.set_banner(L"The display driver's five custom modes are all in use by other software, so 120 Hz "
                              L"could not be added. The virtual screens keep running at 144 Hz.",
                              Severity::Warning);
            break;
        case CustomModeResult::DriverMissing:
            state_.set_banner(L"The Parsec virtual display driver was not found on this PC.", Severity::Warning);
            break;
        case CustomModeResult::WriteFailed:
        default:
            state_.set_banner(L"The display driver's settings could not be changed; nothing else was touched.",
                              Severity::Error);
            break;
    }
    state_.next_expensive_check_s = 0.0;  // re-read the registration now
    device_checks_left_ = 3;              // and the driver, which may have restarted
}

void AppWindow::read_exact_refresh_registration() {
    VddModeSlots slots;
    const int slot = read_vdd_custom_modes(slots) ? find_custom_mode(slots, kExact120Mode) : -1;
    state_.exact_refresh.registered = slot >= 0;
    state_.exact_refresh.ours = plan_custom_mode_removal(slots, kExact120Mode) >= 0;
}

void AppWindow::refresh_health(bool everything) {
    poll_engine(state_);
    if (everything && window_shown_) {
        read_exact_refresh_registration();
        run_expensive_diagnostics(state_);
        return;
    }
    HealthInputs inputs;
    inputs.window_shown = window_shown_;
    inputs.engine_busy = state_.engine.busy();
    inputs.page = state_.page;
    inputs.files_due = state_.now_s >= state_.next_expensive_check_s;
    inputs.devices_due = device_checks_left_ > 0 || state_.now_s >= state_.next_device_check_s;
    const HealthPlan plan = health_plan(inputs);
    if (plan.displays_and_files) {
        read_exact_refresh_registration();
        collect_displays(state_.diagnostics);
        collect_calibration(state_.paths, state_.diagnostics);
        collect_layout_file(state_.paths, state_.diagnostics);
        state_.next_expensive_check_s = state_.now_s + kFileCheckIntervalS;
    }
    if (plan.devices) {
        collect_vdd_driver(state_.diagnostics);
        collect_hid(state_.diagnostics);
        state_.next_device_check_s = state_.now_s + kDeviceCheckIntervalS;
        device_checks_left_ = std::max(0, device_checks_left_ - 1);
    }
    if (plan.telemetry) {
        collect_telemetry(state_.paths, state_.diagnostics);
    }
    if (plan.engine_log) {
        collect_engine_log(state_.paths, state_.diagnostics);
    }
}

void AppWindow::update_tooltip() {
    const std::wstring state_text = engine_process_state_label(state_.engine.snapshot().state);
    tray_.set_tooltip(L"RayNeo Spatial - engine " + state_text);
}

void AppWindow::update_animation_timer() {
    if (hwnd_ == nullptr) {
        return;
    }
    anim::AnimationDemand demand;
    demand.window_paints = IsWindowVisible(hwnd_) != FALSE && IsIconic(hwnd_) == FALSE;
    demand.starting = state_.starting;
    demand.animating = state_.anim.animating();
    demand.wants_frames = state_.anim.wants_frames();
    demand.transition = state_.page_transition.active(state_.now_s);
    demand.fade_pending = fade_dc_ != nullptr;
    // A toast that is just being read needs no frames, only one at its end.
    const bool toast = demand.window_paints && !state_.toast.empty() && state_.now_s < state_.toast_expiry_s;
    if (toast && toast_timer_s_ != state_.toast_expiry_s) {
        toast_timer_s_ = state_.toast_expiry_s;
        SetTimer(hwnd_, kTimerToast,
                 static_cast<UINT>(std::ceil((state_.toast_expiry_s - state_.now_s) * 1000.0)) + 1, nullptr);
    }
    const bool wanted = anim::animation_timer_wanted(demand);
    if (wanted == animation_timer_) {
        return;
    }
    animation_timer_ = wanted;
    if (wanted) {
        last_animation_s_ = state_.now_s;
        SetTimer(hwnd_, kTimerAnimation, kAnimationIntervalMs, nullptr);
    } else {
        KillTimer(hwnd_, kTimerAnimation);
        invalidate();
    }
}

void AppWindow::add_event(const std::wstring& text) {
    state_.add_event(text);
}

namespace {

constexpr WORD kPresetDlgEdit = 1001;
constexpr WORD kPresetDlgError = 1002;

struct PresetNameDialog {
    std::wstring initial;
    std::wstring result;
    bool accepted = false;
};

void dlg_push_u16(std::vector<BYTE>& blob, WORD value) {
    blob.push_back(static_cast<BYTE>(value & 0xFF));
    blob.push_back(static_cast<BYTE>((value >> 8) & 0xFF));
}

void dlg_push_u32(std::vector<BYTE>& blob, DWORD value) {
    dlg_push_u16(blob, static_cast<WORD>(value & 0xFFFF));
    dlg_push_u16(blob, static_cast<WORD>((value >> 16) & 0xFFFF));
}

void dlg_push_wstr(std::vector<BYTE>& blob, const wchar_t* text) {
    for (const wchar_t* p = text;; ++p) {
        dlg_push_u16(blob, static_cast<WORD>(*p));
        if (*p == L'\0') {
            break;
        }
    }
}

void dlg_align_u32(std::vector<BYTE>& blob) {
    while (blob.size() % 4 != 0) {
        blob.push_back(0);
    }
}

void dlg_push_item(std::vector<BYTE>& blob, DWORD style, short x, short y, short cx, short cy,
                   WORD id, WORD class_atom, const wchar_t* text) {
    dlg_align_u32(blob);
    dlg_push_u32(blob, style);
    dlg_push_u32(blob, 0);
    dlg_push_u16(blob, static_cast<WORD>(x));
    dlg_push_u16(blob, static_cast<WORD>(y));
    dlg_push_u16(blob, static_cast<WORD>(cx));
    dlg_push_u16(blob, static_cast<WORD>(cy));
    dlg_push_u16(blob, id);
    dlg_push_u16(blob, 0xFFFF);
    dlg_push_u16(blob, class_atom);
    dlg_push_wstr(blob, text);
    dlg_push_u16(blob, 0);
}

std::vector<BYTE> build_preset_name_template() {
    std::vector<BYTE> blob;
    dlg_push_u32(blob, DS_MODALFRAME | DS_SETFONT | WS_POPUP | WS_CAPTION | WS_SYSMENU);
    dlg_push_u32(blob, 0);
    dlg_push_u16(blob, 5);
    dlg_push_u16(blob, 0);
    dlg_push_u16(blob, 0);
    dlg_push_u16(blob, 178);
    dlg_push_u16(blob, 74);
    dlg_push_u16(blob, 0);
    dlg_push_u16(blob, 0);
    dlg_push_wstr(blob, L"Save preset");
    dlg_push_u16(blob, 8);
    dlg_push_wstr(blob, L"MS Shell Dlg");
    dlg_push_item(blob, WS_CHILD | WS_VISIBLE | SS_LEFT, 7, 7, 164, 8, 0xFFFF, 0x0082,
                  L"Preset &name:");
    dlg_push_item(blob, WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_BORDER | ES_AUTOHSCROLL, 7, 17,
                  164, 14, kPresetDlgEdit, 0x0081, L"");
    dlg_push_item(blob, WS_CHILD | WS_VISIBLE | SS_LEFT, 7, 33, 164, 18, kPresetDlgError, 0x0082,
                  L"");
    dlg_push_item(blob, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, 67, 56, 50, 14,
                  IDOK, 0x0080, L"OK");
    dlg_push_item(blob, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 121, 56, 50, 14,
                  IDCANCEL, 0x0080, L"Cancel");
    return blob;
}

}  // namespace

INT_PTR CALLBACK AppWindow::preset_name_dlg_proc(HWND dlg, UINT message, WPARAM wparam,
                                                 LPARAM lparam) {
    if (message == WM_INITDIALOG) {
        SetWindowLongPtrW(dlg, DWLP_USER, lparam);
        const PresetNameDialog* state = reinterpret_cast<PresetNameDialog*>(lparam);
        SendDlgItemMessageW(dlg, kPresetDlgEdit, EM_SETLIMITTEXT, 64, 0);
        if (state != nullptr && !state->initial.empty()) {
            SetDlgItemTextW(dlg, kPresetDlgEdit, state->initial.c_str());
            SendDlgItemMessageW(dlg, kPresetDlgEdit, EM_SETSEL, 0, -1);
        }
        return TRUE;
    }
    if (message != WM_COMMAND) {
        return FALSE;
    }
    const WORD id = LOWORD(wparam);
    if (id == IDCANCEL) {
        EndDialog(dlg, IDCANCEL);
        return TRUE;
    }
    if (id != IDOK) {
        return FALSE;
    }
    wchar_t buffer[65] = {};
    GetDlgItemTextW(dlg, kPresetDlgEdit, buffer, 65);
    std::string error;
    const std::string name = utf8_from_wide(buffer);
    if (!layout_preset_name_valid(name, error)) {
        SetDlgItemTextW(dlg, kPresetDlgError, wide_from_utf8(error).c_str());
        MessageBeep(MB_ICONWARNING);
        return TRUE;
    }
    PresetNameDialog* state =
        reinterpret_cast<PresetNameDialog*>(GetWindowLongPtrW(dlg, DWLP_USER));
    if (state != nullptr) {
        state->result = buffer;
        state->accepted = true;
    }
    EndDialog(dlg, IDOK);
    return TRUE;
}

bool AppWindow::prompt_preset_name(std::string& name) {
    PresetNameDialog state;
    state.initial = wide_from_utf8(state_.loaded_preset);
    const std::vector<BYTE> templ = build_preset_name_template();
    const INT_PTR rc = DialogBoxIndirectParamW(
        instance_, reinterpret_cast<const DLGTEMPLATE*>(templ.data()), hwnd_, preset_name_dlg_proc,
        reinterpret_cast<LPARAM>(&state));
    if (rc != IDOK || !state.accepted) {
        return false;
    }
    name = utf8_from_wide(state.result);
    return true;
}

}  // namespace gt::ui
