# Performance

Work of 2026-12-23. [laptop.md](laptop.md) has the measurements with the glasses. The other pages were
written before that, without glasses or GPU: their numbers come from tests and cloud machines.

| Page | Contents |
|---|---|
| [laptop.md](laptop.md) | Old and new with the glasses, what the hardware showed, what is left for a wearer |
| [second-round.md](second-round.md) | Later savings: faster start, cheaper display checks, what was tried and dropped |
| [engine-loop.md](engine-loop.md) | Capture cadence, work moved off the render thread, old and new engine side by side |
| [gpu.md](gpu.md) | Partial capture copies, depth buffer, constants, picture comparison |
| [refresh.md](refresh.md) | Virtual monitors and glasses at 120 Hz |
| [stutter-report.md](stutter-report.md) | Late-frame counter, and who was busy on the graphics chip |
| [shared-gpu.md](shared-gpu.md) | Freezes while another program uses the graphics chip: the cause, the realtime class, measurements |
| [controller-imu.md](controller-imu.md) | Controller painting and sleep, IMU thread |
| [rest.md](rest.md) | Picture off while the glasses lie on a table: detector, rules, estimate |
| [heading-drift.md](heading-drift.md) | Why the centre screen drifted while worn, and what the compass owns now |

`.github/workflows/perf-ci.yml` runs every suite and benchmark on real Windows for each pull request
into `main` and each push to `performance-optimizations`. A commit message that contains `[compare]` also builds the original commit
(bc995b9) and measures both on one machine (`.github/scripts/compare.ps1`).
