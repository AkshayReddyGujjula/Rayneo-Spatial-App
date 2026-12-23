# On the laptop, with the glasses (2026-12-23)

Lenovo laptop with an Intel Arc 140V, RayNeo GT glasses lying flat on a table, three virtual monitors, the
owner's layout. Old is `main` before this work (bc995b9). Runs alternated old, new, old, new.

## Old and new

| | Old | New |
|---|---:|---:|
| Glasses | 60 Hz | **120 Hz** |
| Virtual monitors | 60 Hz | **120 Hz** (exact mode enabled) |
| Pictures checked per second | 60.0 | 119.9-120.0 |
| Missed refreshes in 28 s | 0 | 1 |
| Private memory | 78 MB | 65 MB |
| Working set | 104 MB | 90 MB |

| Engine cost, two runs each | CPU, million cycles/s: old -> new | GPU busy: old -> new |
|---|---:|---:|
| Still picture | 189, 191 -> 143, 142 | 17.3, 9.2 -> 1.5, 1.1% |
| Typing | 190, 186 -> 103, 100 | 17.1, 8.8 -> 0.9, 0.8% |
| Scrolling a window | 191, 161 -> 171, 163 | 23.7, 12.7 -> 6.1, 4.3% |
| Video window | 166, 162 -> 157, 152 | 23.2, 12.7 -> 8.6, 6.3% |

- CPU is the process cycle counter. GPU is the engine's own running time; its percentage also depends on the
  clock Windows picks, which is why the two old runs differ by a factor of two. Compare within a pair.
- **The head did not move.** With the head moving every frame is drawn. One run with frame skipping switched
  off gave the upper limit: 189-210 million cycles/s and 10.6-12.1% GPU at 120 Hz. That is about what the
  old version used at 60 Hz. On four recorded worn sessions 45-83% of the frames of a 60 Hz display needed
  drawing.
- Watts: the whole processor package used 5.6-8.4 W with the new and 5.7-12.2 W with the old version.
  Other programs move that number more than the engine does, so no saving in watts is claimed.

## Five minutes in one go

Still, scrolling, video and typing for 72 s each at 120.0 fps: 1 missed refresh in 288 s, memory flat at
65 MB, no thread's cost growing. **Drift on the table:** the view moved 0.15 deg in the first 50 s and then
stayed within 0.1 deg; pitch and roll within 0.02 deg.

The controller window costs 12.5 million cycles/s while shown on the Home page and 2.4 hidden in the tray
(3.3 MB).

## What made the difference here

1. **Unchanged frames are not redrawn** (`Renderer::needs_render`). The loop still wakes for every refresh
   and samples the newest head pose, but draws only when a screen, the cursor or a setting changed, or the
   view moved a tenth of a pixel. A frame is drawn at least four times a second. A new picture waits for the
   refresh with `WaitForVBlank`, so the first frame after a pause is not late.
2. **The graphics driver's worker threads are off**
   (`D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS`). They were half of the engine's CPU time:
   281 -> 210 million cycles/s idle and 258 -> 189 scrolling, before frame skipping.

## Problems only the hardware showed

- The switch from 60 to 120 Hz can blink the glasses' link. In 1 of about 30 starts Windows then built its
  own arrangement: laptop panel back as the primary, one virtual desktop gone, start failed. The engine now
  checks the arrangement after the switch and puts it back (AGENTS.md bug 48). Tested by injecting exactly that
  arrangement at the start, twice in a row, and 8 s into a session: 120 fps again after about 4-6 s each time,
  everything restored on exit.
- Windows can remember a virtual display as switched off. Every later start then failed, in the old version
  too. It is attached explicitly now (bug 49).
- After Stop from the controller the taskbar's auto-hide setting was lost, in the old version too (bug 51).

## Also checked live

Exact 120 Hz on all three (and four) virtual monitors; adding a screen above the centre, removing it, turning
the left screen to portrait and back, all at 120 Hz with the glasses set to 120 again after each change; the
picture on the glasses against the desktop after scrolling (no block differs by more than 2%, so no stale
patches); window positions, the taskbar setting, the glasses' 60 Hz and the laptop panel after every exit.

## Only a wearer can judge

The seams while turning the head, how 120 Hz and Sharper text feel, the motion-to-photon delay, protected
video, and pulling the cable in the middle of a session.
