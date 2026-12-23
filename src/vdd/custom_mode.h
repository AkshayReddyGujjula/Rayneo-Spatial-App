#pragma once

#include <array>
#include <functional>
#include <optional>
#include <string>

namespace gt {

// Registering an exact 1920x1080 @ 120 Hz mode with the Parsec VDD.
//
// The driver offers 24/30/60/144/240 Hz at 1080p. It also reads up to five
// extra modes from HKLM\SOFTWARE\Parsec\vdd\<0..4> (DWORD width, height, hz)
// when its adapter starts, so a new mode needs an administrator once and an
// adapter restart (or a Windows restart). Slots 2 to 4 belong to Parsec's own
// host, which deletes and rewrites them at the start of a session.

inline constexpr int kVddModeSlots = 5;

struct VddCustomMode {
    int width = 0;
    int height = 0;
    int hz = 0;
    // Written by this app (a marker value beside the three the driver reads).
    // Only such a slot is ever removed again.
    bool ours = false;

    bool same_mode(const VddCustomMode& other) const {
        return width == other.width && height == other.height && hz == other.hz;
    }
};
inline constexpr VddCustomMode kExact120Mode{1920, 1080, 120, true};

// One entry per slot; empty when the driver would ignore it (missing or all
// values 0). A half-written slot is foreign, never free.
using VddModeSlots = std::array<std::optional<VddCustomMode>, kVddModeSlots>;

// Pure planning (unit-tested).
// The slot already holding `mode`, whoever wrote it, or -1.
int find_custom_mode(const VddModeSlots& slots, const VddCustomMode& mode);
// The slot to write `mode` to: its present one, else the lowest free one
// (0 and 1 first: Parsec's host never touches those). -1 when all are taken;
// a foreign slot is never chosen.
int plan_custom_mode_slot(const VddModeSlots& slots, const VddCustomMode& mode);
// The slot to clear when undoing: ours and still holding `mode`, or -1.
int plan_custom_mode_removal(const VddModeSlots& slots, const VddCustomMode& mode);

// Outcome of the elevated helper; the value is its process exit code, so
// never renumber. 1 is left to "crashed / could not start".
enum class CustomModeResult : int {
    Done = 0,             // registered (or removed) and the adapter restarted
    RestartNeeded = 10,   // registry is right; the driver reads it after a restart
    NoFreeSlot = 11,      // all five slots hold other modes; nothing changed
    WriteFailed = 12,     // the registry refused (not elevated?); nothing changed
    DriverMissing = 13,   // no Parsec VDD on this PC; nothing changed
};
// Any other exit code reads as WriteFailed (nothing can be claimed).
CustomModeResult custom_mode_result_from_exit_code(unsigned long code);

// Machine access, injectable for the selftest.
struct CustomModeOps {
    std::function<bool(VddModeSlots&)> read_slots;
    std::function<bool(int slot, const VddCustomMode&)> write_slot;
    std::function<bool(int slot)> clear_slot;
    std::function<bool()> driver_present;
    // Active virtual displays block the adapter restart (it would unplug
    // them, whoever they belong to).
    std::function<bool()> displays_active;
    std::function<bool()> restart_adapter;
};
CustomModeOps win32_custom_mode_ops();

// Runs in the elevated helper process. An already registered mode is not
// written again, but the adapter is still restarted, so pressing the button
// twice repairs a restart that failed the first time.
CustomModeResult register_custom_mode(const CustomModeOps& ops, const VddCustomMode& mode);
// Undo. With nothing of ours to remove it reports Done and touches nothing.
CustomModeResult unregister_custom_mode(const CustomModeOps& ops, const VddCustomMode& mode);

// Read-only, no administrator needed. False when the key exists but could
// not be read; a missing key is five empty slots.
bool read_vdd_custom_modes(VddModeSlots& slots);

}  // namespace gt
