#include "vdd/custom_mode.h"

#include "vdd/display_config.h"
#include "vdd/vdd_client.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cwchar>
#include <iterator>
#include <string>
#include <vector>

namespace gt {
namespace {

constexpr wchar_t kSlotsKey[] = L"SOFTWARE\\Parsec\\vdd";
constexpr wchar_t kOwnerValue[] = L"owner";
constexpr wchar_t kOwnerText[] = L"RayNeo Spatial";

std::wstring slot_key(int slot) {
    return std::wstring(kSlotsKey) + L"\\" + std::to_wstring(slot);
}

// ERROR_FILE_NOT_FOUND leaves value at 0 and still succeeds.
bool read_dword(HKEY key, const wchar_t* name, int& value) {
    DWORD data = 0;
    DWORD size = sizeof(data);
    const LSTATUS status = RegGetValueW(key, nullptr, name, RRF_RT_REG_DWORD, nullptr, &data, &size);
    value = status == ERROR_SUCCESS ? static_cast<int>(data) : 0;
    return status == ERROR_SUCCESS || status == ERROR_FILE_NOT_FOUND;
}

bool write_slot(int slot, const VddCustomMode& mode) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, slot_key(slot).c_str(), 0, nullptr, 0,
                        KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    const auto put = [&](const wchar_t* name, int value) {
        const DWORD data = static_cast<DWORD>(value);
        return RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&data),
                              sizeof(data)) == ERROR_SUCCESS;
    };
    // The marker first: a write that fails half-way is then still known as ours.
    const bool ok = RegSetValueExW(key, kOwnerValue, 0, REG_SZ,
                                   reinterpret_cast<const BYTE*>(kOwnerText),
                                   sizeof(kOwnerText)) == ERROR_SUCCESS &&
                    put(L"width", mode.width) && put(L"height", mode.height) && put(L"hz", mode.hz);
    RegCloseKey(key);
    return ok;
}

bool clear_slot(int slot) {
    return RegDeleteKeyExW(HKEY_LOCAL_MACHINE, slot_key(slot).c_str(), KEY_WOW64_64KEY, 0) ==
           ERROR_SUCCESS;
}

}  // namespace

int find_custom_mode(const VddModeSlots& slots, const VddCustomMode& mode) {
    for (int slot = 0; slot < kVddModeSlots; ++slot) {
        const auto& entry = slots[static_cast<size_t>(slot)];
        if (entry && entry->same_mode(mode)) {
            return slot;
        }
    }
    return -1;
}

int plan_custom_mode_slot(const VddModeSlots& slots, const VddCustomMode& mode) {
    const int present = find_custom_mode(slots, mode);
    if (present >= 0) {
        return present;
    }
    for (int slot = 0; slot < kVddModeSlots; ++slot) {
        if (!slots[static_cast<size_t>(slot)]) {
            return slot;
        }
    }
    return -1;
}

int plan_custom_mode_removal(const VddModeSlots& slots, const VddCustomMode& mode) {
    for (int slot = 0; slot < kVddModeSlots; ++slot) {
        const auto& entry = slots[static_cast<size_t>(slot)];
        if (entry && entry->ours && entry->same_mode(mode)) {
            return slot;
        }
    }
    return -1;
}

CustomModeResult custom_mode_result_from_exit_code(unsigned long code) {
    for (const CustomModeResult known :
         {CustomModeResult::Done, CustomModeResult::RestartNeeded, CustomModeResult::NoFreeSlot,
          CustomModeResult::DriverMissing}) {
        if (code == static_cast<unsigned long>(known)) {
            return known;
        }
    }
    return CustomModeResult::WriteFailed;
}

CustomModeResult register_custom_mode(const CustomModeOps& ops, const VddCustomMode& mode) {
    if (!ops.driver_present()) {
        return CustomModeResult::DriverMissing;
    }
    VddModeSlots slots;
    if (!ops.read_slots(slots)) {
        return CustomModeResult::WriteFailed;
    }
    const int slot = plan_custom_mode_slot(slots, mode);
    if (slot < 0) {
        return CustomModeResult::NoFreeSlot;
    }
    const bool present = slots[static_cast<size_t>(slot)].has_value();
    if (!present && !ops.write_slot(slot, mode)) {
        ops.clear_slot(slot);  // it was free: leave no half-written mode
        return CustomModeResult::WriteFailed;
    }
    return !ops.displays_active() && ops.restart_adapter() ? CustomModeResult::Done
                                                           : CustomModeResult::RestartNeeded;
}

CustomModeResult unregister_custom_mode(const CustomModeOps& ops, const VddCustomMode& mode) {
    VddModeSlots slots;
    if (!ops.read_slots(slots)) {
        return CustomModeResult::WriteFailed;
    }
    const int slot = plan_custom_mode_removal(slots, mode);
    if (slot < 0) {
        return CustomModeResult::Done;
    }
    if (!ops.clear_slot(slot)) {
        return CustomModeResult::WriteFailed;
    }
    return !ops.displays_active() && ops.restart_adapter() ? CustomModeResult::Done
                                                           : CustomModeResult::RestartNeeded;
}

bool read_vdd_custom_modes(VddModeSlots& slots) {
    slots = VddModeSlots{};
    for (int slot = 0; slot < kVddModeSlots; ++slot) {
        HKEY key = nullptr;
        const LSTATUS opened = RegOpenKeyExW(HKEY_LOCAL_MACHINE, slot_key(slot).c_str(), 0,
                                             KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key);
        if (opened == ERROR_FILE_NOT_FOUND || opened == ERROR_PATH_NOT_FOUND) {
            continue;
        }
        if (opened != ERROR_SUCCESS) {
            return false;
        }
        VddCustomMode mode;
        // A value of another type is foreign data: report it as unreadable
        // rather than as a free slot.
        const bool read = read_dword(key, L"width", mode.width) &&
                          read_dword(key, L"height", mode.height) && read_dword(key, L"hz", mode.hz);
        wchar_t owner[64]{};
        DWORD size = sizeof(owner);
        mode.ours = RegGetValueW(key, nullptr, kOwnerValue, RRF_RT_REG_SZ, nullptr, owner, &size) ==
                        ERROR_SUCCESS &&
                    std::wcscmp(owner, kOwnerText) == 0;
        RegCloseKey(key);
        if (!read) {
            return false;
        }
        if (mode.width != 0 || mode.height != 0 || mode.hz != 0) {
            slots[static_cast<size_t>(slot)] = mode;
        }
    }
    return true;
}

CustomModeOps win32_custom_mode_ops() {
    CustomModeOps ops;
    ops.read_slots = read_vdd_custom_modes;
    ops.write_slot = write_slot;
    ops.clear_slot = clear_slot;
    ops.driver_present = [] {
        return VddClient::driver_status() != VddDriverStatus::NotInstalled;
    };
    ops.displays_active = [] {
        const auto displays = enumerate_virtual_displays();
        return std::any_of(displays.begin(), displays.end(),
                           [](const VirtualDisplayInfo& display) { return display.active; });
    };
    ops.restart_adapter = restart_vdd_adapter;
    return ops;
}

}  // namespace gt
