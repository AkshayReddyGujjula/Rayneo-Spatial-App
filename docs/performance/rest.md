# Rest while the glasses lie on a table

When the glasses lie still, the engine turns the picture off, stops copying the desktops and slows its loop
from 120 to about 4 turns per second. Picking them up brings everything back. Comfort page, "Rest when put
down"; `--rest on|off`; on by default.

## Telling a table from a head

`src/imu/table_detector.*` looks at the spread of 50 ms averages inside 2 s windows. A worn head always moves
a little (pulse, breathing, balance). A table shows only the sensor's own noise.

| Spread in a 2 s window | Gyro, deg/s | Accelerometer, m/s2 |
|---|---:|---:|
| Table, undisturbed (319 s run), median | 0.021 | 0.0022 |
| Same, 95% of windows below | 0.024 | 0.0026 |
| **Limit: both must be below** | **0.05** | **0.008** |
| Stillest worn window of 8.4 hours | 0.375 | 0.027 |
| 1% of worn windows below (lowest of five sessions) | 0.48 | 0.026 |

One quiet window is not enough: every window for 50 s in a row must be quiet. For the stillest 50 s of each
worn session, this is how many times stiller the wearer would have had to be:

| Session | Gyro | Accelerometer |
|---|---:|---:|
| 2026-11-19 | 22.6 | 6.6 |
| 2026-12-07 | 14.8 | 5.2 |
| 2026-12-08 | 16.0 | 6.4 |
| 2026-12-14 (without the table part) | 13.5 | 4.8 |
| 2026-12-23 | 308 | 46 |

Over all five sessions the detector fired once: in the 2026-12-14 session, 50 s into a stretch in which the
glasses really lay on the table (gravity is upside down there). Direction is not used as a condition.

Commands: `rest_selftest --replay FILE...` on an `imu_raw.csv`; `--skip A-B` leaves out seconds A to B.

**What the recordings do not contain:** a second person, and somebody lying down with the head on a pillow. A
supported head moves less. If the picture ever fades while worn, any normal head movement brings it back;
then switch it off and keep the log.

## Rules

- **Rest** needs 50 s of quiet, no keyboard or mouse for 2 minutes, and 50 s since the last wake-up. The
  picture fades out in 1.5 s.
- **Wake:** movement above 4 deg/s or 0.5 m/s2 (10 ms averages), or movement like a pulse for three windows in
  a row, or any of the app's hotkeys, or anything changed in the controller, or a changed layout file, or a
  sensor that has measured nothing new for half a second (unplugged, stalled or sending garbage).
- **Keyboard and mouse only delay a rest.** The laptop panel is off while the workspace runs, so somebody may
  be looking at the glasses on the table. They do not end a rest: a mouse on a shaking table reports movement,
  and that would light the picture all night.
- A knock on the table (up to about 1.5 deg/s recorded) does not wake it. A push does.
- The sensor thread, the pose estimator, the heading lock and the virtual displays are untouched. `imu_bench`
  prints the same pose hash before and after (`cd162b9c9acef897` with `--samples 600000 --mag`).

On waking, all screens are captured again in the first frame and the picture appears from the second one. A
screen whose capture had to start again stays dark until its first new picture, for 2 s at most. So an old
desktop image is never shown. The view starts at the current pose instead of gliding there.

## Timing (replayed or simulated, not measured on the glasses)

| | ms |
|---|---:|
| Two recorded pick-ups and two pushes: first movement to detection | 21, 42, 37, 29 |
| Detection to the first visible frame, 120 Hz (calculated) | about 10-25 |
| From there to full brightness | about 90 |

## What it should save

From the thread costs of the five-minute run on the laptop (million cycles/s):

| | Still picture | Scrolling or video | Resting (estimate) |
|---|---:|---:|---:|
| Render thread | 57 | 95 | 2-4 |
| Sensor and other threads | 40 | 38 | about 40 |
| Engine, total | 97 | 133 | about 43 |
| Engine GPU time | 2.1% | 5.6-6.9% | close to 0 |

So about 55-70% of the engine's CPU time and nearly all of its GPU time. The sensor stream is what remains.
Windows still composes the virtual desktops, so a playing video keeps costing that part. The black OLED
picture should be the largest saving, but nothing here can measure it.

## In the log

    [312.4s] rest: the glasses lie still, picture off
    [905.1s] rest: awake after 593 s (the glasses moved)

The status file has `resting=1` meanwhile, and `fps` reads about 4.
