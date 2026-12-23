#include "vdd/display_config.h"
#include "vdd/refresh_rate.h"
#include "vdd/vdd_client.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <shellapi.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cwchar>
#include <cwctype>
#include <iterator>
#include <map>
#include <set>
#include <thread>
#include <tuple>

namespace gt {
namespace {

// Device names are ASCII (\\.\DISPLAYn); used only in error text.
std::string ascii_device_name(const std::wstring& wide) {
    std::string out;
    out.reserve(wide.size());
    for (wchar_t ch : wide) {
        out.push_back(ch < 0x80 ? static_cast<char>(ch) : '?');
    }
    return out;
}


bool contains_case_insensitive(const std::wstring& text, const wchar_t* needle) {
    std::wstring lower_text = text;
    std::wstring lower_needle = needle;
    std::transform(lower_text.begin(), lower_text.end(), lower_text.begin(), std::towlower);
    std::transform(lower_needle.begin(), lower_needle.end(), lower_needle.begin(), std::towlower);
    return lower_text.find(lower_needle) != std::wstring::npos;
}

// Rates of the width x height base mode in either orientation: a display that
// is currently rotated (portrait, possibly persisted from an earlier session)
// lists its modes in the rotated orientation, so 1920x1080 reads as 1080x1920.
// EDS_ROTATEDMODE asks for every orientation's modes.
std::vector<int> refresh_rates(const std::wstring& device_name, int width, int height) {
    std::set<int> unique;
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    for (DWORD index = 0;
         EnumDisplaySettingsExW(device_name.c_str(), index, &mode, EDS_ROTATEDMODE); ++index) {
        const int w = static_cast<int>(mode.dmPelsWidth);
        const int h = static_cast<int>(mode.dmPelsHeight);
        if (((w == width && h == height) || (w == height && h == width)) &&
            mode.dmDisplayFrequency > 1) {
            unique.insert(static_cast<int>(mode.dmDisplayFrequency));
        }
        mode = DEVMODEW{};
        mode.dmSize = sizeof(mode);
    }
    return std::vector<int>(unique.begin(), unique.end());
}

bool adapter_is_primary(const std::wstring& device_name) {
    DISPLAY_DEVICEW device{};
    device.cb = sizeof(device);
    for (DWORD index = 0; EnumDisplayDevicesW(nullptr, index, &device, 0); ++index) {
        if (device_name == device.DeviceName) {
            return (device.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0;
        }
        device = DISPLAY_DEVICEW{};
        device.cb = sizeof(device);
    }
    return false;
}

// Queries display paths with the sizing/query race retried: a display
// arriving mid-call surfaces as ERROR_INSUFFICIENT_BUFFER and simply
// re-sizes. Vectors are trimmed to the returned counts so they can be
// submitted straight back to SetDisplayConfig.
bool query_display_config(DWORD flags, std::vector<DISPLAYCONFIG_PATH_INFO>& paths,
                          std::vector<DISPLAYCONFIG_MODE_INFO>& modes, std::string& error) {
    UINT32 path_count = 0;
    UINT32 mode_count = 0;
    LONG query_result = ERROR_SUCCESS;
    for (int attempt = 0; attempt < 4; ++attempt) {
        UINT32 sized_paths = 0;
        UINT32 sized_modes = 0;
        const LONG size_result = GetDisplayConfigBufferSizes(flags, &sized_paths, &sized_modes);
        if (size_result != ERROR_SUCCESS) {
            error =
                "could not query the display topology (code " + std::to_string(size_result) + ")";
            return false;
        }
        if (sized_paths == 0 || sized_modes == 0) {
            error = "no active display paths found";
            return false;
        }
        paths.assign(sized_paths, DISPLAYCONFIG_PATH_INFO{});
        modes.assign(sized_modes, DISPLAYCONFIG_MODE_INFO{});
        path_count = sized_paths;
        mode_count = sized_modes;
        query_result = QueryDisplayConfig(flags, &path_count, paths.data(), &mode_count,
                                          modes.data(), nullptr);
        if (query_result != ERROR_INSUFFICIENT_BUFFER) {
            break;
        }
    }
    if (query_result != ERROR_SUCCESS) {
        error = "could not query the display topology (code " + std::to_string(query_result) + ")";
        return false;
    }
    paths.resize(path_count);
    modes.resize(mode_count);
    return true;
}

}  // namespace

int parse_vdd_driver_index(const std::wstring& device_id) {
    std::wstring upper = device_id;
    std::transform(upper.begin(), upper.end(), upper.begin(), std::towupper);
    const size_t marker = upper.find(L"UID");
    if (marker == std::wstring::npos) {
        return -1;
    }
    size_t cursor = marker + 3;
    int uid = 0;
    bool have_digit = false;
    while (cursor < upper.size() && upper[cursor] >= L'0' && upper[cursor] <= L'9') {
        have_digit = true;
        uid = uid * 10 + (upper[cursor] - L'0');
        ++cursor;
    }
    if (!have_digit || uid < 0x100 || uid >= 0x110) {
        return -1;
    }
    return uid - 0x100;
}

// Rate for one virtual desktop, with the reason in the log.
// Measured live 2026-11-19: right after a VDD removal Windows can be
// re-applying its saved arrangement for the remaining monitors, and a VDD
// briefly lists no modes. Poll instead of failing the reload, against one
// deadline shared by the whole batch (2 s in total, not per display).
int settled_refresh_rate(const std::wstring& device_name, int width, int height, bool portrait,
                         int preferred, std::chrono::steady_clock::time_point deadline) {
    for (int waited = 0;; waited += 100) {
        const std::vector<int> offered = refresh_rates(device_name, width, height);
        // Listed is not always accepted. Without this test a refused 144 Hz
        // would fail the whole takeover where 60 Hz used to work.
        const int refresh = choose_accepted_refresh_rate(offered, preferred, [&](int rate) {
            DEVMODEW mode{};
            mode.dmSize = sizeof(mode);
            // The mode that will be staged: portrait is the rotated one.
            mode.dmPelsWidth = static_cast<DWORD>(portrait ? height : width);
            mode.dmPelsHeight = static_cast<DWORD>(portrait ? width : height);
            mode.dmDisplayFrequency = static_cast<DWORD>(rate);
            mode.dmDisplayOrientation = portrait ? DMDO_90 : DMDO_DEFAULT;
            mode.dmFields =
                DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_DISPLAYORIENTATION;
            const LONG tested = ChangeDisplaySettingsExW(device_name.c_str(), &mode, nullptr,
                                                         CDS_TEST, nullptr);
            if (tested != DISP_CHANGE_SUCCESSFUL) {
                std::printf("  %ls refresh: Windows refused %d Hz in the mode test (code %ld)\n",
                            device_name.c_str(), rate, tested);
            }
            return tested == DISP_CHANGE_SUCCESSFUL;
        });
        if (refresh != 0 || std::chrono::steady_clock::now() >= deadline) {
            if (refresh != 0 && waited > 0) {
                std::printf("  %ls listed its modes again after %d ms\n", device_name.c_str(), waited);
            }
            if (refresh != 0) {
                std::string rates;
                for (const int rate : offered) {
                    rates += (rates.empty() ? "" : "/") + std::to_string(rate);
                }
                const int nominal = nominal_refresh_rate(refresh);
                std::printf("  %ls refresh: target %d Hz -> %d Hz (%s; offers %s)\n",
                            device_name.c_str(), preferred, refresh,
                            nominal == preferred  ? "exact"
                            : nominal > preferred ? "target not available, next rate above"
                                                  : "target not available, highest rate below",
                            rates.c_str());
            }
            return refresh;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

int choose_refresh_rate(const std::vector<int>& available, int preferred) {
    if (available.empty()) {
        return 0;
    }
    if (std::find(available.begin(), available.end(), preferred) != available.end()) {
        return preferred;
    }
    int best_below = 0;
    int lowest_above = 0;
    for (int rate : available) {
        if (rate <= preferred) {
            best_below = std::max(best_below, rate);
        } else if (lowest_above == 0 || rate < lowest_above) {
            lowest_above = rate;
        }
    }
    return best_below != 0 ? best_below : lowest_above;
}

std::vector<VirtualDisplayInfo> enumerate_virtual_displays() {
    std::map<int, VirtualDisplayInfo> by_index;
    DISPLAY_DEVICEW adapter{};
    adapter.cb = sizeof(adapter);
    for (DWORD adapter_index = 0; EnumDisplayDevicesW(nullptr, adapter_index, &adapter, 0);
         ++adapter_index) {
        DISPLAY_DEVICEW monitor{};
        monitor.cb = sizeof(monitor);
        for (DWORD monitor_index = 0;
             EnumDisplayDevicesW(adapter.DeviceName, monitor_index, &monitor,
                                 EDD_GET_DEVICE_INTERFACE_NAME);
             ++monitor_index) {
            const std::wstring id = monitor.DeviceID;
            if (contains_case_insensitive(id, L"PSCCDD0")) {
                const int driver_index = parse_vdd_driver_index(id);
                if (driver_index >= 0) {
                    VirtualDisplayInfo info;
                    info.driver_index = driver_index;
                    info.device_name = adapter.DeviceName;
                    info.device_id = id;
                    info.adapter_flags = adapter.StateFlags;
                    info.monitor_flags = monitor.StateFlags;
                    info.active = (adapter.StateFlags & DISPLAY_DEVICE_ACTIVE) != 0 &&
                                  (monitor.StateFlags & DISPLAY_DEVICE_ACTIVE) != 0;
                    // Disconnects leave registry ghosts behind that carry the
                    // same UID as a freshly-connected display. The live entry
                    // always wins: a ghost name has no mode list and can never
                    // be configured.
                    const auto existing = by_index.find(driver_index);
                    if (existing == by_index.end() ||
                        (!existing->second.active && info.active)) {
                        by_index[driver_index] = std::move(info);
                    }
                }
            }
            monitor = DISPLAY_DEVICEW{};
            monitor.cb = sizeof(monitor);
        }
        adapter = DISPLAY_DEVICEW{};
        adapter.cb = sizeof(adapter);
    }
    std::vector<VirtualDisplayInfo> result;
    for (auto& entry : by_index) {
        result.push_back(std::move(entry.second));
    }
    return result;
}

bool wait_for_virtual_displays(const std::vector<int>& driver_indices, int timeout_ms,
                               const char* phase, std::vector<VirtualDisplayInfo>& displays,
                               std::string& error) {
    using Clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;
    const std::set<int> expected(driver_indices.begin(), driver_indices.end());
    const auto start = Clock::now();
    const auto deadline = start + std::chrono::milliseconds(timeout_ms);
    std::map<int, long long> first_active_ms;
    for (;;) {
        displays = enumerate_virtual_displays();
        const auto now = Clock::now();
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();
        std::set<int> found;
        for (const VirtualDisplayInfo& display : displays) {
            if (expected.contains(display.driver_index) && display.active &&
                !display.device_name.empty()) {
                found.insert(display.driver_index);
                first_active_ms.try_emplace(display.driver_index, elapsed);
            }
        }
        if (found == expected) {
            std::erase_if(displays, [&](const VirtualDisplayInfo& display) {
                return !expected.contains(display.driver_index);
            });
            std::printf("  VDD wait (%s): ready in %lld ms", phase, elapsed);
            for (const auto& [index, first_ms] : first_active_ms) {
                std::printf(" [%d]=%lld ms", index, first_ms);
            }
            std::printf("\n");
            return true;
        }
        if (now >= deadline) {
            std::printf("  VDD wait (%s): timed out after %lld ms\n", phase, elapsed);
            for (int index : expected) {
                const auto entry = std::find_if(displays.begin(), displays.end(),
                    [index](const VirtualDisplayInfo& info) { return info.driver_index == index; });
                const bool present = entry != displays.end();
                std::printf("  VDD[%d]: found=%s device=%ls adapter_flags=0x%08lx "
                            "monitor_flags=0x%08lx active=%s elapsed_ms=%lld\n",
                            index, present ? "yes" : "no",
                            present && !entry->device_name.empty() ? entry->device_name.c_str() : L"-",
                            present ? entry->adapter_flags : 0UL,
                            present ? entry->monitor_flags : 0UL,
                            present && entry->active ? "yes" : "no", elapsed);
            }
            break;
        }
        std::this_thread::sleep_until(std::min(deadline, now + 100ms));
    }
    error = std::string("timed out waiting for active Parsec virtual displays (") + phase + ")";
    return false;
}

std::map<int, std::wstring> active_virtual_display_names(
    const std::vector<VirtualDisplayInfo>& displays) {
    std::map<int, std::wstring> names;
    for (const auto& display : displays) {
        if (display.active && !display.device_name.empty()) {
            names.emplace(display.driver_index, display.device_name);
        }
    }
    return names;
}

bool wait_for_no_virtual_displays(int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    do {
        bool any_active = false;
        for (const VirtualDisplayInfo& display : enumerate_virtual_displays()) {
            if (display.active) {
                any_active = true;
                break;
            }
        }
        if (!any_active) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

namespace {

// Lexicographic "closest to straight ahead": |yaw|, then |pitch|, then driver.
bool nearer_forward(const ScreenPlacement& a, const ScreenPlacement& b) {
    const float ay = std::fabs(a.yaw_deg);
    const float by = std::fabs(b.yaw_deg);
    if (ay != by) return ay < by;
    const float ap = std::fabs(a.pitch_deg);
    const float bp = std::fabs(b.pitch_deg);
    if (ap != bp) return ap < bp;
    return a.driver_index < b.driver_index;
}

bool nearer_level(const ScreenPlacement& a, const ScreenPlacement& b) {
    const float ap = std::fabs(a.pitch_deg);
    const float bp = std::fabs(b.pitch_deg);
    if (ap != bp) return ap < bp;
    return a.driver_index < b.driver_index;
}

// Groups screens into desktop columns. Screens share a column when their yaws
// are within half the narrower screen's angular width of the column's first
// screen AND they are vertically separated from every member (pitch apart by
// at least half the shorter screen's angular height). Visually overlapping
// screens therefore stay side by side. Every eligible column is considered,
// not only the newest one (a narrow screen between two stacked screens must
// not split the stack); the nearest anchor yaw wins, ties to the earlier
// column. Columns come out in ascending anchor yaw; members keep ascending
// pitch.
std::vector<std::vector<ScreenPlacement>> group_columns(std::vector<ScreenPlacement> screens) {
    // Canonical yaw in (-180, 180]: -180 and +180 deg are the same direction
    // and must group identically (the column order below uses the same range).
    for (ScreenPlacement& screen : screens) {
        screen.yaw_deg = std::remainder(screen.yaw_deg, 360.0f);
        if (screen.yaw_deg <= -180.0f) screen.yaw_deg += 360.0f;
    }
    std::sort(screens.begin(), screens.end(), [](const auto& a, const auto& b) {
        if (a.yaw_deg != b.yaw_deg) return a.yaw_deg < b.yaw_deg;
        return a.driver_index < b.driver_index;
    });
    std::vector<std::vector<ScreenPlacement>> columns;
    for (const ScreenPlacement& screen : screens) {
        std::vector<ScreenPlacement>* target = nullptr;
        float target_distance = 0.0f;
        for (auto& column : columns) {
            const ScreenPlacement& anchor = column.front();
            // Wrapped: 179 and -179 deg are 2 deg apart, not 358.
            const float distance =
                std::fabs(std::remainder(screen.yaw_deg - anchor.yaw_deg, 360.0f));
            const float half_width = 0.5f * std::min(anchor.width_deg, screen.width_deg);
            bool separated = distance < half_width;
            for (const ScreenPlacement& member : column) {
                const float half_height = 0.5f * std::min(member.height_deg, screen.height_deg);
                separated = separated && std::fabs(screen.pitch_deg - member.pitch_deg) >= half_height;
            }
            if (separated && (target == nullptr || distance < target_distance)) {
                target = &column;
                target_distance = distance;
            }
        }
        if (target != nullptr) {
            target->push_back(screen);
        } else {
            columns.push_back({screen});
        }
    }
    for (auto& column : columns) {
        std::sort(column.begin(), column.end(), [](const auto& a, const auto& b) {
            if (a.pitch_deg != b.pitch_deg) return a.pitch_deg < b.pitch_deg;
            return a.driver_index < b.driver_index;
        });
    }
    return columns;
}

}  // namespace

int select_center_driver(const std::vector<ScreenPlacement>& screens) {
    // The primary is the most level screen of the column nearest straight
    // ahead, so a screen stacked above the centre never steals the origin.
    const auto columns = group_columns(screens);
    const ScreenPlacement* best = nullptr;
    for (const auto& column : columns) {
        const ScreenPlacement& base = *std::min_element(column.begin(), column.end(), nearer_level);
        if (best == nullptr || nearer_forward(base, *best)) {
            best = &base;
        }
    }
    return best == nullptr ? -1 : best->driver_index;
}

namespace {

struct ColumnArrangement {
    std::vector<std::vector<ScreenPlacement>> columns;  // left to right
    std::vector<size_t> bases;                         // base row per column
    size_t center_column = 0;
};

// Groups and orders the columns exactly as the planner lays them out.
ColumnArrangement arrange_columns(const std::vector<ScreenPlacement>& screens, int center_driver) {
    ColumnArrangement arrangement;
    auto& columns = arrangement.columns;
    columns = group_columns(screens);
    // Order columns by their base (most level) screen's yaw relative to the
    // centre's column, wrapped into (-180, 180]: +180 and -180 deg encode the
    // same direction, and a stack must not change sides with the encoding.
    // For layouts that do not straddle the seam this is the raw yaw order.
    float center_yaw = 0.0f;
    for (const auto& column : columns) {
        for (const ScreenPlacement& member : column) {
            if (member.driver_index == center_driver) {
                center_yaw = std::min_element(column.begin(), column.end(), nearer_level)->yaw_deg;
            }
        }
    }
    const auto relative_yaw = [&](const std::vector<ScreenPlacement>& column) {
        float offset = std::remainder(
            std::min_element(column.begin(), column.end(), nearer_level)->yaw_deg - center_yaw,
            360.0f);
        if (offset <= -180.0f) offset += 360.0f;
        return offset;
    };
    std::stable_sort(columns.begin(), columns.end(), [&](const auto& a, const auto& b) {
        return relative_yaw(a) < relative_yaw(b);
    });
    for (size_t c = 0; c < columns.size(); ++c) {
        for (const ScreenPlacement& member : columns[c]) {
            if (member.driver_index == center_driver) arrangement.center_column = c;
        }
    }
    // Row 0 of each column is the centre itself in its column, else the most
    // level screen, so every column's base row lines up with the primary.
    arrangement.bases.assign(columns.size(), 0);
    for (size_t c = 0; c < columns.size(); ++c) {
        const auto& column = columns[c];
        arrangement.bases[c] = static_cast<size_t>(
            std::min_element(column.begin(), column.end(), nearer_level) - column.begin());
        for (size_t r = 0; r < column.size(); ++r) {
            if (column[r].driver_index == center_driver) arrangement.bases[c] = r;
        }
    }
    return arrangement;
}

}  // namespace

std::vector<int> workspace_base_row(const std::vector<ScreenPlacement>& screens,
                                    int center_driver) {
    const ColumnArrangement arrangement = arrange_columns(screens, center_driver);
    std::vector<int> row;
    for (size_t c = 0; c < arrangement.columns.size(); ++c) {
        row.push_back(arrangement.columns[c][arrangement.bases[c]].driver_index);
    }
    return row;
}

std::vector<PlannedDesktop> plan_workspace_desktops(const std::vector<ScreenPlacement>& screens,
                                                    int center_driver, int width, int height) {
    const ColumnArrangement arrangement = arrange_columns(screens, center_driver);
    const auto& columns = arrangement.columns;
    const auto& bases = arrangement.bases;
    const size_t center_column = arrangement.center_column;
    // Per-display extents: a portrait desktop is the landscape base mode rotated.
    const auto extent_w = [&](const ScreenPlacement& s) { return s.portrait ? height : width; };
    const auto extent_h = [&](const ScreenPlacement& s) { return s.portrait ? width : height; };
    std::vector<int> column_widths(columns.size(), 0);
    for (size_t c = 0; c < columns.size(); ++c) {
        for (const ScreenPlacement& member : columns[c]) {
            column_widths[c] = std::max(column_widths[c], extent_w(member));
        }
    }
    // Base x relative to its column's left edge (members centre on the base).
    const auto base_offset = [&](size_t c) {
        return (column_widths[c] - extent_w(columns[c][bases[c]])) / 2;
    };
    // The centre desktop sits at (0,0); every base row is vertically centred
    // on its centre line.
    const int center_height =
        columns.empty() ? height : extent_h(columns[center_column][bases[center_column]]);
    // Column left edges: the centre column is placed so its base lands at
    // x = 0; the others abut outward by their (widest-member) widths.
    std::vector<int> column_left(columns.size(), 0);
    if (!columns.empty()) {
        column_left[center_column] = -base_offset(center_column);
        for (size_t c = center_column + 1; c < columns.size(); ++c) {
            column_left[c] = column_left[c - 1] + column_widths[c - 1];
        }
        for (size_t c = center_column; c-- > 0;) {
            column_left[c] = column_left[c + 1] - column_widths[c];
        }
    }
    std::map<int, PlannedDesktop> position;  // driver -> desktop
    for (size_t c = 0; c < columns.size(); ++c) {
        const auto& column = columns[c];
        const size_t base = bases[c];
        const int base_x = column_left[c] + base_offset(c);
        const int base_w = extent_w(column[base]);
        std::vector<int> ys(column.size(), 0);
        ys[base] = (center_height - extent_h(column[base])) / 2;
        // Higher pitch (looking up) is above: negative Windows y, cumulative
        // heights.
        for (size_t r = base + 1; r < column.size(); ++r) {
            ys[r] = ys[r - 1] - extent_h(column[r]);
        }
        for (size_t r = base; r-- > 0;) {
            ys[r] = ys[r + 1] + extent_h(column[r + 1]);
        }
        for (size_t r = 0; r < column.size(); ++r) {
            PlannedDesktop desktop;
            desktop.driver_index = column[r].driver_index;
            desktop.width = extent_w(column[r]);
            desktop.height = extent_h(column[r]);
            desktop.portrait = column[r].portrait;
            desktop.x = base_x + (base_w - desktop.width) / 2;
            desktop.y = ys[r];
            position[desktop.driver_index] = desktop;
        }
    }
    std::vector<PlannedDesktop> planned;
    planned.reserve(screens.size());
    for (const ScreenPlacement& screen : screens) {
        const auto found = position.find(screen.driver_index);
        if (found != position.end()) {
            planned.push_back(found->second);
        } else {
            PlannedDesktop desktop;
            desktop.driver_index = screen.driver_index;
            planned.push_back(desktop);
        }
    }
    return planned;
}

bool desktops_tile_seamlessly(const std::vector<PlannedDesktop>& desktops, std::string& reason,
                              const std::vector<int>& base_row) {
    reason.clear();
    // The base row must be one unbroken strip: neighbouring bases share a
    // vertical edge of positive length. Connectivity through a stacked row
    // could otherwise hide a gap between two bases (a portrait base under a
    // wide stacked screen leaves 420 px between it and the next base).
    const auto find_desktop = [&](int driver) -> const PlannedDesktop* {
        for (const PlannedDesktop& desktop : desktops) {
            if (desktop.driver_index == driver) return &desktop;
        }
        return nullptr;
    };
    for (size_t i = 1; i < base_row.size(); ++i) {
        const PlannedDesktop* left = find_desktop(base_row[i - 1]);
        const PlannedDesktop* right = find_desktop(base_row[i]);
        if (left == nullptr || right == nullptr) continue;
        const bool abut = left->x + left->width == right->x && left->y < right->y + right->height &&
                          right->y < left->y + left->height;
        if (!abut) {
            reason = "virtual desktops " + std::to_string(left->driver_index) + " and " +
                     std::to_string(right->driver_index) +
                     " are neighbours in the main row but do not touch (a gap of " +
                     std::to_string(right->x - (left->x + left->width)) +
                     " px; a stacked screen is wider than the screen below it)";
            return false;
        }
    }
    const auto overlaps = [](const PlannedDesktop& a, const PlannedDesktop& b) {
        return a.x < b.x + b.width && b.x < a.x + a.width && a.y < b.y + b.height &&
               b.y < a.y + a.height;
    };
    const auto share_edge = [](const PlannedDesktop& a, const PlannedDesktop& b) {
        const bool vertical_edge = a.x + a.width == b.x || b.x + b.width == a.x;
        const bool vertical_overlap = a.y < b.y + b.height && b.y < a.y + a.height;
        const bool horizontal_edge = a.y + a.height == b.y || b.y + b.height == a.y;
        const bool horizontal_overlap = a.x < b.x + b.width && b.x < a.x + a.width;
        return (vertical_edge && vertical_overlap) || (horizontal_edge && horizontal_overlap);
    };
    for (size_t i = 0; i < desktops.size(); ++i) {
        for (size_t j = i + 1; j < desktops.size(); ++j) {
            if (overlaps(desktops[i], desktops[j])) {
                reason = "virtual desktops " + std::to_string(desktops[i].driver_index) + " and " +
                         std::to_string(desktops[j].driver_index) + " overlap";
                return false;
            }
        }
    }
    if (desktops.empty()) return true;
    std::vector<bool> reached(desktops.size(), false);
    std::vector<size_t> frontier{0};
    reached[0] = true;
    while (!frontier.empty()) {
        const size_t current = frontier.back();
        frontier.pop_back();
        for (size_t j = 0; j < desktops.size(); ++j) {
            if (!reached[j] && share_edge(desktops[current], desktops[j])) {
                reached[j] = true;
                frontier.push_back(j);
            }
        }
    }
    for (size_t i = 0; i < desktops.size(); ++i) {
        if (!reached[i]) {
            reason = "virtual desktop " + std::to_string(desktops[i].driver_index) +
                     " shares no edge with the rest of the workspace (a gap)";
            return false;
        }
    }
    return true;
}

ReadbackVerdict classify_display_readback(const DisplayReadback& planned,
                                          const DisplayReadback& actual) {
    if (actual.width != planned.width || actual.height != planned.height ||
        actual.orientation != planned.orientation || actual.primary != planned.primary) {
        return ReadbackVerdict::Mismatch;
    }
    if (actual.x != planned.x || actual.y != planned.y) return ReadbackVerdict::PositionOnly;
    return ReadbackVerdict::Match;
}

DEVMODEW build_virtual_desktop_mode(const PlannedDesktop& desktop, int refresh_hz) {
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    mode.dmPelsWidth = static_cast<DWORD>(desktop.width);
    mode.dmPelsHeight = static_cast<DWORD>(desktop.height);
    mode.dmDisplayFrequency = static_cast<DWORD>(refresh_hz);
    mode.dmPosition.x = static_cast<LONG>(desktop.x);
    mode.dmPosition.y = static_cast<LONG>(desktop.y);
    mode.dmDisplayOrientation = desktop.portrait ? DMDO_90 : DMDO_DEFAULT;
    mode.dmFields =
        DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_POSITION | DM_DISPLAYORIENTATION;
    return mode;
}

RECT center_desktop_rect(const std::vector<ConfiguredDisplay>& displays) {
    RECT rect{0, 0, 1920, 1080};
    for (const ConfiguredDisplay& display : displays) {
        if (display.x == 0 && display.y == 0 && display.width > 0 && display.height > 0) {
            rect.right = display.width;
            rect.bottom = display.height;
            break;
        }
    }
    return rect;
}


std::wstring select_internal_display(
    const std::vector<std::tuple<std::wstring, bool, bool>>& displays) {
    std::wstring first_internal;
    for (const auto& [name, internal, primary] : displays) {
        if (!internal) {
            continue;
        }
        if (primary) {
            return name;
        }
        if (first_internal.empty()) {
            first_internal = name;
        }
    }
    return first_internal;
}

bool display_rects_intersect(int ax, int ay, int aw, int ah, int bx, int by, int bw, int bh) {
    return ax < bx + bw && bx < ax + aw && ay < by + bh && by < ay + ah;
}

std::vector<PlannedAside> plan_aside_moves(
    const std::vector<DisplayModeSnapshot>& snapshots,
    const std::vector<PlannedDesktop>& slots, const std::set<std::wstring>& vdd_devices) {
    int base_x = 0;
    for (const DisplayModeSnapshot& snapshot : snapshots) {
        // Virtual displays are being re-staged into the slots, so their
        // current positions say nothing about where free space starts: a
        // just-added one can still sit where Windows dropped it, far right,
        // and counting it would stage the aside past a gap.
        if (vdd_devices.contains(snapshot.device_name)) {
            continue;
        }
        base_x = std::max(base_x, static_cast<int>(snapshot.mode.dmPosition.x) +
                                        static_cast<int>(snapshot.mode.dmPelsWidth));
    }
    for (const PlannedDesktop& slot : slots) {
        base_x = std::max(base_x, slot.x + slot.width);
    }
    const auto needs_aside = [&](const DisplayModeSnapshot& snapshot) {
        if (vdd_devices.contains(snapshot.device_name)) {
            return false;
        }
        if (snapshot.primary) {
            return true;
        }
        const int x = static_cast<int>(snapshot.mode.dmPosition.x);
        const int y = static_cast<int>(snapshot.mode.dmPosition.y);
        const int w = static_cast<int>(snapshot.mode.dmPelsWidth);
        const int h = static_cast<int>(snapshot.mode.dmPelsHeight);
        for (const PlannedDesktop& slot : slots) {
            if (display_rects_intersect(x, y, w, h, slot.x, slot.y, slot.width, slot.height)) {
                return true;
            }
        }
        return false;
    };
    std::vector<PlannedAside> moves;
    int cursor = base_x;
    for (bool want_primary : {true, false}) {
        for (const DisplayModeSnapshot& snapshot : snapshots) {
            if (snapshot.primary != want_primary || !needs_aside(snapshot)) {
                continue;
            }
            PlannedAside move;
            move.device_name = snapshot.device_name;
            move.x = cursor;
            move.y = 0;
            cursor += static_cast<int>(snapshot.mode.dmPelsWidth);
            moves.push_back(std::move(move));
        }
    }
    return moves;
}

RECT migrate_window_rect(const RECT& window, const RECT& from, const RECT& to) {
    const int width = static_cast<int>(window.right - window.left);
    const int height = static_cast<int>(window.bottom - window.top);
    int x = static_cast<int>(to.left + (window.left - from.left));
    int y = static_cast<int>(to.top + (window.top - from.top));
    const int bound_w = static_cast<int>(to.right - to.left);
    const int bound_h = static_cast<int>(to.bottom - to.top);
    if (width >= bound_w) {
        x = static_cast<int>(to.left);
    } else {
        x = (std::max)(static_cast<int>(to.left), (std::min)(x, static_cast<int>(to.right - width)));
    }
    if (height >= bound_h) {
        y = static_cast<int>(to.top);
    } else {
        y = (std::max)(static_cast<int>(to.top),
                       (std::min)(y, static_cast<int>(to.bottom - height)));
    }
    RECT out{};
    out.left = x;
    out.top = y;
    out.right = x + width;
    out.bottom = y + height;
    return out;
}

namespace {

struct WindowSnapshotContext {
    RECT laptop{};
    std::vector<MigratedWindow>* out = nullptr;
};

// Top-level, non-shell, non-transient: the windows the migration owns. The
// visibility/minimized state is checked by each caller (the repair passes
// deliberately handle minimized windows).
bool window_is_managed(HWND hwnd) {
    if (GetAncestor(hwnd, GA_ROOT) != hwnd) {
        return false;
    }
    wchar_t klass[64]{};
    if (GetClassNameW(hwnd, klass, static_cast<int>(std::size(klass))) > 0) {
        if (wcscmp(klass, L"Shell_TrayWnd") == 0 || wcscmp(klass, L"Shell_SecondaryTrayWnd") == 0 ||
            wcscmp(klass, L"Progman") == 0 || wcscmp(klass, L"WorkerW") == 0) {
            return false;
        }
    }
    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    return (style & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) == 0;
}

BOOL CALLBACK snapshot_window_proc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<WindowSnapshotContext*>(lParam);
    if (IsWindowVisible(hwnd) == FALSE || IsIconic(hwnd) != FALSE) {
        return TRUE;
    }
    if (!window_is_managed(hwnd)) {
        return TRUE;
    }
    RECT rect{};
    if (GetWindowRect(hwnd, &rect) == FALSE) {
        return TRUE;
    }
    if (rect.right <= rect.left || rect.bottom <= rect.top) {
        return TRUE;
    }
    if (!display_rects_intersect(
            static_cast<int>(rect.left), static_cast<int>(rect.top),
            static_cast<int>(rect.right - rect.left), static_cast<int>(rect.bottom - rect.top),
            static_cast<int>(ctx->laptop.left), static_cast<int>(ctx->laptop.top),
            static_cast<int>(ctx->laptop.right - ctx->laptop.left),
            static_cast<int>(ctx->laptop.bottom - ctx->laptop.top))) {
        return TRUE;
    }
    MigratedWindow entry;
    entry.hwnd = hwnd;
    entry.home = rect;
    entry.zoomed = IsZoomed(hwnd) != FALSE;
    ctx->out->push_back(entry);
    return TRUE;
}

// Bounded unminimize+unmaximize: ShowWindow restores one step per call (a
// minimized-maximized window lands maximized first), and a hung window never
// settles, so cap the iterations and report honestly.
bool restore_window_state(HWND hwnd) {
    for (int i = 0; i < 3 && (IsIconic(hwnd) != FALSE || IsZoomed(hwnd) != FALSE); ++i) {
        ShowWindow(hwnd, SW_RESTORE);
    }
    return IsIconic(hwnd) == FALSE && IsZoomed(hwnd) == FALSE;
}

bool move_recorded_window(HWND hwnd, const RECT& target, bool was_zoomed) {
    if (IsWindow(hwnd) == FALSE) {
        return false;
    }
    // No minimized skip: SetWindowPos on an iconic window returns success
    // while ignoring the position, which would count a window that never
    // moved. Settle it to normal first so the move below is effective.
    if (!restore_window_state(hwnd)) {
        return false;
    }
    const int width = static_cast<int>(target.right - target.left);
    const int height = static_cast<int>(target.bottom - target.top);
    if (SetWindowPos(hwnd, nullptr, static_cast<int>(target.left), static_cast<int>(target.top),
                     width, height, SWP_NOZORDER | SWP_NOACTIVATE) == FALSE) {
        return false;
    }
    if (was_zoomed) {
        ShowWindow(hwnd, SW_MAXIMIZE);
    }
    return true;
}

struct IconicSnapshotContext {
    std::set<HWND>* out = nullptr;
};

BOOL CALLBACK iconic_snapshot_proc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<IconicSnapshotContext*>(lParam);
    if (IsIconic(hwnd) != FALSE) {
        ctx->out->insert(hwnd);
    }
    return TRUE;
}

BOOL CALLBACK monitor_hit_proc(HMONITOR monitor, HDC /*dc*/, LPRECT /*clip*/, LPARAM lParam) {
    const auto* rect = reinterpret_cast<const RECT*>(lParam);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(monitor, &info) == FALSE) {
        return TRUE;
    }
    if (display_rects_intersect(
            static_cast<int>(rect->left), static_cast<int>(rect->top),
            static_cast<int>(rect->right - rect->left), static_cast<int>(rect->bottom - rect->top),
            static_cast<int>(info.rcMonitor.left), static_cast<int>(info.rcMonitor.top),
            static_cast<int>(info.rcMonitor.right - info.rcMonitor.left),
            static_cast<int>(info.rcMonitor.bottom - info.rcMonitor.top))) {
        return FALSE;
    }
    return TRUE;
}

// True when the rect touches any live display right now (no cache: the set is
// mid-churn during the repairs).
bool rect_hits_live_displays(const RECT& rect) {
    if (rect.right <= rect.left || rect.bottom <= rect.top) {
        return false;
    }
    return EnumDisplayMonitors(nullptr, nullptr, monitor_hit_proc,
                               reinterpret_cast<LPARAM>(&rect)) == FALSE;
}

bool window_normal_rect(HWND hwnd, RECT& out) {
    WINDOWPLACEMENT placement{};
    placement.length = sizeof(placement);
    if (GetWindowPlacement(hwnd, &placement) == FALSE) {
        return false;
    }
    out.left = placement.rcNormalPosition.left;
    out.top = placement.rcNormalPosition.top;
    out.right = placement.rcNormalPosition.right;
    out.bottom = placement.rcNormalPosition.bottom;
    return true;
}

struct WaveRepairContext {
    const std::set<HWND>* was_iconic = nullptr;
    const std::set<HWND>* recorded = nullptr;
    std::set<HWND>* repaired_set = nullptr;
    RECT laptop_home{};
    int repaired = 0;
};

BOOL CALLBACK wave_repair_proc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<WaveRepairContext*>(lParam);
    if (IsIconic(hwnd) == FALSE || ctx->recorded->contains(hwnd) || !window_is_managed(hwnd)) {
        return TRUE;
    }
    // Pre-iconic is only an exclusion when the window hides on-screen (a
    // deliberate minimize): an off-screen normal rect means a wave victim a
    // previous pass missed (aside/dead-display coords), which is repaired.
    // Without this the record skips them (iconic) and the repair skips them
    // (pre-iconic) forever, stranding one more window per run.
    if (ctx->was_iconic->contains(hwnd)) {
        RECT normal{};
        if (!window_normal_rect(hwnd, normal) || rect_hits_live_displays(normal)) {
            return TRUE;
        }
    }
    if (!restore_window_state(hwnd)) {
        return TRUE;
    }
    // Newly-minimized and not ours: restore in place, clamped onto the laptop
    // when the wave orphaned it off-screen (a from==to map is clamp-only).
    // Zoom is not recovered here (unstored for unrecorded windows); one click.
    WINDOWPLACEMENT placement{};
    placement.length = sizeof(placement);
    if (GetWindowPlacement(hwnd, &placement) == FALSE) {
        return TRUE;
    }
    RECT home{};
    home.left = placement.rcNormalPosition.left;
    home.top = placement.rcNormalPosition.top;
    home.right = placement.rcNormalPosition.right;
    home.bottom = placement.rcNormalPosition.bottom;
    const RECT target = migrate_window_rect(home, ctx->laptop_home, ctx->laptop_home);
    const int width = static_cast<int>(target.right - target.left);
    const int height = static_cast<int>(target.bottom - target.top);
    if (SetWindowPos(hwnd, nullptr, static_cast<int>(target.left), static_cast<int>(target.top),
                     width, height, SWP_NOZORDER | SWP_NOACTIVATE) == FALSE) {
        return TRUE;
    }
    ++ctx->repaired;
    ctx->repaired_set->insert(hwnd);
    return TRUE;
}

}  // namespace

void snapshot_laptop_windows(const RECT& laptop_rect, std::vector<MigratedWindow>& out) {
    WindowSnapshotContext ctx;
    ctx.laptop = laptop_rect;
    ctx.out = &out;
    EnumWindows(snapshot_window_proc, reinterpret_cast<LPARAM>(&ctx));
}

int place_windows_on_center(const std::vector<MigratedWindow>& windows, const RECT& from_rect,
                            const RECT& center_rect) {
    int moved = 0;
    for (const MigratedWindow& entry : windows) {
        if (IsIconic(entry.hwnd) != FALSE) {
            continue;  // Unexpected before the detach; the repair maps from home.
        }
        RECT current{};
        if (GetWindowRect(entry.hwnd, &current) == FALSE) {
            continue;
        }
        if (move_recorded_window(entry.hwnd, migrate_window_rect(current, from_rect, center_rect),
                                 entry.zoomed)) {
            ++moved;
        }
    }
    return moved;
}

int restore_windows_home(const std::vector<MigratedWindow>& windows) {
    int moved = 0;
    for (const MigratedWindow& entry : windows) {
        if (move_recorded_window(entry.hwnd, entry.home, entry.zoomed)) {
            ++moved;
        }
    }
    return moved;
}

void snapshot_iconic_windows(std::set<HWND>& out) {
    IconicSnapshotContext ctx;
    ctx.out = &out;
    EnumWindows(iconic_snapshot_proc, reinterpret_cast<LPARAM>(&ctx));
}

int repair_takeover_wave(const std::vector<MigratedWindow>& windows, const RECT& laptop_home,
                         const RECT& center_rect, int timeout_ms) {
    std::set<HWND> repaired_all;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    int quiet = 0;
    while (quiet < 3 && std::chrono::steady_clock::now() < deadline) {
        int repaired = 0;
        for (const MigratedWindow& entry : windows) {
            if (IsWindow(entry.hwnd) == FALSE || IsIconic(entry.hwnd) == FALSE) {
                continue;
            }
            if (move_recorded_window(entry.hwnd,
                                     migrate_window_rect(entry.home, laptop_home, center_rect),
                                     entry.zoomed)) {
                ++repaired;
                repaired_all.insert(entry.hwnd);
            }
        }
        if (repaired == 0) {
            ++quiet;
        } else {
            quiet = 0;
        }
        if (quiet < 3) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    }
    return static_cast<int>(repaired_all.size());
}

int repair_restore_wave(const std::vector<MigratedWindow>& windows, const std::set<HWND>& was_iconic,
                        const RECT& laptop_home, int timeout_ms) {
    std::set<HWND> recorded;
    for (const MigratedWindow& entry : windows) {
        recorded.insert(entry.hwnd);
    }
    std::set<HWND> repaired_all;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    int quiet = 0;
    while (quiet < 3 && std::chrono::steady_clock::now() < deadline) {
        int repaired = 0;
        for (const MigratedWindow& entry : windows) {
            if (IsWindow(entry.hwnd) != FALSE && IsIconic(entry.hwnd) != FALSE &&
                move_recorded_window(entry.hwnd, entry.home, entry.zoomed)) {
                ++repaired;
                repaired_all.insert(entry.hwnd);
            }
        }
        WaveRepairContext ctx;
        ctx.was_iconic = &was_iconic;
        ctx.recorded = &recorded;
        ctx.laptop_home = laptop_home;
        ctx.repaired_set = &repaired_all;
        EnumWindows(wave_repair_proc, reinterpret_cast<LPARAM>(&ctx));
        repaired += ctx.repaired;
        if (repaired == 0) {
            ++quiet;
        } else {
            quiet = 0;
        }
        if (quiet < 3) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    }
    return static_cast<int>(repaired_all.size());
}

bool snapshot_attached_displays(std::vector<DisplayModeSnapshot>& snapshots, std::string& error) {
    std::vector<DisplayModeSnapshot> candidate;
    DISPLAY_DEVICEW device{};
    device.cb = sizeof(device);
    for (DWORD index = 0; EnumDisplayDevicesW(nullptr, index, &device, 0); ++index) {
        if ((device.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) == 0) {
            device = DISPLAY_DEVICEW{};
            device.cb = sizeof(device);
            continue;
        }
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        if (!EnumDisplaySettingsExW(device.DeviceName, ENUM_CURRENT_SETTINGS, &mode, 0)) {
            error = "could not snapshot the current display modes";
            return false;
        }
        DisplayModeSnapshot snapshot;
        snapshot.device_name = device.DeviceName;
        DISPLAY_DEVICEW monitor{};
        monitor.cb = sizeof(monitor);
        if (EnumDisplayDevicesW(device.DeviceName, 0, &monitor, 0)) {
            snapshot.monitor_id = monitor.DeviceID;
        }
        snapshot.mode = mode;
        snapshot.primary = (device.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0;
        candidate.push_back(std::move(snapshot));
        device = DISPLAY_DEVICEW{};
        device.cb = sizeof(device);
    }
    if (candidate.empty()) {
        error = "no attached displays found to snapshot";
        return false;
    }
    snapshots = std::move(candidate);
    return true;
}

bool is_display_attached(const std::wstring& device_name) {
    DISPLAY_DEVICEW device{};
    device.cb = sizeof(device);
    for (DWORD index = 0; EnumDisplayDevicesW(nullptr, index, &device, 0); ++index) {
        if (device_name == device.DeviceName) {
            return (device.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;
        }
        device = DISPLAY_DEVICEW{};
        device.cb = sizeof(device);
    }
    return false;
}

std::vector<std::pair<std::wstring, std::wstring>> live_device_identities() {
    std::vector<std::pair<std::wstring, std::wstring>> attached;
    std::vector<std::pair<std::wstring, std::wstring>> detached;
    DISPLAY_DEVICEW device{};
    device.cb = sizeof(device);
    for (DWORD index = 0; EnumDisplayDevicesW(nullptr, index, &device, 0); ++index) {
        DISPLAY_DEVICEW monitor{};
        monitor.cb = sizeof(monitor);
        std::wstring id;
        if (EnumDisplayDevicesW(device.DeviceName, 0, &monitor, 0)) {
            id = monitor.DeviceID;
        }
        if (!id.empty()) {
            if ((device.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0) {
                attached.emplace_back(device.DeviceName, id);
            } else {
                detached.emplace_back(device.DeviceName, id);
            }
        }
        device = DISPLAY_DEVICEW{};
        device.cb = sizeof(device);
    }
    // Attached first: a ghost twin of a live display must not shadow it.
    attached.insert(attached.end(), detached.begin(), detached.end());
    return attached;
}

std::wstring active_display_signature() {
    std::wstring text;
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR monitor, HDC, LPRECT, LPARAM data) -> BOOL {
            MONITORINFOEXW info{};
            info.cbSize = sizeof(info);
            const bool known = GetMonitorInfoW(monitor, &info) != FALSE;
            DEVMODEW mode{};
            mode.dmSize = sizeof(mode);
            if (known) EnumDisplaySettingsExW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode, 0);
            const RECT& r = info.rcMonitor;
            wchar_t line[128];
            swprintf_s(line, L"%p %.32ls %ld,%ld,%ld,%ld %lu Hz\n", static_cast<void*>(monitor),
                       info.szDevice, r.left, r.top, r.right, r.bottom, mode.dmDisplayFrequency);
            reinterpret_cast<std::wstring*>(data)->append(line);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&text));
    return text;
}

std::wstring resolve_live_device_name(
    const std::vector<std::pair<std::wstring, std::wstring>>& live_devices,
    const std::wstring& snapshot_name, const std::wstring& snapshot_id) {
    if (!snapshot_id.empty()) {
        for (const auto& [name, id] : live_devices) {
            if (!id.empty() && id == snapshot_id) {
                return name;
            }
        }
    }
    return snapshot_name;
}

void strip_display_frequency(DEVMODEW& mode) {
    mode.dmFields &= static_cast<DWORD>(~DM_DISPLAYFREQUENCY);
    mode.dmDisplayFrequency = 0;
}

bool find_internal_display(std::wstring& device_name, std::string& error) {
    device_name.clear();
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (!query_display_config(QDC_ONLY_ACTIVE_PATHS, paths, modes, error)) {
        return false;
    }
    std::vector<std::tuple<std::wstring, bool, bool>> candidates;
    for (size_t i = 0; i < paths.size(); ++i) {
        const DISPLAYCONFIG_PATH_INFO& path = paths[i];
        if ((path.flags & DISPLAYCONFIG_PATH_ACTIVE) == 0) {
            continue;
        }
        DISPLAYCONFIG_SOURCE_DEVICE_NAME name{};
        name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        name.header.size = sizeof(name);
        name.header.adapterId = path.sourceInfo.adapterId;
        name.header.id = path.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS) {
            continue;
        }
        const bool internal =
            path.targetInfo.outputTechnology == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL;
        candidates.emplace_back(name.viewGdiDeviceName, internal,
                                adapter_is_primary(name.viewGdiDeviceName));
    }
    device_name = select_internal_display(candidates);
    return true;
}

namespace {

std::set<std::wstring> virtual_device_names() {
    std::set<std::wstring> names;
    for (const VirtualDisplayInfo& display : enumerate_virtual_displays()) {
        if (!display.device_name.empty()) {
            names.insert(display.device_name);
        }
    }
    return names;
}

// Polls for an expected attach state after a mode commit. The commit itself
// is synchronous, but a bounded re-check keeps a transient enumeration lag
// from failing a takeover or a restore. A device that no longer enumerates
// counts as detached.
bool wait_for_attach_state(const std::wstring& device_name, bool attached) {
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (is_display_attached(device_name) == attached) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return false;
}

LONG commit_display_changes() {
    return ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr);
}

// True when the display currently reports the expected geometry (and, when
// asked, the expected primary flag). Single shot; the waiter below polls it.
// A rotation is part of the mode: the orientation must match too (a portrait
// toggle that did not land reads back as the old orientation).
bool display_layout_matches(const std::wstring& device_name, int x, int y, int w, int h,
                            DWORD orientation, bool check_primary, bool want_primary) {
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    return EnumDisplaySettingsExW(device_name.c_str(), ENUM_CURRENT_SETTINGS, &mode, 0) != 0 &&
           static_cast<int>(mode.dmPosition.x) == x && static_cast<int>(mode.dmPosition.y) == y &&
           static_cast<int>(mode.dmPelsWidth) == w && static_cast<int>(mode.dmPelsHeight) == h &&
           mode.dmDisplayOrientation == orientation &&
           (!check_primary || adapter_is_primary(device_name) == want_primary);
}

// Polls the layout check: commits apply synchronously, but a bounded re-check
// absorbs transient re-layout.
bool wait_for_display_layout(const std::wstring& device_name, int x, int y, int w, int h,
                             DWORD orientation, bool check_primary, bool want_primary) {
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (display_layout_matches(device_name, x, y, w, h, orientation, check_primary,
                                   want_primary)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return false;
}

// Polls until the display is attached and its rect overlaps none of the
// slots. Asides are verified by non-overlap (not exact coordinates) because
// Windows packs a gapped display adjacent instead of honoring the gap.
bool wait_for_aside_clear(const std::wstring& device_name,
                          const std::vector<PlannedDesktop>& slots) {
    for (int attempt = 0; attempt < 5; ++attempt) {
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        if (is_display_attached(device_name) &&
            EnumDisplaySettingsExW(device_name.c_str(), ENUM_CURRENT_SETTINGS, &mode, 0)) {
            bool clear = true;
            for (const PlannedDesktop& slot : slots) {
                if (display_rects_intersect(
                        static_cast<int>(mode.dmPosition.x), static_cast<int>(mode.dmPosition.y),
                        static_cast<int>(mode.dmPelsWidth),
                        static_cast<int>(mode.dmPelsHeight), slot.x, slot.y, slot.width,
                        slot.height)) {
                    clear = false;
                    break;
                }
            }
            if (clear) {
                return true;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return false;
}

// Deactivates exactly the internal display path (CCD). A NULL-mode
// ChangeDisplaySettingsEx detach is silently ignored on this machine, staged
// or immediate, so the detach goes through here. Deliberately NOT persisted
// (no SDC_SAVE_TO_DATABASE): a reboot returns to the pristine topology.
DetachTry try_deactivate_internal_path(const std::wstring& detach_device, std::string& error) {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (!query_display_config(QDC_ONLY_ACTIVE_PATHS, paths, modes, error)) {
        return DetachTry::Failed;
    }
    size_t target = paths.size();
    for (size_t i = 0; i < paths.size(); ++i) {
        if ((paths[i].flags & DISPLAYCONFIG_PATH_ACTIVE) == 0 ||
            paths[i].targetInfo.outputTechnology != DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL) {
            continue;
        }
        DISPLAYCONFIG_SOURCE_DEVICE_NAME name{};
        name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        name.header.size = sizeof(name);
        name.header.adapterId = paths[i].sourceInfo.adapterId;
        name.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS) {
            continue;
        }
        if (detach_device == name.viewGdiDeviceName) {
            target = i;
            break;
        }
    }
    if (target == paths.size()) {
        error = "the laptop display left the active topology before it could be detached";
        return DetachTry::Gone;
    }
    paths[target].flags &= ~DISPLAYCONFIG_PATH_ACTIVE;
    const LONG apply_result =
        SetDisplayConfig(static_cast<UINT32>(paths.size()), paths.data(),
                         static_cast<UINT32>(modes.size()), modes.data(),
                         SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG);
    if (apply_result != ERROR_SUCCESS) {
        error = "Windows refused to detach the laptop display (code " +
                std::to_string(apply_result) + ")";
        return DetachTry::Refused;
    }
    return DetachTry::Detached;
}

bool deactivate_internal_path(const std::wstring& detach_device, std::string& error) {
    return detach_with_retries(
        [&](std::string& detail) { return try_deactivate_internal_path(detach_device, detail); },
        [](int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }, error);
}

bool commit_topology_snapshots(const std::vector<DisplayModeSnapshot>& snapshots) {
    // Primary first: every stage call validates the pending batch, which must
    // never transiently lack a primary at the origin.
    bool staged = true;
    for (bool want_primary : {true, false}) {
        for (const DisplayModeSnapshot& snapshot : snapshots) {
            if (snapshot.primary != want_primary) {
                continue;
            }
            DEVMODEW mode = snapshot.mode;
            DWORD flags = CDS_UPDATEREGISTRY | CDS_NORESET;
            if (snapshot.primary) {
                flags |= CDS_SET_PRIMARY;
            }
            if (ChangeDisplaySettingsExW(snapshot.device_name.c_str(), &mode, nullptr, flags,
                                         nullptr) != DISP_CHANGE_SUCCESSFUL) {
                staged = false;
            }
        }
    }
    // Always committed: a half staged batch must not stay pending.
    return commit_display_changes() == DISP_CHANGE_SUCCESSFUL && staged;
}

}  // namespace

bool detach_with_retries(const std::function<DetachTry(std::string&)>& once,
                         const std::function<void(int)>& sleep_ms, std::string& error) {
    constexpr std::array delays_ms{0, 250, 500, 1000};
    std::string detail;
    for (size_t attempt = 0; attempt < delays_ms.size(); ++attempt) {
        if (delays_ms[attempt] != 0) sleep_ms(delays_ms[attempt]);
        switch (once(detail)) {
            case DetachTry::Detached:
                return true;
            case DetachTry::Gone:
                // A refused try can still have landed.
                if (attempt > 0) return true;
                error = std::move(detail);
                return false;
            case DetachTry::Failed:
                error = std::move(detail);
                return false;
            case DetachTry::Refused:
                std::printf("  %s, try %zu of %zu\n", detail.c_str(), attempt + 1, delays_ms.size());
                break;
        }
    }
    error = std::move(detail);
    return false;
}

bool redetach_internal_display(const std::wstring& panel_name, const RECT& pristine_laptop,
                               const RECT& center_rect, std::vector<MigratedWindow>& migrated,
                               std::string& error) {
    RedetachOps ops;
    // Exactly the panel the takeover detached (the caller resolves its live
    // name by monitor id), never "any internal panel": a machine with two
    // internal targets must not lose the other one.
    ops.find_panel = [&](std::wstring& panel, std::string&) {
        panel = !panel_name.empty() && is_display_attached(panel_name) ? panel_name
                                                                        : std::wstring{};
        return true;
    };
    ops.read_rect = [](const std::wstring& panel, RECT& rect) {
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        if (!EnumDisplaySettingsExW(panel.c_str(), ENUM_CURRENT_SETTINGS, &mode, 0)) {
            return false;
        }
        rect.left = mode.dmPosition.x;
        rect.top = mode.dmPosition.y;
        rect.right = rect.left + static_cast<LONG>(mode.dmPelsWidth);
        rect.bottom = rect.top + static_cast<LONG>(mode.dmPelsHeight);
        return true;
    };
    ops.snapshot_windows = snapshot_laptop_windows;
    ops.place_windows = [](const std::vector<MigratedWindow>& windows, const RECT& from,
                           const RECT& to) { place_windows_on_center(windows, from, to); };
    ops.restore_home = [](const std::vector<MigratedWindow>& windows) {
        restore_windows_home(windows);
    };
    // One try: the picture stands still meanwhile, and the caller comes back
    // half a second later anyway.
    ops.detach = [](const std::wstring& panel, std::string& detail) {
        return try_deactivate_internal_path(panel, detail) == DetachTry::Detached;
    };
    ops.wait_detached = [](const std::wstring& panel) {
        return wait_for_attach_state(panel, false);
    };
    ops.repair = [&](const std::vector<MigratedWindow>& windows) {
        repair_takeover_wave(windows, pristine_laptop, center_rect, 3000);
    };
    return redetach_internal_display(ops, pristine_laptop, center_rect, migrated, error);
}

bool redetach_internal_display(const RedetachOps& ops, const RECT& pristine_laptop,
                               const RECT& center_rect, std::vector<MigratedWindow>& migrated,
                               std::string& error) {
    error.clear();
    std::wstring panel;
    if (!ops.find_panel(panel, error) || panel.empty()) {
        return false;
    }
    RECT current{};
    if (!ops.read_rect(panel, current)) {
        error = "could not read the re-attached laptop display's position";
        return false;
    }
    // Same order as the takeover: move the windows off the panel first, so
    // the detach's minimize-on-disconnect wave has nothing of ours to hide.
    std::vector<MigratedWindow> recorded;
    ops.snapshot_windows(current, recorded);
    ops.place_windows(recorded, current, center_rect);
    std::string detach_error;
    const bool detach_ok = ops.detach(panel, detach_error);
    // Judge by the outcome, not the call: a detach that reports an error can
    // still land, and then the moved windows must be recorded.
    if (!ops.wait_detached(panel)) {
        // Still attached: put the windows back exactly where they were on the
        // panel (`home` is still their recorded rect there; it stays visible,
        // so they need no restore record).
        ops.restore_home(recorded);
        error = detach_ok ? "the laptop display is still attached after the re-detach"
                          : detach_error;
        return false;
    }
    for (MigratedWindow& entry : recorded) {
        entry.home = migrate_window_rect(entry.home, current, pristine_laptop);
    }
    ops.repair(recorded);
    for (const MigratedWindow& entry : recorded) {
        const bool known = std::any_of(migrated.begin(), migrated.end(), [&](const auto& other) {
            return other.hwnd == entry.hwnd;
        });
        if (!known) {
            migrated.push_back(entry);
        }
    }
    return true;
}

ArrangementResult hold_workspace_arrangement(const ArrangementRepairOps& ops, int attempts,
                                             std::string& error) {
    error.clear();
    if (ops.holds()) {
        return ArrangementResult::Held;
    }
    double patience_ms = kReattachPatienceMs;
    for (int attempt = 1; attempt <= attempts; ++attempt) {
        std::printf("Windows replaced the workspace arrangement; setting it again "
                    "(attempt %d of %d)\n",
                    attempt, attempts);
        if (attempt == attempts) {
            ops.stop_rate_requests();
        }
        // The laptop panel goes last: it may be the primary display, and only
        // the re-pin gives the desktop another one.
        std::string detail;
        bool attached = ops.reattach(detail);
        if (!attached && ops.pause && ops.now_ms) {
            const double from = ops.now_ms();
            const double until = from + patience_ms;
            while (!attached && ops.now_ms() < until) {
                ops.pause(250);
                detail.clear();
                attached = ops.reattach(detail);
            }
            const double waited = ops.now_ms() - from;
            patience_ms -= waited;
            std::printf("  the virtual displays %s after %.0f ms\n", attached ? "were back" : "are still gone", waited);
        }
        const bool ok = attached && ops.reposition(detail) && ops.redetach(detail);
        if (ops.holds()) {
            error.clear();
            return ArrangementResult::Repaired;
        }
        error = ok ? "Windows keeps replacing the workspace arrangement" : detail;
        std::printf("  %s\n", error.c_str());
    }
    return ArrangementResult::Failed;
}

bool workspace_arrangement_holds(const std::vector<ConfiguredDisplay>& displays, int center_driver,
                                 const std::wstring& panel_name) {
    if (!panel_name.empty() && is_display_attached(panel_name)) {
        return false;
    }
    return std::all_of(displays.begin(), displays.end(), [&](const ConfiguredDisplay& display) {
        return is_display_attached(display.device_name) &&
               display_layout_matches(display.device_name, display.x, display.y, display.width,
                                      display.height, static_cast<DWORD>(display.orientation), true,
                                      display.driver_index == center_driver);
    });
}

namespace {

// A Parsec adapter that is off but alive (it lists modes; the ghosts earlier
// displays leave behind do not). `driver_index` is -1 when Windows dropped the
// monitor's identity with the display.
struct InactiveVirtualAdapter {
    std::wstring name;
    int driver_index = -1;
};

std::vector<InactiveVirtualAdapter> inactive_virtual_adapters() {
    std::vector<InactiveVirtualAdapter> found;
    DISPLAY_DEVICEW adapter{};
    adapter.cb = sizeof(adapter);
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &adapter, 0); ++i) {
        InactiveVirtualAdapter entry;
        entry.name = adapter.DeviceName;
        const bool candidate = (adapter.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) == 0 &&
                               contains_case_insensitive(adapter.DeviceString, L"parsec");
        adapter = DISPLAY_DEVICEW{};
        adapter.cb = sizeof(adapter);
        if (!candidate || refresh_rates(entry.name, 1920, 1080).empty()) continue;
        DISPLAY_DEVICEW monitor{};
        monitor.cb = sizeof(monitor);
        for (DWORD m = 0; EnumDisplayDevicesW(entry.name.c_str(), m, &monitor,
                                              EDD_GET_DEVICE_INTERFACE_NAME); ++m) {
            const std::wstring id = monitor.DeviceID;
            if (contains_case_insensitive(id, L"PSCCDD0")) {
                entry.driver_index = parse_vdd_driver_index(id);
                break;
            }
            monitor = DISPLAY_DEVICEW{};
            monitor.cb = sizeof(monitor);
        }
        found.push_back(std::move(entry));
    }
    return found;
}

std::set<int> missing_virtual_displays(const std::vector<int>& driver_indices) {
    std::set<int> missing(driver_indices.begin(), driver_indices.end());
    for (const VirtualDisplayInfo& display : enumerate_virtual_displays()) {
        if (display.active) missing.erase(display.driver_index);
    }
    return missing;
}

}  // namespace

bool virtual_display_missing(const std::vector<int>& driver_indices) {
    return !missing_virtual_displays(driver_indices).empty();
}

bool is_primary_display(const std::wstring& device_name) { return adapter_is_primary(device_name); }

bool reattach_virtual_displays(const std::vector<ConfiguredDisplay>& displays, std::string& error) {
    std::vector<int> indices;
    for (const ConfiguredDisplay& display : displays) indices.push_back(display.driver_index);
    const std::set<int> missing = missing_virtual_displays(indices);
    if (missing.empty()) return true;
    std::vector<InactiveVirtualAdapter> off = inactive_virtual_adapters();
    int slot_x = GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN);
    std::vector<std::wstring> staged;
    for (const ConfiguredDisplay& display : displays) {
        if (!missing.contains(display.driver_index)) {
            continue;
        }
        // By identity; without one, the adapter it was on, then any that is off.
        auto match = std::find_if(off.begin(), off.end(), [&](const auto& entry) {
            return entry.driver_index == display.driver_index;
        });
        if (match == off.end()) {
            match = std::find_if(off.begin(), off.end(), [&](const auto& entry) {
                return entry.driver_index < 0 && entry.name == display.device_name;
            });
        }
        if (match == off.end()) {
            match = std::find_if(off.begin(), off.end(),
                                 [](const auto& entry) { return entry.driver_index < 0; });
        }
        if (match == off.end()) {
            commit_display_changes();  // nothing may stay pending
            error = "virtual display " + std::to_string(display.driver_index) +
                    " has no adapter to attach";
            return false;
        }
        const std::wstring name = match->name;
        off.erase(match);
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        mode.dmPelsWidth = static_cast<DWORD>(display.width);
        mode.dmPelsHeight = static_cast<DWORD>(display.height);
        mode.dmDisplayFrequency = static_cast<DWORD>(display.refresh_hz);
        mode.dmDisplayOrientation = static_cast<DWORD>(display.orientation);
        mode.dmPosition.x = slot_x;
        mode.dmPosition.y = 0;
        mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_POSITION |
                        DM_DISPLAYORIENTATION;
        const LONG result = ChangeDisplaySettingsExW(name.c_str(), &mode, nullptr,
                                                     CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
        if (result != DISP_CHANGE_SUCCESSFUL) {
            commit_display_changes();  // nothing may stay pending
            error = "Windows rejected re-attaching " + ascii_device_name(name) +
                    " (code " + std::to_string(result) + ")";
            return false;
        }
        slot_x += display.width;
        staged.push_back(name);
    }
    const LONG committed = commit_display_changes();
    for (const std::wstring& name : staged) {
        if (committed != DISP_CHANGE_SUCCESSFUL || !wait_for_attach_state(name, true)) {
            error = ascii_device_name(name) + " did not re-attach";
            return false;
        }
        std::printf("  re-attached %ls\n", name.c_str());
    }
    return true;
}

namespace {

// Attaches the virtual displays of `driver_indices` that exist but are off.
int attach_inactive_virtual_displays(const std::vector<int>& driver_indices) {
    std::vector<ConfiguredDisplay> off;
    for (const int driver_index : missing_virtual_displays(driver_indices)) {
        ConfiguredDisplay display;
        display.driver_index = driver_index;
        display.width = 1920;
        display.height = 1080;
        display.refresh_hz = 60;  // every driver version lists it; the takeover sets the real one
        off.push_back(std::move(display));
    }
    if (off.empty()) return 0;
    std::printf("Windows keeps %zu new virtual display(s) switched off; attaching\n", off.size());
    std::string error;
    if (!reattach_virtual_displays(off, error)) {
        std::printf("  %s\n", error.c_str());
        return 0;
    }
    return static_cast<int>(off.size());
}

}  // namespace

bool wait_for_added_virtual_displays(const AddedDisplayWaitOps& ops, int timeout_ms,
                                     std::string& error) {
    if (ops.wait(timeout_ms / 2, error)) {
        return true;
    }
    ops.attach_inactive();
    return ops.wait(timeout_ms - timeout_ms / 2, error);
}

bool wait_for_added_virtual_displays(const std::vector<int>& driver_indices, int timeout_ms,
                                     const char* phase, std::vector<VirtualDisplayInfo>& displays,
                                     std::string& error) {
    AddedDisplayWaitOps ops;
    ops.wait = [&](int part_ms, std::string& detail) {
        return wait_for_virtual_displays(driver_indices, part_ms, phase, displays, detail);
    };
    ops.attach_inactive = [&] { return attach_inactive_virtual_displays(driver_indices); };
    const bool ready = wait_for_added_virtual_displays(ops, timeout_ms, error);
    if (ready) error.clear();
    return ready;
}

bool restore_display_topology(WorkspaceTopology& topo, VddClient& vdd, std::string& error);

bool apply_workspace_topology(const std::vector<DisplayModeSnapshot>& snapshots,
                              const std::vector<PlannedDesktop>& planned, int center_driver,
                              int width, int height, int preferred_hz,
                              const std::wstring& detach_device, const MigrationSeed& seed,
                              VddClient& vdd, WorkspaceTopology& topo,
                              std::vector<ConfiguredDisplay>& configured, std::string& error) {
    topo = WorkspaceTopology{};
    // Snapshot the taskbar preference before any churn: the restore hands it
    // back (Explorer recreates the taskbar across the detach and drops it).
    const int taskbar_state = query_taskbar_state();
    topo.taskbar_state = taskbar_state;
    if (planned.empty()) {
        error = "no virtual displays planned";
        return false;
    }
    if (snapshots.empty()) {
        error = "no display snapshots to roll back to";
        return false;
    }
    std::vector<int> indices;
    indices.reserve(planned.size());
    for (const PlannedDesktop& desktop : planned) {
        indices.push_back(desktop.driver_index);
    }
    // The mode query below needs live devices: a freshly-connected VDD only
    // exposes its mode list once Windows has attached it. The name map is
    // rebuilt from that same active set, never from a pre-wait enumeration
    // that may still point at registry ghosts.
    std::vector<VirtualDisplayInfo> enumerated;
    if (!wait_for_added_virtual_displays(indices, kVirtualDisplayWaitMs, "startup", enumerated,
                                         error)) {
        return false;
    }
    const auto device_names = active_virtual_display_names(enumerated);
    const std::set<std::wstring> vdd_devices = virtual_device_names();

    struct StagedMode {
        std::wstring device;
        DEVMODEW mode;
        bool primary = false;
        int driver = -1;  // VDD driver index, or -1 for an aside move
        int hz = 0;
        int x = 0;
        int y = 0;
        int w = 0;  // the desktop's own extent (rotated when portrait)
        int h = 0;
        DWORD orientation = DMDO_DEFAULT;
    };
    // Resolve every mode before touching anything: a failure here changes nothing.
    std::vector<StagedMode> staged;
    staged.reserve(planned.size());
    const auto mode_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    for (const PlannedDesktop& desktop : planned) {
        const auto name = device_names.find(desktop.driver_index);
        if (name == device_names.end() || name->second.empty()) {
            error = "a planned virtual display has no Windows display name";
            return false;
        }
        const int refresh = settled_refresh_rate(name->second, width, height, desktop.portrait,
                                                 preferred_hz, mode_deadline);
        if (refresh == 0) {
            error = "the Parsec VDD does not expose the requested display mode on " + ascii_device_name(name->second);
            return false;
        }
        // Explicit orientation every time: Windows persists rotation per
        // monitor, so a landscape slot must say DMDO_DEFAULT.
        const DEVMODEW mode = build_virtual_desktop_mode(desktop, refresh);
        StagedMode item;
        item.device = name->second;
        item.mode = mode;
        item.primary = desktop.driver_index == center_driver;
        item.driver = desktop.driver_index;
        item.hz = refresh;
        item.x = desktop.x;
        item.y = desktop.y;
        item.w = desktop.width;
        item.h = desktop.height;
        item.orientation = mode.dmDisplayOrientation;
        staged.push_back(item);
    }
    const auto live_aside = live_device_identities();
    for (const PlannedAside& aside : plan_aside_moves(snapshots, planned, vdd_devices)) {
        const DisplayModeSnapshot* snapshot = nullptr;
        for (const DisplayModeSnapshot& candidate : snapshots) {
            if (candidate.device_name == aside.device_name) {
                snapshot = &candidate;
                break;
            }
        }
        if (snapshot == nullptr) {
            error = "an aside target has no snapshot";
            return false;
        }
        DEVMODEW mode = snapshot->mode;
        mode.dmPosition.x = static_cast<LONG>(aside.x);
        mode.dmPosition.y = static_cast<LONG>(aside.y);
        mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_POSITION;
        StagedMode item;
        item.device =
            resolve_live_device_name(live_aside, aside.device_name, snapshot->monitor_id);
        item.mode = mode;
        item.primary = false;
        staged.push_back(item);
    }

    // The window record arrives pre-built (see MigrationSeed): recording here
    // would run post-connect, when the laptop may already sit asided and the
    // pristine home rect matches nothing.
    std::vector<MigratedWindow> migrated = seed.windows;
    const RECT laptop_home = seed.laptop_home;
    const bool have_laptop_home = seed.have_laptop_home;
    // Who has focus when the takeover starts: the restore hands it back.
    HWND focus_window = GetForegroundWindow();
    bool touched = false;
    const auto rollback = [&]() {
        std::printf("display landscape before startup rollback:\n%s",
                    describe_display_landscape().c_str());
        // A failed stage/commit leaves its batch pending system-wide, where it
        // would poison the restore commits below; flush it first (a no-op when
        // the pending set is already empty).
        commit_display_changes();
        if (!touched) {
            vdd.disconnect();
            return;
        }
        // The full shutdown path on a temp topology (pins, window move-back,
        // minimize repair): a mid-takeover failure converges identically.
        WorkspaceTopology partial;
        partial.snapshots = snapshots;
        partial.migrated_windows = migrated;
        partial.focus_window = focus_window;
        partial.taskbar_state = taskbar_state;
        // So the restore re-attaches a non-primary panel the failed takeover
        // already detached (harmless when it is the primary or still attached).
        partial.detached_device = detach_device;
        partial.active = true;
        std::string restore_error;
        if (!restore_display_topology(partial, vdd, restore_error)) {
            error += "; restoring the previous display arrangement also failed: " + restore_error;
        }
    };
    // commitA in dependency order: the new center (primary at the origin)
    // first, then the other slots, then the aside moves. Staged in any other
    // order the batch fails validation (-1) or is silently dropped.
    for (int pass = 0; pass < 3; ++pass) {
        for (const StagedMode& item : staged) {
            const int item_pass = item.primary ? 0 : (item.driver >= 0 ? 1 : 2);
            if (item_pass != pass) {
                continue;
            }
            DEVMODEW mode = item.mode;
            DWORD flags = CDS_UPDATEREGISTRY | CDS_NORESET;
            if (item.primary) {
                flags |= CDS_SET_PRIMARY;
            }
            const LONG stage_result = ChangeDisplaySettingsExW(item.device.c_str(), &mode, nullptr,
                                                               flags, nullptr);
            if (stage_result != DISP_CHANGE_SUCCESSFUL) {
                error = "Windows rejected the workspace display mode (code " +
                        std::to_string(stage_result) + ")";
                rollback();
                return false;
            }
        }
    }
    const LONG commit_result = commit_display_changes();
    touched = true;
    if (commit_result != DISP_CHANGE_SUCCESSFUL) {
        error = "Windows failed to commit the workspace display arrangement (code " +
                std::to_string(commit_result) + ")";
        rollback();
        return false;
    }
    {
        std::vector<VirtualDisplayInfo> active;
        if (!wait_for_virtual_displays(indices, kVirtualDisplayWaitMs, "startup after positioning",
                                       active, error)) {
            rollback();
            return false;
        }
    }
    for (const StagedMode& item : staged) {
        if (item.driver < 0) {
            continue;
        }
        if (!wait_for_display_layout(item.device, item.x, item.y, item.w, item.h,
                                     item.orientation, true,
                                     item.primary)) {
            error = item.primary ? "the center desktop did not become the primary display"
                                 : "a virtual desktop did not reach its arranged position";
            rollback();
            return false;
        }
    }
    for (const StagedMode& item : staged) {
        if (item.driver >= 0) {
            continue;
        }
        if (!wait_for_aside_clear(item.device, planned)) {
            error = "a display did not move out of the workspace slots";
            rollback();
            return false;
        }
    }
    // The windows rode commitA aside with the laptop; move them onto the
    // center desktop now, while every display is alive and no automatic
    // migration is in flight. Best-effort: on a query failure the windows
    // stay put and the restore's move-back still collects the survivors.
    int windows_placed = 0;
    int takeover_repaired = 0;
    RECT center_rect{};
    bool have_center = false;
    if (!detach_device.empty() && !migrated.empty()) {
        int center_x = 0;
        int center_y = 0;
        int center_w = width;
        int center_h = height;
        for (const PlannedDesktop& slot : planned) {
            if (slot.driver_index == center_driver) {
                center_x = slot.x;
                center_y = slot.y;
                center_w = slot.width;
                center_h = slot.height;
            }
        }
        DEVMODEW aside_mode{};
        aside_mode.dmSize = sizeof(aside_mode);
        if (EnumDisplaySettingsExW(detach_device.c_str(), ENUM_CURRENT_SETTINGS, &aside_mode, 0) !=
            FALSE) {
            RECT from{};
            from.left = aside_mode.dmPosition.x;
            from.top = aside_mode.dmPosition.y;
            from.right = from.left + static_cast<LONG>(aside_mode.dmPelsWidth);
            from.bottom = from.top + static_cast<LONG>(aside_mode.dmPelsHeight);
            center_rect.left = static_cast<LONG>(center_x);
            center_rect.top = static_cast<LONG>(center_y);
            center_rect.right = center_rect.left + static_cast<LONG>(center_w);
            center_rect.bottom = center_rect.top + static_cast<LONG>(center_h);
            have_center = true;
            windows_placed = place_windows_on_center(migrated, from, center_rect);
        }
    }
    if (!detach_device.empty()) {
        if (!deactivate_internal_path(detach_device, error)) {
            rollback();
            return false;
        }
        if (!wait_for_attach_state(detach_device, false)) {
            error = "the laptop display is still attached after the workspace takeover";
            rollback();
            return false;
        }
        // The detach must not shuffle the slots; re-pin them if it did.
        const auto slots_hold = [&]() {
            for (const StagedMode& item : staged) {
                if (item.driver < 0) {
                    continue;
                }
                if (!wait_for_display_layout(item.device, item.x, item.y, item.w, item.h,
                                     item.orientation, true,
                                             item.primary)) {
                    return false;
                }
            }
            return true;
        };
        if (!slots_hold()) {
            for (int pass = 0; pass < 2; ++pass) {
                for (const StagedMode& item : staged) {
                    if (item.driver < 0 || (item.primary ? 0 : 1) != pass) {
                        continue;
                    }
                    DEVMODEW mode = item.mode;
                    DWORD flags = CDS_UPDATEREGISTRY | CDS_NORESET;
                    if (item.primary) {
                        flags |= CDS_SET_PRIMARY;
                    }
                    if (ChangeDisplaySettingsExW(item.device.c_str(), &mode, nullptr, flags,
                                                 nullptr) != DISP_CHANGE_SUCCESSFUL) {
                        error = "Windows rejected the workspace display mode while re-pinning";
                        rollback();
                        return false;
                    }
                }
            }
            if (commit_display_changes() != DISP_CHANGE_SUCCESSFUL) {
                error = "Windows failed to re-pin the workspace arrangement";
                rollback();
                return false;
            }
            if (!slots_hold()) {
                error = "a virtual desktop did not reach its arranged position";
                rollback();
                return false;
            }
        }
        // The detach minimizes windows by stale display-association (Windows 11
        // "minimize on disconnect", on by default): unminimize ours back onto
        // the center desktop, mapped from their laptop homes (an iconic window
        // reports (-32000,-32000), which carries no offset).
        if (have_laptop_home && have_center && !migrated.empty()) {
            takeover_repaired =
                repair_takeover_wave(migrated, laptop_home, center_rect, 10000);
        }
    }
    topo.snapshots = snapshots;
    topo.detached_device = detach_device;
    topo.migrated_windows = std::move(migrated);
    topo.focus_window = focus_window;
    topo.windows_placed = windows_placed;
    topo.windows_repaired = takeover_repaired;
    topo.active = true;
    std::vector<ConfiguredDisplay> candidate;
    candidate.reserve(planned.size());
    for (const StagedMode& item : staged) {
        if (item.driver < 0) {
            continue;
        }
        candidate.push_back(
            ConfiguredDisplay{item.driver, item.device, item.w, item.h, item.hz, item.x, item.y,
                              static_cast<int>(item.orientation)});
    }
    configured = std::move(candidate);
    return true;
}

bool reposition_virtual_displays(const std::vector<PlannedDesktop>& planned,
                                 const std::map<int, std::wstring>& device_names, int center_driver,
                                 int width, int height, int preferred_hz,
                                 std::vector<ConfiguredDisplay>& configured, std::string& error) {
    if (planned.empty()) {
        error = "no virtual displays planned";
        return false;
    }
    struct StagedMode {
        std::wstring device;
        DEVMODEW mode;
        bool primary = false;
        bool needs_change = false;
        int driver = -1;
        int hz = 0;
        int x = 0;
        int y = 0;
        int w = 0;  // the desktop's own extent (rotated when portrait)
        int h = 0;
        DWORD orientation = DMDO_DEFAULT;
    };
    std::vector<StagedMode> staged;
    staged.reserve(planned.size());
    std::vector<DisplayModeSnapshot> snapshots;
    snapshots.reserve(planned.size());
    const auto mode_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    bool primary_changed = false;
    for (const PlannedDesktop& desktop : planned) {
        const auto name = device_names.find(desktop.driver_index);
        if (name == device_names.end() || name->second.empty()) {
            error = "a planned virtual display has no Windows display name";
            return false;
        }
        DEVMODEW previous{};
        previous.dmSize = sizeof(previous);
        if (!EnumDisplaySettingsExW(name->second.c_str(), ENUM_CURRENT_SETTINGS, &previous, 0)) {
            error = "could not snapshot a virtual display before configuration";
            return false;
        }
        DisplayModeSnapshot snapshot;
        snapshot.device_name = name->second;
        snapshot.mode = previous;
        // A failed portrait toggle must roll the rotation back too.
        snapshot.mode.dmFields |= DM_DISPLAYORIENTATION;
        snapshot.primary = adapter_is_primary(name->second);
        const int refresh = settled_refresh_rate(name->second, width, height, desktop.portrait,
                                                 preferred_hz, mode_deadline);
        if (refresh == 0) {
            error = "the Parsec VDD does not expose the requested display mode on " + ascii_device_name(name->second);
            return false;
        }
        // Explicit orientation every time: Windows persists rotation per
        // monitor, so a landscape slot must say DMDO_DEFAULT.
        const DEVMODEW mode = build_virtual_desktop_mode(desktop, refresh);
        StagedMode item;
        item.device = name->second;
        item.mode = mode;
        item.primary = desktop.driver_index == center_driver;
        item.driver = desktop.driver_index;
        item.hz = refresh;
        item.x = desktop.x;
        item.y = desktop.y;
        item.w = desktop.width;
        item.h = desktop.height;
        item.orientation = mode.dmDisplayOrientation;
        primary_changed = primary_changed || (item.primary && !snapshot.primary);
        item.needs_change = snapshot.primary != item.primary ||
                            previous.dmPelsWidth != mode.dmPelsWidth ||
                            previous.dmPelsHeight != mode.dmPelsHeight ||
                            previous.dmDisplayOrientation != mode.dmDisplayOrientation ||
                            // 143 and 144 are the same mode read back: no commit.
                            nominal_refresh_rate(static_cast<int>(previous.dmDisplayFrequency)) !=
                                nominal_refresh_rate(refresh) ||
                            previous.dmPosition.x != mode.dmPosition.x ||
                            previous.dmPosition.y != mode.dmPosition.y;
        snapshots.push_back(std::move(snapshot));
        staged.push_back(item);
    }
    // Real displays (the glasses) that overlap a planned slot move right of
    // everything, exactly as at takeover: a screen stacked above the centre
    // lands where the glasses' home above the laptop usually sits. They are
    // snapshotted too, so a failed commit puts them back.
    {
        std::vector<DisplayModeSnapshot> live;
        std::string live_error;
        if (!snapshot_attached_displays(live, live_error)) {
            error = live_error;
            return false;
        }
        for (const PlannedAside& aside :
             plan_aside_moves(live, planned, virtual_device_names())) {
            const auto source = std::find_if(live.begin(), live.end(), [&](const auto& entry) {
                return entry.device_name == aside.device_name;
            });
            if (source == live.end()) {
                continue;
            }
            StagedMode item;
            item.device = source->device_name;
            item.mode = source->mode;
            item.mode.dmPosition.x = static_cast<LONG>(aside.x);
            item.mode.dmPosition.y = static_cast<LONG>(aside.y);
            item.mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_POSITION;
            item.needs_change = true;
            item.x = aside.x;
            item.y = aside.y;
            std::printf("  moving %ls aside to (%d,%d) (was (%ld,%ld)) to free a planned slot\n",
                        source->device_name.c_str(), aside.x, aside.y,
                        source->mode.dmPosition.x, source->mode.dmPosition.y);
            snapshots.push_back(*source);
            staged.push_back(item);
        }
    }
    // Measured live 2026-11-19: after a VDD removal Windows can re-apply the
    // arrangement it saved for the remaining monitor set (a screen that was
    // portrait earlier in the session turned portrait again) a moment AFTER
    // this commit, and an item whose snapshot already matched was not even
    // staged. A mismatch therefore re-stages every item and commits again,
    // twice at most, before failing into the caller's rollback.
    for (int attempt = 0;; ++attempt) {
    std::vector<ConfiguredDisplay> candidate;
    bool retry = false;
    // The new center stages first (same primary-first rule as the takeover),
    // then the other virtual displays, then the aside moves. When the primary
    // moves, stage every virtual position relative to the new origin.
    for (int pass = 0; pass < 3; ++pass) {
        for (const StagedMode& item : staged) {
            const int item_pass = item.primary ? 0 : (item.driver >= 0 ? 1 : 2);
            if ((!primary_changed && !item.needs_change) || item_pass != pass) {
                continue;
            }
            DEVMODEW mode = item.mode;
            DWORD flags = CDS_UPDATEREGISTRY | CDS_NORESET;
            if (item.primary) {
                flags |= CDS_SET_PRIMARY;
            }
            if (ChangeDisplaySettingsExW(item.device.c_str(), &mode, nullptr, flags, nullptr) !=
                DISP_CHANGE_SUCCESSFUL) {
                error = "Windows rejected the virtual display mode";
                if (!commit_topology_snapshots(snapshots)) {
                    error += "; restoring the previous display modes also failed";
                }
                return false;
            }
        }
    }
    if (std::any_of(staged.begin(), staged.end(), [](const StagedMode& item) {
            return item.needs_change;
        }) && commit_display_changes() != DISP_CHANGE_SUCCESSFUL) {
        error = "Windows failed to commit the virtual display arrangement";
        if (!commit_topology_snapshots(snapshots)) {
            error += "; restoring the previous display modes also failed";
        }
        return false;
    }
    // Read back what Windows actually applied. A position-only shift is
    // tolerated (warned, and the live position is published); a persistent
    // extent, orientation or primary mismatch fails, so the caller's rollback
    // restores the snapshot instead of publishing a mode Windows never applied.
    candidate.reserve(staged.size());
    for (const StagedMode& item : staged) {
        if (item.driver < 0) {
            if (!wait_for_aside_clear(item.device, planned)) {
                std::printf("  warning: %ls still overlaps a planned desktop after the reload\n",
                            item.device.c_str());
            }
            continue;
        }
        ConfiguredDisplay verified{item.driver, item.device, item.w, item.h, item.hz,
                                   item.x, item.y, static_cast<int>(item.orientation)};
        if (!wait_for_display_layout(item.device, item.x, item.y, item.w, item.h,
                                     item.orientation, true,
                                     item.primary)) {
            DEVMODEW actual{};
            actual.dmSize = sizeof(actual);
            const bool read =
                EnumDisplaySettingsExW(item.device.c_str(), ENUM_CURRENT_SETTINGS, &actual, 0) != 0;
            const DisplayReadback want{item.x, item.y, item.w, item.h, item.orientation,
                                       item.primary};
            const DisplayReadback got{static_cast<int>(actual.dmPosition.x),
                                      static_cast<int>(actual.dmPosition.y),
                                      static_cast<int>(actual.dmPelsWidth),
                                      static_cast<int>(actual.dmPelsHeight),
                                      actual.dmDisplayOrientation,
                                      adapter_is_primary(item.device)};
            const ReadbackVerdict verdict =
                read ? classify_display_readback(want, got) : ReadbackVerdict::Mismatch;
            std::printf("  %s: VDD[%d] %ls is at (%ld,%ld) %lux%lu orientation %lu%s, planned "
                        "(%d,%d) %dx%d orientation %lu%s\n",
                        verdict == ReadbackVerdict::Mismatch ? "error" : "warning", item.driver,
                        item.device.c_str(), actual.dmPosition.x, actual.dmPosition.y,
                        actual.dmPelsWidth, actual.dmPelsHeight, actual.dmDisplayOrientation,
                        got.primary ? " as primary" : "", item.x, item.y, item.w, item.h,
                        item.orientation, item.primary ? " as primary" : "");
            // A recalled arrangement can also keep the right mode at the old
            // position (a screen back to the right of the centre instead of
            // above it), so a position-only shift is retried too and only
            // tolerated on the last attempt.
            if (verdict != ReadbackVerdict::Match && attempt < 2) {
                std::printf("  re-applying the arrangement (attempt %d): Windows changed "
                            "VDD[%d] after the commit\n",
                            attempt + 2, item.driver);
                retry = true;
                break;
            }
            if (verdict == ReadbackVerdict::Mismatch) {
                error = "Windows did not apply the planned mode of virtual display " +
                        ascii_device_name(item.device) +
                        " (size, rotation or primary differs from the plan)";
                if (!commit_topology_snapshots(snapshots)) {
                    error += "; restoring the previous display modes also failed";
                }
                return false;
            }
            verified.x = got.x;  // publish the live position
            verified.y = got.y;
        }
        candidate.push_back(std::move(verified));
    }
    if (retry) {
        for (StagedMode& item : staged) {
            item.needs_change = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        continue;
    }
    configured = std::move(candidate);
    return true;
    }
}

namespace {
// Stages one restore pin, retrying once without the refresh rate when the
// driver rejects the snapshot mode as unsupported (BADMODE): the snapshot
// can capture a transient/VRR rate, and a stale rate must not fail the
// whole restore.
LONG stage_restore_mode(const std::wstring& device, DEVMODEW mode, DWORD flags) {
    const LONG first = ChangeDisplaySettingsExW(device.c_str(), &mode, nullptr, flags, nullptr);
    if (first != DISP_CHANGE_BADMODE) {
        return first;
    }
    strip_display_frequency(mode);
    return ChangeDisplaySettingsExW(device.c_str(), &mode, nullptr, flags, nullptr);
}
}  // namespace

bool is_glasses_display(const std::wstring& description, const std::wstring& device_id,
                        bool primary) {
    const std::wstring searchable = description + L" " + device_id;
    if (contains_case_insensitive(searchable, L"smartglasses") ||
        contains_case_insensitive(searchable, L"rayneo")) {
        return true;
    }
    return !primary && contains_case_insensitive(searchable, L"tcl");
}

bool is_glasses_friendly_name(const std::wstring& friendly_name) {
    return contains_case_insensitive(friendly_name, L"smartglasses") ||
           contains_case_insensitive(friendly_name, L"rayneo") ||
           contains_case_insensitive(friendly_name, L"tcl");
}

bool find_detached_glasses_display(std::wstring& device_name) {
    const std::set<std::wstring> vdd_devices = virtual_device_names();
    std::wstring tcl_fallback;
    DISPLAY_DEVICEW adapter{};
    adapter.cb = sizeof(adapter);
    for (DWORD index = 0; EnumDisplayDevicesW(nullptr, index, &adapter, 0); ++index) {
        const std::wstring name = adapter.DeviceName;
        const bool attached =
            (adapter.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;
        adapter = DISPLAY_DEVICEW{};
        adapter.cb = sizeof(adapter);
        if (attached || vdd_devices.contains(name)) {
            continue;
        }
        DISPLAY_DEVICEW monitor{};
        monitor.cb = sizeof(monitor);
        if (EnumDisplayDevicesW(name.c_str(), 0, &monitor, 0) == 0) {
            continue;  // Empty port or stale ghost: no EDID, nothing to match.
        }
        // A detached display is never primary; match as a secondary so an
        // unbranded TCL panel is found (branded names match regardless).
        // Branded wins immediately; a TCL-only match waits as fallback so a
        // detached TCL TV never shadows detached glasses.
        if (!is_glasses_display(monitor.DeviceString, monitor.DeviceID, false)) {
            continue;
        }
        const std::wstring searchable =
            std::wstring(monitor.DeviceString) + L" " + monitor.DeviceID;
        if (contains_case_insensitive(searchable, L"smartglasses") ||
            contains_case_insensitive(searchable, L"rayneo")) {
            device_name = name;
            return true;
        }
        if (tcl_fallback.empty()) {
            tcl_fallback = name;
        }
    }
    if (!tcl_fallback.empty()) {
        device_name = tcl_fallback;
        return true;
    }
    return false;
}

bool reattach_detached_glasses(std::string& error) {
    std::wstring target;
    if (!find_detached_glasses_display(target)) {
        error = "no disconnected glasses display is present";
        return false;
    }
    DEVMODEW stored{};
    stored.dmSize = sizeof(stored);
    const bool have_stored =
        EnumDisplaySettingsExW(target.c_str(), ENUM_CURRENT_SETTINGS, &stored, 0) != 0 &&
        stored.dmPelsWidth > 0 && stored.dmPelsHeight > 0;
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (have_stored) {
        mode = stored;
    } else {
        // No usable registry mode (never attached under this install): ask
        // the driver for 1080p at a sane rate instead of guessing blind.
        const int refresh = choose_refresh_rate(refresh_rates(target, 1920, 1080), 60);
        if (refresh == 0) {
            error = "the disconnected glasses display exposes no usable mode";
            return false;
        }
        mode.dmPelsWidth = 1920;
        mode.dmPelsHeight = 1080;
        mode.dmDisplayFrequency = static_cast<DWORD>(refresh);
    }
    // Phase 1 (attach): like R1a, attach and move are separate commits - an
    // overlapping staged slot is auto-relocated by Windows instead of
    // honored (measured: staging (0,0) landed at (-1920,0)), so stage right
    // of the desktop, which is overlap-free by construction (a free staged
    // slot is honored: (2880,0) landed at (2880,0)). Never takes primary.
    mode.dmPosition.x =
        GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN);
    mode.dmPosition.y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_POSITION;
    LONG stage_result =
        stage_restore_mode(target, mode, CDS_UPDATEREGISTRY | CDS_NORESET);
    if (stage_result != DISP_CHANGE_SUCCESSFUL && have_stored) {
        // A stale registry mode (driver update changed the mode list) must
        // not brick the recovery: retry once with a driver-queried mode.
        commit_display_changes();
        mode.dmPelsWidth = 1920;
        mode.dmPelsHeight = 1080;
        mode.dmDisplayFrequency =
            static_cast<DWORD>(choose_refresh_rate(refresh_rates(target, 1920, 1080), 60));
        stage_result =
            stage_restore_mode(target, mode, CDS_UPDATEREGISTRY | CDS_NORESET);
    }
    if (stage_result != DISP_CHANGE_SUCCESSFUL) {
        commit_display_changes();
        error = "Windows rejected the glasses re-attach mode (code " +
                std::to_string(stage_result) + ")";
        return false;
    }
    if (commit_display_changes() != DISP_CHANGE_SUCCESSFUL) {
        commit_display_changes();
        error = "Windows failed to re-attach the glasses display";
        return false;
    }
    if (!wait_for_attach_state(target, true)) {
        error = "the glasses display did not re-attach";
        return false;
    }
    // Phase 2 (move, best-effort): the attach lands wherever Windows puts
    // it; when the registry still holds the pre-disconnect position and its
    // slot is free, move back there. The contract is attached, not placed:
    // a failed move still returns success.
    if (have_stored) {
        DEVMODEW current{};
        current.dmSize = sizeof(current);
        if (EnumDisplaySettingsExW(target.c_str(), ENUM_CURRENT_SETTINGS, &current, 0) != 0) {
            const int w = static_cast<int>(current.dmPelsWidth);
            const int h = static_cast<int>(current.dmPelsHeight);
            const int x = stored.dmPosition.x;
            const int y = stored.dmPosition.y;
            bool blocked = false;
            DISPLAY_DEVICEW other{};
            other.cb = sizeof(other);
            for (DWORD index = 0; EnumDisplayDevicesW(nullptr, index, &other, 0); ++index) {
                const std::wstring name = other.DeviceName;
                const bool attached =
                    (other.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;
                other = DISPLAY_DEVICEW{};
                other.cb = sizeof(other);
                if (!attached || name == target) {
                    continue;
                }
                DEVMODEW other_mode{};
                other_mode.dmSize = sizeof(other_mode);
                if (EnumDisplaySettingsExW(name.c_str(), ENUM_CURRENT_SETTINGS, &other_mode,
                                           0) == 0) {
                    continue;
                }
                if (display_rects_intersect(x, y, w, h, other_mode.dmPosition.x,
                                            other_mode.dmPosition.y,
                                            static_cast<int>(other_mode.dmPelsWidth),
                                            static_cast<int>(other_mode.dmPelsHeight))) {
                    blocked = true;
                    break;
                }
            }
            if (!blocked) {
                DEVMODEW home = current;
                home.dmPosition.x = x;
                home.dmPosition.y = y;
                home.dmFields =
                    DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_POSITION;
                if (stage_restore_mode(target, home, CDS_UPDATEREGISTRY | CDS_NORESET) ==
                    DISP_CHANGE_SUCCESSFUL) {
                    commit_display_changes();
                } else {
                    commit_display_changes();
                }
            }
        }
    }
    return true;
}

bool reactivate_glasses_path(std::string& error) {
    std::vector<DISPLAYCONFIG_PATH_INFO> all_paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> all_modes;
    if (!query_display_config(QDC_ALL_PATHS, all_paths, all_modes, error)) {
        return false;
    }
    // Inactive glasses paths, branded targets first (a TCL match could be a
    // TV; the strict post-activation verify plus rollback is the backstop).
    std::vector<size_t> candidates;
    for (size_t i = 0; i < all_paths.size(); ++i) {
        const DISPLAYCONFIG_PATH_INFO& path = all_paths[i];
        if ((path.flags & DISPLAYCONFIG_PATH_ACTIVE) != 0) {
            continue;
        }
        DISPLAYCONFIG_TARGET_DEVICE_NAME target{};
        target.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        target.header.size = sizeof(target);
        target.header.adapterId = path.targetInfo.adapterId;
        target.header.id = path.targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&target.header) != ERROR_SUCCESS) {
            continue;
        }
        if (!is_glasses_friendly_name(target.monitorFriendlyDeviceName)) {
            continue;
        }
        const bool branded =
            contains_case_insensitive(target.monitorFriendlyDeviceName, L"smartglasses") ||
            contains_case_insensitive(target.monitorFriendlyDeviceName, L"rayneo");
        candidates.insert(branded ? candidates.begin() : candidates.end(), i);
    }
    if (candidates.empty()) {
        error = "no inactive glasses display path exists";
        return false;
    }
    const auto same_endpoint = [](const LUID& a, UINT32 a_id, const LUID& b, UINT32 b_id) {
        return a.HighPart == b.HighPart && a.LowPart == b.LowPart && a_id == b_id;
    };
    std::string last_error = "no inactive glasses path could be activated";
    for (size_t candidate : candidates) {
        const DISPLAYCONFIG_PATH_INFO& template_path = all_paths[candidate];
        std::vector<DISPLAYCONFIG_PATH_INFO> paths;
        std::vector<DISPLAYCONFIG_MODE_INFO> modes;
        if (!query_display_config(QDC_ONLY_ACTIVE_PATHS, paths, modes, error)) {
            return false;
        }
        bool conflicted = false;
        for (const DISPLAYCONFIG_PATH_INFO& active : paths) {
            if (same_endpoint(active.sourceInfo.adapterId, active.sourceInfo.id,
                              template_path.sourceInfo.adapterId,
                              template_path.sourceInfo.id) ||
                same_endpoint(active.targetInfo.adapterId, active.targetInfo.id,
                              template_path.targetInfo.adapterId,
                              template_path.targetInfo.id)) {
                conflicted = true;  // A source/target drives one active path.
                break;
            }
        }
        if (conflicted) {
            last_error = "all inactive glasses paths conflict with active ones";
            continue;
        }
        DISPLAYCONFIG_PATH_INFO submit = template_path;
        submit.flags |= DISPLAYCONFIG_PATH_ACTIVE;
        const UINT32 stored_src = template_path.sourceInfo.modeInfoIdx;
        const UINT32 stored_dst = template_path.targetInfo.modeInfoIdx;
        // QDC_ALL_PATHS marks inactive-path indexes INVALID per spec, so this
        // branch is defensive; when indexes are present they must name modes
        // for this path's own endpoints (and must be real indexes, not the
        // virtual-mode union). Anything else falls back to preferred mode.
        const bool indexes_usable =
            (template_path.flags & DISPLAYCONFIG_PATH_SUPPORT_VIRTUAL_MODE) == 0 &&
            stored_src != DISPLAYCONFIG_PATH_MODE_IDX_INVALID &&
            stored_dst != DISPLAYCONFIG_PATH_MODE_IDX_INVALID &&
            stored_src < all_modes.size() && stored_dst < all_modes.size();
        const bool have_stored =
            indexes_usable &&
            all_modes[stored_src].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE &&
            all_modes[stored_dst].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET &&
            same_endpoint(all_modes[stored_src].adapterId, all_modes[stored_src].id,
                          template_path.sourceInfo.adapterId, template_path.sourceInfo.id) &&
            same_endpoint(all_modes[stored_dst].adapterId, all_modes[stored_dst].id,
                          template_path.targetInfo.adapterId, template_path.targetInfo.id);
        // Preferred-mode construction shared by the first attempt (no stored
        // modes) and the retry (stored modes refused): target-native mode at
        // a free slot right of the desktop.
        const auto build_preferred_modes = [&](DISPLAYCONFIG_PATH_INFO& out_submit,
                                               std::vector<DISPLAYCONFIG_MODE_INFO>& out_modes) {
            DISPLAYCONFIG_TARGET_PREFERRED_MODE preferred{};
            preferred.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_PREFERRED_MODE;
            preferred.header.size = sizeof(preferred);
            preferred.header.adapterId = template_path.targetInfo.adapterId;
            preferred.header.id = template_path.targetInfo.id;
            if (DisplayConfigGetDeviceInfo(&preferred.header) != ERROR_SUCCESS ||
                preferred.width == 0 || preferred.height == 0) {
                return false;
            }
            DISPLAYCONFIG_MODE_INFO source{};
            source.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
            source.adapterId = template_path.sourceInfo.adapterId;
            source.id = template_path.sourceInfo.id;
            source.sourceMode.width = preferred.width;
            source.sourceMode.height = preferred.height;
            source.sourceMode.pixelFormat = DISPLAYCONFIG_PIXELFORMAT_32BPP;
            source.sourceMode.position.x = GetSystemMetrics(SM_XVIRTUALSCREEN) +
                                           GetSystemMetrics(SM_CXVIRTUALSCREEN);
            source.sourceMode.position.y = GetSystemMetrics(SM_YVIRTUALSCREEN);
            DISPLAYCONFIG_MODE_INFO target{};
            target.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_TARGET;
            target.adapterId = template_path.targetInfo.adapterId;
            target.id = template_path.targetInfo.id;
            target.targetMode = preferred.targetMode;
            out_submit.sourceInfo.modeInfoIdx = static_cast<UINT32>(out_modes.size());
            out_modes.push_back(source);
            out_submit.targetInfo.modeInfoIdx = static_cast<UINT32>(out_modes.size());
            out_modes.push_back(target);
            return true;
        };
        const size_t base_modes = modes.size();
        bool used_stored = false;
        if (have_stored) {
            submit.sourceInfo.modeInfoIdx = static_cast<UINT32>(modes.size());
            modes.push_back(all_modes[stored_src]);
            submit.targetInfo.modeInfoIdx = static_cast<UINT32>(modes.size());
            modes.push_back(all_modes[stored_dst]);
            used_stored = true;
        } else if (!build_preferred_modes(submit, modes)) {
            last_error = "an inactive glasses path has no usable mode";
            continue;
        }
        // Snapshots for rollback (non-const: SetDisplayConfig takes mutable
        // pointers, though it does not modify the submission).
        std::vector<DISPLAYCONFIG_PATH_INFO> pre_paths = paths;
        std::vector<DISPLAYCONFIG_MODE_INFO> pre_modes = modes;
        paths.push_back(submit);
        LONG apply_result = SetDisplayConfig(
            static_cast<UINT32>(paths.size()), paths.data(), static_cast<UINT32>(modes.size()),
            modes.data(), SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_SAVE_TO_DATABASE);
        if (apply_result != ERROR_SUCCESS && used_stored) {
            // Stored modes refused (stale row): rebuild preferred and retry
            // once before moving to the next candidate.
            modes.resize(base_modes);
            submit = template_path;
            submit.flags |= DISPLAYCONFIG_PATH_ACTIVE;
            if (!build_preferred_modes(submit, modes)) {
                last_error = "an inactive glasses path has no usable mode";
                continue;
            }
            paths.back() = submit;
            apply_result = SetDisplayConfig(
                static_cast<UINT32>(paths.size()), paths.data(),
                static_cast<UINT32>(modes.size()), modes.data(),
                SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_SAVE_TO_DATABASE);
        }
        if (apply_result != ERROR_SUCCESS) {
            last_error = "Windows refused to activate the glasses display path (code " +
                         std::to_string(apply_result) + ")";
            continue;
        }
        // Strict verify against the ACTIVATED endpoint (not any-attached
        // display): map the path back to its GDI device and require the
        // strict matcher there, else roll back (wrong display).
        bool verified = false;
        for (int attempt = 0; attempt < 20 && !verified; ++attempt) {
            std::vector<DISPLAYCONFIG_PATH_INFO> verify_paths;
            std::vector<DISPLAYCONFIG_MODE_INFO> verify_modes;
            std::string verify_error;
            if (query_display_config(QDC_ONLY_ACTIVE_PATHS, verify_paths, verify_modes,
                                     verify_error)) {
                for (const DISPLAYCONFIG_PATH_INFO& active : verify_paths) {
                    if (!same_endpoint(active.targetInfo.adapterId, active.targetInfo.id,
                                       template_path.targetInfo.adapterId,
                                       template_path.targetInfo.id)) {
                        continue;
                    }
                    DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
                    source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                    source.header.size = sizeof(source);
                    source.header.adapterId = active.sourceInfo.adapterId;
                    source.header.id = active.sourceInfo.id;
                    if (DisplayConfigGetDeviceInfo(&source.header) == ERROR_SUCCESS &&
                        is_display_attached(source.viewGdiDeviceName)) {
                        DISPLAY_DEVICEW adapter{};
                        adapter.cb = sizeof(adapter);
                        bool primary = false;
                        const std::wstring source_device = source.viewGdiDeviceName;
                        for (DWORD index = 0;
                             EnumDisplayDevicesW(nullptr, index, &adapter, 0); ++index) {
                            if (source_device == adapter.DeviceName) {
                                primary = (adapter.StateFlags &
                                           DISPLAY_DEVICE_PRIMARY_DEVICE) != 0;
                                break;
                            }
                            adapter = DISPLAY_DEVICEW{};
                            adapter.cb = sizeof(adapter);
                        }
                        DISPLAY_DEVICEW monitor{};
                        monitor.cb = sizeof(monitor);
                        if (EnumDisplayDevicesW(source.viewGdiDeviceName, 0, &monitor, 0) !=
                                0 &&
                            is_glasses_display(monitor.DeviceString, monitor.DeviceID,
                                               primary)) {
                            verified = true;
                        }
                    }
                    break;  // One active path per target; no need to look on.
                }
            }
            if (!verified) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
        if (verified) {
            return true;
        }
        // Not the glasses (a TCL TV, or the modes did not stick): resubmit
        // the pre-attempt set, SAVED (the apply above persisted the wrong
        // config; leaving it would poison the next recall).
        const LONG rollback_result = SetDisplayConfig(
            static_cast<UINT32>(pre_paths.size()), pre_paths.data(),
            static_cast<UINT32>(pre_modes.size()), pre_modes.data(),
            SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_SAVE_TO_DATABASE);
        last_error = rollback_result == ERROR_SUCCESS
                         ? "an activated display path did not resolve to the glasses"
                         : "rollback failed after a wrong-path activation (code " +
                               std::to_string(rollback_result) + ")";
    }
    error = last_error;
    return false;
}

namespace {

std::string narrow_display_string(const wchar_t* wide) {
    if (wide == nullptr || wide[0] == L'\0') {
        return "(none)";
    }
    const int bytes =
        WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    if (bytes <= 1) {
        return "(?)";
    }
    std::string out(static_cast<size_t>(bytes - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, out.data(), bytes, nullptr, nullptr);
    return out;
}

}  // namespace

std::string describe_display_landscape() {
    std::string out;
    DISPLAY_DEVICEW adapter{};
    adapter.cb = sizeof(adapter);
    for (DWORD index = 0; EnumDisplayDevicesW(nullptr, index, &adapter, 0); ++index) {
        const std::wstring name = adapter.DeviceName;
        const bool attached =
            (adapter.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;
        const bool primary =
            (adapter.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0;
        adapter = DISPLAY_DEVICEW{};
        adapter.cb = sizeof(adapter);
        DISPLAY_DEVICEW monitor{};
        monitor.cb = sizeof(monitor);
        const bool have_monitor = EnumDisplayDevicesW(name.c_str(), 0, &monitor, 0) != 0;
        out += "  gdi " + narrow_display_string(name.c_str()) +
               (attached ? " attached" : " detached") + (primary ? " primary" : "") +
               " monitor=" +
               (have_monitor ? narrow_display_string(monitor.DeviceString) + " " +
                                   narrow_display_string(monitor.DeviceID)
                             : "(no EDID)") +
               "\n";
    }
    UINT32 path_count = 0;
    UINT32 mode_count = 0;
    if (GetDisplayConfigBufferSizes(QDC_ALL_PATHS, &path_count, &mode_count) !=
            ERROR_SUCCESS ||
        path_count == 0) {
        out += "  qdc: query unavailable\n";
        return out;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
    if (QueryDisplayConfig(QDC_ALL_PATHS, &path_count, paths.data(), &mode_count,
                           modes.data(), nullptr) != ERROR_SUCCESS) {
        out += "  qdc: query failed\n";
        return out;
    }
    int active_paths = 0;
    std::set<std::string> inactive_named;
    for (UINT32 i = 0; i < path_count; ++i) {
        const DISPLAYCONFIG_PATH_INFO& path = paths[i];
        if ((path.flags & DISPLAYCONFIG_PATH_ACTIVE) != 0) {
            ++active_paths;
            continue;
        }
        DISPLAYCONFIG_TARGET_DEVICE_NAME target{};
        target.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        target.header.size = sizeof(target);
        target.header.adapterId = path.targetInfo.adapterId;
        target.header.id = path.targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&target.header) != ERROR_SUCCESS ||
            target.monitorFriendlyDeviceName[0] == L'\0') {
            continue;
        }
        const char* tech =
            path.targetInfo.outputTechnology == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL
                ? "internal"
                : "external";
        inactive_named.insert("  qdc inactive " + std::string(tech) + " " +
                              narrow_display_string(target.monitorFriendlyDeviceName));
    }
    out += "  qdc active paths: " + std::to_string(active_paths) + "\n";
    for (const std::string& line : inactive_named) {
        out += line + "\n";
    }
    return out;
}

bool restore_pinned_layout(const std::vector<DisplayModeSnapshot>& snapshots, VddClient& vdd,
                           std::string& error, const std::wstring& reattach_device) {
    if (snapshots.empty()) {
        error = "no display snapshots to restore";
        return false;
    }
    const DisplayModeSnapshot* primary = nullptr;
    for (const DisplayModeSnapshot& snapshot : snapshots) {
        if (snapshot.primary) {
            primary = &snapshot;
            break;
        }
    }
    if (primary == nullptr) {
        error = "no primary display snapshot to restore";
        return false;
    }
    const auto layout_of = [](const DisplayModeSnapshot& snapshot, int& x, int& y, int& w,
                              int& h) {
        x = static_cast<int>(snapshot.mode.dmPosition.x);
        y = static_cast<int>(snapshot.mode.dmPosition.y);
        w = static_cast<int>(snapshot.mode.dmPelsWidth);
        h = static_cast<int>(snapshot.mode.dmPelsHeight);
    };
    // VDDs out first: Windows recalls the pre-takeover arrangement for the
    // surviving set once the virtual displays are gone. The pins below then
    // converge whatever is left (usually nothing moves: the fast paths skip).
    vdd.disconnect();
    const bool drained = wait_for_no_virtual_displays(15000);
    const auto flush_pending = []() { commit_display_changes(); };
    // R1a: attach the primary snapshot when detached. Staging any mode
    // re-attaches it at its last position; the move home is R1b's (a commit
    // cannot move and re-primary a display it just attached). Names renumber
    // across churn, so each phase resolves through the stable monitor id.
    const std::wstring primary_r1a = resolve_live_device_name(
        live_device_identities(), primary->device_name, primary->monitor_id);
    if (!is_display_attached(primary_r1a)) {
        DEVMODEW mode = primary->mode;
        const LONG stage_result =
            stage_restore_mode(primary_r1a, mode, CDS_UPDATEREGISTRY | CDS_NORESET);
        if (stage_result != DISP_CHANGE_SUCCESSFUL) {
            flush_pending();
            error = "Windows rejected the primary display attach mode (code " +
                    std::to_string(stage_result) + ")";
            return false;
        }
        if (commit_display_changes() != DISP_CHANGE_SUCCESSFUL) {
            error = "Windows failed to re-attach the primary display";
            return false;
        }
        if (!wait_for_attach_state(primary_r1a, true)) {
            error = "the laptop display did not re-attach during the topology restore";
            return false;
        }
    }
    // R1b: the primary snapshot home, alone. Fresh map: R1a's attach commit
    // above is exactly the kind of churn that renumbers names.
    const std::wstring primary_r1b = resolve_live_device_name(
        live_device_identities(), primary->device_name, primary->monitor_id);
    {
        int x = 0;
        int y = 0;
        int w = 0;
        int h = 0;
        layout_of(*primary, x, y, w, h);
        if (!display_layout_matches(primary_r1b, x, y, w, h, primary->mode.dmDisplayOrientation, true,
                                    true)) {
            DEVMODEW mode = primary->mode;
            const LONG stage_result = stage_restore_mode(
                primary_r1b, mode, CDS_UPDATEREGISTRY | CDS_NORESET | CDS_SET_PRIMARY);
            if (stage_result != DISP_CHANGE_SUCCESSFUL) {
                flush_pending();
                error = "Windows rejected the primary display home mode (code " +
                        std::to_string(stage_result) + ")";
                return false;
            }
            if (commit_display_changes() != DISP_CHANGE_SUCCESSFUL) {
                error = "Windows failed to restore the primary display";
                return false;
            }
            if (!wait_for_display_layout(primary_r1b, x, y, w, h,
                                         primary->mode.dmDisplayOrientation, true, true)) {
                error = "the primary display did not return to its position";
                return false;
            }
        }
    }
    // R2: pin every other snapshot (never a VDD: anything still attached here
    // is stale and belongs to someone else).
    const std::set<std::wstring> virtual_devices = virtual_device_names();
    const auto live_r2 = live_device_identities();
    // The detached panel is force-attached only when its identity is proven:
    // a known monitor id that no longer enumerates means its old GDI name may
    // belong to another display now, which must not get the panel's mode.
    const auto forced_reattach = [&](const DisplayModeSnapshot& snapshot,
                                     const std::vector<std::pair<std::wstring, std::wstring>>&
                                         live_map) {
        if (reattach_device.empty() || snapshot.device_name != reattach_device) {
            return false;
        }
        if (snapshot.monitor_id.empty()) {
            return true;
        }
        return std::any_of(live_map.begin(), live_map.end(), [&](const auto& entry) {
            return entry.second == snapshot.monitor_id;
        });
    };
    for (const DisplayModeSnapshot& snapshot : snapshots) {
        if (snapshot.primary) {
            continue;
        }
        const std::wstring live = resolve_live_device_name(live_r2, snapshot.device_name,
                                                           snapshot.monitor_id);
        if (virtual_devices.contains(live)) {
            continue;
        }
        const bool must_reattach = forced_reattach(snapshot, live_r2);
        if (!is_display_attached(live) && !must_reattach) {
            continue;  // Unplugged since the snapshot; nothing to pin.
        }
        int x = 0;
        int y = 0;
        int w = 0;
        int h = 0;
        layout_of(snapshot, x, y, w, h);
        if (display_layout_matches(live, x, y, w, h, snapshot.mode.dmDisplayOrientation, true,
                                   false)) {
            continue;
        }
        DEVMODEW mode = snapshot.mode;
        const LONG stage_result =
            stage_restore_mode(live, mode, CDS_UPDATEREGISTRY | CDS_NORESET);
        if (stage_result != DISP_CHANGE_SUCCESSFUL) {
            flush_pending();
            error = "Windows rejected a display mode while restoring (code " +
                    std::to_string(stage_result) + ")";
            return false;
        }
    }
    if (commit_display_changes() != DISP_CHANGE_SUCCESSFUL) {
        error = "Windows failed to restore the display positions";
        return false;
    }
    for (const DisplayModeSnapshot& snapshot : snapshots) {
        if (snapshot.primary) {
            continue;
        }
        // The attach commit above is churn that can renumber names: resolve
        // the re-attached panel through a fresh map.
        const auto live_now = live_device_identities();
        const bool must_reattach = forced_reattach(snapshot, live_now);
        const std::wstring live = resolve_live_device_name(
            must_reattach ? live_now : live_r2, snapshot.device_name, snapshot.monitor_id);
        if (virtual_devices.contains(live)) {
            continue;
        }
        if (!is_display_attached(live) && !must_reattach) {
            continue;
        }
        int x = 0;
        int y = 0;
        int w = 0;
        int h = 0;
        layout_of(snapshot, x, y, w, h);
        if (!wait_for_display_layout(live, x, y, w, h, snapshot.mode.dmDisplayOrientation,
                                     true, false)) {
            error = "a display did not return to its position";
            return false;
        }
    }
    if (!drained) {
        error = "some virtual displays are still attached";
        return false;
    }
    return true;
}

int query_taskbar_state() {
    APPBARDATA data{};
    data.cbSize = sizeof(data);
    data.hWnd = FindWindowW(L"Shell_TrayWnd", nullptr);
    return static_cast<int>(SHAppBarMessage(ABM_GETSTATE, &data));
}

namespace {

std::wstring lower_copy(const std::wstring& text) {
    std::wstring out = text;
    for (wchar_t& ch : out) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return out;
}

struct NoticeTextScan {
    std::vector<std::wstring> texts;
};

BOOL CALLBACK collect_child_text(HWND child, LPARAM param) {
    auto* scan = reinterpret_cast<NoticeTextScan*>(param);
    wchar_t text[512]{};
    if (GetWindowTextW(child, text, 512) > 0) {
        scan->texts.emplace_back(text);
    }
    return TRUE;
}

std::wstring process_image_of(HWND hwnd) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (process == nullptr) {
        return {};
    }
    wchar_t path[MAX_PATH]{};
    DWORD size = MAX_PATH;
    const BOOL ok = QueryFullProcessImageNameW(process, 0, path, &size);
    CloseHandle(process);
    return ok ? std::wstring(path, size) : std::wstring{};
}

struct NoticeSweep {
    std::vector<HWND> matches;
};

BOOL CALLBACK find_autohide_notice(HWND hwnd, LPARAM param) {
    if (!IsWindowVisible(hwnd)) {
        return TRUE;
    }
    // The class comes first: it is a cheap filter, and unlike GetWindowTextW it
    // never sends a message. The sweep runs on the housekeeping thread, and
    // reading the title of the engine's own render window would wait for the
    // render thread, which waits for this one while the engine stops.
    wchar_t title[64]{};
    wchar_t window_class[64]{};
    GetClassNameW(hwnd, window_class, 64);
    if (std::wcscmp(window_class, L"#32770") != 0) {
        return TRUE;
    }
    // A dialog of our own process (a driver or shell hook can open one on the
    // render thread) would wait in the same way.
    DWORD owner = 0;
    GetWindowThreadProcessId(hwnd, &owner);
    if (owner == GetCurrentProcessId()) {
        return TRUE;
    }
    GetWindowTextW(hwnd, title, 64);
    if (std::wcscmp(title, L"Taskbar") != 0) {
        return TRUE;
    }
    NoticeTextScan scan;
    EnumChildWindows(hwnd, collect_child_text, reinterpret_cast<LPARAM>(&scan));
    if (is_taskbar_autohide_notice(title, window_class, process_image_of(hwnd), scan.texts)) {
        reinterpret_cast<NoticeSweep*>(param)->matches.push_back(hwnd);
    }
    return TRUE;
}

}  // namespace

bool is_taskbar_autohide_notice(const std::wstring& title, const std::wstring& window_class,
                                const std::wstring& process_image,
                                const std::vector<std::wstring>& texts) {
    if (title != L"Taskbar" || window_class != L"#32770") {
        return false;
    }
    const std::wstring image = lower_copy(process_image);
    const size_t slash = image.find_last_of(L"\\/");
    const std::wstring base = slash == std::wstring::npos ? image : image.substr(slash + 1);
    if (base != L"explorer.exe") {
        return false;
    }
    // Measured live: the notice is a TaskDialog whose message lives in a
    // DirectUIHWND (no readable window text); its only readable child is the
    // OK button. A classic MessageBox variant exposes the message as a Static.
    // Every readable child must be the message or the OK button: any other
    // control (Cancel, a choice) means this is not the notice.
    bool ok_button = false;
    for (const std::wstring& text : texts) {
        const std::wstring lowered = lower_copy(text);
        if (lowered.find(L"auto-hide toolbar") != std::wstring::npos ||
            lowered.find(L"already hidden on this side") != std::wstring::npos) {
            continue;
        }
        if (lowered != L"ok") {
            return false;
        }
        ok_button = true;
    }
    return ok_button;
}

int dismiss_taskbar_autohide_notices() {
    NoticeSweep sweep;
    EnumWindows(find_autohide_notice, reinterpret_cast<LPARAM>(&sweep));
    for (HWND notice : sweep.matches) {
        PostMessageW(notice, WM_CLOSE, 0, 0);  // the dialog's only button is OK
    }
    return static_cast<int>(sweep.matches.size());
}

namespace {

// Re-applies a taskbar state captured at takeover. Best-effort, never fatal:
// the taskbar must not fail a display restore. Explorer recreates the tray
// asynchronously after display churn (the minimize waves prove its reactions
// lag display events by seconds), so a single set-and-check can pass and
// then flip: require the wanted state to hold steady for 3 s, re-setting on
// every deviation, within a 15 s budget. Returns true when a set was needed
// and the final state matches.
int masked_taskbar_state() {
    return query_taskbar_state() & (ABS_AUTOHIDE | ABS_ALWAYSONTOP);
}

bool reapply_taskbar_state(int saved_state) {
    const int want = saved_state & (ABS_AUTOHIDE | ABS_ALWAYSONTOP);
    bool applied = false;
    int steady_ms = 0;
    for (int elapsed = 0; elapsed < 15000; elapsed += 500) {
        if (masked_taskbar_state() == want) {
            steady_ms += 500;
            if (steady_ms >= 3000) {
                return applied;
            }
        } else {
            steady_ms = 0;
            APPBARDATA data{};
            data.cbSize = sizeof(data);
            data.hWnd = FindWindowW(L"Shell_TrayWnd", nullptr);
            data.lParam = want;
            SHAppBarMessage(ABM_SETSTATE, &data);
            applied = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    return applied && masked_taskbar_state() == want;
}

void refresh_saved_taskbar_state(WorkspaceTopology& topo) {
    if (topo.taskbar_state < 0) {
        return;
    }
    topo.taskbar_before = query_taskbar_state();
    topo.taskbar_reapplied = reapply_taskbar_state(topo.taskbar_state);
    topo.taskbar_after = query_taskbar_state();
}

}  // namespace

bool restore_display_topology(WorkspaceTopology& topo, VddClient& vdd, std::string& error) {
    if (!topo.active) {
        return true;
    }
    // Fresh pre-wave iconic state: a takeover-era snapshot would be stale by
    // the whole session, and unminimizing a window the user minimized mid-run
    // would fight them.
    std::set<HWND> was_iconic;
    snapshot_iconic_windows(was_iconic);
    if (!restore_pinned_layout(topo.snapshots, vdd, error, topo.detached_device)) {
        // Pins failed, but the user's taskbar preference is still ours to
        // hand back: the churn already happened either way.
        refresh_saved_taskbar_state(topo);
        return false;
    }
    topo.windows_restored = restore_windows_home(topo.migrated_windows);
    // The restore leg's unplug wave re-minimizes after the move-back (stale
    // center-association, one wave per vanishing device): unminimize until
    // quiet, then hand focus back where the takeover found it.
    topo.windows_repaired = 0;
    // The windows' homes are on the panel the takeover detached, which is not
    // always the primary (an external primary with a secondary laptop panel).
    const DisplayModeSnapshot* primary = nullptr;
    for (const DisplayModeSnapshot& snapshot : topo.snapshots) {
        if (!topo.detached_device.empty() && snapshot.device_name == topo.detached_device) {
            primary = &snapshot;
            break;
        }
    }
    for (const DisplayModeSnapshot& snapshot : topo.snapshots) {
        if (primary == nullptr && snapshot.primary) {
            primary = &snapshot;
            break;
        }
    }
    if (primary != nullptr) {
        RECT laptop_home{};
        laptop_home.left = primary->mode.dmPosition.x;
        laptop_home.top = primary->mode.dmPosition.y;
        laptop_home.right = laptop_home.left + static_cast<LONG>(primary->mode.dmPelsWidth);
        laptop_home.bottom = laptop_home.top + static_cast<LONG>(primary->mode.dmPelsHeight);
        topo.windows_repaired =
            repair_restore_wave(topo.migrated_windows, was_iconic, laptop_home, 10000);
    }
    if (topo.focus_window != nullptr) {
        SetForegroundWindow(topo.focus_window);
    }
    refresh_saved_taskbar_state(topo);
    topo.active = false;
    return true;
}

}  // namespace gt
