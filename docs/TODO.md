# ZMOD Liberty to-do

Milliseconds are per frame on the Poco X6 Pro (Dimensity 8300 Ultra, Mali-G615),
from the run12 simpleperf profile (2026-11-27, before PGO), ±50%.

Two threads set the frame rate; the slower one decides:

- the game render thread, ~23 ms: half game code, ~11.5 ms our capture
  (`SubmitTitleCommand` / `ValidateAndCopyCommand`)
- the Vulkan recording thread (GtaRecorder), ~20 ms

Each rework step gets its own cvar and launcher switch so a bad step can be
turned off without a rebuild, and a Debug Log run before and after.

## Renderer rework: game render thread (do these first)

- [x] **1. Per-draw resource lookup cache: already in place** (checked
  2026-11-28). Buffers and textures both have a two-way per-handle cache
  (`BufferCaptureSlot`, `TextureCaptureSlot`), and buffers are validated once
  per frame. The `Clock` read in the texture path runs only with Debug Log
  timing on. What is left on a cache hit (~1.2 ms) is `weak_ptr::lock` and
  the per-frame shadow compare: the reference counting that hands each draw
  its resources, not the lookup. Removing it is the ownership rework (1b).
- [ ] **1b. Ownership without reference counting** (saves maybe ~1-1.5 ms
  across both threads, high effort, medium risk). Each draw copies
  `shared_ptr`s to its buffers and textures, and the recorder releases them
  on another core, so the counts bounce between cores. Frame-scoped
  generation handles with a fence-based release would remove it. It touches
  resource reclamation, so it is days of work.
- [ ] **2. Fewer locks per command** (saves ~1 ms of 1.5 ms, medium risk).
  `command_capture_mutex_` and `render_mutex_` are taken for every command
  (mutex lock/unlock 6.4%). Submission can come from more than one host
  thread, so batch the locking rather than removing it.
- [ ] **3. Shader-constant delta memory** (saves ~0.3 ms at most). Recycled
  commands already keep their buffers; the allocation that remains is
  because the renderer takes over the payload (`Apply(..., consume)`) to keep
  it as the next constant version. Avoiding it means copying instead, so
  there is little to win.
- [ ] **4. Cheaper dirty-state delta and fixed-function hash** (saves ~0.5 ms of
  0.9 ms, low risk). `BuildDirtyStateDeltaUnchecked` 2.3%,
  `HashFixedFunctionState` 1.6%. The hash half is in (2026-11-29):
  `gta4_native_fixed_state_memo` reuses the previous draw's hash when the
  decoded state is equal (launcher: Reuse pipeline state, off by default).

## Renderer rework: recording thread

- [ ] **5. Skip texture setup when textures match the previous draw** (saves
  ~1.5-2 ms of 3.6 ms, medium risk). `PrepareFrameTextures` is 18% of the
  thread, 8.7% of it its own loop.
- [ ] **6. Skip re-binding unchanged draw state** (saves ~1 ms of 2.4 ms, low
  risk). `BindCommonDrawState` 12% (5.7% self, plus hashing).
- [ ] **7. Fewer Mali driver calls** (saves ~0.5-1 ms of 3.6 ms). Mostly follows
  from 5 and 6.
- [ ] **8. Record the shadow pass on a second core** (moves ~5 ms off the
  recorder's 20 ms; large effort, ~2 weeks and 4-6 phone builds). Plan below.

### Step 8 plan: parallel shadow-pass recording

**When it pays off.** Only once the game render thread is faster than the
recorder. With shadows on, the game render thread (~25 ms of work) is the
limit, not the recorder (~20 ms), so this step shows in FPS only after the
game-render-thread steps (2, 4, 1b, rewrites) bring it under ~20 ms. With
shadows off it does nothing. Do it after those.

**Today.** `RecordNativeFrame` records the whole frame on one thread:
`PrepareFrameTextures` walks all commands first (texture uploads), then one
~5,500-line loop records every command into one primary command buffer with
dynamic rendering. The per-draw functions write recorder-owned state with no
locks: `native_draw_state_cache_`, `worker_constant_ring_`,
`frame_constant_arenas_`, the descriptor backend and pages, `upload_buffer_`,
the persistent buffer maps, `draw_pipeline_cache_`, `surface_images_by_handle_`,
and the diagnostic counters.

**0. Measure (1 build).** Log, per frame, the recorder's command ranges by
retail phase, to confirm the shadow pass (phase 21, ~9 lists, ~1,100 draws)
is one contiguous range or a few. List what its draws read besides their own
buffers and constants (alpha-tested textures), and what state it leaves
behind for the commands after it. Also time the recorder's shadow range
directly, so the gain is measured rather than estimated.

**1. Recording context (no behaviour change, 1 build).** Move the per-draw
mutable state into a `RecordContext`: command buffer, constant ring and arena
slice, descriptor pages, draw-state cache, upload slice, diagnostic counters.
The main thread uses context 0. Check on the phone that FPS and images are
unchanged.

**2. Shared caches made safe.** The pipeline cache gets a shared lock (lookups
are reads; creation is rare after warm-up). The shadow map's surface image and
the textures the shadow draws sample are resolved on the main thread before
the worker starts. The worker never touches the surface maps.

**3. The worker.** At frame start, find the shadow range. Snapshot the
recorder state at its start (`pipeline_state_` and the bound-state trackers).
A worker thread on another big core records the range into its own command
buffer, either a secondary buffer executed in place (`vkCmdExecuteCommands`
inside the shadow pass's rendering) or a separate primary buffer submitted
first if the pass is self-contained. Meanwhile the main thread fast-forwards
through the range, applying state only (no draws), and records the rest. Join
before submit.

**4. Check modes.** `gta4_native_parallel_shadow = off | inline | thread`:
`inline` runs the worker code on the main thread, to separate refactor bugs
from threading bugs. The Vulkan validation layer runs on a debug build if the
phone allows it.

**Risks.** State leaking out of the pass (D3D state persists; the main
thread's fast-forward must apply every state change). Resolve and clear
ordering around the shadow map. Constant-ring and descriptor-pool sizing per
context. CPU heat from a fourth busy core.

Expected total: game render thread ~23 → ~17 ms, recorder ~20 → ~14 ms
(including shadows every 2nd frame). Then:

- [ ] **40 FPS frame cap option.** 40 divides 120 Hz evenly; try it once 1-6 land.
  Needs the above-30 FPS gameplay fixes first (below).

## Stutter and scheduling (run15, 2026-11-28)

run15 (`profiling/2026-11-28-mali-g615/run15-baseline-720p`, 1280x575, FXAA,
ped density 30%, draw distance 60%): average 30 FPS but 1% low 13-15 FPS,
from ~15-20 frames of 50-90 ms per 1024. In those frames the recorder's
`record` is 38-89 ms and the title thread is slow too, with no new pipelines,
textures or disk reads: the cores were slow, not the work bigger. 4 of 21 long
frames sampled the recorder on a little core (0-2), and core 7 often read
400-1300 MHz. The CPU caps fell from 2.2/2.7 GHz (little/big) to 1.3/2.3 GHz
within 2 minutes; the prime core never got above 2.7 GHz (rated 3.35).

- [ ] **Thread pinning rework** (from the Dark Souls II recomp's
  `ds2_affinity.cpp`). Today `gta4_thread_pinning` is off by default, and when
  on it gives each of the busiest threads one core of its own, fastest first:
  the busiest thread alone on core 7. DS2 measured that layout as the worst
  (Android parks a lone prime core; a thread allowed only there waits for it,
  50-65 ms stalls). Instead: the frame threads (game render thread, recorder,
  render worker, game main thread) on cores 4-7 as a group, never one core
  alone; everything else, audio included, unchanged. Re-check once a second
  and re-pin threads whose mask Android reset (moving the app between cpusets
  resets every thread to all cores; log when it happens). New cvar mode so
  off / old / group can be compared. Check: 1% low against run15's 13-15 FPS.
  In (2026-11-29): `gta4_frame_thread_group` (launcher: Frame threads on big
  cores, 4 or 5 threads), logged as `thread-pinning: group of ...` with the
  thread names and a `resets=` count of masks Android put back. Note the PGO +
  A715 build alone lifted the 1% lows to 16-19 FPS (runs 18-20), so compare
  against those runs, not run15.
- [ ] **uclamp.min experiment** (DS2's `ds2_sched_hints.cpp`, also only an
  experiment there): `sched_setattr` uclamp.min on the same frame threads, so
  the scheduler keeps them on fast cores at a minimum clock between bursts.
  First check that Android lets an app raise it for its own threads.
- [ ] **Game Turbo test** (no code). Xiaomi's thermal daemon picks limits per
  app; run15 had the prime core capped at 2.7 GHz from the start. Same route
  with Game Turbo set to Performance, fresh and after 15 minutes.
- [x] **Phase 26 is the present, a wait** (run 23, 2026-11-29). Its time is
  one generic callback, 0x821B3990 (~14 ms a frame in that window), which
  calls `rage::grcSetup` vf 5 (0x828C5BA0, the present: frame pacing and the
  frame limit; the end fence itself is 0.1 ms/s). So the game render
  thread's real work is the census total minus phase 26, ~24 ms, and the
  rest is waiting for the 30 FPS cadence.

## Loading

- [ ] **Streaming reads: wait instead of poll + sleep** (FusionFix
  `memory.ixx`, `StreamingReadWait`: "shorter hitches when the game has to
  load the area at once", much faster loading screens). The Xbox code has the
  same loop: `sub_826799E0` walks a ring of 8 reads, polls each read's
  semaphore with `sub_82849790` (`sub_82A13040(handle, 0)`, a zero timeout),
  and calls `Sleep(10)` (`sub_82849918`) when it is not done, so a finished
  read can wait up to 10 ms to be noticed. Replace it natively
  (`REX_HOOK_RAW`): wait on the semaphore with a 10 ms timeout, no sleep.
  Behind a cvar. Check: loading screen time and the hitch after a teleport or
  mission start. Probably not the in-game long frames (no reads in them).
- [ ] **Loading screen flushes** (FusionFix `loadingdelays.ixx`): the PC game
  sets the loading render function every frame while faded out, and each call
  waits for four render-thread frames, twice. Find the Xbox equivalent and
  skip the call when nothing changes.

## Above 30 FPS (before any cap above 30)

- [ ] **Port the high frame rate gameplay fixes.** The old desktop app has 11
  in `LibertyRecomp/patches/gta4_fps_*` (camera shake, drunk steering,
  helicopter, ladder, loading UI, pathfinding, physics, police blip, vehicle
  camera, water force, water particles); the Android app (`gta4-recomp`) has
  none. Also FusionFix's `frameratevigilante.ixx`: the game's millisecond
  timers drop the fraction of each frame's step (an endless loading screen
  around some cutscenes above 30 FPS), peds shot at stay in cover for good
  above 30 FPS, camera springs. Check each against the Xbox code.

## GPU on Mali (later: not the limit at 30 FPS, but heat and 40/60 FPS)

- [ ] **Fixed-rate compression of render targets** (Arm AFRC, via
  `VK_EXT_image_compression_control`, which the G615 driver offers). Tried as
  an option by the DS2 recomp (v0.5.9); watch for colour banding.
- [ ] **MSAA resolves inside the render pass** (`resolveImageView` on the
  rendering attachment) instead of separate resolves: resolves are 5.3 of
  15.3 ms GPU per frame (run6b). Also an option in DS2 0.5.9 ("fewer render
  target copies").
- [ ] **Store op DONT_CARE** for attachments not read again in the frame;
  every pass stores colour, depth and stencil today.

## Performance options

- [ ] **Tree / tree shadow toggle.** Drop draws using the tree shaders at
  capture. Decide from the draw-list census (tree-imposters phase) and a park
  versus downtown run.
- [ ] **Night light cap.** Only if the census shows light volumes are large.

## Shadows

- [x] **Shadows every 2nd frame: dropped** (tested 2026-11-28). The skip works
  (~790 commands/frame left out, shadow phase 6.95 -> 4.73 ms/frame), but the
  shadows jump: the map follows the camera, and on a skipped frame the old map
  is projected with this frame's shadow matrix. The launcher is back to on/off;
  Off now leaves the map's draws out at capture too.
- Census (Debug Log, 2026-11-28, ms per frame on the game render thread):
  shadow (21) 6.95 for ~1100 draws, scene-to-gbuffer (31) 5.1, draw-scene (15)
  2.9, water reflection (17) 1.2, environment reflection (19) 1.0, and phase 26
  7.8 ms with no draws (probably the frame-limit or present wait; check).
- FusionFix's "improved cascaded shadows performance" (`shadows.ixx`, checked
  2026-11-29) is GPU work on the PC renderer: its cascades were drawn at twice
  the tile size and copied down into the atlas, and FusionFix draws them
  straight into the atlas tiles, depth only. Nothing for the CPU here: our
  shadow cost is the capture of ~800 draws (the native draw path's shadow
  slice), and our shadow pass is already depth only. It also sets the cascade
  split distances to 10 / 30 / 85 / 256 m for quality, not speed.
- [ ] **Far cascade draw count** (idea from the above). Count the shadow
  pass's draws per cascade (~9 shadow lists a frame). If the farthest cascade
  holds most of them, a shorter far split is a CPU option to test. Not the
  shadow range cvar: below 1.0 it shrinks the shadow volume and shadows sink.
- [ ] **Game-side shadow DC filtering** (~2.5 ms of game code per frame for
  shadows, measured; only useful with shadows Off or if a stale-matrix fix is
  found). Needs the `gta4-dl-census:` lines from a Debug Log run with
  shadows on Every frame. Classify phase-21 DC classes by their Execute
  address, then skip only the draw DCs on skipped frames.

## Testing

- [ ] PGO `use` build with both recordings; compare 1% lows with the normal build
  on the same route.
- [ ] CPU boost = Maximum on the same route: are the long recorder frames rarer?

## Audio thread (checked 2026-11-28; not a bottleneck)

The game thread that spends ~40% in three functions is the audio engine
(XMA decoding and mixing), busy ~48% of one core. `sub_829321A0` is per-voice
float DSP, `sub_82199BC8` vector mixing (already SIMD through simde/NEON),
`sub_82935BD0` integer buffer work. XMA hardware register emulation
(`MMIOHandler::CheckStore`, `XmaDecoder::WriteRegister`) is ~7.5% of it. It
does not limit the frame rate; leave it unless density raises it near 100%.

## Checked, not worth doing

- **Free uploaded buffers from a list** (a reGRANDIV-v2 web-port change).
  `ReleaseUnusedBufferResources` walks every cached buffer, but only every 120
  frames (`kNativeBufferCachePollFrames`), and all reclamation together is
  under 0.1% of the recorder in the run12 profile.
