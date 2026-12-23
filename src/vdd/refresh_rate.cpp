#include "vdd/refresh_rate.h"

#include "vdd/display_config.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <thread>

namespace gt {
namespace {

// A mode set can take the glasses' link down for a moment, so the readback is
// patient; it returns as soon as the mode is there.
constexpr int kReadbackMs = 5000;
constexpr int kPollMs = 100;

int mode_hz(const DEVMODEW& mode) {
    return nominal_refresh_rate(static_cast<int>(mode.dmDisplayFrequency));
}

bool same_size(const DEVMODEW& a, const DEVMODEW& b) {
    return a.dmPelsWidth == b.dmPelsWidth && a.dmPelsHeight == b.dmPelsHeight;
}

bool attached_glasses(const std::wstring& wanted_id, std::wstring& name, std::wstring& id) {
    DISPLAY_DEVICEW adapter{};
    adapter.cb = sizeof(adapter);
    for (DWORD index = 0; EnumDisplayDevicesW(nullptr, index, &adapter, 0); ++index) {
        DISPLAY_DEVICEW monitor{};
        monitor.cb = sizeof(monitor);
        if ((adapter.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0 &&
            EnumDisplayDevicesW(adapter.DeviceName, 0, &monitor, 0)) {
            const bool primary = (adapter.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0;
            const std::wstring monitor_id = monitor.DeviceID;
            const bool match = wanted_id.empty()
                                   ? is_glasses_display(monitor.DeviceString, monitor_id, primary)
                                   : monitor_id == wanted_id;
            if (match && !monitor_id.empty()) {
                name = adapter.DeviceName;
                id = monitor_id;
                return true;
            }
        }
        adapter = DISPLAY_DEVICEW{};
        adapter.cb = sizeof(adapter);
    }
    return false;
}

}  // namespace

int nominal_refresh_rate(int hz) {
    if (hz <= 1) {
        return 0;
    }
    const int above = hz + 1;
    return above % 24 == 0 || above % 30 == 0 ? above : hz;
}

int choose_desktop_refresh_rate(const std::vector<int>& available, int target_hz) {
    const int target = nominal_refresh_rate(target_hz);
    int match = 0;
    int above = 0;
    int highest = 0;
    for (const int rate : available) {
        const int nominal = nominal_refresh_rate(rate);
        if (nominal == 0) {
            continue;
        }
        highest = (std::max)(highest, rate);
        if (nominal == target) {
            match = (std::max)(match, rate);  // 120 before 119
        } else if (nominal > target && (above == 0 || rate < above)) {
            above = rate;
        }
    }
    return match != 0 ? match : above != 0 ? above : highest;
}

int choose_accepted_refresh_rate(const std::vector<int>& available, int target_hz,
                                 const std::function<bool(int)>& accepts) {
    const int first = choose_desktop_refresh_rate(available, target_hz);
    if (first == 0 || accepts(first)) {
        return first;
    }
    const int target = nominal_refresh_rate(target_hz);
    // The same rate under its other name (119 for 120) before any other.
    for (const int rate : available) {
        if (rate != first && nominal_refresh_rate(rate) == target && accepts(rate)) {
            return rate;
        }
    }
    std::vector<int> above;
    std::vector<int> others;
    for (const int rate : available) {
        const int nominal = nominal_refresh_rate(rate);
        if (nominal != 0 && nominal != target && rate != first) {
            (nominal > target ? above : others).push_back(rate);
        }
    }
    std::sort(others.begin(), others.end(), std::greater<int>());
    // Only the nearest rate above, and only when the first choice was the
    // target itself: beyond that (240 for 120) the desktops only cost power.
    if (nominal_refresh_rate(first) == target && !above.empty()) {
        others.insert(others.begin(), *std::min_element(above.begin(), above.end()));
    }
    for (const int rate : others) {
        if (accepts(rate)) {
            return rate;
        }
    }
    return first;
}

int session_refresh_target(int option_hz, int shown_on_hz) {
    const int shown = nominal_refresh_rate(shown_on_hz);
    return shown == 0 ? option_hz : (std::min)(option_hz, shown);
}

int current_refresh_rate(const std::wstring& device_name) {
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    return EnumDisplaySettingsExW(device_name.c_str(), ENUM_CURRENT_SETTINGS, &mode, 0)
               ? static_cast<int>(mode.dmDisplayFrequency)
               : 0;
}

GlassesRateOps win32_glasses_rate_ops() {
    GlassesRateOps ops;
    ops.resolve = [](std::wstring& monitor_id) {
        std::wstring name;
        std::wstring id;
        if (!attached_glasses(monitor_id, name, id)) {
            return std::wstring{};
        }
        monitor_id = id;
        return name;
    };
    ops.read_mode = [](const std::wstring& device, DEVMODEW& mode) {
        mode = DEVMODEW{};
        mode.dmSize = sizeof(mode);
        return EnumDisplaySettingsExW(device.c_str(), ENUM_CURRENT_SETTINGS, &mode, 0) != FALSE;
    };
    ops.list_modes = [](const std::wstring& device) {
        std::vector<DEVMODEW> modes;
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        for (DWORD index = 0; EnumDisplaySettingsExW(device.c_str(), index, &mode, 0); ++index) {
            modes.push_back(mode);
            mode = DEVMODEW{};
            mode.dmSize = sizeof(mode);
        }
        return modes;
    };
    ops.change = [](const std::wstring& device, DEVMODEW* mode, DWORD flags) {
        return ChangeDisplaySettingsExW(device.c_str(), mode, nullptr, flags, nullptr);
    };
    ops.sleep_ms = [](int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); };
    return ops;
}

bool GlassesRateSession::pick_mode(const std::wstring& device, const DEVMODEW& current, int hz,
                                   DEVMODEW& mode) {
    bool found = false;
    for (const DEVMODEW& candidate : ops_.list_modes(device)) {
        if (!same_size(candidate, current) || mode_hz(candidate) != hz ||
            candidate.dmBitsPerPel != current.dmBitsPerPel ||
            (candidate.dmDisplayFlags & DM_INTERLACED) != 0) {
            continue;
        }
        if (!found || candidate.dmDisplayFrequency > mode.dmDisplayFrequency) {
            mode = candidate;
            found = true;
        }
    }
    return found;
}

int GlassesRateSession::plan(int target_hz) {
    target_hz = nominal_refresh_rate(target_hz);
    const std::wstring device = ops_.resolve(monitor_id_);
    DEVMODEW current{};
    if (device.empty() || !ops_.read_mode(device, current)) {
        return 0;
    }
    original_hz_ = static_cast<int>(current.dmDisplayFrequency);
    DEVMODEW mode{};
    return pick_mode(device, current, target_hz, mode) ? target_hz : mode_hz(current);
}

// Sets `hz` on the display and waits for it to read back at the same size.
bool GlassesRateSession::switch_to(const std::wstring& device, const DEVMODEW& from, int hz,
                                   bool test_first) {
    DEVMODEW mode{};
    if (!pick_mode(device, from, hz, mode)) {
        std::printf("glasses refresh: %ls lists no %d Hz mode at %lux%lu\n", device.c_str(), hz,
                    from.dmPelsWidth, from.dmPelsHeight);
        return false;
    }
    // Only the rate changes: the position is stated so the arrangement around
    // the glasses cannot move with it.
    mode.dmPosition = from.dmPosition;
    mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_POSITION;
    if (test_first) {
        const LONG tested = ops_.change(device, &mode, CDS_TEST);
        if (tested != DISP_CHANGE_SUCCESSFUL) {
            std::printf("glasses refresh: Windows refused %d Hz in the mode test (code %ld)\n", hz,
                        tested);
            return false;
        }
    }
    const LONG applied = ops_.change(device, &mode, 0);
    if (applied != DISP_CHANGE_SUCCESSFUL) {
        std::printf("glasses refresh: Windows refused %d Hz (code %ld)\n", hz, applied);
    }
    // Judge by the outcome: a call that reports an error can still have landed.
    const int budget_ms = applied == DISP_CHANGE_SUCCESSFUL ? kReadbackMs : kPollMs;
    for (int waited = 0; waited <= budget_ms; waited += kPollMs) {
        if (waited > 0) {
            ops_.sleep_ms(kPollMs);
        }
        const std::wstring live = ops_.resolve(monitor_id_);
        DEVMODEW now{};
        if (!live.empty() && ops_.read_mode(live, now) && same_size(now, from) &&
            mode_hz(now) == hz) {
            return true;
        }
    }
    return false;
}

bool GlassesRateSession::apply(int target_hz) {
    target_hz = nominal_refresh_rate(target_hz);
    const std::wstring device = ops_.resolve(monitor_id_);
    DEVMODEW before{};
    if (device.empty() || !ops_.read_mode(device, before)) {
        return false;
    }
    attempted_ = true;
    if (original_hz_ == 0) {
        original_hz_ = static_cast<int>(before.dmDisplayFrequency);
    }
    if (mode_hz(before) == target_hz) {
        std::printf("glasses refresh: %ls already runs at %lu Hz\n", device.c_str(),
                    before.dmDisplayFrequency);
        return true;
    }
    applied_hz_ = target_hz;
    if (switch_to(device, before, target_hz, true)) {
        changed_ = true;
        std::printf("glasses refresh: %ls switched from %lu to %d Hz for this session (its own "
                    "%d Hz comes back on exit)\n",
                    device.c_str(), before.dmDisplayFrequency, target_hz, original_hz_);
        return true;
    }
    // Whatever state the failure left behind: only the old mode is acceptable.
    const std::wstring live = ops_.resolve(monitor_id_);
    DEVMODEW after{};
    if (live.empty()) {
        changed_ = true;  // it may come back at the session rate; restore() judges then
        std::printf("glasses refresh: the glasses display dropped out during the switch\n");
        return false;
    }
    if (ops_.read_mode(live, after) &&
        (!same_size(after, before) || mode_hz(after) != mode_hz(before))) {
        DEVMODEW old = before;
        old.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_POSITION;
        const LONG undone = ops_.change(live, &old, 0);
        std::printf("glasses refresh: the display came up as %lux%lu at %lu Hz; put its old mode "
                    "back (code %ld)\n",
                    after.dmPelsWidth, after.dmPelsHeight, after.dmDisplayFrequency, undone);
    }
    std::printf("glasses refresh: staying at %lu Hz\n", before.dmDisplayFrequency);
    return false;
}

void GlassesRateSession::reassert() {
    if (!changed_ || reassert_stopped_ || reassert_failures_ >= 3) {
        return;
    }
    const std::wstring device = ops_.resolve(monitor_id_);
    DEVMODEW current{};
    if (device.empty() || !ops_.read_mode(device, current) || mode_hz(current) == applied_hz_) {
        return;
    }
    const bool ok = switch_to(device, current, applied_hz_, false);
    reassert_failures_ = ok ? 0 : reassert_failures_ + 1;
    std::printf("glasses refresh: Windows went back to %lu Hz after a display change; %s %d Hz\n",
                current.dmDisplayFrequency, ok ? "set again to" : "could not set", applied_hz_);
}

void GlassesRateSession::accept_current() {
    // Whatever they run at now, and also when the link is down right now.
    reassert_stopped_ = true;
    const std::wstring device = ops_.resolve(monitor_id_);
    DEVMODEW current{};
    if (!changed_ || device.empty() || !ops_.read_mode(device, current)) {
        return;
    }
    applied_hz_ = mode_hz(current);
    changed_ = applied_hz_ != nominal_refresh_rate(original_hz_);
}

void GlassesRateSession::restore() {
    if (!changed_) {
        return;
    }
    changed_ = false;
    const std::wstring device = ops_.resolve(monitor_id_);
    DEVMODEW current{};
    if (device.empty() || !ops_.read_mode(device, current)) {
        // Never stored, so a reconnect comes back at the user's own rate.
        std::printf("glasses refresh: the glasses are gone; nothing to put back\n");
        return;
    }
    const int original = nominal_refresh_rate(original_hz_);
    if (mode_hz(current) != applied_hz_) {
        std::printf("glasses refresh: back at %lu Hz\n", current.dmDisplayFrequency);
        return;
    }
    if (switch_to(device, current, original, false)) {
        std::printf("glasses refresh: put back to %d Hz\n", original_hz_);
        return;
    }
    const LONG reset = ops_.change(device, nullptr, 0);  // the stored mode was never touched
    std::printf("glasses refresh: %d Hz refused; reset to the stored mode (code %ld)\n",
                original_hz_, reset);
}

}  // namespace gt
