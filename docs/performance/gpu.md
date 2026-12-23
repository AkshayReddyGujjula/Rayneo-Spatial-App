# Capture and drawing

## What changed

| Part | Before | Now |
|---|---|---|
| Desktop capture | every new image copied the whole desktop (8.3 MB) | only the changed and moved rectangles; a full copy when they cover 75% or more, or when anything is uncertain |
| Hidden parts of screens | depth buffer and depth test, always | no depth buffer when screens do not overlap; a plane test at the seam when neighbours cross (the shipped 1.7 m default); depth buffer only for real overlaps |
| Draw calls | every screen, every frame | screens outside the view are skipped |
| Constants and cursor geometry | rewritten every frame | uploaded when they change |
| Upright screens | rotation maths and vertex colour for every pixel | neither |
| Shader compiler DLL | loaded for the whole session | loaded while compiling at start, then freed |

A full capture copy is made after every (re)start of the duplication, a lost update, a change of
protected-content masking, or missing or malformed rectangle data.

## Measured

`perf_bench` and `perf_bench --legacy`: three 1920x1080 desktops, 1920x1080 output, the shipped
layout, 150 frames, median of three alternating runs. Cloud Linux machine, Wine, software
rasteriser. No GPU was available.

| Scenario | MB copied per frame | CPU ms per frame, whole process | Frame time, ms |
|---|---:|---:|---:|
| Idle desktop | 0 -> 0 | 37.9 -> 26.3 | 11.0 -> 7.6 |
| Typing | 1.106 -> 0.0005 | 40.1 -> 26.7 | 11.6 -> 7.9 |
| Mouse moving | 0 -> 0 | 36.4 -> 29.8 | 10.6 -> 8.7 |
| Scrolling a window | 4.147 -> 1.946 | 40.4 -> 29.4 | 11.7 -> 8.8 |
| Video on the centre screen | 4.147 -> 4.147 | 40.2 -> 30.2 | 11.6 -> 8.8 |
| Video on all three | 12.442 -> 12.442 | 44.3 -> 33.3 | 12.6 -> 9.8 |

- **Bytes copied** depend only on the workload and carry over to real hardware for the same rectangles.
- **The times do not carry over.** Here the CPU also does the GPU's work. They show less work per
  frame, not what the laptop will save. Single runs varied by up to about 30%.
- The same benchmark on a Windows cloud machine with Microsoft's software rasteriser: frame time
  6.61 -> 5.37 ms (idle), 6.68 -> 5.53 (typing), 7.01 -> 5.60 (scrolling), 7.16 -> 5.91 (video on all
  three); CPU per frame 25.0 -> 19.5, 26.2 -> 19.8, 25.4 -> 19.8 and 26.2 -> 21.7 ms. Also a machine
  without a GPU, so also not a laptop figure.
- Our own drawing code takes about 0.01-0.03 ms per frame before and after (driver work excluded).
- **Memory on Windows:** private 76.6 -> 69.7 MB, working set 87.8 -> 77.4 MB. With a software
  rasteriser this includes what would be graphics memory; the depth buffer that is no longer allocated
  is 1920x1080x4 = 8.3 MB (calculated).

## Sharper text (optional, off)

Between two pixel positions a bilinear read averages neighbouring pixels, which softens small text. The
switch on the Comfort page uses a Catmull-Rom filter instead (five reads per pixel instead of one). In
`gpu_selftest` the mean contrast of one-pixel lines rises from 56.0 to 66.3; flat areas keep their colour and
off is the same shader as before. The cursor is not sharpened.

## Is the picture the same?

`gpu_selftest` runs the frozen original code (`src/tools/legacy`) next to the new code.

- Capture: 2500 random polls with moves, access loss and failures. Every texture equals the desktop
  and the original's texture byte for byte.
- Drawing: 8 layouts and 250 random updates. Compared with the original minus its vertex colour, and
  with a depth buffer bound in both, **0 pixels differ**, apart from the seam pixels below.
- Seam pixels: where two crossing screens are equally near, the original's choice was depth-buffer
  rounding. 26 such pixels over 30 frames of 1280x720 in the shipped layout. They are counted, not
  compared.
- Compared with the untouched original there are small differences: usually 1/255 (the vertex colour
  interpolates to 0.9999999 instead of 1), plus 61 larger ones in 30 frames of the shipped layout.
  On real Windows (Microsoft's rasteriser) it is 38 larger ones out of 27.6 million pixels, all on the
  seam where the two screens are equally near; everything else is within 1/255.
- Removing the seam test makes the suite fail.

## Left out

- **Holding a frame until the next poll.** Microsoft recommends it, but this app polls without
  waiting, and a slowly polled screen might then miss every other update. `capture_smoketest` compared
  both on real Windows and holding was not better, so it stays off (`set_hold_frames`).
- **Setting pipeline state only once.** All our per-frame code is about 0.01-0.03 ms, so there is
  almost nothing to gain, and a missed state would be a visible bug.
- **Comparing frames in the GDI fallback.** It needs another 8.3 MB per screen and the screen read
  still has to happen.
- **Label textures** stay: they are what is shown while a screen has no capture.

## Still to check

- Done on real Windows: the suites with the Microsoft compiler, and `capture_smoketest` on a real desktop
  (8 of 8 rounds of partial copies identical to a full copy, with 16.5% of the bytes).
- Done with the glasses ([laptop.md](laptop.md)): scrolling without stale patches, a portrait screen, GPU use.
- For a wearer: the seams while turning the head, the cursor crossing a seam, protected video.

## If a screen ever shows a stale patch

Set the environment variable `RAYNEO_FULL_CAPTURE_COPIES=1` before starting `RayNeo Spatial.exe`
(the engine inherits it). Every new desktop image is then copied whole, as before this change, and
`logs/engine.log` says so per screen. If the patch disappears, the display driver reported incomplete
changed areas; if it stays, the cause is elsewhere.
