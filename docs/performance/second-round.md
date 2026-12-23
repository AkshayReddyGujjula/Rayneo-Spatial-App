# Second round of savings (2026-12-23)

Laptop with an Intel Arc 140V. Everything here was measured with offline tools and small probes next to other
running programs, not with a session on the glasses. "Live" marks what still has to be read from one.

## Kept

| What | Before | After | Printed by |
|---|---:|---:|---|
| End of the display takeover to head tracking | 5.76 s | 2.76 s | `imu_start_selftest` |
| Looking after the displays, per look | 3.0 ms | 0.23 ms | `loop_bench` |
| Same, CPU cycles, virtual displays on | 6-17 million | 0.2-0.3 million | probe |
| Sharper text at 50%, GPU per 1080p frame | 0.429 ms | 0.381 ms | probe, 579 paired frames |
| Same at 25% / 100% | 0.471 / 0.550 ms | 0.435 / 0.534 ms | probe |
| `spatial_desk.exe` | 2.05 MB | 0.76 MB | file size |
| `RayNeo Spatial.exe` | 2.55 MB | 1.02 MB | file size |

**Sensor and displays start together.** The takeover takes about 12 s and the sensor needs 4 s after its stream
starts. They used to run one after the other. Now the stream starts before the takeover
(`ImuSource::hold_startup`); its samples are counted, not used. Afterwards the estimator starts as always, with
the warm-up shortened by the time served. One second always remains, so "Hold your head still" still comes with
notice. Every sample the estimator gets is consecutive, and the pose is bit-identical to the estimator alone on
those samples. `imu_raw.csv` starts at the release: replay it with `imu_replay --warmup 1`. Preview mode and a
reconnect in the middle of a session keep the 4 s.

**Display checks.** Finding a display by its monitor id lists everything Windows knows about displays. The
background thread did that two or three times per turn, twice a second for half a minute after a start and every
3 s later; live runs showed that thread at 40-77 and then 9-14 million cycles/s. Now each turn compares a
signature of the active displays: names, places, rates and the render window's rectangle (`app/display_check.h`).
The full check runs when that differs, when Windows announces a change, on every turn while something is wrong,
and every 5 to 30 s anyway.

**Sharper text.** The shader asked the texture for its size in every pixel. It is a constant now. The pictures
`gpu_selftest` saves are the same bytes.

## Tried or measured, not kept

| Idea | Result |
|---|---|
| Changed areas only for mipmaps, less anisotropy | there are no mipmaps and no anisotropic filter |
| Skipping the clear before drawing | 0.0001 ms |
| Map instead of UpdateSubresource for constants | 4.3 instead of 5.0 us per frame |
| Setting D3D11 state only once | all state calls together about 20 us per frame; the rest, 25 us per draw call, is the driver |
| Drawing from the duplicated surface without a copy (a full copy costs 0.25-0.3 ms, as much as drawing) | the surface is lost at every poll, also when that finds nothing new |
| Compiling the shaders at build time | about 0.1-0.2 s of a 15 s start for one more build step |
| Reading several sensor reports at once | our code is 0.5 us of about 20 us per sample, the rest is Windows; it would delay the pose |

**An option that changes something:** a capture poll that finds nothing costs 130 000 cycles (42 us), so three
quiet screens at 120 Hz cost 47 million cycles/s. Asking a quiet side screen only every second refresh would save
about 16 million (roughly 9% of the engine), and delay the first change on it by 4 ms on average, 8 at most.

## Live

- `logs/engine.log`: `startup phase: hold_still` about 1 s after the first frame (was 4.2 s), `tracking` about 3 s
  (was 6.0 s).
- Per-thread cycles: the background thread well below 10 million/s in the first 30 s (was 40-77).
