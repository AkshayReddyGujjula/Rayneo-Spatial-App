# Sharing the graphics chip

## The session that started this

2026-12-23, worn, installed version 1.1.0. From second 78 to 255 the picture froze about four times a second,
mostly for 50 ms (six refreshes at 120 Hz). While the head turned, that was one freeze every 12 degrees. Before
and after it ran at 119 frames per second. The recording shows:

- The freezes began within 0.1 s of a dictation program (Murmur) having loaded its speech model, and came once
  per decode: 514 groups of freezes for 501 decodes. 97% of the groups start with a gap of 5 to 7 refreshes.
- They do not depend on head speed, on where the wearer looked, or on whether the program was typing. Turning
  the head only makes them visible.
- The sensor thread was never late (5 ms at most), so the processor was not the bottleneck. The desktop copies
  took 0.2 ms. The render loop was therefore waiting for the graphics chip or the display.

## Not reproduced

The glasses lay on a table, every frame was drawn, and the longest gap was 35 ms in all of these:

| Load beside the engine | Longest gap |
|---|---:|
| `gpu_load`: compute and 3D jobs of 50 to 90 ms | 10-28 ms |
| Matrix products with the same GPU library (ggml, Vulkan) | 10-28 ms |
| The same speech model, 2.5 and 4.5 s of speech every 360 ms, and without a pause | 22-32 ms |
| Murmur's own worker transcribing a file (it uses its smaller model for files), also with 91% of memory in use | 26-35 ms |
| Moving caption window, simulated typing, scrolling, video | 28 ms |

So the speech model alone is not the whole explanation. What was not tested is a live dictation while the
glasses are worn. The engine log now names the step that was held up (waiting for the display, copying,
drawing, handing over the picture, other work), so the next real session answers it.

## Priority on the graphics chip

`IDXGIDevice::SetGPUThreadPriority(7)`, set once when the renderer starts; it needs no administrator. One run
with the speech model working every 360 ms, ten seconds each, in this order:

| Priority | Late frames | Longest gap |
|---|---:|---:|
| 0 | 8 | 23 ms |
| 7 | 0 | 10 ms |
| 7, and the process in the "high" class | 0 | 10 ms |
| 0 | 1 | 20 ms |
| 7 | 0 | 10 ms |
| 7, and "high" | 0 | 10 ms |

Three earlier runs point the same way (8 to 0, 5 to 0, 48 in 19 s to 13 in 15 s). The engine needs the chip for
well under a millisecond per frame, so others lose next to nothing. The process class added nothing and is not used.
**This is not shown to cure the freezes of that session**, because they could not be reproduced.

`gpu_load` (never shipped) keeps the chip busy on purpose: `gpu_load --queue compute|3d --ms 50 --period 135`.
