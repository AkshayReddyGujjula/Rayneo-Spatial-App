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

The strength slider (`render/sharpness.h`) moves along the line from the bilinear picture (0 %) to this filter
(50 %, the default, the same shader as before) and as far again beyond it (100 %). Softer costs one more texture
read. Sharper costs three gathers, which also give the limits that keep it calm: each colour channel stays between
the four texels around the point, or the 50 % picture where that already lies outside them. Printed by
`gpu_selftest` for small ClearType text (contrast and colour out of 255; "uneven" is how much the weight of single
words varies):

| Strength | Edge contrast | Colour | Ringing on grey text | Uneven |
|---|---:|---:|---:|---:|
| off, 0 | 29.33 | 19.37 | 0 | 0.000 |
| 25 | 31.85 | 20.91 | 12 | 0.010 |
| 50 (default) | 34.38 | 22.45 | 25 | 0.019 |
| 75 | 36.28 | 23.62 | 25 | 0.033 |
| 100 | 37.74 | 24.51 | 25 | 0.050 |

Pushing half as far again (strength 3 instead of 2) was tried and dropped: single words turned bold and purple.
GPU time per frame at 1920x1080 on an Intel Arc 140V, `perf_bench --sharp N`, idle scene, median of three noisy
runs: off 0.27 ms, 50 0.34, 25 0.35, 100 0.42. A 120 Hz frame has 8.3 ms. Later 3 to 11% less, see
[second-round.md](second-round.md).

## Zoom shortcut

`Renderer::set_zoom` replaces one screen's quad by a nearer one (`render/screen_zoom.h`) and draws it last,
without a depth or seam test, then its own pointer. The camera never leaves the origin, so nearer means bigger
around the screen's own centre: it always covers the part its neighbours leave out at a seam. With no zoom the
draw calls are the same as before. Each step of the 200 ms movement marks the picture as changed; a zoomed screen
that has arrived does not, so unchanged frames are skipped as usual. The capture rate follows the enlarged quad.
A layout reload ends the zoom before anything else happens.

## Shortcuts panel

`Ctrl+Shift+Z` held: `app/shortcut_overlay.*` shows a picture (`render/overlay_panel.*`) in the middle of the
display, drawn last, one texel per pixel, 90% opaque. It is drawn by the renderer because a window on top would take
the glasses off the fast display path. The picture, its texture and its two small shaders are made on the
housekeeping thread at the first use (24 to 46 ms, longer on a busy PC, too long for the render thread) and kept: about 2.7 MB
at 1920x1080. GDI+ is loaded only then. While hidden it costs one check per loop turn and one per drawn frame. The
fade (0.1 s) marks each step as a change; a steady panel does not, so unchanged frames are skipped as usual.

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
