# ZMOD Liberty to-do

Milliseconds are per frame on the Redmi K70E (Dimensity 8300, Mali-G615),
from the run12 simpleperf profile (2026-11-27, before PGO), ±50%.

Two threads set the frame rate; the slower one decides:

- the game render thread, ~23 ms: half game code, ~11.5 ms our capture
  (`SubmitTitleCommand` / `ValidateAndCopyCommand`)
- the Vulkan recording thread (GtaRecorder), ~20 ms

Each rework step gets its own cvar and launcher switch so a bad step can be
turned off without a rebuild, and a Debug Log run before and after.

## Renderer rework: game render thread (do these first)

- [ ] **1. Per-draw resource lookup cache** (saves ~2 ms of 3.1 ms, low risk).
  `CaptureBufferResource` (8.6% of the thread: map lookup, `weak_ptr::lock`,
  `memcmp`) and `CaptureTextureResource` (4.8%) run for every draw. Cache the
  last resource per stream and texture slot by handle and generation. Drop the
  `Clock::host_tick_count` read in the texture path (0.8%).
- [ ] **2. Fewer locks per command** (saves ~1 ms of 1.5 ms, medium risk).
  `command_capture_mutex_` and `render_mutex_` are taken for every command
  (mutex lock/unlock 6.4%). Submission can come from more than one host
  thread, so batch the locking rather than removing it.
- [ ] **3. Reuse shader-constant delta memory** (saves ~0.8 ms of 1.2 ms, low
  risk). `CaptureConstantPayloadDelta` allocates and frees per draw
  (`operator new`/`free`/`memmove` 3.4%).
- [ ] **4. Cheaper dirty-state delta and fixed-function hash** (saves ~0.5 ms of
  0.9 ms, low risk). `BuildDirtyStateDeltaUnchecked` 2.3%,
  `HashFixedFunctionState` 1.6%.

## Renderer rework: recording thread

- [ ] **5. Skip texture setup when textures match the previous draw** (saves
  ~1.5-2 ms of 3.6 ms, medium risk). `PrepareFrameTextures` is 18% of the
  thread, 8.7% of it its own loop.
- [ ] **6. Skip re-binding unchanged draw state** (saves ~1 ms of 2.4 ms, low
  risk). `BindCommonDrawState` 12% (5.7% self, plus hashing).
- [ ] **7. Fewer Mali driver calls** (saves ~0.5-1 ms of 3.6 ms). Mostly follows
  from 5 and 6.

Expected total: game render thread ~23 → ~17 ms, recorder ~20 → ~14 ms
(including shadows every 2nd frame). Then:

- [ ] **40 FPS frame cap option.** 40 divides 120 Hz evenly; try it once 1-6 land.

## Performance options

- [ ] **Traffic and pedestrian density slider** (100/75/50%). The car and ped
  density multiplier natives, called every frame (the way health regen calls
  natives). Cuts draws and the game's own AI, physics and animation time,
  which nothing else reduces.
- [ ] **Tree / tree shadow toggle.** Drop draws using the tree shaders at
  capture. Decide from the draw-list census (tree-imposters phase) and a park
  versus downtown run.
- [ ] **Night light cap.** Only if the census shows light volumes are large.

## Shadows

- [ ] **Verify shadows every 2nd frame** (build 3b99841): `shadow-skipped=`
  ~800 per frame in a Debug Log, no flicker.
- [ ] **Game-side shadow DC filtering** (saves up to ~3 ms of game code on
  skipped frames). Needs the `gta4-dl-census:` lines from a Debug Log run with
  shadows on Every frame. Classify phase-21 DC classes by their Execute
  address, then skip only the draw DCs on skipped frames.

## Testing

- [ ] PGO `use` build with both recordings; compare 1% lows with the normal build
  on the same route.
- [ ] CPU boost = Maximum on the same route: are the long recorder frames rarer?
