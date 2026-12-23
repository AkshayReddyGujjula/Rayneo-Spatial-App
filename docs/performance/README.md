# Performance

Work of 2026-12-23. No glasses, GPU or laptop were available: numbers come from tests and from cloud
machines, and each page says which. What must be checked on the laptop is listed in each page.

| Page | Contents |
|---|---|
| [engine-loop.md](engine-loop.md) | Capture cadence, work moved off the render thread, old and new engine side by side |
| [gpu.md](gpu.md) | Partial capture copies, depth buffer, constants, picture comparison |
| [refresh.md](refresh.md) | Virtual monitors and glasses at 120 Hz |
| [controller-imu.md](controller-imu.md) | Controller painting and sleep, IMU thread |

`.github/workflows/perf-ci.yml` runs every suite and benchmark on real Windows for each push to
`performance-optimizations`. A commit message that contains `[compare]` also builds the original commit
(bc995b9) and measures both on one machine (`.github/scripts/compare.ps1`).
