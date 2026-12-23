# Controller and IMU thread: CPU and memory

Measured on 2026-12-23 in the cloud under Wine with MinGW builds, on a virtual display and without
glasses. Compare before with after; do not read the absolute values as laptop values. Wine rasterises
text and shapes much more slowly than Windows (AGENTS.md bug 41 has 6-13 ms per page on the laptop
where Wine needs 100-170 ms).

## Results

Controller process, window maximised (1920x1054 client), Home page, 60 s per state, CPU time from
`/proc` (10 ms resolution, so about +/-10 ms per minute):

| State | CPU ms per minute, before | after | Private memory MiB, before | after |
|---|---:|---:|---:|---:|
| Shown, no engine | 2620 | 70 | 45.8 | 40.8 |
| Shown, engine running (stand-in) | 2780 | 220 | 45.7 | 40.9 |
| Hidden, no engine | 110 | 20 | 45.8 | 33.1 |
| Hidden, engine running (stand-in) | 60 | 30 | 45.7 | 33.2 |

The table was measured before the refresh-rate setting was merged. With it merged the CPU figures hold
(shown with the stand-in engine 200-250 ms, hidden 0-30 ms), but private memory is about 6 MiB higher in
every state under Wine: 46.9 MiB shown and 39.2 MiB hidden. **On real Windows there is no such increase**
(old and new build on one cloud machine, 1024x768 desktop): shown 5.2 -> 5.3 MiB, hidden 5.2 -> 2.6 MiB.

CPU on that Windows machine (`controller_probe`, process cycle counter, ms per minute, mean of two runs;
both runs agree within 7%):

| State | Before | Now |
|---|---:|---:|
| Shown, no engine | 496 | 150 |
| Shown, engine running (stand-in) | 506 | 152 |
| Hidden, no engine | 43.9 | 5.9 |
| Hidden, engine running (stand-in) | 92.0 | 13.2 |

The back buffer freed while hidden is width x height x 4 bytes: 7.7 MiB here, 19.3 MiB at 2880x1760
(calculated).

One paint at 2880x1760, 168 dpi (`ui_snapshot --bench 6`), in ms. "Before" is the full repaint that
every paint used to be:

| Page | Before | Nothing changed | Engine values changed | Hover frame |
|---|---:|---:|---:|---:|
| Home, engine running | 160 | 0.28 | 22.1 | 12.2 |
| Diagnostics | 169 | 0.10 | 13.0 | 14.9 |
| Settings | 110 | 0.15 | 0.32 | 1.4 |
| Comfort | 107 | 0.14 | 0.23 | 0.24 |

Status collectors (`shell_bench --calls 400`):

| Collector | us before | after | allocations before | after |
|---|---:|---:|---:|---:|
| Telemetry tail | 546 | 188 | 639 | 11 |
| Engine log tail | 244 | 133 | 319 | 21 |

IMU worker (`imu_bench`, 1 million samples, median of 3 runs, share of one core at 476 Hz):

| Job | ns per sample, before | after | core %, before | after |
|---|---:|---:|---:|---:|
| Raw log on (`--log`, how the controller starts the engine) | 8531 | 1162 | 0.41 | 0.055 |
| Raw log off | 786 | 713 | 0.037 | 0.034 |

The raw-log-off difference is close to the run-to-run noise.

The same bench on real Windows with the Microsoft compiler (old and new alternating on one machine,
500,000 samples, median of 3): raw log on 2299 -> 628 ns per sample, off 372 -> 337 ns. The hashes of the
published poses are equal in every run (estimator `9e78d5876de8579c`, worker `23ca2bac62824885`).

Log volume, unchanged: `imu_raw.csv` about 86 bytes x 476 Hz = 147 MB per hour (measured row size);
`telemetry.csv` one row of about 100 bytes per rendered frame, so roughly 43 MB per hour at 120 fps and
22 MB at 60 (estimated).

## What changed

- **Painting** (`ui_retained.*`). A paint records the page's draw calls, compares them with the previous
  frame and redraws only the rectangles that differ. An unchanged window draws and copies nothing.
- **Hidden or minimised.** Only the engine is polled (state, taskbar, display recovery, session logs,
  tray tooltip). The back buffer is freed. Everything is collected again before the window shows, and
  before a tray command runs. The process asks for EcoQoS, except while the engine starts or stops, a
  calibration runs, the display is being recovered, or a child process is created.
- **Shown.** Telemetry and the log are read only for the pages that draw them. The sensor (HID) and
  display-driver enumeration follows WM_DEVICECHANGE, with a 30 s backstop; it used to open the streaming
  glasses' HID interfaces every 2 s. A toast uses one timer shot instead of 66 ticks per second.
- **IMU worker.** The raw-log row is formatted with exact integer rounding instead of printf. Its buffer is
  32 KB (0.7 s of samples) instead of 4 KB. One clock read per sample was removed. The thread asks for
  THREAD_PRIORITY_HIGHEST and high QoS.

## How sameness was checked

- Retained frames: 1321 frames over all page shots (merged build), each compared with a full repaint byte for byte.
  Shrinking the recorded bounds on purpose makes the check fail.
- The 69 snapshot PNGs had the same hashes as before; after merging the refresh-rate setting only the four
  that show the Settings page differ.
- Raw-log text: 4.5 million values equal to printf; a one-million-row log equal in every column except the
  host clock.
- Pose: `pose_selftest`, `pose_scenarios` and `mag_heading_selftest` print the same text; the hashes of the
  published pose and telemetry and the `imu_replay` output of a 630 s synthetic log are equal.

## Not improved

Scrolling, page transitions (220 ms), theme switches and resizing still redraw the whole content area.

## Left out

- Trimming the working set while hidden: it only moves pages out of the count and costs faults later.
- Coalesced timers for the hidden poll: one wake per second, no measurable gain.
- Batching HID reads: it would delay the pose.

## Check on the laptop

`controller_probe "RayNeo Spatial.exe" --seconds 60` prints the first table on real Windows. Use a copy of
the app folder, with the controller and engine closed.
