# Refresh rate: three virtual monitors at 120 Hz

## What was wrong

The engine asked for 1920x1080 at 120 Hz, but the Parsec driver lists 24/30/60/144/240 Hz and the
selection rule took the closest rate below the request. All virtual monitors ran at **60 Hz**. The
glasses offer 120 Hz, but nothing switched them; live logs show 58-59 fps.

## What changed

| | Before | Now, stock driver | Now, exact 120 Hz enabled |
|---|---:|---:|---:|
| Virtual monitors, 120 Hz glasses | 60 Hz | 144 Hz | 120 Hz |
| Virtual monitors, glasses stuck at 60 Hz | 60 Hz | 60 Hz | 60 Hz |
| Glasses, if they offer 120 Hz | left as set | 120 Hz for the session | 120 Hz for the session |
| Battery saver chosen | not available | 60 Hz everywhere | 60 Hz everywhere |

The rates for the virtual monitors are what the selection code returns for the driver's known mode
list (`vdd_selftest`), and what the real driver gave on the laptop ([laptop.md](laptop.md)).

- One target per session (`--refresh-hz`, default 120), used by the takeover, reloads and re-pins.
- The glasses are switched for the session only and get their own rate back on every exit path.
- Settings page: 120 Hz / 60 Hz battery saver, and a one-time **Enable exact 120 Hz** button with undo.
- The log prints the target, each desktop's rate with the reason, and the glasses' rate.

## Power

This is a smoothness fix, not a saving: going from 60 to 120 Hz makes Windows and the engine draw
up to twice as many frames when content or the head moves. Frame skipping and the driver setting more than
pay for that in the engine ([laptop.md](laptop.md)).

Exact 120 Hz is better than 144 Hz. The glasses show 120 frames a second, so of 144 desktop frames
about 24 are never seen and the rest arrive at uneven intervals. 120 instead of 144 is 16.7% fewer
composed frames (arithmetic, not a measurement), and each one is shown once.

## Tested, and not tested

Tested with fakes under Wine: the selection rule; the glasses switch (refused, ignored, slow, wrong
resolution, link drop, renumbered name, unplugged at exit, rate changed by the user); the slot
planner; the helper's exit codes; preferences and command line; the UI renders. The registry writer
ran against Wine's registry. Pose suite output is identical to the baseline.

Tested later on the laptop with the glasses: the wiring in `spatial_desk.cpp`, the adapter restart, 120 Hz
from the driver's registry slot, and screen changes in the middle of a session.

## On the laptop

1. Optional, once: set the glasses to 1920x1080 at 120 Hz in Windows display settings. This avoids a
   short blank at every start.
2. With the engine stopped, open Settings > Refresh rate, press **Enable exact 120 Hz** and accept
   the prompt. If it says **Restart Windows**, do that once.
3. Start the workspace and look in `logs/engine.log` for:
   - `refresh: target 120 Hz, render display 120 Hz, virtual displays target 120 Hz`
   - `... refresh: target 120 Hz -> 120 Hz (exact; ...)` for each virtual display. `-> 144 Hz` means the
     driver has not picked the mode up.
   - about 120 fps on the Home page while moving your head.
4. Add and remove a screen. The glasses should stay at 120 Hz; a line `Windows went back to 60 Hz
   after a display change; set again to 120 Hz` is expected and fine.
5. Quit. The laptop panel, window positions and the glasses' old rate should all be back.

If a start fails or the glasses go black, choose 60 Hz in Settings and keep `logs/engine.log`.

## Risks

- The glasses may blank for a moment at start (and after a layout reload) if Windows has them at 60 Hz. If
  their link drops with it, Windows rearranges the displays; the engine puts them back (about 4 s).
- If Windows refuses 144 Hz (or exact 120 Hz) in its mode test, the engine takes the next choice, down to
  60 Hz, and logs it. A mode that passes the test and fails afterwards still ends the start.
- The **On** badge reads the driver's settings. If Windows still has to restart and the controller was
  restarted instead, it says On while the driver gives 144 Hz; `logs/engine.log` has the real rate.
- If the engine is killed, the glasses keep 120 Hz until the next display change or reconnect.
- A reload that moves the glasses aside stores 120 Hz for that monitor arrangement in Windows.
- Slots 2 to 4 belong to Parsec's own host. If 0 and 1 are taken, Parsec may erase the 120 Hz mode.

## Rejected

- Saving the glasses' rate in Windows: a crash would leave the user's setting changed.
- Switching the glasses before or inside the takeover: it would add a mode change to the sequence that
  has caused most display bugs.
- 240 Hz, or 144 Hz with 60 Hz glasses: more work for frames nobody sees.
- Running the engine or the controller as administrator.
