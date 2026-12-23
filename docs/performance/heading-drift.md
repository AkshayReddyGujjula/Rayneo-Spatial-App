# Heading drift while worn: the compass owns the vertical gyro bias

2026-12-23. Five worn recordings: 257 s of that day (`w23`) and four of about two hours (2026-11-19 `n19`,
2026-12-07 `d07`, 2026-12-08 `d08`, 2026-12-14 `d14`). Only sessions with a compass (mag) calibration change.

## What was wrong

The true gyro bias about the vertical is steady: about 0.02 deg/s of slow variation in a session, and roughly 0.07 deg/s
over the whole warm-up. It was our own estimate that moved. A worn head at rest still turns slowly, and rest adaptation
learned those turns as bias (up to 0.14 deg/s away from the truth; in `w23` 0.42 -> 0.27 deg/s while the truth stayed near
0.45). The heading lock then had to chase the error, always a little late. Its own integral, limited to 0.15 deg/s, was
nearly used up.

## Real view error, or only the lock's reading?

Mostly the reading. The log's `err` has about 0.9 deg of noise in every compass sample. In addition the compass is 21 to
55 ms ahead of the gyro pose, which reads as 2 to 5 deg while the head turns at 100 deg/s. The real view error in `w23` was
0.32 deg rms around its own middle, about 1.2 deg rms from where the session started, 2.5 deg at worst.

Delaying the compass sample by 35 ms was tried and dropped: it cleans up the reading, but the view does not get better
(turn errors cancel out long before a 10 s loop reacts), and two recordings got slightly worse.

## What changed

- While the lock is active, its integral goes into the gyro bias along the vertical (one owner of steady error).
  Rest adaptation, the slow escape and its rollback keep the other two axes. After 30 s without a
  usable compass heading (disturbed, silent or too weak), rest adaptation gets the vertical back.
- The lock starts quick (time constant 4 s) and settles to 20 s after about two minutes (it was 10 s throughout).
  Returning to the remembered reference makes the heading part quick again, not the bias part.
- Once locked for 8 s, a startup reseed may move the vertical bias only as far as the lock's lag supports, and a revert
  not at all. On `d07` a revert had thrown away a correct bias.
- The correction rate limit (0.5 deg/s), the bias clamp and the instant recenter are as before.
- In the engine log, `int=` of `mag_heading` is now the total the compass has taught the bias.

## Numbers

Truth: gyro heading with a slowly varying bias (60 s knots), fitted to the compass with a hard-iron offset refitted per
recording, using future data as well. Its 10 s mean agrees with the compass to 0.25 to 0.55 deg, so differences below
about 0.1 deg mean little.

| View error, deg | w23 | n19 | d07 | d08 | d14 |
|---|---:|---:|---:|---:|---:|
| rms around the session's median, before -> after | 0.32 -> 0.36 | 0.68 -> 0.55 | 0.74 -> 0.57 | 0.53 -> 0.47 | 0.58 -> 0.55 |
| change over 60 s, rms | 0.55 -> 0.61 | 0.94 -> 0.72 | 1.03 -> 0.75 | 0.68 -> 0.50 | 0.71 -> 0.53 |
| first 5 min from the start position, rms | 1.17 -> 0.90 | 2.38 -> 1.79 | 0.67 -> 0.64 | 0.69 -> 0.53 | 1.33 -> 1.64 |
| the same, averaged over fresh starts (71 in all) | 1.15 -> 0.91 | 3.59 -> 1.19 | 0.88 -> 0.76 | 0.50 -> 0.36 | 0.81 -> 0.75 |

Of the 71 starts, 13 were better by more than 0.25 deg and 2 worse. Leave-one-out: gains chosen on the other four
recordings score within 0.11 deg of the best possible on the fifth. Reading steadiness and turning lag are unchanged
(`--smooth-eval`).

`imu_replay FILE --orientation config/orientation.json --trace OUT.csv` prints what the scores are made of; add
`--own 0 --lock-tau 10 --lock-ki 0.5 --lock-start 0,0` for the lock as it was.

## What this does not show

- `w23` is slightly worse around its own median (+0.04 deg), while closer to the start position.
- A measure without any compass, how much the head's yaw varies while the wearer looks at the centre screen, is 0.04 to
  0.09 deg worse with the change on all five. The offline truth also scores worse than the old code there on the four
  long recordings. The likely reason is that the wearer followed the screens as the old code drew them, which favours it.
  So it cannot decide, and only wearing the new version can.
- A distorted field that passes the lock's gates is still followed, with up to 2 deg of it acting on the bias.
- Synthetic cases (`mag_heading_selftest`): earbud put in 0.54 -> 0.33 deg, in and out 0.96 -> 0.21 deg; a perfectly still
  simulated head 0.07 -> 0.14 deg, a magnet on the desk 5.93 -> 6.07 deg.
