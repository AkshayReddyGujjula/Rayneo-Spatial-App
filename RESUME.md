# Performance run, 2026-12-23: resume notes

Branch `performance-optimizations`. Goal: three virtual monitors at 120 Hz with the least CPU, RAM
and GPU, no drift, every feature kept. Hard stop 09:00 London on 2026-12-23.
Stop rule: at 95% of a usage window, update this section, push, and wait for the hourly resume task.

## Status
- [x] CI: `.github/workflows/perf-ci.yml` builds with MSVC and runs all suites on real Windows,
      plus real desktop duplication (`capture_smoketest`) and the benchmarks. Baseline 11/11.
- [x] Engine frame loop: in-view capture schedule, wait before capture, background housekeeping
      (e4d9021), `loop_bench` (d4e6043). 11/11 on Windows.
- [x] GPU: dirty-rect copies, depth buffer, constants, `gpu_selftest`, `perf_bench`
- [x] True 120 Hz monitors and glasses mode
- [x] Controller and IMU CPU
- [x] Merged; 12/12 suites on Windows; old-versus-new numbers from one Windows machine
- [x] Independent review; fixes (AGENTS.md bug 44, refused rates, replugged glasses, stuck helper)
- [x] AGENTS.md, docs/performance/
- [x] Report page with before/after charts
- [x] First part complete (no hardware).
- [x] Second part, on the laptop with the glasses: measured, two hardware-only start failures fixed, heading
      lock, frame skipping, driver threads, Sharper text. Results: docs/performance/laptop.md.
      Left for a wearer: "Only a wearer can judge" on that page.
      The app before this work: branch `backup/main-before-performance-2026-12-23`, tag `backup-main-2026-12-23`.

---

# Overnight improvement run — resume notes

Branch: `overnight-claude-improvements` (local only — never push, never merge into `main`).
Started 2026-11-12 ~22:55 local. Hard stop 10:30 local (2026-11-13) — changed from 07:30 by the user at 23:00.

## Status
- [x] Branch created, baseline build + 10/10 ctest green
- [x] Track A — startup-bias confirmation + 35 ms turn prediction: merged (e28e4ef), 11/11 green.
- [x] Track B — calibration --progress-json/--auto/--earbuds, mag status keys, opt-in earbud hard-iron tracker: merged (dd5e995), 11/11 green. Orientation-calibration averaging NOT done.
- [x] Track C — UI redesign + setup guide: merged (1ea0a5d), 11/11 green. Live-window check still needed.
- [x] Integrate track branches into `overnight-claude-improvements`, full suite, docs, report
- [x] Round 2 (R2-A review, R2-B calibration repeats, R2-C single-episode startup) and round 3 (R3-A UI bugs,
      R3-B visual QA, R3-C maths review) merged; 11/11 green.
- [x] Round 4 (R4-A startup phases + hold-still prompt, R4-B plain wording) merged (dc5f8c7); 11/11 green,
      clean from-scratch rebuild 0 warnings.
- [x] RUN COMPLETE at ~05:10. Nothing left on the plan that can be verified without the glasses. Remaining
      items all need a person with the glasses (see docs/overnight/REPORT.md "Try this first") or a user
      decision (calibration repeats default). Agent worktrees/branches under .claude/worktrees are kept (not deleted).

## Integration TODO (orchestrator)
1. DONE: Track B merged (imu_replay.cpp conflict resolved by keeping both tool sets).
   DONE 00:04: items 2-5 merged (7c9cc6e): predict-ms Off/20/35/50 (default 35), heading-lock badge,
   earbud switch (default off), in-app calibration in --auto mode with countdown + real cancel.
   (Originally delegated at 00:00 to an integration agent (worktree branch `worktree-agent-aa47a624fb8f72fa7`,
   reset onto overnight-claude-improvements). Merge it when done; if it stopped early, re-spawn from its branch.
2. Wire the UI's `EngineOptions.motion_prediction` (src/app_shell/ui_model.h, Tracking page) to the
   engine flag `--predict-ms N` (default 35, 0 = off) in the launch command (app_state.cpp).
   Decision: UI default ON at 35 ms (replay: turn error 2.92 -> 1.19 deg rms, reading bit-identical).
3. Wire `AppState::heading_lock` (Off/Locked/Disturbed/Relearning) to Track B's engine status keys.
4. Wire Track B's opt-in flags (e.g. `--mag-track-hard-iron`) into EngineOptions + Tracking page.
5. Check Track C's calibration wizard against Track B's real `--progress-json`/`--auto` behaviour
   (ENTER to advance, `q` cancels, `--mag --output <file>`).
6. Fold docs/overnight/track-*.md into AGENTS.md (bug table, envelopes, test map: new scenarios 20-23,
   `ui_snapshot` suite). Correct AGENTS.md section 7: the ~20 deg "thermal" drift on 2026-09-25 was
   mostly a contaminated startup bias (Track A: ~0.005 deg/s per degC measured).
7. Morning report: docs/overnight/REPORT.md.

## User decisions (asked before the run)
- Headphones: Huawei FreeBuds Pro 5 (in-ear wireless).
- No glasses available overnight: synthetic tests, replays and offscreen renders only. Never run the display takeover.
- UI: full professional redesign (keep every existing feature/setting).
- Business features: first-run onboarding only.
- Usage rule: stop at ~90% of the 5-hour window, write this file, resume after reset.

## Build (works on this machine)
`cmd /c %LOCALAPPDATA%\Temp\rayneo-overnight\build.cmd <source_dir> <build_dir> test`
(vcvars64 + vcpkg at `C:\Users\aksha\Desktop\GitHub\tools\vcpkg`, Ninja, RelWithDebInfo).
Build dirs live under `%LOCALAPPDATA%\Temp\rayneo-overnight\` (never inside the Desktop tree).

## How to resume
1. `git status`, `git log --oneline main..overnight-claude-improvements`, `git worktree list`, `git branch`.
2. Read the "Status" and "Log" sections here; each track agent writes `docs/overnight/<track>.md` in its branch.
3. Re-spawn any unfinished track from its branch (it keeps its commits), then integrate.

## Log
- 22:55 baseline green (41 s build, 10/10 tests).
- 22:58 Tracks A/B/C launched as Opus (high) agents in separate git worktrees (branches `worktree-agent-*`).
  Each self-stops at >=85% of the 5-hour window and writes `docs/overnight/track-<x>.md`.
  The 5-hour window resets 03:40 local (GMT); scheduled task `rayneo-overnight-resume` nudges the
  orchestrator session at 03:45. A 07:15 wrap-up nudge was refused by the permission classifier,
  so the orchestrator times the 07:30 stop itself.
- Plan: Pro plan, weekly limit was 46% at start; keep weekly below ~90%.
- 23:00 User moved the hard stop to 10:30 local. Second resume nudge `rayneo-overnight-resume-2` scheduled
  for 08:50 (after the next 5-hour reset); it runs in default permission mode and may pause for approval.
- 23:35 Track C finished (4 commits) and merged into the overnight branch; 11/11 green. Renders in
  `.claude/worktrees/agent-af4658d0d73d6c1e7/scratch/ui/`. 5-hour usage 54%, weekly 53%.
- 23:50 Track A finished (4 commits) and merged; 11/11 green. 5-hour usage 70%, weekly 55%.
- 00:00 Track B finished (4 commits) and merged; 11/11 green. Integration agent launched (UI <-> engine wiring).
  5-hour usage 72%, weekly 55%.

- 00:04 Integration merged (7c9cc6e); 11/11 green. 5-hour usage 81% -> PAUSED until the 03:40 reset
  (nudge at 03:45). Weekly 56%.
- 03:46 Resumed (5-hour 3%, weekly 57%). Launched R2-A (review+fix), R2-B (orientation calibration
  averaging/quality), R2-C (startup long-rest guard) as Opus high agents in new worktrees; each stops at 80%.
  Orchestrator: AGENTS.md folded (4241552); docs/overnight/REPORT.md drafted (round-2 section pending).
- 04:02 R2-B merged (61150a9): opt-in `--repeats N` (default 1) with robust averaging + quality band in UI; 11/11 green.
  Open decision for the user: use `--repeats 3` in the in-app wizard (+21 s, modelled error -40%). 5-hour 20%, weekly 60%.
- 04:10 R2-A merged (0393b32; include conflict in orientation_calibration_selftest resolved): 4 confirmed bugs fixed
  (concurrent selftests, prediction overshoot on tracking toggle = scenario 24, hidden-window animation timer,
  setup guide overwriting a failed app.json). 11/11 green; 18x parallel selftest runs 0 failures.
  R3-A launched (Opus medium) for the 3 confirmed-unfixed UI bugs in r2-review.md. R2-C told to use scenario 25+.
- R3-A merged (a685f11): engine start refused during in-app calibration, drag ends on WM_CAPTURECHANGED,
  pressed look cleared on WM_MOUSELEAVE (seam: src/app_shell/ui_input.h). 11/11 green. Waiting on R2-C.
- 04:12 R3-B launched (Opus high): visual QA of all ui_snapshot renders, fix clear defects only.
- 04:15 R2-C merged (bdaec00; pose_scenarios conflict: kept 24 + 25-27): gravity-verified single-episode
  startup confirmation. Verified: pose_selftest and scenarios 1-24 output identical, only 25-27 appended; 11/11.
  Engine log now reports single-episode reseeds (eeaf37d). AGENTS.md round 2 folded (2a8cdec), REPORT round 2 written.
  R3-C launched (Opus high): adversarial review of single-episode confirmation + calibration repeats maths.
- 04:28 R3-B merged (1c09800): 8 visual defects fixed, all text token pairs >= WCAG AA (ui_snapshot now checks). 11/11.
- 04:40 R3-C merged (afd40f5): bug 32 (single-episode gravity check timing) fixed, scenario 28; verified pose_selftest
  and scenarios 1-27 output identical. Calibration repeats reviewed, nothing provable. AGENTS.md + REPORT updated. 11/11.
- 04:42 R4-A launched (Opus high): engine startup phases in the status file + 'hold still' prompt during the
  startup bias window (prevents bug 26 at the source). 5-hour 47%, weekly 63%.
- ~05:00 R4-A merged (a94d846): status keys phase/phase_progress, heartbeat during takeover, Home startup steps.
  Reviewed the heartbeat thread myself (mutex-shared, stops before render loop). pose_scenarios identical; 11/11.
  Clean from-scratch rebuild: 0 warnings, 11/11. AGENTS.md + REPORT updated.

## Round 2 plan (start at 03:45; window 2 ~03:40-08:40, window 3 ~08:45-10:30 hard stop)
Window 2, in parallel, each in its own worktree reset onto overnight-claude-improvements:
- R2-A Review+fix agent (Opus high): adversarial review of `git diff main..overnight-claude-improvements`
  (live UI message paths: hover/drag/wheel/tray/DPI/timer stop, calibration process handling; estimator
  startup confirmation + prediction; mag tracker). Fix only confirmed bugs, each with a regression test.
- R2-B Calibration agent (Opus high): orientation calibration accuracy (repeat averaging, outlier rejection,
  consistency/quality score surfaced through --progress-json quality and the UI).
- R2-C Estimator agent (Opus high): startup single-long-rest-episode guard (Track A "known gap"), proven on
  the startup audit + synthetic scenario, without regressing any envelope.
Then orchestrator: fold docs/overnight/*.md into AGENTS.md (bugs 26+, envelopes, test map incl. scenarios
20-23 and ui_snapshot; correct the "thermal drift" sentence), write docs/overnight/REPORT.md.
Window 3: merge leftovers, final full suite, final report. Stop at 10:30.

## Round 2 ideas (backlog)
- Code review of everything merged (bugs in the redesigned UI's live paths: hover/drag/tray/DPI/timer; estimator changes).
- Track B item 4: orientation calibration averaging + quality/consistency scoring.
- Track A next: guard for the single-long-rest-episode startup case; seed bias from last session.
- Fold docs/overnight/*.md into AGENTS.md; write docs/overnight/REPORT.md (morning report).

## Morning (2026-11-13 ~07:20) — user requests
- DONE dd60425: user chose 3 repeats for in-app head calibration (`kCalHeadRepeats`), wording "about a minute and a half".
- NEXT (paused at 80% of the 5-hour window until the 08:40 reset; nudge `rayneo-overnight-resume-2` at 08:50):
  **Live calibration guide** (user: "a red line in the middle with the ball moving, so I can actually see and move
  my head accurately ... calibration is the most important thing"). Plan for one Opus-high agent (R5-A):
  1. Tool: `@@live {...}` JSON lines at ~25 Hz during waiting/recording (opt-in with --progress-json): step, the head
     motion so far relative to the step's start pose in a guide frame (up = measured gravity from the still step;
     forward from the previous calibration file if present, else yaw-only/gravity-only fallback), the rotation about
     the step's intended axis (deg) vs the 12 deg gate and a recommended target, the off-axis angle, angular speed,
     stillness (gyro rms vs the 1.5 deg/s still gate), and repeat count n/N. Display only: gates and maths unchanged.
  2. Controller: a guide on the GLASSES display (borderless topmost window on the glasses monitor the controller
     already identifies; black = see-through on the birdbath optics): a red centre line along the intended motion,
     a ball showing the live head position, target ticks at the required/recommended excursion, colour feedback
     (green on-axis, amber off-axis, "slower" / "further" hints), a shrinking steadiness ring for the still step,
     repeat dots. The same mini-visual in the PC calibration panel. Closes when calibration ends/cancels.
  3. Research first (functional IMU-to-segment calibration practice: pure single-axis motion, amplitude, speed,
     return to neutral, real-time feedback), write findings into the notes; add any other accuracy aid that is
     provable (e.g. pre-check that the glasses sit level/are worn, speed guidance).
  4. Tests: live-line formatter/parser, guide geometry as pure functions, ui_snapshot renders of each guide state;
     calibration selftests unchanged. Never run hardware/the engine/the UI live.
- 07:22 User said start now, stop at 95%. R5-A (Opus high) launched for the live calibration guide; it stops at 95% with notes
  and is resumed after the reset (08:40-08:50).
- 07:48 R5-A merged (ae3dc86): @@live lines + calibration guide on the glasses and PC panel; 11/11 green,
  renders viewed (turn off-axis, countdown). AGENTS.md section 10 + REPORT section 7 updated. 5-hour ~88%.
- 07:50 User asked: at 08:40 start an in-depth code + correctness review (code-review skill) of everything done,
  3-4 Opus agents at medium/high, find and fix real defects. Nudge task rayneo-overnight-resume-2 moved to 08:41 to start it.
- 08:47 The 08:41 nudge ran but never reached this session; user asked at 08:46. Started the code review now (5-hour 0%).
  Four Opus reviewers R6-A..D (estimator+engine, calibration+guide, controller window/state, paint/widgets).
- 09:18 Code review complete: R6-A..D and follow-ups merged (last 8467772). Clean rebuild 0 warnings, 11/11.
  AGENTS.md section 10 + REPORT section 8 updated.
