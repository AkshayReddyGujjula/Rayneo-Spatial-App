# AGENTS.md — RayNeo Spatial Workspace

Notes for any agent (or human) working on this repository. Read this **before** changing anything.
It records the invariants, the bug history (so the same mistakes are not made twice), the test map,
and the traps that have already cost time.

---

## 1. What this is

A Windows C++20 / Direct3D 11 application that turns a RayNeo GT pair of AR glasses into a spatial
workspace: N real Windows virtual monitors (default 3 at yaw -45 / 0 / +45) rendered as world-locked
screens, head-tracked in 3DoF from the glasses' own IMU, arranged and controlled from the Win32 controller app (`RayNeo Spatial.exe`, `src/app_shell/`).

```
GT IMU (HID, 66/99 protocol, ~476 Hz)
  -> gt_protocol    decode 99 65 nine-axis reports
  -> PoseEstimator  Magdwick fusion + gyro-bias ownership + stillness/constancy gating
  -> ImuSource      worker thread; publishes a coherent pose + telemetry
  -> Renderer       D3D11 flip-model swapchain on the glasses monitor, waitable, quaternion camera
  -> Capture        DXGI Desktop Duplication (GDI fallback) feeding each screen's texture
  -> Vdd            Parsec virtual display driver creates the real Windows monitors
```

Entry points: `RayNeo Spatial.exe` (the controller users run; it launches the engine),
`spatial_desk.exe` (the engine), `orientation_calibrate.exe` (guided sensor-to-head
calibration), `gt_imu_probe.exe` (protocol probe), plus the test binaries below.

---

## 2. Hard invariants — do not break these

1. **Frames.** The fused quaternion is **sensor -> earth, right-handed, Z up** (Madgwick's convention).
   The render world is **Y up, left-handed** (`XMMatrixPerspectiveFovLH`). The camera pose is the
   head-relative rotation conjugated by the earth->render basis, implemented as
   `camera_view_matrix` with the fixed sign triple `(-1, -1, -1)`. Those signs are **load-bearing**:
   flipping any one mirrors the world by up to 180 degrees. There are no user-facing sign toggles and
   there must not be.
2. **Relative rotation is EARTH-frame**: `q_rel = q * conj(q_ref)`. The body-frame order
   (`conj(q_ref) * q`) mixes yaw into pitch/roll whenever the head is tilted at recenter; that was a
   real field bug (up to 16 deg lost pan, 26-34 deg spurious tilt).
3. **Sensor axes.** The package frame is only known through `config/orientation.json`
   (`sensor_to_head`, a proper orthonormal rotation measured by `orientation_calibrate.exe`).
   Never re-introduce a hard-coded `[x, -z, y]` assumption: for the GT the real mounting is
   approximately head-right = sensor X, head-forward = sensor Y, head-up = sensor Z, and gravity must
   map to **+Z of the calibrated frame** (Madgwick's gravity reference). The app refuses to run head
   tracking without a valid calibration file.
4. **One owner for steady error.** The runtime gyro-bias adaptation is the *single* mechanism that
   removes steady error. Drift absorption (subtracting a correction from the published pose) is
   **opt-in and disabled by default** (`drift_rate_cap_degs = 0`). Reason: a correction that nothing
   releases becomes a permanent workspace rotation (see bug 6). If it is ever re-enabled it must keep
   the leak (`drift_leak_tau_s`) and the hard clamp (`drift_limit_degs`). The published pose is
   **always live**: every sample integrates the corrected gyro, and there is no freeze, deadband,
   snap or retroactive quaternion fix anywhere in the estimator. With the compass locked, its
   integral is applied to the bias about the vertical. Nothing else may change that component,
   except a startup reseed the compass agrees with.
5. **The bias is bounded.** `bias_limit_degs = 1.5` (the documented plausible bias band) is clamped
   after every adaptation and after calibration. Nothing in the estimator may be able to spin away.
6. **Stale estimates must always be able to recover - and must not leave a reverse slide.** A
   residual the routine update cannot explain (larger than `adapt_residual_cap_degs`) accumulates
   rest time across rest windows; after `adapt_escape_s` of accumulated rest the slow escape may
   follow it. When the escape opens it snapshots the pre-escape bias, and if the observed rate then
   returns within `escape_return_tol_degs` of that snapshot for `escape_return_dwell_s`, the bias
   rolls back to the snapshot in one step - an ambiguous slow turn therefore cannot produce a
   post-stop reverse slide. Rollback confirmation accumulates only during dwell-qualified rest;
   crossing the snapshot band while either the gyro or accelerometer reports motion must reset it.
   While an escape excursion is armed the fast routine update must NOT be
   allowed to undo it (that unwind is the slide this guard prevents); the excursion ends only via
   the rollback or by the escape itself converging on the persistent rate. A rate that persists (the
   residual never returns) is a genuine bias change and is kept. Keep both halves: a stale estimate
   that locks adaptation out produces unbounded creep, while an escape that unwinds after the wearer
   stops is the reverse slide this guard exists to prevent.
7. **Config paths are discovered, not assumed.** `repo_root_from_executable()` walks parent
   directories looking for `config/layouts/default.json`; do not reintroduce fixed `../..` depths.
8. **The app never renders onto a display it captures.** Parsec/VDD screens are excluded from the
   monitor fallback; keep that exclusion.

---

## 3. Bug history — learn from these

| # | Symptom | Root cause | Fix / guard |
|---|---|---|---|
| 1 | "Monitors spinning around me while the crosshair stays centred" | The Z-up fused quaternion was fed to a Y-up renderer as if the frames matched, so head **yaw acted as a roll** | Exact quaternion basis transform in `camera.cpp`; `camera_selftest` |
| 2 | World swung/tumbled when turning with a tilted head | Relative rotation built in the **body** frame instead of the earth frame | `q * conj(q_ref)`; `pose_selftest` tilted-recenter case |
| 3 | "It spins even when I'm still" (slow creep) | The refinement gate used the *corrected* signal, so a large initial bias error kept it closed forever (up to 379 deg/min in simulation) | Variation-based stillness, rate caps, still-gated calibration, continuous adaptation |
| 4 | Micro head movements felt unregistered, then jumped | A hard **freeze while still** discarded everything below its release threshold | Freeze removed entirely: the pose path is always live and rest only gates *adaptation*. `pose_scenarios` scenario 12 publishes >=90% of 0.5/1.0/2.0 deg adjustments with no sample step > 0.05 deg |
| 5 | Centre screen off-centre after panning out and back | The old bias adaptation used a permissive **raw**-rate gate, so slow pan settling was absorbed into the bias | The original tighter raw-rate gate was later superseded by measured deviation dwell, post-motion hold-off and a 0.35 deg/s residual cap. The current estimator has no separate raw-rate adaptation gate; do not restore the historical value from this row. |
| 6 | The whole workspace slowly rotated until the left screen was almost centred (~10 min) | The drift **correction** and the bias adaptation removed the same error; the correction (owning the integral) was never released, and it also swallowed post-pan accelerometer settling (3.87 deg/min measured in the field) | Single owner (bias); absorption off by default; leak (tau 20 s) + 2 deg clamp if re-enabled |
| 7 | Gating bug: my "corrected-rate" gate was mathematically a *lag* test; a gently ramping rotation passed it, inflated the bias, then locked adaptation out (runaway to -117 deg) | Gate on RAW rate, hard bias clamp, escape valve |
| 8 | Calibration tool aborted at stream-on although the glasses had accepted the command | hidapi on Windows returns `length + 1` for a successful write to this device; the code compared it to `length` | `write_report` returns the raw value; command flows use `send_command_verified` (waits for the `99 c8` ack) |
| 9 | Calibration could not complete ("SMALL_EXCURSION", "HOLD_STILL") | 25 deg excursion gate + 5 deg/s motion detection + a motionless-window still requirement that a worn head cannot satisfy; failures also hid their own diagnostics | 12 deg excursion, 2.5 deg/s detection, quietest-1.5-s still window, diagnostics populated on failure, per-step retries |
| 10 | Capture policy implemented nowhere, GDI fallback churning objects, transient errors killing the app, VDD rollback gaps | See `docs/PROTOCOL-NOTES.md`; fixed in commit `caeef11` |
| 11 | Sub-degree head adjustments disappeared or arrived as a snap, and a slow steady turn left a visible reverse slide as soon as it stopped | The pose froze while "still"; the escape then released the absorbed rate with the fast tau once the raw rate dropped, unwinding the published turn | Always-live pose path; routine updates bounded by `adapt_residual_cap_degs`; escape snapshot + guarded rollback (`pose_scenarios` 11/12/13, `pose_selftest` contiguous-calibration and accel-blocked-rest cases) |
| 12 | A moving rate crossing or an IMU packet gap could validate stale rest state | Rollback dwell did not require qualified rest; a >=50 ms sample gap preserved calibration/rest/absorption history | Rollback dwell is rest-gated and resets on motion; gaps invalidate the startup window, rest dwell, rollback dwell and prior live increment (`pose_scenarios` 14 and timestamp-gap selftest) |
| 13 | Centre screen followed the head and all diagnostics stayed at zero | Startup never finished: the synthetic 0.15 deg/s noise model produced 0.25/0.5 deg/s calibration/rest gates, but measured GT stationary deviation is 0.75 deg/s median and 1.37 deg/s p99 | Hardware-measured 1.5 deg/s gyro deviation gates, separate unchanged 0.35 deg/s runtime residual cap, realistic-noise startup regression, and stream-rate/deviation telemetry during calibration |
| 14 | Takeover left laptop windows minimized/invisible; each run stranded more (record found 21, then 3, then 0 nondeterministically); restored windows landed at virtualized coords, off-home | Windows 11 minimize-on-disconnect hides windows by stale display-association on both legs; post-connect record ran after connect shoved the laptop aside (pristine home matched nothing); unaware-process DPI virtualization lags primary changes (mixed virtual/physical frames) | Pre-connect MigrationSeed record; settle-to-normal mover (no iconic skip, SetWindowPos lies on iconic windows); repair-until-quiet loops on both legs with off-screen-normal-rect override for missed victims; per-monitor awareness at process start (`vdd_selftest` migration math; `scratch/live-migration3.ps1` live PASS 22/22, witness home-exact) |
| 15 | Mid-session display-settings change broke the shutdown restore (BADMODE -2 on the laptop pin); later starts churned a full takeover then exited (glasses gone) | GDI device names renumber across churn, so name-keyed pins staged modes on the wrong display; snapshots can capture a transient/VRR rate; no pre-takeover render-target check | Pins resolve by stable monitor id with name fallback, BADMODE retries once without the rate, workspace mode pre-flights the glasses before touching anything, attach/home errors split (resolve/strip unit checks) |
| 16 | Every escape from workspace mode unhid the user's auto-hide taskbar | Display churn makes Explorer recreate the taskbar, which drops the auto-hide preference; the app never snapshotted it | Takeover captures ABM_GETSTATE into `WorkspaceTopology.taskbar_state`; the restore re-applies it (verify-and-retry, best-effort, never fatal) and the engine logs when it did (`vdd_selftest` read-only state check; live round-trip probe 1->0->1 PASS) |
| 17 | "Glasses display was not found" (exit 1) on every start after the user picked "Disconnect this display" on the glasses in Settings | The engine only scans *active* monitors, so a connected-but-detached display is invisible; the disconnect persists in the display database across starts | Pre-flight and post-takeover recovery: `find_detached_glasses_display` (EDID of detached adapters) + two-phase `reattach_detached_glasses` (attach at an overlap-free slot, then best-effort move home; the contract is attached, not placed). Unbranded-TCL-as-primary can never match the wrong panel. Measured live: /internal repro NOT-FOUND -> reattach OK -> FOUND at auto-placement, move home LANDED at (442,-1080); overlapping staged slot is auto-relocated by Windows ((0,0)->(-1920,0)), a free slot is honored. `vdd_selftest` matcher table + detached-really-detached invariant |
| 18 | Recovery still missed: takeover-time disappearance (pre-flight passed, glasses gone post-takeover, one-shot find silent); taskbar still unhid on escape | A recalled disconnect lands *asynchronously* after the takeover, so the single-shot recovery fired while the adapter was still flagged attached; Explorer recreates the tray seconds after the restore, flipping auto-hide after a set-and-check passed | Recovery runs on every pass of the 15 s post-takeover wait; both failure sites dump `describe_display_landscape` (GDI adapters + named inactive QDC paths: flap vs deactivation). Taskbar re-apply requires 3 s steady within 15 s and both shutdown paths log captured/before/after (`vdd_selftest` landscape check; dump verified live) |
| 19 | Landscape dump showed the deeper disconnect (no TCL EDID anywhere in GDI; SmartGlasses only as inactive CCD paths) and exposed two lifecycle holes: the engine's guard restore is terminated mid-run on quit (8 s grace vs 13-35 s restore), and the controller auto-recovers under a live foreign engine | Recalled disconnect nukes the GDI EDID association; controller quit path never re-applied the taskbar; Failed-branch recovery races a live process | `reactivate_glasses_path` (stored-then-preferred modes, endpoint-mapped strict verify, saved rollback) wired into pre-flight, wait loop and controller Start; controller owns taskbar last word (capture at start, track-while-Running, re-apply on recovery/exit + 10 s sticky poll); Failed-branch recovery gated on process exit with deferred retry; fallback moved outside the wait loop (review-verified: 8 BUGs + 7 CONCERNs triaged, 12 accepted; live 30s run: disappearance recurred and CCD reactivation fired mid-takeover, 6/6 criteria PASS; mid-session taskbar flip caught and re-applied, captured=1 before=0 after=1) |
| 20 | "Nodding only tilts the screens" (no visible pitch) | Two stacked causes, both telemetry-verified: the calibration file carries the wearer's ~4 deg habitual nod lean (M[1][0]=0.07, same magnitude across two calibrations but varying in direction, so no static file cancels it), coupling ~7% of every nod into roll; and the default centre screen exactly fills the view (46.0x26.8 deg vs 46x26.9 FOV), hiding the correct dominant pitch slide while the small roll glares | Default screens shrunk to 1.6x0.9 m (visible edges, per-user approval); fresh calibration aligns the file with current habit; tool prints pairwise axis quality (`[cal] quality:`); nod against a vertical edge. View/estimator math proven exact (10-agent review + log forensics). Flat-surface calibration explicitly rejected: with no head there are no head axes (Standing lesson 12) |
| 21 | "Engine failure" on every quit; engine.log ends mid-restore | Controller stop grace (8 s) shorter than the display restore it must wait out (13-35 s measured): quit always TerminateProcess'd the engine mid-restore (stranded virtual desktops + bogus Failed state). Bug 19 had only papered over the taskbar aftermath | Stop grace 8 -> 45 s, quit wait 12 -> 60 s (message-pumped; the kill stays as a last resort) |
| 22 | Centre screen off-centre after looking around (reported as ~5 min recenter need) | Adaptation starvation: the symmetric 0.5 s deviation EMA took ~2.5 s to drain after a pan, so 1-2 s look-around holds never reached eligibility; the bias sat frozen for 80 s while true bias wandered, walking the centre off ~1.5 deg per 20 look-arounds (scenario 18 failed 1.44 deg pre-fix) | Asymmetric dev EMA (rise 0.5 s, fall 0.08 s): eligibility recovers ~1 s after a pan, noise-flicker behaviour unchanged (scenario 18: 0.62 deg; scenario 16 nominal: 0.28 -> 0.04 deg; full suite green) |
| 23 | "Looking up tilts the screens right, looking down tilts them left" - only after a recenter, never at startup | `q * conj(q_ref)` with a reference carrying earth heading psi rotates every head axis by psi, so a nod became sin(psi) roll. Startup references come from the accelerometer (psi = 0), hence fine until the first recenter. Field telemetry 2026-09-25: nod-to-roll coupling 2 deg before recenter, 14.5 / 17.9 / 27.4 deg after successive recenters | Reference split `q_ref = H*T` (heading twist about earth Z, tilt remainder); publish `conj(H)*q*conj(T)`. Earth yaw stays pure yaw (bug 2 guard kept). `pose_selftest` nod after +40 deg headed recenter: axis error 39.98 -> 0.002 deg |
| 24 | Workspace drifts after turning the chair / slow pans (54 deg/min after one turn, replayed) | Rest was judged from gyro *fluctuation* only; a smooth steady turn at ~15 deg/s has low deviation, qualified as rest, and the escape walked the yaw bias 0.43 -> 1.5 (clamp) -> -0.49 deg/s | Raw-rate ceiling on rest (3 deg/s, motion above 4; the in-band bias norm bound 2.6 + margin, a RAW gate so it cannot lock out; exempt during startup calibration). `pose_selftest` two 360 deg turns out and back: 5.23 -> 0.52 deg; replay of the recording keeps bias at 0.43 |
| 25 | Small-text reading still swam with the 1-euro on; any sub-0.04 deg smoothing decision was blind | `2 * acos(w)` in float cannot resolve rotations below ~0.04 deg (w rounds to 1), so the 1-euro speed estimate moved in 2.4 deg/s steps at 60 Hz; separately the frame-start pose was rendered after the capture pass and the swapchain wait, and the smoother had no hold at all (31 px/s text motion while reading, replayed) | `quat_angle_deg` (atan2 of the vector part); late pose sample after `wait_for_frame()`; reading hold (soft hysteresis deadband, tanh knee, settle leak) with off/low/medium/high presets, default medium, Ctrl+Alt+S cycles live. `pose_scenarios` 19: 0.01 deg measures 0.010000; reading sway 0.654 -> 0.090 deg; off == plain 1-euro. Replay: 31.0 -> 6.7 px/s |
| 26 | Gyro-only heading drifted +35 deg in the first 300 s of the 2026-09-25 session (blamed on "thermal drift") | The 1.26 s startup window held a smooth ~3 deg/s head roll that passes every fluctuation gate: bias (0.00, 0.35, -1.08) vs true (0.0, 0.42, 0.38) deg/s, outside routine authority, so only the slow escape could fix it. Bias vs temperature is only ~0.005 deg/s per deg C | Startup confirmation (`startup_confirm_s` 60, `startup_confirm_agree_degs` 0.3): later motion-separated rest episodes form a consensus that reseeds the bias in one step, with snapshot revert (invariant 6 pattern); one continuous episode can never confirm itself. Replay audit (870 starts): first-60 s drift mean 9.21 -> 7.13 deg, first-180 s 15.7 -> 11.0 deg, time to tracking unchanged. `pose_scenarios` 20-22 |
| 27 | In-app calibration: the wearer had to press "I'm ready" while holding a pose, and every Cancel force-killed the tool with the IMU stream still on | The wizard waited for ENTER; `--auto` never read stdin, so the `q` cancel was ignored and the 4 s TerminateProcess always fired | In-app runs use `--progress-json --auto --auto-delay 5` with a countdown and Start now; a stdin watcher in `--auto` maps `q`/EOF to the normal Ctrl+C path (stream off, `failed`/`cancelled`, exit 1). `app_selftest` tool-argument and countdown cases; `orientation_calibration_selftest` stdin parser |
| 28 | The recorded session's own start stayed wrong for minutes even with startup confirmation (bug 26's known gap) | After the bad startup window the wearer rested continuously for 36+ s: one episode, and one episode cannot outvote the startup because a long slow turn also looks like one consistent episode on the gyro | A single rest episode may reseed only when gravity proves the startup bias wrong: span >= 10 s, the bias disagreement's component perpendicular to gravity >= 0.35 deg/s, the rotation it implies would swing gravity >= 5 deg, and gravity actually moved <= 0.3 of that (a real turn moves gravity exactly as the gyro says, except about the vertical). Snapshot/revert kept. Replay audit: 60 s drift mean 7.13 -> 6.52 deg, the session's own start 20.3 -> 14.7 deg (180 s: 32.8 -> 16.0). Exposure: a contaminated start plus a slow *level* turn in the same episode learns the turn (scenario 27: 19.2 -> 22.4 deg). `pose_scenarios` 25-27 |
| 29 | Selftests failed when run concurrently (app_selftest 50/60 parallel runs); some sessions' logs were left unarchived | Fixed temp-file names, and the session-log archiver's lock was machine-wide: a helper archiving another log folder made this folder's helper exit | Per-process temp names; archiver lock per log folder. 0/120, 0/80, 0/60 failures in parallel runs |
| 30 | Turn prediction overshot ~12.9 deg when yaw or pitch tracking was switched back on | The toggle steps the view in one frame, which the predictor read as an 1800 deg/s turn | `PoseSmoother::restart_prediction()` on all four toggle paths; `pose_scenarios` 24 (12.9 -> 0.000 deg) |
| 31 | Controller kept a ~66 Hz animation timer running while hidden in the tray; setup guide overwrote an app.json that had failed to load; engine could start during an in-app calibration; drag stuck after lost capture; button stuck pressed after release outside | A hidden window never paints, so the frame request never cleared; Finish/Skip saved defaults; `execute()` had no calibration check; no WM_CAPTURECHANGED / press cleared only on button-up | Timer requires a visible, non-minimized window; failed-load file left untouched; start refused while `calibration_.active()`; `src/app_shell/ui_input.h` pointer helpers (capture loss ends the drag without a click, mouse-leave clears press). `app_selftest` |
| 32 | With a *correct* startup bias, a slow nod (about 3 deg/s, under the rest ceiling) could still reseed it through the single-episode rule and leave ~2.8 deg of heading drift per minute | The gravity check compared window-mean gravity (the middle of each 1.26 s window) with rotation integrated end to end, so each side was off by half a window: up to ~3.8 deg at 3 deg/s, against a 5 deg predicted-swing gate | Rotation integrated per calibration window, and the predicted swing taken between window mid-points; no gates or parameters changed. `pose_scenarios` 28 (41 nod lengths): 16/41 false reseeds -> 0/41, worst drift 2.784 -> 0.020 deg. Replay audit neutral (mean 6.52 -> 6.51 deg, 8 of 870 starts changed) |
| 33 | Adding a screen above the centre failed during hot reload. Other reloads alternated between DXGI and GDI capture. | Reload resolved GDI names immediately after the add IOCTL and could see absent outputs or registry ghosts. It also opened a second duplication while the old one was still live. | Wait for active names before positioning and again on rollback. Let additions settle before removal and retry with the IOCTL error visible. Reuse captures with unchanged outputs and modes. `vdd_selftest` applies the grow after a simulated 300 ms arrival, restores 3 desktops when the fourth stays missing, and reports a fatal error after 4 failed removals (3 at the time; bug 36 added a fourth). Live 2026-11-18 (glasses, 4th screen stacked above the centre) found two more causes: the renderer device's DXGI adapter lists only outputs that existed when its factory was created, so a display added by a reload could not be captured ("not owned by the renderer's adapter"); the capture now re-enumerates the same adapter (by LUID) through a fresh factory. And removal IOCTLs take ~3.0 s while Windows re-arranges displays at shutdown, so the old 1000 ms timeout failed with Windows error 258 and left displays alive into the restore ("a display did not return to its position"); the shutdown disconnect now allows 5000 ms per removal (mid-session removals keep 1000 ms plus the retries, so the keepalive ping is never held off for seconds), and slow removals are logged. Live results: fresh 4-screen start (VDDs ready in 15-40 ms), grow 3->4 mid-session (4th output active after 461-470 ms), shrink 4->3, geometry-only edit with no GDI fallback, 58-59 fps throughout, clean restores. The DXGI refresh is live-verified only (it needs a display added after device creation). |
| 34 | The engine failed on start and its `engine.log` was gone, so the failure could not be diagnosed | Only sessions over 10 min were archived; a short session's files were cleared at the next engine start whatever its outcome | A failed session (Failed state latched during the session, non-zero exit, or `engine-status.txt` `state=failed` read from disk) of any length keeps its files in `logs/` with a `session-failed.txt` marker and is staged as `failed-session-*.zip` just before the next start clears the folder (the status file alone covers a restarted controller). Separate strict name class, own rolling three, so failures never evict a long session. `app_selftest` per-session log archive (7 checks fail without the change) |
| 35 | A screen stacked above the centre was reached by moving the mouse right, not up | The desktop planner put every virtual display in one row sorted by yaw and hard-coded y = 0, so vertical layout positions never reached Windows | `plan_workspace_desktops` groups screens into columns. A column takes screens within half a screen width of yaw whose pitches are at least half a screen height apart. The centre is the most level screen of the column nearest straight ahead. Higher pitch gets a lower desktop y. Takeover and reload both use the planned y, and a reload moves the glasses aside when a stacked desktop takes their home slot. The render window follows its monitor. `vdd_selftest` stacked planner cases (up, down, two-high, above a side screen, overlap stays side by side, narrow screens never stack) and a reload aside case that prints 5760 and fails without the fix. Live: up (961,-31), down (961,32), left and right correct with 4 and 5 screens |
| 36 | After adding or removing a screen mid-session the laptop panel came back to the right of the workspace and pushed the glasses further right until quit | Windows re-attaches a CCD-detached internal panel whenever the monitor set changes. The takeover's detach is deliberately not persisted, so nothing held it off | `redetach_internal_display` follows the takeover order: it moves windows off the panel, detaches the panel through CCD, repairs minimized windows and records them for the restore. Then the engine re-pins the virtual desktops and refits the render window. It runs on the layout tick for 15 s after any reload that changes the screen count, and three failures end the watch. A detach that leaves the panel attached puts the windows back on it. One that lands despite an error still records them. A non-primary internal panel is re-attached by the restore (previously only the primary was). The guard touches only the panel the takeover detached, resolved by monitor id. A VDD slow to reappear after the detach leaves the re-pin pending for later ticks. A failed capture rebind exits through the normal restore before the next capture poll. A failed takeover's rollback carries the detached panel too. The render window resolves its monitor by DeviceID and never moves without one. Columns use wrapped yaw distance (the 180 deg seam). The second removal of a 5->3 shrink needed its third attempt live (Windows still re-arranging), so `retry_vdd_removal` gained a fourth attempt after 1.5 s. `vdd_selftest` covers five re-detach fault paths and three removal failures. The OS behaviour itself is live-verified only (it needs the OS behaviour): 3->4->3 and 3->5->3 with the panel absent after each reload, an unchanged set of minimized windows and a clean restore |
| 37 | Feature (not a bug): portrait virtual monitors (`ScreenLayout::portrait`) | The Parsec VDD offers no portrait modes, and Windows persists each monitor's rotation across sessions | Portrait is the 1920x1080 mode rotated, as a real monitor does it: `DMDO_90`, 1080x1920, `DM_DISPLAYORIENTATION` set (`build_virtual_desktop_mode`). Landscape slots always state `DMDO_DEFAULT` explicitly; without it a VDD rotated in an earlier session comes back rotated. Planning, aside moves, readback (`display_layout_matches` compares orientation), the reload's change test, the re-pin and the centre rect (`center_desktop_rect`) all use per-display extents. Rate lookup uses `EDS_ROTATEDMODE` and accepts either dimension order. A rotation toggle with an unchanged screen count re-modes the display and rebinds only its capture. Arrangement: columns are as wide as their widest member, members centre on their base, and base rows centre vertically on the centre desktop (portrait beside a landscape centre: y = -420). A column wider than its base would leave a gap, so `desktops_tile_seamlessly` rejects it before any display is touched. `vdd_selftest` covers portrait left/right/centre, portrait above the centre, consecutive portrait columns, the gap rejection, the mode builder, portrait aside widths and heights, and a toggle reload. The OS behaviour (DMDO_90 on the VDD, persisted rotation, rotated mode enumeration) is live-verified only. Review follow-up: neighbouring column bases must share an edge (a stacked row can no longer hide a main-row gap), yaw -180 groups as +180, `workspace_layout_is_arrangeable` (pure) refuses an untileable layout in the controller's Save and in the engine before any VDD churn (start and reload), and a re-pin readback that finds another extent, rotation or primary now fails into the rollback (only a position shift is tolerated, and the live position is published) |
| 38 | With screen scaling on, removing a screen mid-session always rolled back ("the Parsec VDD does not expose the requested display mode") | The removed VDD's scale was restored and the VDD removed immediately; Windows was still applying the scale change, and the remaining VDDs briefly listed no modes | 750 ms settle after a pre-removal scale restore (`spatial_desk.cpp`, reload resize op); the missing-mode error now names the display. Live only (it needs the OS behaviour): 3->4->3 at 175% failed 2/2 before, passed after, every VDD back to 100% on exit |
| 39 | Every workspace start left a modal Explorer "Taskbar: A toolbar is already hidden on this side of your screen" notice (more after rotation reloads; pre-existing, yesterday's build too) | Explorer reacts to the primary-display change while the taskbar auto-hides; the notice is a TaskDialog whose message is not readable window text | The engine's 0.5 s tick closes it (`dismiss_taskbar_autohide_notices`): title `Taskbar`, class `#32770`, process `explorer.exe`, only readable child `OK` (or the message text). `vdd_selftest` matcher cases (another process, a question, no OK button are left alone). Live: 10 had piled up over test runs; with the sweep, 0 after start, reloads and restore |
| 40 | After a portrait session, shrinking 4->3 screens rolled back (first "the Parsec VDD does not expose the requested display mode", then, once the readback was strict, "Windows did not apply the planned mode") | After a VDD removal Windows re-applies the arrangement it saved for the remaining monitor set (the left screen turned portrait again) a moment AFTER our commit, and a VDD briefly lists no modes meanwhile; an item whose pre-commit snapshot already matched was not even staged | `settled_refresh_rate` polls a VDD's modes for up to 2 s; `reposition_virtual_displays` re-stages every item and commits again (at most twice) when the readback disagrees, before failing into the rollback. Live only (it needs the OS behaviour): portrait left -> 4 -> 3 -> portrait centre at 175% now passes, rects read back correct, "re-applying the arrangement (attempt 2)" logged once |
| 41 | The controller felt capped near 24 fps: scrolling a page and switching pages lagged, worst when maximised on a high-DPI screen | Two costs. (1) The back buffers were `CreateCompatibleBitmap` device bitmaps, and GDI+ anti-aliased drawing into one is 4-6x slower than into a 32bpp DIB section: 42-66 ms per frame at 2878x1714 @ 168 dpi. (2) `Canvas::shadow` blended the full card area once per shadow layer, about 70% of the remaining frame. Separately, a wheel notch jumped the page in one step. | `ui::create_paint_bitmap` (DIB section, DDB fallback) for the main, fade and calibration-guide back buffers. Shadows clip out the card interior and draw each layer once. Opaque `fill_round` fills its interior with GDI and leaves only the corners to GDI+. All three are pixel-identical: the 69 `ui_snapshot` PNGs hash the same before and after. Scrolling now eases toward its target (`ScrollPortal::shown`, tau 55 ms). It snaps on a page switch, a thumb drag or reduced motion. `ui_snapshot --bench N [--bench-size WxH@dpi]` times frames: 6-13 ms per page at the user's size. Live with the window maximised (2880x1760 @ 168 dpi) while smooth-scrolling: paint mean 12.8 ms, p95 16.4 ms, 74 fps. The `smooth-scroll` check fails when scrolling snaps (the first frame reaches the target). |
| 42 | The virtual monitors ran at 60 Hz although the engine asked for 120, and the glasses could stay at 60 | The Parsec VDD lists 24/30/60/144/240 at 1080p, and `choose_refresh_rate` fell to the closest rate *below* the request. The glasses' rate was never touched | `src/vdd/refresh_rate.*`: desktops round up (144) or use a registered exact 120 Hz mode, capped at the glasses' real rate; the glasses are switched dynamically for the session and restored. Every later mode set must go through `reposition_desktops` in `spatial_desk.cpp`: a stored-settings commit drops the glasses back, and that lambda sets them again. `vdd_selftest` rate selection, glasses fault paths and custom-mode planning. Not verified on hardware yet (`docs/performance/refresh.md`) |
| 43 | Virtual screens refreshed below the display rate, and a side screen half in view could refresh once a second | "Poll when 1/fps has passed" misses its deadline by microseconds of jitter and waits a whole frame more (76 captures/s at 120 Hz); the rate depended only on the angle to the screen's centre | `src/app/capture_schedule.h`: due times advance by whole intervals with half a frame of tolerance; any screen in view gets the active rate (`screen_visibility.*`). `view_selftest`: 76.0 -> 120.0 captures/s |
| 44 | Found in review, never shipped: quitting could hang before the display restore (laptop panel stays off until the controller kills the engine) | The taskbar-notice search had moved to the housekeeping thread and called `GetWindowTextW` on every window. On our own window that waits for the render thread, which at exit is joining the housekeeping thread | The class name is read first (needs no message). Rule: nothing on the housekeeping thread may wait for the render thread (`docs/performance/engine-loop.md`). `vdd_selftest` runs the search beside a window whose thread does not pump: hangs without the fix |
| 45 | Performance (not a bug): capture copied 8.3 MB for every changed letter; the controller repainted its whole window once a second; printf took most of the IMU thread | See `docs/performance/` | Dirty-rect copies, depth buffer only for real overlaps, retained painting, exact raw-log formatter. Each is compared with the original byte for byte or pixel for pixel (`gpu_selftest`, `ui_snapshot`, `protocol_selftest`); pose hashes are equal between the old and new build on Windows |
| 46 | After taking the glasses off and putting them down, the workspace stayed up to 4.5 deg to one side for the rest of the session | The heading lock dropped its reference when the field looked different on the table, and took a new one from the drifted view once worn again | The lock remembers its first reference since the last recenter and returns to it when the field matches again for 1 s (`home_return_s`; engine log `returned=N`). `mag_heading_selftest`: error 5.00 -> 0.38 deg, relock 10.2 -> 1.1 s. Worn session of 2026-12-14: 4.5 deg gone. Two sessions without such an event are unchanged, and so is every pose suite |
| 47 | Found in review before the merge | A replaced copy texture could be filled only in its changed parts; a glasses drop-out during the rate switch; a rate the desktops had given up on was asked for again; portrait desktops tested the unrotated mode; a driver restart that Windows had put off counted as done; the notice sweep could message a dialog of our own process | `vdd_selftest` and `gpu_selftest` cases (4 fail without the fixes) |
| 48 | First start with exact 120 Hz failed: laptop panel back as the primary, left virtual desktop gone, "the capture output is not owned by the renderer's D3D11 adapter" | The glasses' switch to 120 Hz can blink their link. Windows then builds its own arrangement for the monitors it sees, after the takeover has already checked its own | `hold_workspace_arrangement` checks after the switch (0.3 s steady) and repairs: attach dropped desktops, re-pin with the centre as primary, detach the panel last. Three attempts; before the last one it stops asking for the rate for good. The 15 s watch (after a start, any reload, and glasses coming back) does the same mid-session: desktops first when one is missing or the panel is primary, then the panel. Dropped desktops are found by driver index, only on Parsec adapters. `vdd_selftest` fake arrangement and rate stop; live with the fault injected at start, twice in a row, at 8 s, and with the panel primary |
| 49 | Every start failed with "timed out waiting for active Parsec virtual displays" (old versions too) | Windows remembers "this display is off" for a set of monitors: left behind by bug 48's arrangement, and it would also be by "Disconnect this display" | `wait_for_added_virtual_displays`: after half of the wait it attaches what exists but is off (ghosts list no modes and are skipped). Startup and added screens. `vdd_selftest`; live: the next start recovered, and the one after was normal |
| 50 | Performance (not a bug): the engine drew identical frames, and the graphics driver's threads were half of its CPU time | See `docs/performance/laptop.md` | `Renderer::needs_render` skips a frame only when nothing changed and the view moved < 0.1 px (`gpu_selftest` "unchanged frames"). **Anything new that changes the picture must set `picture_changed_`.** `fps` counts refreshes checked, `drawn=` in the log the frames drawn |
| 51 | Auto-hide taskbar switched off after every Stop from the controller | Explorer drops auto-hide during the takeover. The controller follows the live state to respect a change by the user, took that drop for one, and wrote it back after the engine had restored the right value | `taskbar_state_to_restore`: only auto-hide switched *on* mid-session is followed. Switching it off mid-session is therefore undone at Stop (the engine's own restore did that already). `app_selftest`; live from the buttons: 1 before, 0 during, 1 after (0 without the fix) |
| 52 | Recentering while the magnetic field was disturbed: once the field was normal again the view slid off its new centre by all the drift since (10.4 deg in the test) | `note_recenter` moved the lock's reference only while it was locked, and just after a disturbance its smoothed error was still the old one | While disturbed a recenter drops the reference and takes a new one; the first error after a disturbance is taken as it is. `mag_heading_selftest`: 10.42 and 9.38 deg -> 0.00. Worn-session replays and pose suites unchanged |
| 53 | `capture_smoketest` failed on the laptop: every pixel differed from the reference | The first frame of a desktop duplication is an empty placeholder on the Intel driver (no present time, all zero); Windows then reports the whole screen as changed | The test skips it. The capture copies the picture after a placeholder whole, whatever its dirty rects say (`gpu_selftest`). The test names where pixels differ and judges only the window it draws in; `--full-copies` is the control |
| 54 | The picture froze for 8 to 102 ms, about once a second, during the first 15 s after a start, a layout change or the glasses coming back | The look for a returned laptop panel (bug 36) and a dropped desktop (bug 48) asked Windows about every display on the render thread, twice a second | `ArrangementWatch`: the housekeeping thread looks, the render thread acts only when that found something. Live, first 15 s: 0.93 -> 0.07 freezes/s, longest 102 -> 25 ms. `vdd_selftest`. **Never enumerate displays on the render thread in normal running** |
| 55 | One start in about ten failed: "Windows refused to detach the laptop display (code 87)" | Windows was still applying the previous display change when the panel was switched off | `detach_with_retries`: the arrangement is read again and tried up to four times within 1.75 s; a refused try that landed all the same counts. `vdd_selftest` |
| 56 | After the engine and the controller were killed together, the taskbar no longer hid itself, and the next session took that for the user's setting | Only a living controller hands the taskbar back (bugs 16, 19, 51) | `logs/session-open.txt` remembers the setting; the next controller start restores it when the session had vanished. `app_selftest` |
| 57 | The render loop could be late without anybody knowing why | Nothing counted late frames or named the cause | Stutter report (`docs/performance/stutter-report.md`): late frames, freezes, what part of the loop held them up, and which other program used the graphics chip. **A loop that slows down on purpose must call `StutterWatch::skip()` every turn** |
| 58 | Feature (not a bug): rest mode | The engine ran at full speed while the glasses lay on a table | Picture off after 50 s of table-still glasses and 2 min without input (`docs/performance/rest.md`). Live: engine 306 -> 66 million cycles/s, GPU 7.1 -> 0.1%. **Never loosen the detector's limits without replaying the worn sessions** (`rest_selftest --replay`) |
| 59 | The centre screen drifted while worn, and the lock's integral climbed to its limit | Rest adaptation learned slow head turns as yaw bias (0.42 -> 0.27 deg/s on 2026-12-23, true value about 0.45), and the lock chased that error for the rest of the session | While locked, the compass owns the bias about the vertical (`compass_owns_bias`) and rest adaptation owns the other two axes; startup reseeds need its agreement. `mag_heading_selftest`: vertical bias error 0.271 -> 0.004 deg/s, view error 1.64 -> 0.10 deg. Five worn sessions, first 5 min of 71 fresh starts: better on average in all five, two starts clearly worse (`docs/performance/heading-drift.md`). Without a compass calibration nothing changes |
| 60 | Found in review before the merge: resting glasses could stay dark for good | A sensor that repeats one report or sends garbage moves no sensor time forward, so neither the table detector nor the 2 s time-out ever acted | `ImuSource` measures silence on the PC's clock: awake after 0.5 s without a new sample, reconnect after 2 s, whatever still arrives. `imu_start_selftest` (silent, repeating and garbage sensor: 5 failures before) |
| 61 | Same review: a compass that went silent while "locked" kept the vertical gyro bias, so nobody corrected it | The hold time counted only while the lock said "not locked"; a repeated reading or a weak horizontal field never changes that state | `MagHeadingLock::silent_s()`: time since the last usable heading. An error is applied for 1 s at most, and after 30 s rest adaptation owns the vertical again. `mag_heading_selftest`: view error after a bias change 44.4 -> 7.9 deg, and 30.5 -> 0.4 deg once the compass works again. Five worn sessions replay bit-identical |
| 62 | Same review: at the bias limit, rest adaptation still changed the vertical bias | The change was made horizontal first and then cut per axis, which turns it | `changed_within` shortens a change instead of cutting single axes. `mag_heading_selftest`: 0.098 -> 0.004 deg/s. Not seen in practice (real biases are about 0.45 of 1.5) |
| 63 | With stacked screens, zoom, "mouse to where I look" and focus dimming picked the wrong one: looking up chose the screen below | `camera_applied_euler` counts pitch down as positive, the layout counts it up | `looked_at_screen` compares the screens' real positions with the real camera. `view_selftest`: above, below and level, head tilted by 0 and 30 deg. Never compare layout pitch with `camera_applied_euler` |
| 64 | Same review: smaller ones | Taskbar recovery depended on the logs being writable and believed damaged or future values; pruning deleted any `.partial-*` folder; a restarted capture showed the picture from before a rest; after sleep the one-second report ran once per frame until it had caught up | `take_taskbar_state_left_behind`, name check before deleting, `OldPictures`, `next_due_s`. `app_selftest`, `rest_selftest`, `view_selftest` |
| 65 | Performance (not a bug): 3 s less start time, cheaper display checks | See `docs/performance/second-round.md` | A workspace start holds the sensor in warm-up during the takeover (`ImuSource::hold_startup`); the estimator gets samples only from after it. Checks in the background go through `DisplayCheck`: **never call `live_device_identities()` on a timer** |
| 66 | One start of the final build failed: "virtual display 0 has no adapter to attach" | The glasses' rate switch made Windows rearrange everything (bug 48), and for seconds the virtual displays were off without listing modes, which looks like a ghost. Three repair attempts were over in about 3 s | The repair at the start waits up to 6 s for them in all (`kReattachPatienceMs`; the controller gives up on a start after 30 s); the repair in the middle of a session never waits. `vdd_selftest`. The cause of the delay is an assumption: seen once, not reproduced on demand |
| 67 | Second review, sensor side: a repeated report was fused as more of the same turn (4 deg in a second at 30 deg/s), and a sensor that ignores "stop sending" hung the worker, and with it Stop | A time step of 0 fell back to 1/476 s; the drain loop before a stream start had no end | A repeated time stamp is no measurement (none in 14.4 million recorded samples); the drain ends after 0.5 s. `imu_start_selftest`: a stall in a turn, a sensor that never stops |
| 68 | Second review, the rest: recentering while the compass is silent pulled the view off its new centre later (10.4 deg); its old reading still counted as evidence for a startup reseed | As bug 52, for a compass that still counts as locked | `note_recenter` and `implied_rate_error_degs` treat a heading older than 1 s as none. `mag_heading_selftest`. Smaller: old pictures are tracked from the dark turns on, the raw log is opened with its first used sample (a failed start no longer empties an earlier one), a damaged start time gets a valid folder name |
| 69 | The picture froze four to five times a second, 40 to 60 ms each, while a dictation program or a game kept the graphics chip busy | Windows lets only the active window's program interrupt long graphics jobs of others; the glasses' picture is background and waited for the end of every job. Murmur was only the trigger | The engine asks for the realtime graphics class (`src/render/gpu_priority.*`, log line `graphics chip priority`). Live, class switched within one run: speech worker 8.0 -> 0 freezes/s, game as the active window 40 -> 80 to 120 fps. **A load started from a console tool may be interruptible and prove nothing**: use a real program with long jobs and another active window (`docs/performance/shared-gpu.md`). `gpu_selftest` "graphics priority" |
| 70 | Feature (not a bug): all shortcuts in the glasses while Ctrl+Shift+Z is held | Nobody remembers ten shortcuts, and a window on top would take the glasses off the fast display path | Drawn by the renderer as the last thing in the frame (`render/overlay_panel.*`), 90% opaque, fixed to the display. `HoldToShow` ends the hold as soon as one key is up. The picture is made on the housekeeping thread at the first use (24 to 46 ms) and kept. **A new global shortcut goes into `src/app/shortcuts.h` and nowhere else**: registration, panel, controller card and log all read it. `app_selftest` (table, hold and fade), `gpu_selftest` "shortcuts panel" (every pixel against the 90% blend, frames drawn only during the fade). Live with real key presses: each of the three keys ends it, a tap does not leave it on |

**Standing lesson:** the IMU path is where the subtle bugs live. Every gating change must be
accompanied by a synthetic scenario that fails before and passes after, and every claim in a commit
message must be reproducible from the test output.

---

## 4. Known limitations (state them, do not hide them)

- **Magnetometer (corrected 2026-09-25).** The old conclusion "heavily distorted field" was wrong.
  The mag axes are rotated 90 deg from the package (`package = (my, -mx, mz)`, `kMagToPackage`)
  and carry a ~25 uT hard-iron offset from the glasses themselves; the raw 71 uT was offset plus
  the ~51 uT earth field, and feeding unrotated raw axes caused the 4.8 deg/s spin. Calibrated
  (`orientation_calibrate --mag`, gyro-constrained linear fit) the field is 51.5 uT at 66.7 deg
  dip and its heading tracks the gyro within ~3 deg over 360 deg turns. `MagHeadingLock` (yaw-only,
  rate-limited 0.5 deg/s, disturbance-gated PI, tau 4 s rising to 20 s) pins yaw to the local field when a mag
  calibration exists. Remaining limits: a fixed local distortion is harmless (only direction
  stability matters), but a field that changes while you work (a magnet, a moving laptop lid
  near the head) is gated out rather than corrected; a moving vehicle rotates the earth frame
  for gyro and mag alike. Without a mag calibration the lock is off and the paragraph below
  applies unchanged.
- **Gyro-only yaw (no mag calibration).** Consequence: with no absolute heading reference a *steady*
  slow yaw rotation is physically indistinguishable from a yaw bias. Every yaw gate is therefore a
  trade-off; the current choice favours the wearer's pan: the escape is slow enough that a 20 s /
  1.0 deg/s turn keeps >=80% of its travel, and its snapshot rollback removes the small absorbed
  part when the turn stops (no reverse slide). A genuinely stale estimate therefore converges over
  tens of seconds, not seconds. Startup tracking stays closed until one valid bias window is
  available; Ctrl+Shift+R (or the controller's Recenter) recenters after an unavoidable ambiguous ultra-slow turn.
- **Stacked mixed-orientation tie (portrait).** The controller's arrangement preflight numbers screens in `vdd_index` order, the engine by live driver index. If two screens in one column are exactly as level as each other (e.g. -30 and +30 deg pitch, nothing at 0) and differ in orientation, the base pick can differ, so the controller may accept a layout the engine then refuses on reload (logged, nothing changes). Very unlikely in practice; the fix is to tie-break on layout rank.
- **Bias band.** The estimator assumes |bias| <= 1.5 deg/s. A larger true bias cannot be corrected and
  would show as creep; better to recalibrate.
- **Virtual displays need the signed Parsec VDD driver**, which is not installed by default. Without
  it run with `--no-virtual-displays` (labelled test screens).
- The glasses monitor must be in **Extend** mode (duplicate/PC-screen-only makes it invisible to the
  app and breaks the geometry).

---

## 5. Drift, bias and the yaw ambiguity (read before touching the estimator)

The estimator has exactly **one** mechanism for steady error: the gyro-bias adaptation. Drift
absorption is opt-in and the published pose is always live. The parameters are not arbitrary - each
one was chosen against a measured failure, and the trade-offs below are **physical**, not
implementation bugs. Do not "fix" them by loosening them; if you change one, re-measure all of the
scenarios and update this table.

| Parameter | Value | Why this value |
|---|---|---|
| `warmup_s` | 4.0 | Live startup logs show the GT bias still settling after 2 s. Nothing reaches the rest detector or fusion during this discard period (a floor: `settle_samples` still applies). |
| `calibration_window_s` / `bias_samples` | 1.0 s / 600 | One *contiguous* high-confidence rest window. At ~476 Hz the 600-sample floor is binding (~1.26 s). A window broken by motion is discarded outright: a contaminated startup bias used to gate out the very adaptation that could correct it. |
| `calibration_timeout_s` | 10 | Diagnostic epoch only: on timeout the app keeps waiting and tracking stays closed. Publishing from a zero/fragmented bias caused visible startup settling, so invalid data is never accepted merely to start sooner. |
| `calibration_gyro_dev_degs` / `calibration_accel_dev_mps2` | 1.5 / 0.3 | The worn-glasses still capture measured 0.75 deg/s median and 1.37 deg/s p99 gyro deviation; the former 0.25 gate never completed on real hardware. Accelerometer deviation measured ~0.05 m/s2 p99, so its tighter gate remains valid. |
| `rest_gyro_dev_degs` / `rest_accel_dev_mps2` | 1.5 / 0.5 | Enter gates for continuous rest. Deviation is the Euclidean vector magnitude, so a proper sensor-to-head rotation cannot change the classification. The accelerometer half stops a quiet gyro on a shaken package from counting as rest. These noise gates only qualify rest; the separate 0.35 deg/s residual cap controls runtime bias authority. |
| `motion_dev_threshold_degs` / `motion_accel_dev_mps2` | 3.0 / 1.0 | Exit gates: crossing either resets the rest dwell and starts the motion hold-off. The gyro exit is above measured stationary peaks; real head-turn ramps and/or accelerometer motion still trip the refractory path. |
| `still_hold_s` | 0.5 | Continuous dwell. Between the enter and exit gates the dwell neither advances nor resets, so a mild periodic tremor can still accumulate rest. |
| `dev_ema_tau_s` | 0.5 | The raw deviation has to be smoothed: unfiltered it flickers on gyro noise and the dwell would never complete. |
| `adapt_residual_cap_degs` | 0.35 | Routine adaptation may only chase a residual this close to the estimate. The tighter 0.2 value failed the breathing-plus-bias envelope; larger errors go through the guarded slow escape. A steady yaw inside this band remains physically ambiguous without an absolute heading reference. |
| `bias_slew_degs_per_s` | 0.15 | Bounds how fast the estimate may move, so no update path can jump it. |
| `motion_holdoff_s` | 1.0 | Long enough to skip the ramp/settle of a deliberate movement, short enough that correction resumes promptly. |
| `bias_adapt_fast_tau_s` | 1.0 | Used by the routine residual update. |
| `adapt_escape_s` | 8 | Accumulated rest (across separate rest windows) with an unexplained residual before the slow escape opens; a wearer who moves periodically can no longer lock a stale estimate out. |
| `bias_adapt_slow_tau_s` | 40 | The escape must be slow enough that a 20 s / 1.0 deg/s ambiguous turn keeps >=80% of its travel (scenario 11). Cost: a genuinely stale runtime estimate converges over tens of seconds, not seconds. |
| `escape_return_tol_degs` / `escape_return_dwell_s` | 0.2 / 0.2 | The rollback trigger: the observed rate must return to the pre-escape snapshot's band for a continuous, dwell-qualified rest interval. Motion resets confirmation. While the excursion is armed the routine update is blocked, so the estimate can only return to the snapshot through this one-step rollback, not through a tau-1 unwind. |
| `drift_rate_cap_degs` | 0 | Absorption off: it was the source of the 3.87 deg/min workspace rotation. |
| `startup_confirm_s` / `startup_confirm_agree_degs` | 60 / 0.3 | Bug 26. Per-rest-episode means after tracking opens; two episodes agreeing within 0.3 deg/s (the routine cap's scale) form a consensus; outside routine authority it reseeds the bias in one step and snapshots the old one, and a later episode agreeing with the snapshot reverts. 0.2 / 0.4 and per-window voting were measured worse (track-a.md). The single-episode gap is closed by the gravity proof below (bug 28). |
| `startup_episode_min_s` / `_tilt_degs` / `_predict_min_deg` / `_observed_ratio` | 10 / 0.35 / 5 / 0.3 | Bug 28. A single long rest episode reseeds the startup bias only when gravity disproves it. Sweeps of 15/20 s span, 0.5 tilt, 8 deg swing and 0.2 ratio did not beat these. Horizontal-only correction cannot help heading; the uncalibrated magnetometer was too loose as a stillness check (r2-estimator.md). |
| `PoseSmoother::predict_s` (`--predict-ms`) | 0.035 | Display-side turn prediction along the 8 Hz low-passed angular velocity, faded in by smoothstep between 10 and 30 deg/s, applied after the 1-euro and reading hold, so reading is bit-identical. 35 ms improves turning error for every assumed latency 15-40 ms; 50 ms is worse at 15 ms. The real GT motion-to-photon latency has never been measured. |

**The ambiguity, stated plainly.** With the magnetometer disabled there is *no* absolute heading
reference, so a steady 1.0 deg/s yaw rotation and a 1.0 deg/s yaw bias are the *same measurement*.
`pose_scenarios` scenario 6 ("a steady 0.5 deg/s rate for 30 s is a bias") and scenario 11 ("a
steady 1.0 deg/s rate for 20 s is motion") are therefore contradictory by construction; no estimator
can satisfy both. This design favours the pan, because the escape is deliberately slow: scenario 11
asserts that at least 80% of the 20 s turn is published, that post-stop reverse motion stays below
0.25 deg (the snapshot rollback), and that the final offset stays bounded. Scenario 13 asserts the
other half: a persistent +1.0 deg/s bias step is learned (not rolled back) and the pose stops
creeping once it converges.

**Measured envelopes (RelWithDebInfo, 2026-09-21).** The assertion is the enforced contract; the
measured value is printed by the current tests and must be refreshed whenever estimator constants
change.

| Behaviour | Measured | Assertion |
|---|---:|---:|
| Always-live micro adjustments, 0.5/1.0/2.0 deg (scenario 12) | 98.8% / 99.5% / 99.7% outbound; max sample step 0.0216 deg | >= 90% outbound and return; step < 0.05 deg |
| 1.0 deg/s for 20 s then hold (scenario 11) | 89.0% at stop; 0.125 deg reverse; 2.318 deg final offset; rollback fired | >= 80%; reverse < 0.25 deg; offset < 4 deg; rollback |
| Genuine +1.0 deg/s bias step (scenario 13) | estimate 0.915 after 90 s; zero rollbacks; last-10-s drift 1.153 deg | > 0.7; zero rollbacks; drift < 3.0 deg |
| Pan-and-return +/-60 deg (scenarios 1/2) | +0.082 / -0.182 deg final yaw | abs(final) < 0.3 deg |
| Slow pan 10 deg at 2 deg/s (scenario 4) | 99.9% registered | >= 80% |
| Fast pan 120 deg at 120 deg/s (scenario 5) | 100.0% registered | >= 95% |
| Residual 0.5 deg/s bias, 30 s (scenario 6) | 0.028 deg published drift | < 0.5 deg |
| Breathing + 0.5 deg/s bias, 30 s (scenario 7) | 0.232 deg half-envelope | < 0.4 deg |
| Band-limit 1.5 deg/s bias, moving wearer (scenario 10) | 29.2 deg bounded final offset | < 40 deg (pre-fix: 90 deg/min, unbounded) |
| 20 pan-and-settle cycles, 0.10 deg/s residual | 0.331 deg offset | < 2.0 deg |
| Absorption enabled (opt-in), 20 pan cycles | 0.927 deg with leak; 1.667 deg without | < 3.5 / 5.0 deg |
| Measured GT stationary noise at startup | calibration completes; bias error 0.002 deg/s; pose publishes | calibration and publication must open within 7 s synthetic run |
| Fragmented startup quiet (`pose_selftest`) | no completion, bias stays 0; one contiguous window completes and matches the truth |
| Timeout with only fragments | tracking stays closed, `calibrated()` false, bias stays 0; a later contiguous window completes |
| Accel shake 4 m/s^2 @ 2 Hz with a quiet gyro | rest blocked while shaking, returns after it stops |
| Bias clamp | abs(bias) <= 1.5 deg/s at startup and after runtime adaptation |
| Moving crossing of the escape snapshot band (scenario 14) | zero rollbacks; persistent estimate survives |
| >=50 ms IMU gap during startup | pre-gap and post-gap samples never form one calibration window |
| Diagonal 0.3/0.3/0.3 deg/s residual for 5 s | bias norm < 0.1 deg/s (vector gate, not per-axis gate) |
| Display 1-euro smoothing, 8 Hz tremor (scenario 15) | raw 0.124 deg p2p -> smoothed 0.040 deg; converge 0.004 deg; 30 deg travel survives | ratio < 0.5; residual < 0.06 deg; converge < 0.1 deg |
| 5-min computer use, net-zero yaw (scenario 16) | 0.038 deg drift (0.285 pre-fix); bias err 0.023 deg/s; adapt duty 77% | drift < 3.0 deg |
| 20 look-arounds and back (scenario 18) | 0.62 deg final (1.44 pre-fix) | abs(final) < 1.0 deg |
| Reading hold, medium preset (scenario 19) | 0.08 deg / 0.4 Hz sway: 0.654 -> 0.090 deg text motion; turn catch-up 0.017 deg; settle 0.029 deg | < 30% of 1-euro; < 0.05 deg; < 0.05 deg |
| Ultra reading hold (scenario 19 + worn session 2, 266 s of reading) | sway 0.3 deg: medium 0.536 -> ultra 0.058 deg; catch-up 0.028 deg; 60 s settle 0.065 deg. Replay: high 5.4 -> ultra 2.3 px/s, p95 step 0.009 -> 0.003 deg, turn lag 1.70 -> 2.59 deg rms. Past a 1.0 deg inner radius gains flatten (1.5/2.5: 1.7 px/s, 3.4 deg lag) | < 50% of medium; < 0.05; < 0.1 deg |
| Reading hold on the worn 2026-09-25 session (`imu_replay --smooth-eval --stabilise N`, 235 s of reading) | off/low/medium/high: 31.0 / 11.1 / 6.7 / 5.2 px/s text motion; p95 frame step 0.025 / 0.015 / 0.010 / 0.008 deg; turn lag rms 1.18 / 1.40 / 1.57 / 1.71 deg | measured, not asserted |
| Mag lock lag on the same session (10 s mean of the lock error) | tau 20: rms 1.07, p95 1.77 deg; tau 10: rms 0.59, p95 0.86 deg; tau 6: 0.44 / 0.55 deg; reading jitter 31.0 px/s at all three | measured, not asserted |
| Noiseless pan-return closure (scenario 17) | +/-0.025 deg final | abs(final) < 0.05 deg |
| Startup window absorbs a 0.8 deg/s turn, then 55 s of work (scenario 20) | drift 46.5 -> 9.7 deg; final yaw bias error 0.77 -> 0.006 deg/s; one reseed | unconfirmed > 10 deg (defect present); confirmation removes >= 70% |
| Scenario 11's turn inside the confirmation period (scenario 21) | 17.83 deg registered, 0.13 deg reverse, no reseed; bit-identical to unconfirmed | as scenario 11 |
| Two separate 0.6 deg/s turns outvote a clean startup (scenario 22) | 1 reseed then 1 revert; 2.6 deg drift (0.27 unconfirmed) - the yaw ambiguity, bounded | < 3.5 deg |
| Turn prediction 35 ms (scenario 23) | turn error vs pose 25 ms later 4.863 -> 1.855 deg rms; reading sway difference 0; overshoot 0.021 deg | reading identical; overshoot < 0.25 deg |
| View step from a tracking toggle with prediction on (scenario 24) | 12.9 deg overshoot -> 0.000; settles as without prediction | no added overshoot; settle diff < 1e-3 deg |
| Contaminated startup, glance, one 45 s rest (scenario 25) | drift 15.56 -> 6.00 deg; bias error 0.523 -> 0.006 deg/s; one single-episode reseed | gap present without the rule; >= half removed; bias error < 0.1 |
| Long slow turns, level 0.6 deg/s 40 s and pitched-head 1.0 deg/s 30 s (scenario 26) | 76.0% / 86.3% registered, 0 reseeds, end yaw bit-identical to no rule; without the gravity comparison the pitched turn is learned (55.3%) | never learned; bit-identical; >= 80% |
| Exposure: contaminated start + slow level turn in one episode (scenario 27) | 19.16 -> 22.37 deg | <= 25% worse than no rule |
| Correct startup, slow nod up / look left and back / nod down, 41 lengths (scenario 28) | 0/41 single-episode reseeds (16/41 before bug 32); worst 60 s drift 0.020 deg | 0 reseeds; drift within 0.1 deg of no rule |
| Startup audit on the 2026-09-25 session, 870 starts (60 s / 180 s mean drift) | none 9.21 / 15.68; two-episode 7.13 / 10.99; + single-episode 6.51 / 10.25 deg (6.52 before bug 32); vs two-episode better/worse by > 3 deg 52 / 4 (60 s); time to tracking unchanged | measured, not asserted |
| Turn prediction on the worn 2026-09-25 session (`--smooth-eval --latency 25 --predict 0.035`) | turning rms off/low/medium/high/ultra: 2.57 -> 0.84, 2.76 -> 1.03, 2.92 -> 1.19, 3.04 -> 1.32, 3.85 -> 2.17 deg; reading unchanged to the printed digit | measured, not asserted |
| Earbud hard-iron step, 30 injected steps on the same session (`--inject-hard-iron`, opt-in tracker) | view departure rms mean 4.86 -> 1.91 deg, median 5.76 -> 0.93, worst 7.71 -> 6.29; 5/30 slightly worse | measured, not asserted (tracker off by default) |

**Lessons from this round, in the order they were learned:**
1. A safety mechanism that is never *released* becomes a permanent error (bug 6).
2. Removing one mechanism's authority exposes the next one's limits - the pan loss only became
   visible (scenario 11) after absorption was disabled.
3. Fixing a lock-out by widening a gate can silently trade it for over-absorption somewhere else;
   the fix must be measured against *all* scenarios, not just the failing one.
4. A new algorithm is not "better" just because it fixes the case it targeted: the episode-gated
   scheme fixed scenario 11 and broke scenarios 6, 7 and the pan-and-settle accumulation, and was
   reverted. Keep the older, measured behaviour unless the replacement wins everywhere.
5. A plausible-looking regression test can encode a contradiction. Scenario 10 and scenario 11
   are the same measurement with opposite labels - that is a fact about the sensor, and it belongs
   in the output, not hidden behind a loosened limit.
6. Test assertions must name the property that matters: "sink during the hold" flagged an absorbed
   rotation unwinding (expected) instead of a permanent offset (the actual defect), so it was
   re-expressed as the net offset.
7. A guard that reacts to the *return* of a signal, not just its presence, can tell an episodic
   rotation from a persistent bias: snapshot the state before acting and roll back only after the
   observed rate has returned to the snapshot's band for a confirmation dwell.
8. A frozen pose hides sub-degree motion entirely. Always-live integration plus a rest detector that
   gates *adaptation only* is strictly better for micro-adjustments (scenario 12).
9. Calibration should discard data rather than use bad data: wait for one contiguous window even
   across diagnostic timeouts. Publishing from zero or averaging fragments can bake visible startup
   drift into the single bias owner.
10. "Locally bounded" is a property of the update, not just of the clamp: only chasing residuals
    close to the current estimate keeps a deliberate slow yaw out of the bias while still tracking
    thermal drift.
11. Rest evidence is invalid across missing samples or detected motion. Reset qualification and
    rollback confirmation at those boundaries; never stitch apparently quiet fragments together.
12. Smoothing has a direction: a symmetric tail that is correct for noise can still starve recovery after real motion. Make only the falling edge fast - the rising edge keeps the flicker protection.
13. A faithful renderer can still *look* wrong: a view-filling screen hides the dominant motion
    axis while a small cross-coupling glares. When the logs say the pose is right but the eyes
    disagree, check (a) the calibration file's off-axis terms against fresh telemetry and (b)
    whether the layout leaves any visual margin. Never calibrate off-head: head axes exist only
    on a head.

## 6. Test map and how to run

Private build directory per agent (never share `build/`, and never use `--preset default` when other
agents may be building — it uses the shared `build/`):

```
cmake -S . -B build/agent-X -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_TOOLCHAIN_FILE="%VCPKG_ROOT%/scripts/buildsystems/vcpkg.cmake"
cmake --build build/agent-X
ctest --test-dir build/agent-X --output-on-failure
```
Run inside the MSVC environment: `call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"`
(CMake's Visual Studio generator cannot find this Build Tools install; Ninja is required.)

| Suite | Covers |
|---|---|
| `camera_selftest` | Frame conversion, the sign triple, single-axis and combined orientation cases |
| `pose_selftest` | Tilted-recenter coupling, contiguous-vs-fragmented startup calibration and its timeout, accelerometer-blocked rest, bias clamp, reconfigure resets, swing/twist helpers, drift-absorption behaviour, 20-cycle pan-and-settle accumulation |
| `pose_scenarios` | Thirty synthetic worn-head scenarios (29-30 added in round 6: prediction restarted on an IMU reconnect and on a recenter; 20-28 added 2026-11-13: contaminated startup window reseeded by confirmation (20), ambiguous turn inside the confirmation period (21), two turns outvote then revert (22), turn prediction with reading unchanged (23), tracking-toggle view step not predicted (24), gravity-verified single rest episode (25), slow turns never single-episode evidence (26), the stated exposure (27), a correct startup and slow nods never reseed (28)); the original nineteen through the real estimator: pan-and-return both ways, small moves, slow and fast pans, residual bias, breathing, diagonal, recenter, the 1.0 deg/s ambiguous turn and its rollback guard (11), always-live micro adjustments (12), persistent bias step (13), and motion-gated rollback crossing (14), display-side smoothing (15), 5-min session drift (16), noiseless closure (17), repeated look-around walk-off (18), and the reading hold plus small-angle precision (19) |
| `orientation_calibration_selftest` | Guided-calibration maths, rejection gates, file round-trip, version handling, `@@progress` format, stdin cancel parser, repeat splitting / outlier rejection / spherical averaging / consistency score (150 noisy sessions: error vs repeats) |
| `protocol_selftest` | 66/99 framing and `99 65` decoding |
| `layout_selftest` | Layout parsing/validation, geometry, capture-policy constraints, portrait screens (round trip with the swapped size, absent key loads false, false never written, a missing `height_m` follows the orientation: 9:16 portrait) |
| `vdd_selftest` | Parsec VDD protocol, cleanup order, index parsing, stacked-screen placement and binding rank, vertical column planning (above/below/two-high/side-column), reload aside moves for the glasses, portrait desktops (per-display extents, orientation mode builder, seamless-tiling check, portrait asides, rotation-toggle reload), capture reuse, fake reload with late or missing outputs, rollback settle and removal retries, fatal IOCTL error propagation, and the virtual-display scale maths and session (clamp to max, monitor-id restore, never the glasses) |
| `view_selftest` | Offline "virtual glasses": real layout + real camera maths projected to NDC, numeric assertions, and 640x360 PPM frames in `scratch/`; portrait screens and rotated Desktop Duplication surfaces (`surface_uv_transform` for 0/90/180/270 checked pixel by pixel against the DXGI sample's rect formulas, with a control that fails when the rotation is ignored; tall-quad projection; `view_portrait_rotations.ppm` composites four rotations to one upright desktop); the in-view test against the real camera, capture cadence at 60/119.88/120/144 Hz, and the housekeeping thread (order, latest status wins, flush on stop) |
| `app_selftest` | The shortcut table (no duplicates, texts, written keys match the registered ones) and hold-to-show. Controller app model: engine command contract, status protocol + freshness gate, preference validation/persistence, presets, field normalisation, 3D face selection and view-plane drag, depth slider scale, portrait screens (the switch swaps width and height only on an aspect mismatch, so on-off-on and off-on-off are the identity; a square keeps its size; a screen added after a portrait one is landscape; 16:9 / 9:16 default height; a user preset round-trips the flag), per-session log archive (10-min gate, rolling three, real tar round trip; failed sessions of any length kept as `failed-session-*.zip`: failure evidence, marker and status-file staging, name validation and near-misses, an independent rolling three per class), telemetry tail, view comfort (ranges, engine switch round-trip, tint/focus/fade maths, app.json persistence), screen scaling (`--display-scale` contract, invalid -> 0) |
| `mag_heading_selftest` | Magnetometer heading lock closed loop (stale bias bounded, integral removes lag, rate limit, disturbance rejected with zero view motion, new environment re-acquired without a jump) and the gyro-constrained hard-iron fit (recovery + rejection), fit observability / weak axis, and the opt-in online hard-iron tracker (earbud in/out learned, desk magnet reverted, passing phone ignored) |
| `gpu_selftest` | The shortcuts panel (`gpu_selftest DIR` writes `gpu_shortcuts_*.ppm` to look at) and the graphics priority class. Capture and renderer against frozen originals (`src/tools/legacy`) over an in-memory duplication (`fake_duplication.h`): copy-plan and overlap fuzz, 2500 random polls byte-identical, renderer pixel comparison over 8 layouts plus random updates. Also: which frames may be skipped, and the sharper filter. Skips only without a D3D11 device. `perf_bench [--legacy]` is the matching timing tool (not a test); see `docs/performance/gpu.md` |
| `stutter_selftest` | Late-frame counter (deliberate gaps, sleep, rate change, an 11 s extract of the 2026-12-23 session), what held up a freeze, the choice of the program named, one real look at the counters |
| `imu_start_selftest` | The real sensor worker on a fake sensor (`fake_hid.h`): warm-up during the takeover, a sensor that stops |
| `rest_selftest` | Table detector on synthetic and recorded noise, rest and wake rules, quick wake; `--replay FILE... [--skip A-B]` runs the detector over `imu_raw.csv` files |
| `ui_snapshot` | Offscreen renders of every controller page, the setup guide and the calibration states at several sizes, DPIs and both themes (PNGs in `scratch/ui`), with hotspot checks (`layout-portrait-*`: a portrait left screen selected in 2D both themes, scrolled to the Portrait switch, narrow 820x640, 3D at 150% and fullscreen 3D); regenerate with `ui_snapshot --out scratch\ui` and look at them after any UI change. Also checks that smooth scrolling glides and settles (bug 41). `--bench N [--bench-size WxH@dpi]` prints ms/frame per shot for paint-performance work |

`ui_snapshot` also checks that the retained painting (`ui_retained.*`: only the draw calls that changed are redrawn) equals a full repaint, byte for byte, while each page goes through hover, focus, engine values, scrolling, page and theme changes. A new `Canvas` operation must be recorded there with bounds that cover every pixel it touches; all drawing goes through `Canvas`, never straight to `canvas.dc()` (that is for measuring text). `protocol_selftest` compares the raw-log formatter with printf over 4.5 million values.

Informational benches (no pass/fail, `@@bench {json}` lines): `imu_bench` (IMU worker ns/sample plus hashes of the published pose; two builds with equal hashes publish equal poses), `shell_bench` (status collectors), `ui_snapshot --bench N`, `controller_probe EXE` (CPU and memory of a running controller, shown and hidden). Numbers and trade-offs: `docs/performance/controller-imu.md`.

Every fix MUST come with a regression test that fails without it. Synthetic IMU scenarios live in
`pose_scenarios.cpp` (`HeadSim` helpers) and `pose_selftest.cpp` (local helpers).

---

## 7. Traps that have already cost time

- **hidapi write return**: never compare to `length`; use `send_command_verified` when a command must
  actually be confirmed.
- **Backgrounded app stdout is buffered away**: run `spatial_desk` in the foreground or use `--log`.
- **`;` is not a cmd separator** in `shell_command` (that runs under cmd.exe): use `&&`.
- **PDB conflicts**: concurrent `cl.exe` runs in the same build dir fail with C1041; that is why each
  agent needs its own `build/agent-*` directory.
- **The diagnostics CSV appends** (`--log`), so multiple runs concatenate; the `elapsed_s` column
  restarts per run.
- **PowerShell here is 5.1**: no `&&`, no ternary, no `call`; and the multi-line patch scripts under
  `scratch/` are the reliable way to make surgical edits with exact strings.
- **Permission model**: agents may write only inside this repository and may run builds/tests; do not
  install packages, drivers or system tooling, and do not modify anything outside the repo.
- **The glasses' display path is flaky**: it appears/disappears; `Win+P -> Extend` restores it.

- **File locking on Desktop**: `LNK1168` (cannot open exe), `LNK1201` (program database) and
  `C1083`/`C1041` (obj/pdb) errors here are a file scanner, not a code problem. `del` the exe and
  pdb and relink, or configure a build directory outside the Desktop tree
  (for example `-B %TEMP%/rayneo-build`), which has never failed.
- **Windows PowerShell 5.1 quoting in patch scripts**: a double backslash inside a single-quoted
  string is literal, so writing a C++ `\n` through `\\n` in a patch script produces a *literal*
  backslash-n in the output (this defect shipped twice). Verify by reading the compiled string back
  out of the test output.
- **The IMU suites are MSVC-only**: scenario 10 passes on MSVC (29.2 deg) but runs away under g++ (90.6 deg) - its escape/rollback thresholds are FP-chaotic across compilers, so g++ numbers are diagnostic only and the contract suite stays `RelWithDebInfo` on MSVC.
- **Replay real sessions**: with `--log` the engine writes `logs/imu_raw.csv` (every sample);
  `imu_replay FILE --orientation config/orientation.json [--observe] [--no-mag]` runs it through the
  real estimator. Measure estimator changes on recorded hardware data, not only on synthetic scenarios.
  `--stats` prints per-interval gate duty (rest/still/routine/escape); `--smooth-eval` replays the
  display smoother at 60 Hz (`--stabilise N`, `--hold inner,outer,tau`, `--min-cutoff`, `--beta`);
  `--lock-tau` / `--lock-ki` retune the heading lock. In observe mode the lock's `err` is exactly the
  gyro-only heading drift. The 2026-09-25 session showed ~20 deg of it, which this file used to call
  thermal gyro drift; the 2026-11-13 replay (bug 26) showed it was mostly a contaminated *startup*
  bias - the measured thermal slope is only ~0.005 deg/s per deg C (0.08 deg/s over the 16 C warm-up,
  well inside routine authority). `--trace`, `--startup-audit`, `--confirm`, `--cal-window`,
  `--latency`/`--predict` and the hard-iron injection flags are documented in `docs/overnight/`.
- **Measure small rotations with `quat_angle_deg`, never `2 * acos(w)`**: in float the latter reads 0 or
  0.0396 deg for anything below ~0.04 deg (bug 25).
- **Two tar.exe on this machine**: Git Bash's GNU tar is first on PATH and `tar -a -c -f x.zip`
  silently writes a *tar* stream under a .zip name. Windows' bsdtar (`%SystemRoot%\System32\tar.exe`)
  writes a real deflate zip (`--format zip`). The session archiver calls it by absolute path.
- **Session logs**: the controller clears `logs/` at each engine start (not at controller launch)
  and archives sessions over 10 min into `logs/sessions/` (newest three). A failed session (Failed
  state, non-zero exit, or `engine-status.txt` `state=failed`) of any length stays in `logs/` with a
  `session-failed.txt` marker and is staged as `failed-session-*.zip` just before the next start
  clears the folder; failed archives keep their own newest three. Replay an archived `imu_raw.csv`
  after extracting it.
- **Regexes over replay output**: `t=` also matches inside `adapt=0`; anchor on ` t=`. A lag metric that
  reads exactly 0.000 is a parser bug, not a perfect loop.
- **Shell heredocs eat backslashes here**: a C++ `\n` written through a bash heredoc into a Python
  patch script lands as a real newline and splits the string literal. Use the editor tool for any
  edit containing escapes.
- **Never trust a redirected build**: `cmake --build ... > nul` hides `FAILED:` lines and you end up
  testing stale binaries whose assertions no longer match the source. Always let the build print.

## 9. Improvement-loop log, 2026-09-23 (agent session)

Reversible session: backup branch/tag `backup/pre-improvement-2026-09-23` (verified) plus one local
commit per feature on `main`; `git revert` any commit to undo it. All builds MSVC Ninja
`RelWithDebInfo`, 9/9 `ctest` green at every commit; glasses mostly disconnected (heat), so all
verification is synthetic plus field-CSV forensics.

| Commit (short subject) | What changed | Evidence |
|---|---|---|
| fix-pitch-hold-freezes-tilt-instead-of-pitch | Pitch-hold twist axis `(0,1,0)` -> `(1,0,0)` (it froze tilt, not pitch) | scenario review + suite green |
| cal-tool-print-pairwise-axis-quality-metrics | Calibration tool prints axis quality | tool output |
| default-screens-visible-edges-plus-bug20-notes | Visible screen edges by default; nod-as-roll diagnosis notes | view_selftest |
| quit-grace-covers-display-restore-45s | Quit grace 8 s -> 45 s (restore needs 13-35 s) | bug-19 lifecycle finding |
| user-named-layout-presets-triple-plus-ultrawide | Named presets: `triple` + `ultrawide` ship, user can add more | layout_selftest + app_selftest |
| hover-help-bubbles-for-every-setting | `?` tooltip beside every setting (effect of increase/decrease) | app_selftest |
| fullscreen-orbitable-3d-arrangement-view | Fullscreen 3D monitor arrangement editor with mouse orbit | view_selftest + app_selftest |
| display-side-1-euro-view-smoothing-plus-scenario15 | `PoseSmoother` (rotational 1-euro) between pose and renderer; `--no-smoothing` opt-out; diagnostics stay raw; recenter resets | scenario 15: tremor 0.124 -> 0.040 deg, converge 0.004 deg |
| scenarios-16-17-five-minute-drift-plus-noiseless-closure | 5-min session bound (< 3.0 deg) + noiseless closure bound (< 0.05 deg); no estimator change | scenario 16: 0.285 deg; scenario 17: 0.025 deg |
| fix-look-around-walkoff-asymmetric-dev-ema-plus-scenario18 | Starvation fix (dev EMA fall 0.08 s) + scenario 18 | 18: 1.44 -> 0.62 deg; 16: 0.28 -> 0.04 deg |
| revert-screen-size-to-original-1.7m | User verdict: original screens better than shrunk 1.6 m | default + triple preset, suite green |
| ui-minimalist-help-marks-plus-roomy-spacing | 24 px help chips -> 16 px faint glyphs; wider spacing rhythm throughout | 9/9 green |
| ui-draggable-splitters-between-sections-persisted | 5 persisted splitters (4 row + column divider), live drag, minimums kept | selftest round-trip, 9/9 green |
| ui-splitter-edge-cases-plus-clamp-guards | Legacy/malformed/degenerate prefs tests; pin boundaries when shrunk below minimums | 9/9 green |

Pin-drift investigation (row 22 above): exonerated the estimator by measurement rather than shipping a
guess. Reverted fixes: shorter still/holdoff gates (harsh drift 16.0 -> 27.6 deg: learns motion into
the bias) and raw-rate routine target (tremor residual 0.040 -> 0.074 deg: couples tremor through the
flickering gate). Standing addition: the LPF routine target is load-bearing against tremor, and the
gates are load-bearing against motion pollution - both were re-proven tonight.

Pin-drift fix (row 22): the user confirmed centre-off-after-looking-around; reproduced in sim
(scenario 18, 1.44 deg), root-caused to adaptation starvation, fixed with the asymmetric dev EMA
(0.62 deg), and field-verified by the user ("so much better", routine duty 6% -> 21%).
Round 2 (no ship): holdoff 1.0 -> 0.7 (18: 0.62 -> 1.23 deg), smoother retune (bad lag trade),
and a routine fast-lane with raw-rate gate (scenario 7: 0.23 -> 2.71 deg) all failed - the tuning
sits exactly on the ridge; every authority widening was reverted. Estimator declared at its floor.
The earlier session attributed remaining field scatter to aim/recenter/slip without a live
confirmed event; the later observation below supersedes that certainty. Checkpoint branch
`checkpoint/verified-lookaround-fix-2026-09-23` marks the verified state.

### Later live drift observation (2026-09-23, 21:13 BST)

The wearer reported another centre/right shift and confirmed the recenter at engine elapsed
2362-2364 s. The live CSV was local, ignored evidence and has since been discarded; the figures below are what it showed.
During elapsed 2304-2359 s, view yaw changed about +1.21 deg while the glasses reported
dwell-qualified rest for about 98% of samples and routine bias adaptation for about 55%.
Projecting raw gyro minus the logged bias through this session's `sensor_to_head` matrix and
integrating at the CSV's sampled cadence predicts about +1.10 deg of camera yaw. No escape
rollback fired and drift absorption was zero. This rules out a separate accumulated offset in
the camera, renderer or display smoother: the view is following the integrated corrected gyro.
It does **not** prove whether that small corrected rate was real slow head movement, true gyro
bias change, or a changing glasses-to-head fit. With the magnetometer disabled, those causes
are observationally indistinguishable from this IMU stream alone. The wearer explicitly chose
preserving intentional slow head turns over treating every slow rate as drift. Do not claim a
software-only estimator retune can guarantee a permanently fixed yaw under that choice; seek
an independent heading or stationary reference before changing bias authority. A second
user-confirmed recenter occurred around elapsed 2797-2798 s.
The wearer then placed the still-running glasses on a stable surface from about 21:27 to
21:30 BST. In a trimmed stationary interval (elapsed 3222.6-3378.2 s, 9,289 sampled rows),
reported yaw changed only -0.033 deg, about -0.015 deg/min. Raw-minus-bias gyro projected
through the active head-up axis predicts -0.034 deg of camera yaw. Rest and routine adaptation
both qualified for 100% of this interval. The worn-event yaw slope was about 70 times larger.
This shows the estimator can hold this stationary device in this orientation, making a simple
constant free-standing sensor drift unlikely. It does not prove the same bias/fit while worn or
after head movement. The strongest current hypothesis is small real glasses-frame motion while
worn (head microturns or frame slip); wear-dependent gyro bias is still possible. The IMU stream
alone cannot distinguish these and cannot guarantee fixed yaw while preserving intentional
slow head turns. Compare worn and stationary conditions before attributing every recenter to
hardware thermal drift or declaring another estimator fix.

## 10. Overnight run log, 2026-11-12/13 (agent session, branch `overnight-claude-improvements`)

Merged into `main` on 2026-11-18 (fast-forward). No glasses were available: every claim is
synthetic, replayed from `dist/reference-logs-2026-09-25.zip`, or an offscreen UI render. Detailed
reports with all numbers and rejected ideas: `docs/overnight/track-a.md` (estimator), `track-b.md`
(calibration + magnetometer), `track-c.md` (UI + integration), `r2-*.md` (round 2), `REPORT.md`.

- **Estimator:** startup confirmation (bug 26) and 35 ms turn prediction, both on by default.
  Scenarios 1-19 and `pose_selftest` printed identical output before and after.
- **Calibration tool:** `--progress-json` (`@@progress {...}` line protocol), `--auto` /
  `--auto-delay`, `--earbuds`, quality scores, hard-iron fit observability, stdin cancel (bug 27).
- **Magnetometer:** status keys `mag` / `mag_error_deg` / `mag_offset_ut`; opt-in online hard-iron
  tracker (`--mag-track-hard-iron`, off by default: on the recording it reacts to one real ambiguous
  field event). Earbud guidance: calibrate the compass *with the earbuds in* if they are normally
  worn; their magnets are then part of the fixed offset.
- **Controller UI:** full redesign (sidebar pages, design tokens, dark/light/system themes, GDI+
  anti-aliasing, idle-stopping animation timer, per-monitor DPI), first-run setup guide
  (`onboarding_complete` in app.json), in-app calibration, Turn prediction Off/20/35/50, compass
  badge, earbud switch. Every previous control is mapped in track-c.md.
- **Round 2:** review-and-fix pass (bugs 29-31), gravity-verified single-episode startup
  confirmation (bug 28), opt-in calibration `--repeats N` with robust averaging and a stored
  orientation quality shown as Good / Fair / Retry recommended (`docs/orientation-calibration.md`
  section 10; modelled error 1.90 -> 1.14 deg mean at N = 3; the in-app calibration uses `--repeats 3` by the owner's decision, `kCalHeadRepeats`; the tool's
  own default stays 1).
- **Round 3:** UI fixes (bug 31), a visual QA pass (all theme text pairs >= WCAG AA, checked by
  `ui_snapshot`; `docs/overnight/r3-ui-qa.md`), and an independent maths review that found bug 32
  (`docs/overnight/r3-maths-review.md`; calibration repeats reviewed, nothing provable).
- **Round 4:** startup phases. New optional status keys `phase` (preparing / takeover /
  waiting_display / connecting / imu_warmup / hold_still / tracking / running / restoring) and
  `phase_progress` (0..1; the hold-still window resets on motion or a >= 50 ms gap). A heartbeat
  thread repeats the last status once a second while the main thread is blocked in the takeover or
  the glasses-display wait (it shares the status write mutex, never touches `g_status`, and stops
  before the render loop). Home shows Screens -> Glasses sensor -> Warm-up -> **Hold your head
  still**, to prevent the contaminated startup window of bug 26 at the source. The glasses show no
  prompt (the renderer has no text path). Read-only accessors only: estimator output unchanged.
  `docs/overnight/r4-startup-phases.md`.
- **Wording:** normal pages use display formatters (`engine_status_display_summary`,
  `layout_display_summary`, `format_degrees`, `calibration_saved_text`); Diagnostics, logs, the
  status file and tool output keep the technical forms (`engine_status_summary`, `layout_summary`).
  Non-ASCII glyphs (degree sign, middle dot, U+2212 minus) are written as `\u` escapes.
- **Round 5 (owner request):** in-app head calibration uses `--repeats 3`; live calibration guide.
  With `--progress-json` the tool emits display-only `@@live {...}` lines (~22 Hz) during waiting
  and recording (`src/imu/calibration_live.*`; contract in `docs/orientation-calibration.md`
  section 10); gates, maths, result file and `@@progress` unchanged. During `--auto` countdowns the
  tool now reads (never records) IMU samples for the live view. The controller draws the guide in
  a black, click-through, non-activating topmost window on the glasses monitor
  (`cal_guide_window.*`, `find_glasses_monitor_rect`, virtual displays excluded) and in the PC
  calibration panel: red line along the commanded axis, live ball, 12 deg gate and 25/20/20 deg
  target marks, off-axis/too-fast/wrong-way colouring and hints, steadiness ring, repeat dots,
  retry corrections. `docs/overnight/r5-calibration-guide.md`.
- **Round 6 (owner request): in-depth code review** of the whole branch by four reviewers
  (`docs/overnight/r6-review-a.md` .. `-d.md`). Fixed, each with a failing-first test: turn
  prediction restarted on an IMU reconnect and on the sample a recenter is applied (new pose epoch,
  `pose_scenarios` 29/30: 23.9 / 12.9 deg overshoot -> 0); orientation_calibrate reads its command
  line as UTF-8 (`wmain`; non-ASCII config paths saved elsewhere or failed); cancel checked before
  every save; progress lines always valid UTF-8; console close waits for stream-off; setup guide
  refused while a calibration runs; console calibrations refused while the sensor is in use; tray
  start refused under the setup guide; logoff cancels a calibration gracefully (2 s cap); page
  switch ends a drag with a normal save; Layout page usable at the minimum window size; one
  go-to-Layout target on Home; slider knob drawn where a press maps; sidebar shows Failed; editor
  labels keep the angle and never overlap; start refused while the layout file cannot load (the
  engine would exit 1); complete shortcuts card; glasses guide repaints only on change and follows
  display changes. `pose_selftest` and scenarios 1-28 printed output unchanged.
- **Needs a person with the glasses:** the calibration guide overlay (appears, stays click-through,
  ball directions in both guide frames, readability on the optics), the live window's message paths, real startup reseeds
  (engine log `startup confirmation: reseeds=N reverts=M`), the prediction horizon (overshoot vs
  trail on a quick turn), calibration cancel turning the stream off, the 5 s auto delay, the
  compass badge.

## 11. Performance run log, 2026-12-23 (agent session, branch `performance-optimizations`)

Goal: three virtual monitors at 120 Hz with the least CPU, memory and GPU, nothing else changed. First part
without glasses or laptop (bug rows 42-45), second part on the laptop with the glasses on a table (rows 46-53,
`docs/performance/laptop.md`). The estimator, camera and calibration maths are untouched; the heading lock
gained the return to its reference (row 46).

- **Test display repairs live by injecting the fault**, and check two starts afterwards: what a tool writes
  with `CDS_UPDATEREGISTRY` stays in Windows' memory for that set of monitors (row 49 was found that way).
- The Comfort page has **Sharper text** (off by default, `--sharp-text on`, `docs/performance/gpu.md`).

- **CI on real Windows:** `.github/workflows/perf-ci.yml`, for pushes to `performance-optimizations`. Put
  `[compare]` in a commit message to measure the original commit and the new one on one machine.
- **Measure CPU with cycle counters** (`QueryProcessCycleTime`, as `controller_probe` does). Windows' CPU
  times advance in 15.6 ms ticks and miss a thread that sleeps between them: one engine run read 0.
- **Stale patch on a screen?** Start with `RAYNEO_FULL_CAPTURE_COPIES=1` (`docs/performance/gpu.md`).
- **Needs a wearer:** seams while turning the head, the feel of 120 Hz and of Sharper text, protected video,
  unplugging the glasses mid-session.

## 8. Definition of done for any change

1. Builds clean under `/W4 /permissive-` (no new warnings).
2. All fifteen test suites pass, and the change's own regression test fails without the change.
3. Numeric claims in the commit message are reproducible from printed test output.
4. Docs updated if behaviour or a trade-off changed (`docs/PROTOCOL-NOTES.md`, this file).
5. No new global state, no unbounded memory/GPU growth, no resource leaks (see `capture_smoketest`
   and the GDI object-count check).
