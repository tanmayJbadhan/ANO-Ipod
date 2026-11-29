# Engine notes: a 3D game on the ESP32-S3 console

What we learned making White Heron (`Crane.cpp`) run at ~18-20 fps on a
456 x 280 AMOLED driven by an ESP32-S3 (2 cores at 240 MHz, ~300 KB of
internal RAM, 8 MB PSRAM, QSPI panel at 40 MHz). These are the rules for the
next game, with the numbers that taught them.

## 1. The frame pipeline that works

```
main core   : sky | land (shared) ......... | record picture | grade low | soft things | update
second core : strips of LAST frame | land (shared) | mirror water | grade top | (idle)
panel bus   : strips of last frame queued by DMA, one window per frame
```

- **Draw the world at half size (228 x 140), show it at full size.** A
  half-size heightmap ray-caster is what the chip can afford; the full-size
  screen is made from it. Users preferred the soft half-size land to a
  sharp full-size one (White Heron+ drew every pixel at full size and looked
  harsher, at 8-9 fps).
- **Enlarge linearly, not with an edge filter.** Bilinear 2x (each frame
  pixel kept, new pixels the average of two or four) has no stair-steps. An
  average of two RGB565 pixels is three operations:
  `(a & b) + (((a ^ b) & 0xF7DE) >> 1)`. A Scale2x-style edge filter cost
  ~70 cycles a pixel for little visible gain.
- **Draw what must be sharp at full size, over the enlarged land:** the
  hero, rings, lanterns, text. Record those draw calls into a display list
  (shadowing the rasteriser's functions, so drawing code is unchanged) and
  replay the list into each strip of the screen.
- **Never keep a full-size picture.** Make the screen in strips of a few
  panel rows in fast DMA memory. A full-size buffer in PSRAM cost ~43 ms
  just to write and read.
- **Strips follow the panel's own order.** The panel is portrait: each of
  its rows is a screen column. Strips of whole panel rows go out through
  ONE address window per frame; strips that cut across panel rows needed a
  window each (~0.6 ms of blocking commands per strip = 22 ms a frame).
  Enlarge straight into panel rows and replay the list turned a quarter
  round, and there is no rotate step at all.
- **Pipeline across frames.** The second core makes and sends frame N's
  strips while the main core draws frame N+1's land: keep a second
  half-size frame (PSRAM, stored column by column so the enlarging reads run
  straight on) and a second display list.
- **Share work with a counter, not by halves.** Both cores take groups of
  38 columns of the land (and strips) from an atomic counter. The second
  core joins whenever it is free. 12 columns was too fine for the cache,
  76 too coarse.
- **Soft things go into the half-size land.** Glows, smoke, shadows,
  reflections of the hero, rings on water, the HUD's translucent band: they
  are blurry anyway and cost a quarter of the pixels there. Only crisp
  shapes go in the full-size list.

## 2. The ray-caster

- **Skip what cannot show, exactly.** A 64 x 64 table of the highest ground
  in each 8 x 8 block (dilated by a block) lets a sample be skipped before
  the map is read; a column stops once its open rows are above where even
  the highest ground could appear. Samples fell from 38k to 10-18k a frame
  with a pixel-identical picture (check that in the simulator).
- **Make per-depth constants once per world**, not per step: the step
  table (fog, mist, map level, row scale) lets the land be cut into column
  groups cheaply.
- **Scale down only where it is invisible.** Beyond 80 units pairs of
  columns share one sample, each finding its own row (from 60 it was visibly
  blocky). Steps start at 0.5 units and grow 2% near, 3% far (0.42 / 1.8%
  before: 9% more steps for no visible difference; 0.55 / 2.2% began to band
  the near forest). Taking the nearest texel's colour far off brought back
  vertical streaks. Together these gave ~2 ms a frame: with both cores
  contending, fewer samples pay back less than you'd expect.
- **Sharper middle, softer edges.** In the outer quarter of the screen on
  each side only every other column is marched; the others are the average
  of their neighbours. The eye is on the hero and the way ahead; the edges
  are side vision, and moving. Invisible at full size, slightly smoother
  sideways zoomed in - and it removes whole columns (the march cost is per
  column-step, so this pays where sharing samples did not): +1.2-1.5 fps.
- **Result** (fixed bench, frames 30-330): Maple Hollow 19.5 fps, River
  Citadel 21.8, Snow Lake 20.3, White Cliffs 20.3 - from 7.5 for the first
  full-size version and ~13 for the first strip renderer.
- **Smooth the generator, not the renderer.** A talus pass (no slope steeper
  than 3 units a texel) removed the comb of vertical stripes on cliffs; a
  rock-wall shading attempt made it worse.

## 3. ESP32-S3 performance traps (each one cost real time to find)

| Trap | Symptom | Fix |
|---|---|---|
| A FreeRTOS task created after big internal allocations | its core ran the same code 1.7x slower (stack landed somewhere slow) | create helper tasks first in `enter()` |
| DMA buffers that don't fit | silent fallback to PSRAM + blocking draw calls (~22 ms) | log the send path at start-up; size buffers to what fits; accept 3-4 slots |
| Polling SPI transfers | `spi_device_polling_*` blocks the CPU for the whole transfer | interrupt queue (`pixelsQueueAsync`/`pixelsCollect`, queue_size 4) |
| Reusing a transfer record still in flight | heap corruption crash | one `spi_transaction_ext_t` per transfer in flight |
| A shared driver forgetting the bus | one failed allocation in `HalfRes` cleared the fast bus for every later game | never clear shared state on a transient failure |
| Each extra game copy | its static arrays live in internal RAM, shrinking everyone's DMA room | keep big tables on the heap (PSRAM) and allocate on entry |
| Seesaw buttons read one by one | `input.poll()` 4.1 ms a frame in every game | `digitalReadBulk` (1.6 ms) |
| Audio synth running at zero volume | 3.7 ms of the second core a frame | write zeros when nothing sounds (0.6 ms) |
| Hot loops in flash | instruction-cache misses, both cores share 16 KB | `IRAM_ATTR` on the hottest loop (land: 43 -> 33 ms); not everything - IRAM is internal RAM |
| `floorf`/`ceilf`, float divisions, per-call `cosf`/`tanf` in hot paths | hidden library calls | inline integer floor/ceil; cache camera trig per frame |
| Per-pixel `blend()` calls | sky glow and clouds ~7 ms | inline blend on a "spread" word (RGB565 fields spaced apart: `(c | c << 16) & 0x07E0F81F`, weights in 1/32 to avoid overflow) |
| Both cores busy at once | the land's bare loop: 54 cycles a step alone, ~140 while the other core makes strips | it's contention for internal memory; overlap still helps, but don't expect 2x |

Ideas checked after reaching ~18-20 fps (none kept):
- Column pairs from 65 units instead of 80: ~0.1 fps. From 50: visibly blocky.
- Each ray stopping once nothing on its own path could show (per-ray
  maximum from the block table): exact, but only 3-15% fewer steps - rays
  near the horizon must go all the way out anyway.
- A cached far-land layer refreshed every few frames: beyond 150 units are
  only 31% of the steps (~3-4 ms a frame), while a climb moves the far land
  5-10 screen pixels between refreshes - a visible crack where near meets far.
- What is left is the cost of stepping each column's ray at all, so the
  gain had to come from fewer columns where they show least (the edges,
  above).

What did **not** help (measured): a more compact map layout (the march is
not cache-miss bound: forcing the 64 KB mip was only 10-15% faster), integer
versions of the skip tests, moving the soft pass to the second core, making
strips after the mirroring with both cores helping, `-O2` for a whole file.

## 4. How to measure (or you will fool yourself)

- **A repeatable bench**: the `Z` key rebuilds the land from a fixed seed,
  resets the random generator and the clock, runs a fixed 1/30 s step, and
  times frames 30-330, printing the hero's final position. Three runs agree
  to 0.2%. Before this, every run flew over freshly generated land and
  differences of ±5 ms were noise.
- **Log the breakdown, per core**: land parts, recording, waits, strips
  (enlarge / replay / swap), audio, the second core's busy time, the game
  update vs render. The critical path is often not where the biggest number
  is (saving 6 ms of sky changed nothing: the main core then waited longer).
- **A PC simulator** (`python -m ziglang c++ -DPC_SIM` with stub headers)
  renders frames to PPM: check every change is pixel-identical (or look at
  the diff) before flashing, and run UBSan.
- **Experiments that remove work** (no strips, no map reads, smallest mip)
  tell you what a cost really is before you build an optimisation for it.

## 5. Design lessons

- The hero sells the game: a heron redrawn from real photographs (glide
  pose, bowed wings, ragged trailing edge, fingered primaries), smooth-edged
  at full size, did more than any amount of terrain detail.
- Interaction with the world (reflection, wake, spray, take-off from water,
  landing when out of wind) makes the world feel solid at no rendering cost.
- Per-hour colour grading and distance haze leaning toward the sun's colour
  give depth cheaply (one pass over the half-size frame, tables per world).
