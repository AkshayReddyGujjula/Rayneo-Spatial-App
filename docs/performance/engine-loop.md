# Engine frame loop

## What was wrong

1. **Captures ran below the display rate.** The rule "poll when 1/120 s has passed since the last poll"
   misses its deadline by microseconds of jitter on a 120 Hz display and then waits a whole frame more.
   Simulated with that jitter: **76 captures per second instead of 120**.
2. **A side screen that was already half in view could refresh once a second.** The rate depended only on
   the angle to the screen's centre.
3. **Work on the render thread that has nothing to do with drawing:** the status file, the diagnostics
   CSV, the layout file check, the window check and the search for Explorer's taskbar notice.
4. **The wait for the display came after the capture**, so the image was older than it had to be.

## What changed

- `src/app/capture_schedule.h`: a screen in view is polled at the policy's active rate, one out of view
  at its mid/idle rates. Due times advance by whole intervals with half a frame of tolerance. A screen
  that enters the view is refreshed in that same frame. `src/render/screen_visibility.*` is the view test.
- Order of a frame: wait for the display, capture, take the newest head pose, draw, present.
- `src/app/housekeeping.*`: one background thread does the file writes and the periodic checks.
- The render thread asks Windows for the highest normal priority and no power throttling
  (`src/util/deadline_thread.h`), because the glasses' window never has the focus.

## Measured (Windows cloud machine, `loop_bench`, 300 samples)

Time the render thread is held up. One frame at 120 Hz is 8333 us.

| Job | Before: mean / worst, us | Now: mean / worst, us |
|---|---:|---:|
| Status file, 1/s | 684 / 3754 | 29 / 446 |
| Diagnostics CSV flush, 1/s | 174 / 3554 | 5.5 / 78 per row, no flush |
| Layout file check, 2/s | 118 / 2546 | none |
| Window check, 2/s | 208 / 1360 | none |
| Taskbar notice search, 2/s | 91 / 548 | none |

A second machine gave 573 / 2188, 156 / 6437, 76 / 241, 169 / 759 and 132 / 563 us for the old jobs.
Captures per second in view (`view_selftest`): 76.0 -> 120.0 at 120 Hz, and 60.0 at 60 Hz.

## Old and new engine side by side (real Windows, no graphics card)

`spatial_desk --no-virtual-displays --no-imu --monitor 0`, five rounds of 15 s, old (bc995b9) and new
alternating on one cloud machine. CPU time from the process cycle counter. The processor also does the
graphics card's work here, so expect the same direction on the laptop, not the same percentages.

| | Before: median (range) | Now: median (range) |
|---|---:|---:|
| CPU ms per frame | 11.75 (10.50-13.40) | 8.77 (8.20-9.41) |
| CPU ms per second | 534 (492-546) | 450 (435-462) |
| Private memory, MiB | 11.2 (11.2-12.0) | 8.5 (8.3-9.3) |

## A rule for the background thread

It must never do anything that waits for the render thread. The render thread joins it on exit and can be
blocked for seconds during a reload. `GetWindowText`, `SendMessage` and similar calls on one of our own
windows wait for the render thread, and then the session hangs before the displays are restored. The
notice search did exactly that in a first version (AGENTS.md bug 44).
