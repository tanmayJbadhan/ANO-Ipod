# White Heron+ speed work (night of 2026-11-28/29)

Goal: about 15 fps or more at full resolution (456 x 280), picture not visibly worse.
Start: 7.5-9.4 fps. Now: **16.5 fps in River Citadel, 13.8-14.3 fps in the other three
worlds** on the repeatable bench (numbers below). Full resolution throughout.

## How it was measured

USB serial, `9` (open White Heron+), then `Z`. The bench key now remakes the world on
show from a **fixed seed**, fixes the pilot's random seed and runs a **fixed 1/30 s time
step**, so every build draws exactly the same frames. It prints
`Crane+ bench frames a-b: X ms/frame` every 60 frames. Each further `Z` makes the next
world, also with a fixed seed. Runs repeat to within about 1%.

The first steps below were measured before the bench existed, with the old autopilot
(random world, so the numbers are noisier). Pictures were checked in the PC sim at six
fixed camera poses after every step: pixel diff, diff maps and zoomed crops. One
`-fsanitize=undefined` run was clean.

## Steps (commit: what, measured)

| # | Change | Result |
|---|--------|--------|
| 0 | baseline `79ceb0a` | 8.0-9.4 fps autopilot (frame ~120 ms: march 36, bands 75) |
| 1 | `0447e4c` Bands are 24 whole screen columns, composed straight into the DMA buffers in the panel's portrait order (no rotate, no landscape band buffers). Columns merge their rays' knots on the fly in fast RAM (the 600 KB PSRAM column table and buildCols are gone). Things in the air are depth-tested against the ray knots (no PSRAM depth buffer). One DMA transfer per band. | 9.7-11.6 fps |
| 2 | `51a65ec` Sky, land and water runs as small separate functions (the big inlined loop was spilling ~16 values per pixel); colour lerp in the spread form; uv packed in one word. | 9.8-12.1 |
| 3 | `c2aa0ac` Local panel-space filler for lines, ellipses and polygons (precomputed slopes, pixel-identical); the sending core starts the next band between columns whenever the bus is idle (send 8.5 -> 2 ms). | 12.4-13.8 |
| 4 | `976e90e` Repeatable bench; edge pixels use the pixel above plus the new knot's colour; one division per span; march rays split even/odd between cores. | bench (River Citadel) 96.2 -> 85.3 ms |
| 5 | `f5e0529` March step constants (powf/expf) made once per world; rays above the horizon stop past the highest ground. | 84.2 |
| 6 | `4b7ad98` March step as a small function per map level; knot shading separate. | 83.6 |
| 7 | `33cb774` **Hot loops in IRAM.** The S3's 16 KB instruction cache is shared by both cores, and two cores running march/compose/replay code kept missing it. | **72.5** |
| 8 | `0ec5587` Aligned 16-byte column knots, one-pass merge, rectangles filled locally, 5 send slots (6 gave nothing). | 70.1 |
| 9 | `1798f06` The second core starts composing bands' land while the main core records the overlays (it gained nothing before step 7). | 66.9 |
| 10 | `74272fb` Water reflects the column's own already-drawn pixels instead of re-evaluating the equation (with the full sky sum) per water pixel. First 4-world bench: River Citadel 66, Snow Lake ~82, White Cliffs ~84, Maple Hollow ~78 ms. | lake worlds -5..15% |
| 11 | `54aacfc` Water loop in the spread form with no calls inside (on the Xtensa windowed ABI a call in a loop leaves it 6 registers); replayBand had been inlined into a flash function, now really in IRAM. | lake worlds -2..4% |
| 12 | `616b3e8` 8-byte ray knots in PSRAM (u, v keep their low 8 bits, all the relief reads; step is a byte; water is the depth byte's low bit). The knot stores were costing PSRAM line fills. | RC 63.7, SL ~76, WC ~78, MH ~74 |
| 13 | `b6cae06` Water edges without a division; two-multiply overlay blend (alpha in 1/64); glyphs outside a band skipped. | RC 61.9, SL 74, WC 73, MH 72 |
| 14 | `1d117d4` One- and two-row spans evaluated in place (dense ground). | RC 61.0 |
| 15 | `2399daf` Sky column angles made once. | see final |

**Final bench (ms/frame, blocks containing a world build left out):** River Citadel 60.6
(16.5 fps), Snow Lake 72.7 (13.8), White Cliffs 71.9 (13.9), Maple Hollow 69.9 (14.3).
The first block after each world build (the low take-off) is the heaviest: 76-79 ms.

## Picture changes (all checked in the sim, none visible at the test poses)

- Odd-step rounding: colour weights in 1/32 steps, overlay alpha in 1/64 steps, depth
  byte 7 bits. Each is at most 1-2 levels of 565.
- Edge (anti-aliased) pixels blend the pixel above with the new knot's own colour.
  Silhouettes look the same zoomed 5x.
- Reflections are the drawn pixels mirrored, so they now include the fine relief. A
  mirror row above the screen reads the top row.
- The march computes each ray's position exactly. The old step-major code had a
  truncation error that grew across the screen, up to ~0.5 texel on the right.
- Overlay edges can differ by a pixel (rounding in the turned axes).

## Memory

Internal RAM while the game runs, with audio on: ~15-18 KB free (largest block 7.7 KB).
The log prints it at entry (`Crane+: audio on; internal free ...`). IRAM code is about
22 KB. More IRAM is possible but tight.

## Tried and dropped

- Ray-by-ray march (each ray walks all its depths): fewer instructions, but it loses the
  map cache reuse of neighbouring rays, so no faster.
- Per-ray staging lines in fast RAM for the march's knot stores: no change.
- Land knot shading as 565 blends: no change, so it was reverted to keep exact colours.
- Waiting for the bus only at band boundaries: it starved the second core of slots, so it
  was slower.

## What's left / ideas

- In dense scenes (cliffs, lakes) everything costs per knot: ~450 cycles in the march,
  ~100 in the merge, ~250 in compose. Columns there carry ~60-66 knots. A distance-based
  knot LOD (drop knots that rise less than a full-res row far away) would cut that most,
  but it changes far detail, so it needs careful A/B in the sim.
- Sky every 4th row with interpolation (~1.5 ms per core); folding the byte swap into
  the writes (~1 ms); things recording on the main core overlaps compose already.
- Flipped screen: checked in the sim (identical apart from 1-pixel overlay edges), not
  on the console.
- Bench key change: `Z` in White Heron+ now remakes the world from a fixed seed and uses
  a fixed time step (bench only). The original White Heron (Crane.cpp) is untouched.
