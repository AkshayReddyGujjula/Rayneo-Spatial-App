#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <functional>
#include <string>
#include <vector>

namespace gt {

// Refresh-rate policy for one engine session. One target rate (--refresh-hz,
// default 120) drives both sides: the glasses are switched to it when their
// panel lists it at the current resolution, and the virtual desktops run at
// the same target, never faster than the glasses can show.

inline constexpr int kDefaultRefreshHz = 120;

// Windows reports the fractional (NTSC) rates rounded down: 59 is 59.94, 119
// is 119.88. Both mean the nominal rate for every decision here. 0 and 1 mean
// "driver default" in a DEVMODE, i.e. unknown: returned as 0.
int nominal_refresh_rate(int hz);

// Rate for a virtual desktop (pure): the target when listed (its fractional
// twin counts, the exact integer wins); else the lowest listed rate above it,
// because the next one down (60 for a 120 Hz target on the Parsec VDD) halves
// the smoothness; else the highest listed. 0 when nothing is listed.
// Not for physical displays: those keep choose_refresh_rate's rule of never
// going above the preference.
int choose_desktop_refresh_rate(const std::vector<int>& available, int target_hz);

// The same choice when Windows can refuse a listed mode: `accepts` tests one
// rate. After the first choice comes the next rate above the target, then the
// rates below it downwards. When every test fails the first choice is
// returned, so a display that cannot be tested behaves as if untested.
int choose_accepted_refresh_rate(const std::vector<int>& available, int target_hz,
                                 const std::function<bool(int)>& accepts);

// Target for the virtual desktops: the option, capped at what the display
// they are shown on really runs at (desktops faster than the glasses only
// cost power). An unknown display rate leaves the option alone.
int session_refresh_target(int option_hz, int shown_on_hz);

// Current rate of a display as Windows reports it, 0 when unknown.
int current_refresh_rate(const std::wstring& device_name);

// The session-only mode switch of the glasses, injectable for the selftest.
struct GlassesRateOps {
    // Live GDI name of the attached glasses, empty when not attached. With an
    // empty `monitor_id` it finds the glasses and fills the id in; after that
    // it resolves by id only (GDI names renumber across display churn).
    std::function<std::wstring(std::wstring& monitor_id)> resolve;
    std::function<bool(const std::wstring&, DEVMODEW&)> read_mode;
    std::function<std::vector<DEVMODEW>(const std::wstring&)> list_modes;
    // ChangeDisplaySettingsEx; a null mode means the stored (registry) mode.
    std::function<LONG(const std::wstring&, DEVMODEW*, DWORD flags)> change;
    std::function<void(int)> sleep_ms;
};
GlassesRateOps win32_glasses_rate_ops();

// Switches the glasses to the session's refresh rate and puts their own rate
// back when destroyed. Every step is best-effort: a refusal is logged and the
// session carries on at the rate the glasses have.
//
// The change itself is dynamic (never CDS_UPDATEREGISTRY), so Windows' stored
// arrangement keeps the user's rate. One exception: a layout reload that moves
// the glasses aside stores their live mode, rate included. A normal exit puts
// the old rate back; after a crash the glasses then stay at the session rate
// (docs/performance/refresh.md). The price of a dynamic change: every commit that re-applies the stored
// settings (a layout reload, a re-pin) can drop the glasses back, which is
// what reassert() is for.
class GlassesRateSession {
public:
    explicit GlassesRateSession(GlassesRateOps ops) : ops_(std::move(ops)) {}
    ~GlassesRateSession() { restore(); }
    GlassesRateSession(const GlassesRateSession&) = delete;
    GlassesRateSession& operator=(const GlassesRateSession&) = delete;

    // Read-only, before the takeover: remembers the glasses' own rate and
    // returns the nominal rate they will have after apply(target_hz). 0 when
    // the glasses are not attached or their rate is unknown.
    int plan(int target_hz);
    // Switches when needed: CDS_TEST, change, bounded readback. A failure
    // that leaves the wrong resolution behind is undone at once. True when
    // the glasses run at the target afterwards.
    bool apply(int target_hz);
    // After our own display commits: sets the session rate again when Windows
    // fell back. No-op unless apply() changed the mode. Gives up after three
    // failures in a row.
    void reassert();
    // Stops asking for the session rate and works with the rate the glasses
    // have now, so that a later reassert() cannot fight that decision.
    void accept_current();
    // Puts the original rate back if (and only if) the display still runs at
    // the rate this session set; a rate chosen meanwhile is left alone.
    void restore();

    // True when apply() found the glasses (whatever the outcome).
    bool attempted() const { return attempted_; }
    bool changed() const { return changed_; }

private:
    bool switch_to(const std::wstring& device, const DEVMODEW& from, int hz, bool test_first);
    bool pick_mode(const std::wstring& device, const DEVMODEW& current, int hz, DEVMODEW& mode);

    GlassesRateOps ops_;
    std::wstring monitor_id_;
    int original_hz_ = 0;  // as Windows reported it (59 stays 59)
    int applied_hz_ = 0;   // nominal
    int reassert_failures_ = 0;
    bool reassert_stopped_ = false;
    bool attempted_ = false;
    bool changed_ = false;
};

}  // namespace gt
