#pragma once

// Hover help for the controller dashboard: one topic per setting, each naming
// what it does plus the effect of raising/lowering it where that applies.
// Header-only so the app and the selftest share the table with no build change.

#include "app_shell/app_layout.h"

namespace gt {

enum class HelpTopic {
    StatusEngine = 0,
    StatusDisplay,
    StatusCalibration,
    StatusHid,
    StatusVdd,
    StatusLayoutFile,
    StatusTelemetry,
    StatusEngineLog,
    EngineStartWorkspace,
    EngineStartPreview,
    EngineStop,
    EngineRecenter,
    EngineReloadLayout,
    EngineYawToggle,
    EnginePitchToggle,
    EngineNoImu,
    DiagCalibration,
    DiagEngineLog,
    DiagLogsFolder,
    DiagCloseToTray,
    DiagRecoverDisplays,
    LayoutFactory,
    LayoutUserPresets,
    LayoutPresetSave,
    LayoutPresetDelete,
    LayoutAddScreen,
    LayoutRemoveScreen,
    LayoutSave,
    LayoutRevert,
    EditorCanvas,
    FieldYaw,
    FieldPitch,
    FieldRoll,
    FieldDistance,
    FieldWidth,
    FieldHeight,
    FieldFov,
    FieldActiveFps,
    FieldMidFps,
    FieldIdleFps,
    FieldEnterDeg,
    FieldLeaveDeg,
    FieldPortrait,
    HeaderRefresh,
    EditorFullscreen,
    EditorDimToggle,
    ComfortStabilise,
    ComfortDimMode,
    ComfortBrightness,
    ComfortFocusDim,
    ComfortSharpText,
    ComfortRestOnTable,
    ComfortSharpStrength,
    ComfortZoom,
    ComfortNightTint,
    ComfortNightStrength,
    ComfortCursorCenter,
    CalibrationHeadInApp,
    CalibrationMag,
    EngineMotionPrediction,
    HeadingLockStatus,
    SettingsTheme,
    SettingsSetupGuide,
    EngineMagTrackHardIron,
    CalibrationEarbuds,
    EngineDisplayScale,
    EngineRefreshHz,
    EngineExactRefresh,
    DiagSmoothness,
    Count,
};

inline const wchar_t* help_text(HelpTopic topic) {
    switch (topic) {
        case HelpTopic::StatusEngine:
            return L"Whether the render engine process is running and healthy. Start "
                   L"workspace (or preview) if it is stopped; open the engine log below "
                   L"when it reports an error.";
        case HelpTopic::StatusDisplay:
            return L"Whether the RayNeo glasses display was found as a Windows monitor. "
                   L"It must read 'present' in Extend mode before Start workspace; use "
                   L"Recover displays if the glasses vanish after sleep.";
        case HelpTopic::StatusCalibration:
            return L"Whether config/orientation.json holds a usable sensor-to-head "
                   L"calibration. Without it the app refuses head tracking; run "
                   L"calibration from the Tracking page.";
        case HelpTopic::StatusHid:
            return L"Whether the glasses IMU answered over USB HID. 'Not found' means the "
                   L"cable, the HID driver or the glasses' USB mode needs attention "
                   L"before tracking can start.";
        case HelpTopic::StatusVdd:
            return L"Whether the Parsec virtual-display driver is installed and ready. "
                   L"Workspace mode needs it to create the real Windows monitors; "
                   L"without it use Start preview.";
        case HelpTopic::StatusLayoutFile:
            return L"Whether the active layout file parsed and validated. A problem here "
                   L"blocks Start; Revert on the Layout page restores the last saved file.";
        case HelpTopic::StatusTelemetry:
            return L"Whether the engine is recording its per-frame diagnostics CSV. It "
                   L"lands in the logs folder and is the first thing to attach when "
                   L"reporting a tracking bug.";
        case HelpTopic::StatusEngineLog:
            return L"Size and path of the engine's own log file. Open it from the "
                   L"Diagnostics page when the engine misbehaves or exits unexpectedly.";
        case HelpTopic::EngineStartWorkspace:
            return L"Creates real Windows virtual monitors and renders them as "
                   L"world-locked screens on the glasses. Switches the laptop panel off "
                   L"until exit; quitting restores everything.";
        case HelpTopic::EngineStartPreview:
            return L"Renders labelled test screens without touching your displays or "
                   L"needing the Parsec driver. Use it to arrange screens and check "
                   L"tracking safely.";
        case HelpTopic::EngineStop:
            return L"Asks the engine to quit gracefully: virtual desktops are removed and "
                   L"your display layout is restored. The controller waits up to a "
                   L"minute for the restore.";
        case HelpTopic::EngineRecenter:
            return L"Re-zeros head tracking where you are looking now (same as R / "
                   L"Ctrl+Shift+R). Press it whenever the centre drifts or after putting "
                   L"the glasses on.";
        case HelpTopic::EngineReloadLayout:
            return L"Tells the running engine to re-read the layout file right now. Save "
                   L"and apply on the Layout page already does this; use it after "
                   L"hand-editing JSON.";
        case HelpTopic::EngineYawToggle:
            return L"Enables panning: looking left/right moves the view. Turn it off to "
                   L"freeze yaw while keeping pitch; Ctrl+Alt+Y does the same from anywhere.";
        case HelpTopic::EnginePitchToggle:
            return L"Enables nodding: looking up/down moves the view. Turn it off to freeze "
                   L"pitch while keeping yaw; Ctrl+Alt+P does the same from anywhere.";
        case HelpTopic::EngineNoImu:
            return L"Preview ignores the glasses IMU and pins the camera still. Only for "
                   L"arranging screens at your desk without wearing the glasses.";
        case HelpTopic::DiagCalibration:
            return L"Opens the guided sensor-to-head calibration in its own console window "
                   L"(nod, tilt and yaw on request). Redo it when nodding visibly tilts the "
                   L"screens: that means a stale file.";
        case HelpTopic::DiagEngineLog:
            return L"Opens the engine log in your text editor. It records per-second pose, "
                   L"display topology changes and shutdown restore steps.";
        case HelpTopic::DiagLogsFolder:
            return L"Opens the folder with engine logs, telemetry CSVs and status files. "
                   L"Its \"recent\" folder has the text logs of the last five sessions and how each "
                   L"ended. Zip it when asking for help with tracking or display bugs.";
        case HelpTopic::DiagCloseToTray:
            return L"ON: closing the window hides it in the notification area and the "
                   L"engine keeps running. OFF: closing quits everything.";
        case HelpTopic::DiagRecoverDisplays:
            return L"Re-applies the Windows Extend display mode and restores the taskbar "
                   L"auto-hide setting. Try it before rebooting when the glasses vanish.";
        case HelpTopic::LayoutFactory:
            return L"One-click starter arcs: Single, Triple (default), Quad, Five and Wide. "
                   L"Clicking loads one into the editor unsaved; Save and apply writes it.";
        case HelpTopic::LayoutUserPresets:
            return L"Your saved presets from config/layouts/presets; a star marks the "
                   L"loaded one. Click a preset to load it, then Save and apply to push "
                   L"it live.";
        case HelpTopic::LayoutPresetSave:
            return L"Saves the current editor arrangement under a name you choose. Triple "
                   L"and ultrawide ship by default; add as many as you like.";
        case HelpTopic::LayoutPresetDelete:
            return L"Deletes the loaded (starred) preset file. The live layout is "
                   L"untouched; this cannot be undone, but the file is tiny JSON.";
        case HelpTopic::LayoutAddScreen:
            return L"Adds a screen (lowest free id and virtual-display slot) at the "
                   L"centre. Move it in the arrangement view or with the sliders.";
        case HelpTopic::LayoutRemoveScreen:
            return L"Removes the selected screen from the editor, unsaved. Its "
                   L"virtual-display slot becomes free for the next added screen.";
        case HelpTopic::LayoutSave:
            return L"Validates, writes the layout file and tells the engine to reload it "
                   L"live. The glasses view updates within a second.";
        case HelpTopic::LayoutRevert:
            return L"Throws away unsaved editor changes and reloads the last saved file. "
                   L"Use it when an experiment goes sideways.";
        case HelpTopic::EditorCanvas:
            return L"Arrangement preview: you are the dot, screens are the coloured "
                   L"shapes. Click any screen to select it and drag to move it. In 3D, "
                   L"the drag can also change depth; the depth slider fine-tunes it. "
                   L"Drag empty space to orbit and scroll to zoom. Tab for arrow keys.";
        case HelpTopic::EditorFullscreen:
            return L"Expands the arrangement editor to fill the whole window for fine "
                   L"adjustments. Press Esc or the button again to dock it back.";
        case HelpTopic::EditorDimToggle:
            return L"Switches the editor between the flat top-down map (2D) and the "
                   L"orbitable perspective view (3D). Both edit the same layout.";
        case HelpTopic::FieldYaw:
            return L"Sideways angle of the selected screen in degrees. Negative moves it "
                   L"left, positive right; -45/0/+45 is the classic triple arc.";
        case HelpTopic::FieldPitch:
            return L"Vertical angle of the screen. Positive floats it above eye level, "
                   L"negative sinks it below; keep 0 for a level arc.";
        case HelpTopic::FieldRoll:
            return L"In-plane tilt of the screen. Almost always stays 0; small values "
                   L"straighten a screen that looks rotated.";
        case HelpTopic::FieldDistance:
            return L"How far away the screen floats, in metres. Larger pushes it away "
                   L"(smaller on the glasses, more head-turn to see); smaller pulls it close.";
        case HelpTopic::FieldWidth:
            return L"Screen width in metres. Wider fills more of your view; shrink it if "
                   L"the edges feel out of sight when looking straight.";
        case HelpTopic::FieldHeight:
            return L"Screen height in metres. Taller shows more vertical content; keep the "
                   L"16:9 ratio with width (9:16 for a portrait screen) unless you want a "
                   L"custom shape.";
        case HelpTopic::FieldPortrait:
            return L"Turn this screen sideways (1080 x 1920) for long documents and chats.";
        case HelpTopic::FieldFov:
            return L"Horizontal field of view of the glasses render in degrees. Match your "
                   L"glasses (46); larger shows more but shrinks everything.";
        case HelpTopic::FieldActiveFps:
            return L"Capture rate for the screen you are looking at. Higher is smoother "
                   L"(120 max); lower saves CPU/GPU when the image is mostly static.";
        case HelpTopic::FieldMidFps:
            return L"Capture rate for screens near your gaze but not centred. 30 is a good "
                   L"balance; raise it if side screens visibly lag while turning.";
        case HelpTopic::FieldIdleFps:
            return L"Capture rate for screens far from your gaze. 1 keeps them alive "
                   L"cheaply; they ramp up as you look over.";
        case HelpTopic::FieldEnterDeg:
            return L"How close to a screen's centre, in degrees, your gaze must get before "
                   L"it counts as active. Lower switches sooner; higher needs a direct look.";
        case HelpTopic::FieldLeaveDeg:
            return L"Gaze angle where an active screen drops back to the mid rate. Keep "
                   L"below Enter; the gap between them stops rapid flickering.";
        case HelpTopic::HeaderRefresh:
            return L"Re-runs all health checks and re-reads config files from disk. Press "
                   L"it after editing JSON by hand or reconnecting hardware.";
        case HelpTopic::ComfortStabilise:
            return L"Holds the screens steady while your head is nearly still, so small text "
                   L"stops swimming. Higher levels hold harder but trail a little more when you "
                   L"turn; Ultra is the maximum. Ctrl+Alt+S cycles it live.";
        case HelpTopic::ComfortDimMode:
            return L"Off: every screen at full brightness. Manual: each screen at its own "
                   L"slider. Focus: the screen you look at stays bright and the others dim, "
                   L"fading as you turn.";
        case HelpTopic::ComfortBrightness:
            return L"Brightness of this screen in Manual dimming. Lower dims it; 10% is the "
                   L"floor so a screen never disappears.";
        case HelpTopic::ComfortFocusDim:
            return L"In Focus dimming, how bright the screens you are not looking at stay. "
                   L"Lower makes the looked-at screen stand out more.";
        case HelpTopic::ComfortSharpText:
            return L"Draws screens more sharply so small text stays crisp between pixels. Adds a little "
                   L"work for the graphics chip; edges can look harsher and fine detail may shimmer as "
                   L"you move. Try it while reading and keep whichever looks better. Applies live.";
        case HelpTopic::ComfortRestOnTable:
            return L"After about 50 seconds without any movement of the glasses and 2 minutes without "
                   L"keyboard or mouse, the picture fades out and the app nearly stops working. Your "
                   L"windows stay where they are. Pick up the glasses or press any of the app's "
                   L"shortcuts to bring the picture back at once. Applies live.";
        case HelpTopic::ComfortSharpStrength:
            return L"How strong the sharper text is. 50% is the standard look; lower is softer, "
                   L"higher makes edges harder and can shimmer more as you move. Applies live.";
        case HelpTopic::ComfortZoom:
            return L"How big a screen gets when you press Ctrl+Alt+X while looking at it. Press it "
                   L"again to put the screen back. Only the view changes: your layout, windows and "
                   L"mouse stay as they are.";
        case HelpTopic::ComfortNightTint:
            return L"Warms all screens by cutting blue (and some green) light, for evening "
                   L"use. Applies live.";
        case HelpTopic::ComfortNightStrength:
            return L"How warm the night tint is. Higher removes more blue; 100% is roughly a "
                   L"warm-white lamp.";
        case HelpTopic::ComfortCursorCenter:
            return L"Moves the mouse pointer to the middle of the centre screen, like Ctrl+Alt+F. "
                   L"Ctrl+Alt+H moves it to the middle of the screen you are looking at. Both work "
                   L"from anywhere while the workspace runs.";
        case HelpTopic::CalibrationHeadInApp:
            return L"Runs the guided head calibration inside this window: wear the glasses, "
                   L"sit upright and follow each prompt. It replaces the saved calibration "
                   L"only when it succeeds. Stop the engine first.";
        case HelpTopic::CalibrationMag:
            return L"Teaches the glasses the local magnetic field so heading cannot slowly "
                   L"drift sideways. Needs a head calibration first; do it wearing what you "
                   L"normally wear (earbuds included), away from magnets.";
        case HelpTopic::EngineMotionPrediction:
            return L"Shows the world slightly ahead during fast head turns so it keeps up with "
                   L"your head. Increase if screens trail a quick turn; decrease if they "
                   L"overshoot when you stop. Has no effect while reading. Applies at the next "
                   L"start.";
        case HelpTopic::EngineMagTrackHardIron:
            return L"Experimental. Earbud magnets move with your head and shift the compass, "
                   L"which can slowly turn the workspace when you put them in or take them out. "
                   L"This follows such a change instead. Measured only on recordings, never on "
                   L"glasses; it can also react to a real field change. Needs a compass "
                   L"calibration. Applies at the next start.";
        case HelpTopic::EngineDisplayScale:
            return L"Changes Windows' display scale on the virtual screens while the workspace "
                   L"runs, so text and controls are larger. Each screen goes back to its own "
                   L"scale when the workspace stops. 175% is the largest Windows allows on "
                   L"these 1080p screens, and it is about as large as 300% on a 2880x1800 "
                   L"laptop: the percentage depends on a screen's pixels, so the same size "
                   L"has a smaller number here. Applies at the next start.";
        case HelpTopic::EngineRefreshHz:
            return L"120 Hz is the smoothest the glasses can show. 60 Hz halves the frames Windows "
                   L"and the engine draw, for longer battery life; head turns and scrolling look "
                   L"less smooth. If the glasses do not offer the rate, they keep their own and "
                   L"the virtual screens follow it. Applies at the next start.";
        case HelpTopic::EngineExactRefresh:
            return L"Adds a 1920x1080 at 120 Hz mode to the Parsec virtual display driver's "
                   L"settings and restarts that driver. Only this step needs an administrator; "
                   L"the app itself never does. Without it everything still works, at 144 Hz. "
                   L"Turn off removes the entry again.";
        case HelpTopic::CalibrationEarbuds:
            return L"Turn on if you are wearing in-ear earbuds for this compass calibration. "
                   L"Calibrate the way you normally work: their magnets are then part of the "
                   L"saved offset. It only records that they were in.";
        case HelpTopic::HeadingLockStatus:
            return L"Live state of the magnetic heading lock: Locked holds the centre steady, "
                   L"Disturbed means a nearby magnet or metal is changing the field, "
                   L"Re-learning means it is adapting to a new place.";
        case HelpTopic::SettingsTheme:
            return L"Dark suits the glasses best at night; Light is easier on a bright desk. "
                   L"Match Windows follows your Windows app colour setting.";
        case HelpTopic::SettingsSetupGuide:
            return L"Walks through the glasses check, both calibrations and a starting layout "
                   L"again. It never starts the workspace or changes your displays by itself.";
        case HelpTopic::DiagSmoothness:
            return L"A late frame means the glasses showed the old picture once more. A freeze is a "
                   L"gap of 25 ms or longer, which you can see when you turn your head. Another "
                   L"program that keeps the graphics chip busy is the usual cause; its name is a good "
                   L"guess, not proof.";
        case HelpTopic::Count:
            break;
    }
    return L"";
}

inline HelpTopic help_for_field(LayoutField field) {
    return static_cast<HelpTopic>(static_cast<int>(HelpTopic::FieldYaw) +
                                  static_cast<int>(field));
}

}  // namespace gt
