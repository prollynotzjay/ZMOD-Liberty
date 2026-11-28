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
  `HashFixedFunctionState` 1.6%.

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
