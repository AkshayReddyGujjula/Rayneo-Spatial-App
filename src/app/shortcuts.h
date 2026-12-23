#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>

namespace gt {

// Every shortcut that works in any app while the workspace runs. The one list
// behind the registration (spatial_desk.cpp), the panel in the glasses
// (shortcut_panel_image.cpp) and the controller's card (ui_pages.cpp).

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
    kHotkeyShowShortcuts = 10,
};

enum class ShortcutGroup { Tracking, View, Mouse, Workspace };

inline const wchar_t* shortcut_group_name(ShortcutGroup group) {
    switch (group) {
        case ShortcutGroup::Tracking: return L"Tracking";
        case ShortcutGroup::View: return L"View";
        case ShortcutGroup::Mouse: return L"Mouse";
        case ShortcutGroup::Workspace: break;
    }
    return L"Workspace";
}

struct Shortcut {
    HotkeyId id;
    UINT modifiers;
    UINT key;
    const wchar_t* keys;         // as people write it; '+' separates the key caps
    const wchar_t* label;        // a few words, for the log
    const wchar_t* description;  // for the panel and the controller's card
    ShortcutGroup group;
};

// Entries of one group stand together.
inline constexpr Shortcut kShortcuts[] = {
    {kHotkeyRecenter, MOD_CONTROL | MOD_SHIFT, 'R', L"Ctrl+Shift+R", L"recenter",
     L"Put the centre screen in front of you", ShortcutGroup::Tracking},
    {kHotkeyToggleYaw, MOD_CONTROL | MOD_ALT, 'Y', L"Ctrl+Alt+Y", L"yaw tracking",
     L"Left-right head tracking (yaw) on or off", ShortcutGroup::Tracking},
    {kHotkeyTogglePitch, MOD_CONTROL | MOD_ALT, 'P', L"Ctrl+Alt+P", L"pitch tracking",
     L"Up-down head tracking (pitch) on or off", ShortcutGroup::Tracking},
    {kHotkeyZoom, MOD_CONTROL | MOD_ALT, 'X', L"Ctrl+Alt+X", L"zoom looked-at screen",
     L"Zoom the screen you look at, or put it back", ShortcutGroup::View},
    {kHotkeyCycleStabilise, MOD_CONTROL | MOD_ALT, 'S', L"Ctrl+Alt+S", L"reading stabilisation",
     L"Change reading stabilisation (off to ultra)", ShortcutGroup::View},
    {kHotkeyCursorToCenter, MOD_CONTROL | MOD_ALT, 'F', L"Ctrl+Alt+F", L"cursor to centre",
     L"Move the mouse to the centre screen", ShortcutGroup::Mouse},
    {kHotkeyCursorToLookedAt, MOD_CONTROL | MOD_ALT, 'H', L"Ctrl+Alt+H",
     L"cursor to looked-at screen", L"Move the mouse to the screen you look at", ShortcutGroup::Mouse},
    {kHotkeyShowShortcuts, MOD_CONTROL | MOD_SHIFT, 'Z', L"Ctrl+Shift+Z", L"hold to show shortcuts",
     L"Hold to see these shortcuts in the glasses", ShortcutGroup::Workspace},
    {kHotkeyQuit, MOD_CONTROL | MOD_ALT, 'Q', L"Ctrl+Alt+Q", L"quit", L"Close the workspace",
     ShortcutGroup::Workspace},
    {kHotkeyExitWorkspace, MOD_CONTROL | MOD_SHIFT, VK_OEM_5, L"Ctrl+Shift+\\", L"exit workspace",
     L"Close the workspace (same as Ctrl+Alt+Q)", ShortcutGroup::Workspace},
};

// Every key of it is down. down: whether one key is down right now.
template <class KeyDown>
bool shortcut_held(const Shortcut& shortcut, const KeyDown& down) {
    return down(shortcut.key) && ((shortcut.modifiers & MOD_CONTROL) == 0 || down(VK_CONTROL)) &&
           ((shortcut.modifiers & MOD_SHIFT) == 0 || down(VK_SHIFT)) &&
           ((shortcut.modifiers & MOD_ALT) == 0 || down(VK_MENU));
}

// A set of shortcuts, one bit per id.
using ShortcutSet = uint32_t;
inline constexpr ShortcutSet shortcut_bit(HotkeyId id) { return ShortcutSet{1} << id; }

}  // namespace gt
