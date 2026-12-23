# Stutter report

On 2026-12-23 a dictation program kept the graphics chip's compute engine about 37% busy. The render loop
missed about five refreshes in a row, four times a second, and nothing in the app said why.

## Counting late frames

`src/app/late_frames.h` looks at the time between two turns of the render loop and the display's rate. A gap
of two or more refreshes is late; a gap of 25 ms or more is a freeze. Not counted: start-up, layout reloads,
display checks (each with a second of settling when it blocked for over 0.25 s), unplugged glasses and a
sleeping PC. **A loop that slows down on purpose must call `StutterWatch::skip()` every turn.**

"Not smooth" means three freezes, or 10% of all refreshes missed, in the last five seconds.

An 11 s extract of that session is a test case (`stutter_selftest`): 156 refreshes missed, 31 freezes, the
longest 75 ms. It is smooth up to second 77 and not smooth from second 78 on.

The log gets a line only for a second with late frames:

```
  late frames: 21 refreshes missed, 4 freezes, longest gap 58 ms (session: 812, 190, 108 ms)
  graphics chip while frames were late: likely "Murmur" (Murmur.exe), 37% of its busiest part
```

The status file gets the optional keys described in `src/app/smoothness_status.h`.

## Who was using the graphics chip

`src/app/gpu_usage.*` reads Windows' "GPU Engine" counters for the chip that draws the glasses' picture. It
names the other program with the busiest single part of the chip, from 10% up. Video decoding does not count
(separate hardware). Our own programs, `dwm.exe` and `csrss.exe` are never named.

- **When:** only while it is not smooth, at most every 15 s, one measurement of a second.
- **Where:** in the engine, on the housekeeping thread. The engine knows at once that frames are late, the
  answer stands in `engine.log` beside the numbers, and it works when the controller is hidden or gone. It
  waits for nothing on the render thread. `pdh.dll` is not even loaded before the first look.
- **Cost** on the laptop with 450 counters: the first look 220 to 390 ms of that thread (Windows loads its counter
  tables), about 1 ms for each later step. `D3DKMTQueryStatistics` took 16 to 22 ms every time and was
  refused for 194 of 379 processes.

Checked with a test program that waited on the chip 34% of the time: it was named, with 28 and 29%.

It is a guess: the busiest other program is the usual cause, not a proven one.
