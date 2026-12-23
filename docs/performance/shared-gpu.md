# Sharing the graphics chip

## What happened

While the wearer dictated with a speech program (Murmur), the picture in the glasses froze four to five times a
second for 40 to 60 ms. Turning the head makes that visible. Two worn sessions on 2026-12-23 show it; in the
second one the engine named the step that was held up: waiting for the display, 1191 times out of 1191.

## Cause

- A frame needs about 0.5 ms on the graphics chip. In a freeze it **started** 35 to 50 ms late.
- Only one program at a time may interrupt long graphics jobs of others: the one whose window is active.
  Everybody else waits until the job ends. The speech model's jobs take about 47 ms each.
- The glasses' picture is nearly always in the background: the active window is the one being typed into.

So it is not about one program. A small test window showed the same gaps on any display and with almost nothing
to draw. Made the active window, it ran without a gap, and a test job in the background got the 50 ms instead.
Copying and clearing are never delayed, only work on the shader cores.

An earlier version of this page said the freezes could not be reproduced. The model had been started from a test
program, and its jobs could be interrupted. Murmur's own worker, started by a small driver with the same 3.5 s of
speech every 360 ms, shows them at once.

## Fix

`src/render/gpu_priority.*` puts the engine into the **realtime** graphics class
(`D3DKMTSetProcessSchedulingPriorityClass`) when the renderer starts. It needs no administrator. The log says
which class was granted:

```
graphics chip priority: realtime (hardware scheduling on)
```

Measured live, the class switched back and forth within one run:

| Beside the engine | Class normal | Class realtime |
|---|---:|---:|
| Murmur's speech worker | 83 to 87 fps, 7 to 8 freezes/s | **120 fps, no freeze**, at most one late frame per second (6 times) |
| Heavy game (40 fps) as the active window | 40 fps, 19 freezes/s | **80 to 120 fps**, single freezes of 25 ms, mostly while the game starts (5 runs) |
| Game and speech worker together | 20 fps, 17 freezes/s, up to 150 ms | **66 to 109 fps**, about 3 freezes/s, up to 33 ms (3 runs) |

- **Not enough:** the high class, `SetGPUThreadPriority(7)` alone (still set), the multimedia scheduler classes,
  a third buffer.
- **Others lose little:** the engine needs about 5% of the chip's time. The speech worker took 254 ms for a piece
  of speech instead of 236 and kept the same pace (one run, switched five times).
- **NVIDIA with hardware scheduling on:** the engine stops at the high class there, because realtime can hang
  those drivers (known from streaming programs, not tested here). Freezes may remain on such a PC.
- **Limit, a game on a virtual screen:** the engine copies that screen, and the copy waits until the game's own
  picture is finished. This can cost one refresh per picture of the game (17 ms, not a freeze). Only a second
  graphics device for the copying would avoid it.
- **Limit:** a single drawing step that takes longer than a refresh cannot be interrupted. Games draw in
  thousands of short steps.

## Trying it again

`gpu_load` (never shipped) keeps the chip busy: `gpu_load --queue compute|3d --ms 50 --period 135`. Its jobs can be
interrupted, so it does **not** show these freezes. Use a real program with long jobs, keep another window active,
and read the `late frames` lines in `engine.log`.
