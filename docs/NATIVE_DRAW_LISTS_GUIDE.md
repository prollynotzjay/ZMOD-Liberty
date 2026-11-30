# Native draw lists: research and implementation guide

Option 2 from 2026-11-30: run the game's heavy draw commands natively and send
compact, self-contained draws to the recorder, then spread the work over cores.
Everything below was re-checked from the logs, the generated code, the Rust
rewrite (portable: the project owner contributes to it) and upstream (OZORDI/LibertyRecomp, `c44f296857`).
Nothing is carried over from earlier notes without a source.

## 1. Measured facts

### 1.1 Two runs used

| | Run 33 (`debug-20261130-104050`) | Run 34 (`debug-20261130-105045`) |
|---|---|---|
| Settings | frame limit 30, CPU boost Steady | frame limit 40, CPU boost Steady |
| Phone | cool (headroom ~0.99) | hot (headroom 1.15, big cores 1.6-1.8 GHz) |
| FPS / 1% low | 30 / 21.6 | 22-29 / 16.6-20 |
| Render thread CPU per frame | ~25 ms (`gta4-title-profile`) | 35-38 ms |

The "title" thread that the profiler sampled is the game's **render thread**:
it calls the frame wait (`sub_82A46D70`) and runs the draw-list loop
(`sub_821BB2D0`, lr `821BB394`). Upstream's research doc confirms the game's
structure: the update thread records draw commands (DCs) for frame N while
the render thread draws frame N-1 (`sub_821B5890` hands off, `sub_821B5B20`
is the render loop).

### 1.2 Where the render thread's time goes

**Our capture is more than half of it** (`gta4-native-capture-timing`):

| | Run 33 (cool) | Run 34 (hot) |
|---|---|---|
| Draws captured / s | 79,700 | 63,700-66,800 |
| Other commands / s | 248,500 | 223,300-225,900 |
| Capture ms/s (draws + others + lock wait) | 340 + 73 + 31 = 444 | 378 + 81 + 33 = 492 |
| Capture per frame | **14.8 of 25 ms (59%)** | **19.6 of 38 ms (52%)** |
| Per draw | 4.3 µs | 5.7-5.9 µs |

Per draw (run 34): validate 3.8 µs (constants 1.0, fixed state and targets
0.4, buffers 0.9, textures 0.8), texture protection 0.7, temporal 0.2,
publish 0.3.

**Per phase** (`gta4-dl-census`, run 34, ~25 FPS, ms per frame):

| Phase | ms/frame | DCs/frame | Draws/frame |
|---|---|---|---|
| 21 warp shadow (9 lists) | 13.0 | 805 | 217 (batches; 1,277 geometries) |
| 31 scene to G-buffer | 10.7 | 521 | 580 |
| 15 draw scene | 7.0 | 375 | 249 |
| 1 lights to screen | 3.7 | 41 | 179 |
| 19 environment reflection | 1.6 | 145 | 98 |
| radar, post viewport, others | ~1.5 | | |
| **Total** | **~37.5** | | |

**Material evaluations** (`sub_828C6620`, the per-geometry shader pass loop):
20,190/s, 304 ms/s = **12.1 ms/frame**, split per evaluation (run 34,
`material-eval split`):

| Kind, phase | µs/eval | of which our D3D draw capture | apply (states, binds, constants, textures) |
|---|---|---|---|
| rigid, G-buffer | 14.9 | 7.2 | 3.8 (textures 1.8) |
| rigid, scene | 17.1 | 8.0 | 4.6 |
| rigid, env reflection | 13.6 | 7.0 | 3.2 |
| rigid, shadow | 16.0 | 7.1 | 4.2 |
| posed (skinned), G-buffer | 25.4 | 10.0 | 8.7 |
| posed, scene | 33.2 | 11.5 | 13.3 |

**Shadow casters on the override path** (`gta4-native-draw-path`, mode 5):
32,000 geometries/s, 6.1 µs each, of which **6.0 µs is capture** (191 ms/s,
7.6 ms/frame). Our native loop and batching already skip the game's code
here; the remaining cost is almost all capture.

**Profiler call sites** (run 34 normal frames, ms/frame): `828BFCB8` 8.1 (the
D3D draw call inside `sub_828BFC00` → our capture), `828CC1C8` 6.2 (our mode 5
shadow loop and batch capture, which runs under that return address),
`828E00D8` 2.6 (texture set `sub_82A44B78`, our hook), `828BFE38` 2.0
(`sub_828BFDD8` → `82A3DF60`, the non-indexed draw), `828C2328` 1.5
(immediate-mode batch draw `sub_828BF270`), `828BFC94` / `828BFC74` /
`828BFC68` ~1 each (stream, indices and declaration sets, our hooks).
Together, **about 22 of 38 ms is our hooks**; the rest is the game's code
(draw-list walk, DC bodies, model loops, material evaluation, D3D state code).

### 1.3 The draw commands

The entity draw command, `CDrawEntityDC` (vtable `82001070`, vf1
`sub_821BB6D8`), is the main draw entry in every heavy phase: 13,100/s in
the shadow phase, and its model call (return address `821BB880`) is the
source of the normal model path in G-buffer (8,290/s), scene (2,350/s) and
environment reflection (980/s) (`gta4-dl-census: draw-path`). The scene phase
also draws models from `827E3B44` (1,170/s; not the entity command).

Its chain (generated code, upstream's `gta4_scene_models.inc`, Rust index):

```
sub_821BB6D8  CDrawEntityDC vf1                       Rust: noted (not ported); upstream: native rewrite
  model info = *(0x82B3A1A0 + u16(dc+48)*4); drawable = info+8 -> +180, else info+12 -> +0
  rotation dc+16 normalised in place; position dc+32
  sub_8235CA58  globalScalars.x = fade  (dc+50)        Rust: checked
  sub_8235CAC8  globalScalars.z = ambient (dc+51)      Rust: checked (timecycmod)
  sub_8235CF60  lamp state = dc+52                     Rust: checked
  sub_82860058  quaternion + position -> matrix        Rust: checked
  sub_828C4078  forced shader?                         Rust: checked (forcedshader.rs)
  drawable vf8 (rigid, -> sub_828D41A8) or vf11 (override, sub_828CC1A0)
  sub_8235CF60(0)
sub_828D41A8  rigid drawable                           Rust: checked; upstream: native rewrite
  sub_828BD250 world matrix (copy, then sub_828BD1D8 viewport matrices)
  per model (visibility mask): sub_828C4338
sub_828C4338  rigid model                              Rust: noted; upstream: native rewrite
  bounds tests sub_828BD478 (model box, then per geometry); custom collector 0x831C2F0C -> sub_828E12D0
  material override 0x831C2F54; bucket filter; keep-state when the next geometry shares material +14
  sub_828C6620(material, model, geometry, lod, cleanup)
sub_828C6620  material evaluation                      Rust: checked (grmshader.rs)
  sub_828C6568 begin technique -> pass count            Rust: checked (grceffecttech.rs)
  per pass: sub_828C8F38 apply                          Rust: checked (grcprograms.rs apply_pass)
    sub_828E02E8 render states                          Rust: checked
    sub_828C8DB0 vertex program + variables             Rust: checked (bind_with_variables)
    sub_828C8E80 pixel program + variables              Rust: checked
      constants sub_828DFF50 / sub_828E01E0, textures sub_828E0048 -> sub_82A44B78
    sub_828C42F0 geometry draw -> sub_828E7000 (grmGeometryQB vf2) -> sub_828BFC00
      -> D3D: declaration 82A42930, indices 82A3B7B0, stream 82A3B690, draw 82A3E348 (our capture)
  sub_827BAEE0 end pass (when cleanup)
```

Posed (skinned) models go through `sub_828CC298` (rmcDrawable vf12, Rust
checked), `sub_828C4578` and `sub_828C66E8` (technique 1), with the bone
palette set by `sub_828CAF58` (Rust checked).

`apply_pass` (Rust `grcprograms.rs`, checked against the game) is fully
data-driven: a pass's render-state pairs, then for each program the list of
the pass's variables, each either a texture (with sampler states) or `count`
constants copied from the variable's data pointer into the program
parameter's register. So **a pass compiles once into a fixed recipe**: the
fixed state, the program pair, and a list of (stage, register, count, data
pointer) and (sampler, texture pointer) entries. Per draw only the data
behind those pointers is read. Level B's material cache (run 31) failed
because it replayed recorded *values* (c64-c72 change per object); a recipe
of *pointers* doesn't have that problem.

### 1.4 What upstream did

Upstream rewrote `CDrawEntityDC` vf1, `sub_828D41A8`, `sub_828C4338` and the
posed loops natively (`gta4_scene_models.inc`, keeping the guest stack frames
and return addresses), but **kept the game's material evaluation**
(`sub_828C6620`) and captures at the selected pass (`GeometryPassScope`,
`DrawCompiled`, `DrawMesh`) into scene packets. Only their Metal renderer
consumes those packets; on Vulkan everything still goes through the D3D
capture. Their research doc lists what must keep happening when guest draw
code is skipped: fence bookkeeping, texture-lock readbacks, resource
lifetimes, and the model references the draw queue holds (taken at DC build
time on the update thread, released later; unaffected if we don't touch the
DCs). Their code is our upstream, so it can be ported.

### 1.4b What the Rust code gives directly

The Rust rewrite can be ported too (translated to C++; its functions are
written over traits, so each port swaps the trait calls for guest memory
reads). Ports checked against the game that cover this path: `grcprograms.rs`
(`apply_pass`, `bind_with_variables`, parameter constants and textures),
`grmshader.rs` (`draw_geometry`, techniques 0 and 1), `grceffecttech.rs`
(begin technique), `grccore.rs` and `effect.rs` (program binds, render
states, constant sets), `grcprogrambind.rs` and `d3dsampler.rs` (texture and
sampler binds), `grmdrawgeometry.rs` (rmcDrawable vf12, geometry draw,
second stream, vertex declarations), `drawable.rs` (vf11, LOD choice),
`grcviewport.rs` (the viewport's combined matrices), `forcedshader.rs`,
`timecycmod.rs`, `dcentity.rs` (entity command layouts) and
`drawlist_buffers.rs` (the list loop and arena). Not ported in Rust:
`CDrawEntityDC` vf1 and the rigid model loop `sub_828C4338` (only noted);
those come from upstream's native rewrite.

### 1.5 Unknowns that cap the result

1. **Update thread CPU per frame.** Never logged. If it's above ~25 ms, 40 FPS
   is out of reach whatever we do on the render thread. At 30 FPS cool it is
   at most 33 ms (the game holds 30).
2. **Recorder (`GtaRecorder`) CPU per frame in normal frames.** Only long-frame
   samples exist: record 15-24 ms (run 34). It becomes the limit once the
   render thread drops below it.
3. **GPU time.** Long frames show gpu-wait 0, so the GPU doesn't limit 30 FPS;
   unknown at 40.

Step 1's build logs 1 and 2 every 10 s alongside its real work (per-thread
CPU from `/proc/self/task/*/schedstat`; no extra build).

## 2. Design

### 2.1 The packet

A new title command, `NativeMaterialDraw`, self-contained, so it doesn't
depend on the device state the capture tracks:

```
struct NativeMaterialDraw {
  uint32_t recipe;            // compiled pass: fixed state, program pair, constant and texture slots
  uint32_t pass_context;      // id of the render target, viewport, scissor and clip state (set by the
                              // phase's own setup commands, which stay on the capture path)
  uint16_t vs_bytes, ps_bytes;// constants follow: c0-c15 matrices, then the recipe's slots in order
  uint32_t declaration, vertex_buffer, stride, offset, index_buffer;
  uint32_t primitive, index_count, base_vertex;
  uint32_t textures[n];       // guest texture objects, resolved by the recorder's texture cache
};
```

It goes into the same command stream as captured commands, in game order, so
everything before and after it (setup commands, 2D, post-processing) stays
exactly as now. The recorder handles it with the same pipeline cache, shader
translation and texture cache it uses today; it just skips decoding a device
snapshot.

### 2.2 The recipe cache

Key: (pass address, vertex program address, pixel program address, override
shader). Built the first time a pass is seen: a C++ port of Rust's
`apply_pass` / `bind_with_variables` over guest memory, recording each
constant and texture source instead of setting it. Holds: the render-state pairs turned into our `FixedFunctionState`
part, the two programs, and the slots. Invalidated when a program or pass
address is freed (the streaming unload path; hook the shader group's
destructor, or verify a stamp of the pass's first words each use).

### 2.3 Per draw (target ~1-1.5 µs, instead of 14-17)

1. Read the DC (rotation, position, model index, fade, ambient, lamp,
   bucket, flags); resolve the drawable as `sub_821BB6D8` does.
2. Keep the game's side effects: set globalScalars x/z and the lamp state
   (call `sub_8235CA58`, `sub_8235CAC8`, `sub_8235CF60`, which are tiny, or
   write the same globals).
3. Build the world matrix (`sub_82860058`), then world·view and
   world·view·projection from the current viewport (`0x831C2200`, Rust
   `grcviewport.rs`) natively: c0-c15, as `sub_828BD1D8` uploads them.
4. Walk models and geometries as `sub_828C4338` does, including its bounds
   tests (call `sub_828BD478`, or port it), the custom collector (fall back
   when `0x831C2F0C` is set), the material override and the keep-state rule.
5. Per geometry: recipe lookup, copy the slot data (on average 1.7 vertex and
   0.5 pixel constant sets per evaluation, 1-1.3 textures), decode the geometry
   as mode 3 already does (`gta4_native_draw_path.cpp`, proven with zero
   mismatches over 2.3 million geometries), append the packet.
6. After the command, leave RAGE's caches consistent: write sentinels into
   the cached declaration (`0x831C22A8`), stream object (`0x831C2414`), current
   pass and technique (`0x831C3DDC`, `0x831C3DE0`) so the next guest draw sets
   everything again. Mode 5 already does the vertex input part of this.

### 2.4 Fallback

Anything the native path doesn't handle runs the game's code exactly as now:
custom collector set, more than one stream, instanced geometry (+68),
double-buffered geometry (+72) until handled, a pass with a variable type the
recipe doesn't know, a texture the recorder can't resolve, temporal capture
or a cached list being recorded. Each fallback reason is counted in the
census line.

### 2.5 Verify mode

`gta4_native_entity = 0 off | 1 verify | 2 on`. In verify mode the game draws
as today, and for every Nth geometry the native path builds its packet and
compares it field by field with what the capture produced for that draw
(constants per register, textures, fixed state, buffers, primitive, count).
This is how mode 2 proved the shadow decode. Verify and on are the same
build, chosen in the launcher; a run with verify, then one with on.

## 3. Steps

Gains are render-thread ms per frame, hot run 34 first, cool run 33 in
brackets (cool scaled by its lower per-draw cost). "New cost" is the native
path's own cost, estimated at 1.5 µs per rigid geometry and 3 µs per posed
one.

### Step 1. Packet, recipe cache, recorder consumer, rigid G-buffer

The biggest single slice: rigid evaluations in phase 31, 452 per frame.

**Implementation:**
1. `title_commands.h`: add `NativeMaterialDraw` (ABI bump), with its
   validation in `graphics_system.cpp` (reject out-of-range sizes; the
   recorder only reads the packet's own bytes).
2. Recorder (`RecordNativeFrame`): a case for it. Look up or create the
   pipeline from the recipe's fixed state and program pair (the same
   `draw_pipeline_cache_` the captured draws use), write the constants into
   the constant ring, resolve textures through the existing texture cache, bind
   vertex and index buffers, draw. Pass context: the render target, viewport,
   scissor and clip state are whatever the captured setup commands left, as for
   captured draws today.
3. `gta4_native_entity.cpp` (new): the recipe compiler and the per-draw path
   above, hooked at `sub_821BB6D8`, active for phase 31 (current phase from the
   executing task, `DecodeExecutedGpuDrawList`, already used by the census).
   Start from upstream's `DrawEntityBody` / `RigidDrawableBody` /
   `RigidModelBody`, replacing their `sub_828C6620` call with the recipe path.
4. Verify mode, fallback counters, and the update thread and recorder CPU line.
5. Launcher: "Native entity draws: Off / Verify / On" (Debug Log runs use
   Verify on the first run).

**Expected:** saves 452 x (14.9 - 1.5) µs = **6.0 ms (cool ~4 ms)**. Render
thread 38 → 32 ms hot, 25 → 21 ms cool.

**FPS:** at limit 30: cool 30, 1% low ~23; hot ~28-30 instead of the low to
mid 20s.

**Risks:**
- Image differences from a missed variable type, or a global variable whose
  data pointer moves. Verify mode catches both.
- Streaming freeing a pass the recipe points to (stale recipe). Stamp check.

**Effort:** the largest step: 3-4 builds (verify run, fixes, on run).

### Step 2. The other phases and posed models

Same path for rigid evaluations in phases 15 and 19 (177 per frame), and the
posed path (`sub_828CC298`, `sub_828C4578`, `sub_828C66E8`, palette
`sub_828CAF58`) for phases 31, 15 and 21 (126 per frame). The bone palette is
uploaded as constants by the posed technique; the recipe slots cover it once
the palette's data pointer is a slot like any other.

**Expected:** rigid 177 x (15.3 - 1.5) = 2.4 ms; posed 126 x (24 - 3) =
2.6 ms; **~5 ms hot (cool ~3.3)**. Render thread hot ~27 ms, cool ~18 ms.

**Effort:** 2-3 builds. Posed models are where most of the risk is (palette
layout, the reverse loop order upstream notes).

### Step 3. Shadow casters as one packet per drawable

Mode 5 already walks the casters natively, but expands each batch into the
same state and draw commands as the D3D hooks, so capture still costs 6.0 µs
per geometry. Replace the expansion with one `NativeShadowBatch` packet: the
override pass context once per list, then per geometry only c0-c15 (built
natively from the bone and world matrices) and the vertex input. The recorder
binds the override pipeline once and draws the batch.

**Expected:** 1,277 geometries per frame x (6.1 - 0.6) µs = **7.0 ms hot
(cool ~4.6)**. Render thread hot ~20 ms, cool ~13 ms.

**Effort:** 1-2 builds. Low risk: the shadow decode is already proven, and
the override pass binds no material.

### Step 4. Smaller draw paths (optional)

Lights to screen (phase 1, 3.7 ms, 179 draws per frame through the deferred
light passes), the immediate-mode batch draw (`sub_828BF270`, ~1.5 ms), the
non-indexed draws (`sub_828BFDD8`, ~2 ms), ped props (`sub_821BBDA8`) and
frags. Each is a small packet type on the same recorder path. **~3-5 ms hot**
in total, 1 build each. Only worth it if steps 1-3 leave the render thread
as the limit.

### Step 5. Several cores

After steps 1-3 the per-draw work is ours and reads guest memory without
writing shared game state, which makes both of these possible:

1. **Parallel recording.** The recorder splits a frame at list (task)
   boundaries and records each phase's commands on its own worker into
   secondary command buffers (`vkCmdExecuteCommands`), one recording context
   (constant ring slice, descriptor pages, draw-state cache) per worker, a
   shared lock on the pipeline cache. This is TODO step 8, now feasible
   because the heavy commands no longer depend on a device snapshot.
   Expected: recorder 15-20 ms → ~7-9 ms on 2-3 cores.
2. **Native fill on workers.** On the render thread the entity command only
   reserves a packet slot and snapshots what changes between commands (the
   viewport matrices, globalScalars, lamp state, override shader: ~200 bytes),
   and a worker fills the packet. The recorder waits for each slot before
   recording it. Expected: the render thread down to the list walk and
   setup commands, ~5-8 ms.

**Effort:** 3-4 builds. Risk is in synchronisation (a slot recorded before it
is filled), which a debug check per slot catches.

## 4. Expected results

Render thread (ms per frame):

| After | Hot | Cool |
|---|---|---|
| Now | 35-38 | ~25 |
| Step 1 | ~32 | ~21 |
| Steps 1-2 | ~27 | ~18 |
| Steps 1-3 | ~20 | ~13 |
| Step 5 | ~6-9 | ~5-7 |

Each step also cuts the capture lock wait (1.2-1.3 ms per frame now) in
proportion, and sends the recorder fewer commands.

FPS (avg / 1% low), assuming the update thread stays under the frame budget
(unknown 1):

| After | Limit 30, cool | Limit 30, hot | Limit 40, cool | Limit 40, hot |
|---|---|---|---|---|
| Now | 30 / 21.6 (measured) | ~25-28 / ~17 (not measured) | — | 22-29 / 17-20 (measured) |
| Step 1 | 30 / ~23 | ~28-30 / ~20 | — | — |
| Steps 1-3 | 30 / ~26 | 30 / ~24 | 34-40 (recorder-bound) | ~30-34 |
| Step 5 | 30 / ~27 | 30 / ~26 | ~38-40 | ~34-38 |

60 FPS is not in reach: every thread and the GPU would need under 16.6 ms,
and the phone throttles at sustained high load (run 34: headroom 1.15).

**CPU use** (the overlay's total over 8 cores, now ~50%: the render thread
pegs one big core, the recorder about half of one, the audio thread about
half of one): at limit 30, steps 1-3 *lower* it to roughly 35-45%, because
the same frame costs less work. That also means less heat, which is what
holds 30 FPS when hot. At limit 40 after step 5, roughly 55-70%. 100% is not
a useful target on a phone: sustained full load throttles within minutes and
the frame rate falls.

## 5. Order and decision points

1. Step 1 first: it builds the packet, recipe and recorder pieces everything
   else uses, and its CPU line answers unknowns 1 and 2.
2. If the update thread turns out above ~25 ms, 40 FPS isn't reachable; stop
   after step 3 (holds 30 hot, better 1% lows, less heat).
3. If the recorder is the limit after step 3, do step 5.1 before 5.2.

## 6. Findings while building (2026-11-30)

- **The capture reads the Xbox device's registers.** A captured draw is the
  device's constant bank, fetch constants and render-state registers in guest
  memory (written by the game's D3D code), read back as deltas by
  `ValidateAndCopyCommand` from the draw's dirty words. So a native material
  path has two halves: (a) the RAGE and D3D layers done natively (Rust ports),
  writing the same registers and dirty words, and (b) a capture path for draws
  whose writes are already known, so it needn't scan for them.
- **There are already three stages.** Producer (the game's render thread:
  capture), render worker (applies constant deltas to a canonical bank,
  snapshots the pipeline, writes the constant ring, hashes), recorder
  (Vulkan). Step 5's parallel recording splits the third stage; the worker
  stage already runs on its own core.
- **Step 3a (6ffcb46):** a shadow drawable's meshes with the first mesh's
  layout ride on its captured draw as extras (own stream 0, index buffer,
  primitive, count); the recorder draws them with the leader's state. Shadow
  drawables average 2.6 meshes (32,000 meshes in 12,200 drawables a second),
  so this skips the capture for ~1.6 meshes per drawable: ~20,000 captures a
  second, **~3.5 ms per frame hot (~2.5 cool)**, not the full 7 ms. The rest
  needs step 3b: batching across drawables, each with its own c0-c15, which
  the render worker must apply per extra.
- **Step 3b:** a shadow drawable whose only change from the previous one is
  c0-c15 (dirty words checked) and whose meshes share the staged leader's
  vertex layout is appended to the leader (its 256 bytes of matrices and its
  buffers). The render worker expands each appended drawable into a command
  of its own: the leader's processed state with that constant delta applied
  to the canonical bank, in order, so the bank ends where the device does.
- **Steps 1, 2 and 4 as built:** the RAGE material layer turned out thin; the
  cost under it is our own hooks and one capture call (and lock) per state
  command. So while a draw list runs, the render thread's state commands wait
  and go to the capture with the draw they lead to, as one `kCommandBatch`
  under one lock (`gta4_native_submit_batch`); a draw always ends a batch,
  because a draw's capture reads the device registers. This covers every
  phase (G-buffer, scene, reflections, lights, 2D). Repeated texture binds
  (same texture and fetch words on a stage) are skipped
  (`gta4_native_skip_repeated_texture_binds`). A native port of the pass
  apply (Rust `apply_pass`) would save only its own ~0.9 µs per evaluation
  (~0.5 ms a frame); left for after these are measured.
- **Step 5:** not built. The title profiler now logs every busy thread's CPU
  per frame (`gta4-title-profile: threads`), which says whether the recorder,
  the render worker or the update thread limits next.
