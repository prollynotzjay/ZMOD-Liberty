# Native draw path: plan

Goal: stop translating the emulated Xbox 360 graphics device draw by draw.
Hook GTA IV higher up, where it draws a piece of geometry with a material,
and record Vulkan from that. Written 2026-11-28 from the run12 phone profile
(Poco X6 Pro, Dimensity 8300 Ultra, simpleperf, 60 s of play, before PGO).
Every number below is an estimate unless it says "measured".

## 1. Where the game render thread's time goes (measured)

The game render thread runs the deferred draw lists (`sub_821BB2D0`). Each
sample was put in the layer of the first game function found walking up
from the sample, or in "capture" if `SubmitTitleCommand` was on the stack.
At ~23 ms a frame then:

| Layer | Share | ms/frame |
|---|---|---|
| Our capture (`SubmitTitleCommand`, `ValidateAndCopyCommand`) | 52.3% | ~12.0 |
| RAGE draw layer, `0x828B0000-0x828EFFFF` (models, materials, geometry) | 21.2% | ~4.9 |
| Other game code (scene traversal, DC building, culling) | 13.5% | ~3.1 |
| Xbox D3D runtime in the game, `0x82A30000-0x82A5FFFF` | 9.2% | ~2.1 |
| Draw-list executor and DC dispatch, `0x821B0000-0x821BFFFF` | 3.4% | ~0.8 |

The draw path, from the profile's call chains and the comments in
`gta4_native_hooks.cpp`:

```
sub_821BB2D0  run one deferred draw list                     99% (incl.)
 sub_821BB6D8  Execute of the main draw DC (vtable 82001070)  43%
  sub_828D41A8  rigid model list (r6 = material bucket)       27%
  sub_828CC1A0  (another model path)                          14%
   sub_828C42F0 / sub_828C4338 / sub_828C6620  per model / material
    sub_828E7000  "render entry" (geometry draw)              41%
     sub_828BFC00  "indexed entry"                            40%
      sub_82A3E348  Xbox D3D DrawIndexedPrimitive (hooked)    31%
       -> gpu_pass::Submit -> SubmitTitleCommand              30%
      sub_82A3B690 / sub_82A3B7B0 / sub_82A42930  D3D Set*    2.5% each
```

Also hooked in that range: skinned submodels `sub_828C4578`, a model with a
transform `sub_828D4268`, a matrix setter `sub_828BD250`, material vertex
setup `sub_828C8DB0`.

## 2. Three levels to hook at

| Level | What is replaced | Game render thread | Recorder | Risk |
|---|---|---|---|---|
| **A. Lean D3D layer** (the UnleashedRecomp approach): keep RAGE and the Xbox D3D calls; capture each D3D call as a small command instead of snapshotting the whole device state per draw | Our capture's per-draw snapshot | 23 -> ~14-15 ms | ~20 ms, same | Medium |
| **B. RAGE geometry level** (`sub_828E7000` / `sub_828BFC00`): RAGE has chosen the shader, material and geometry; record a compact draw from those objects | Capture + Xbox D3D runtime + part of RAGE's device setup | 23 -> ~8-10 ms | ~20 -> ~10 ms | High |
| **C. Model level** (`sub_828D41A8` and siblings): draw whole models natively | All of the above + RAGE's material system | 23 -> ~6-8 ms | ~8-10 ms | Very high: RAGE's material and effect system is reimplemented |

Level B is the sweet spot: it removes the expensive translation and keeps
RAGE's own decisions (which shader, which textures, which pass). Level C
saves ~2 ms more for far more work. Level A is the safe fallback if B turns
out to need too much of RAGE's internals.

At level B, with shadows on, both threads land near 10 ms: a steady 40 FPS
with room to spare, 60 FPS in most places (see section 6).

## 3. What must be known first (research, no builds)

Done 2026-11-28 from the generated code (`gta4-recomp/generated`), the hook
comments and the run12 profile. Names are descriptive (RAGE's usual
structure), not symbols. Offsets are from the code; anything marked (?) was
not confirmed.

### R1. The functions on the path

| Function | Role | Arguments | Notes |
|---|---|---|---|
| `sub_821BB2D0` | Run one deferred draw list | list, offset, end token | 99% of the thread (incl.) |
| `sub_821BB6D8` | Execute of the main entity draw command (vtable `82001070`) | r3 = the command | Builds the world matrix, then calls the drawable through its vtable. 43% incl.; ~225 commands a frame in the shadow pass |
| `sub_828C4078` | Returns the **override shader** (global `0x831C2F54`) | — | Non-null when a pass forces one shader on everything |
| `sub_828D41A8` | Drawable draw, normal path (drawable vtable slot 8) | r3 drawable, r4 matrix, r5 bucket, r7 LOD, r8 visibility mask (?) | Sets the matrix, loops the LOD's models, calls `sub_828C4338` per model. 27% |
| `sub_828CC1A0` | Drawable draw, **override path** (slot 11) | r3 drawable, r4 matrix, r5 LOD, r6 bucket (-1 = all), r7 visibility mask | Sets the matrix, loops models and geometries, filters by the material's bucket, and draws geometry only: **no per-material shader binding**. 14% |
| `sub_828D4268` | Drawable draw with its own transform | | Hooked for temporal data |
| `sub_828C4578` | Skinned submodel draw | | Hooked for temporal data |
| `sub_828BD250` | Set world matrix | r3 matrix state (global `0x831C2200`), r4 matrix | Copies it, builds world·view, world·view·proj and one more product (`sub_828BD1D8`, three 4x4 multiplies), then uploads |
| `sub_828BCFA8` | Upload the matrices | r3 matrix state | `sub_82A42168` = SetVertexShaderConstantF(c0, 16 registers) from state+128; also SetPixelShaderConstantF (`sub_82A42250`) when the flag at `0x82B09D08` is set |
| `sub_828C4338` | Model draw, normal path | r3 model, r4 matrix, r5 bucket, r6 LOD | Bounds test (`sub_828BD478`), then per geometry `sub_828C6620` |
| `sub_828C6620` | Material draw: all passes of one shader on one geometry | r3 shader, r4 model, r5 geometry index | `sub_828C6568` begin (picks the technique, returns the pass count), per pass `sub_828C8F38` bind, `sub_828C42F0` draw, `sub_827BAEE0` end |
| `sub_828C8F38` | Bind one pass | r3 pass | Render states (`sub_828E02E8` SetRenderState per pair), vertex program and constants (`sub_828C8DB0`), pixel program, textures and constants (`sub_828C8E80`) |
| `sub_828C42F0` | Draw geometry i of a model | r3 model, r4 index | model+4 is the geometry array; tail-calls geometry vtable slot 2 |
| `sub_828E7000` | Geometry draw (vtable slot 2) | r3 geometry | Picks vertex and index buffer (double-buffered when +72 is set), optional second stream (+68), calls `sub_828BFC00` |
| `sub_828BFC00` | Indexed draw | r3 primitive type, r4 declaration, r5 vertex buffer, r6 index buffer, r7 index count | SetVertexDeclaration (`sub_82A42930`, cached), SetIndices (`sub_82A3B7B0`), SetStreamSource(0) (`sub_82A3B690`), DrawIndexedPrimitive (`sub_82A3E348`) |

The table in `unleashed-rendering-study/05-hook-coverage-audit.md` labels
`sub_82A3B690` as SetRenderTarget and `sub_82A3B7B0` as SetDepthStencilSurface.
The call site shows they are SetStreamSource and SetIndices.

### R2. Object layouts

- **Entity draw command** (vtable `82001070`): +16 rotation quaternion
  (normalised in place), +32 position, +48 u16 model-info index (table at
  `0x82B3A1A0`; entry +8 → +180, or entry +12 → +0, is the drawable), +50 and
  +51 u8 fade values, +52 u8 (set through `sub_8235CF60`, reset after), +53 u8
  bucket, +54 low 2 bits flags.
- **Drawable**: +8 shader group (+8 = shader array); LOD model lists at
  +(12+LOD)·4 and +(16+LOD)·4 (two paths read different bases (?)); a model
  list is a pointer array at +0 with a u16 count at +4.
- **Model**: +4 geometry pointer array, +12 bounds, +16 u16 shader index per
  geometry, +26 u16 geometry count.
- **Shader (material)**: +9 u8 draw bucket, +11 u8 flag; +24 techniques
  (16 bytes each, pass count at +12), +64 technique selection table.
- **Pass**: +0 vertex program index, +12 pixel program index (12 bytes per
  program), +24 render-state pairs, +28 u16 pair count.
- **Geometry**: +4 declaration, +12/+16 vertex buffers, +28/+32 index buffers
  (pair chosen by the double-buffer index from `0x831C6214` when +72 is set),
  +44 index count, +54 u16 primitive type (table at `0x82B0B4F4`), +64/+68
  instanced declaration and second stream.
- **Vertex buffer object**: +12 the D3D buffer, +28 stride. **Index buffer
  object**: +4 count, +12 the D3D buffer. The device pointer is at
  `0x831C22A4`.
- **Matrix state** (`0x831C2200`): +0 world, +128..+383 the 16 registers
  uploaded to c0-c15 (world, world·view, world·view·proj, one more), +384 view,
  +448 projection, +576 a third matrix (?).

### R3. What stays on the Xbox device path

Set once per list or pass by the phase's setup commands (vtables `8200101C`,
`82001054`, `82001038` and others in the census): render target and depth
surface, viewport, scissor, clears and resolves, the override shader's own
bind (its programs, render states and constants such as the light's
view·projection). Those keep their current hooks and capture; they are a few
dozen commands a frame. Only the per-geometry work moves: the world-matrix
upload (c0-c15), declaration, streams, indices and the draw.

### R4. The first slice: rigid shadow casters on the override path

In the shadow pass the game forces one override shader on everything, so the
rigid casters go through `sub_828CC1A0`, which binds **no material at all** per
geometry. Per draw only the matrices and the geometry change. That makes it
the simplest possible native slice:

1. Hook `sub_828CC1A0`. When the override shader is set and the phase is the
   shadow pass, run its loop natively (LOD, visibility mask, bucket filter).
2. Per geometry, do the matrix math natively (the three multiplies of
   `sub_828BD1D8`) and push one compact command: c0-c15 (256 bytes), the
   declaration, the vertex and index buffer handles, primitive type and index
   count. No device snapshot, no D3D runtime, no translated RAGE code.
3. The recorder draws it with the pipeline already bound by the override
   shader's pass (its translated programs, unchanged), writing c0-c15 into its
   constant state first. Same shaders and constants as today, so the image
   should match exactly.
4. Anything unusual takes the old path: double-buffered or instanced
   geometry (+72, +68), a non-shadow override shader, skinned casters (other
   command classes such as `820010A8`).

Expected: the shadow pass on the game render thread from ~7 ms to ~2 ms
(about 0.5 µs instead of ~6 µs per draw), and a cheaper recorder path for
these draws. Check on the PC by rendering the shadow map both ways in one
frame and comparing the depth values (T3).

### The three open questions (checked 2026-11-28)

No dump of the game's vtables exists in the repo (they are data in the
executable), so these were answered from the code. A Debug Log run confirms
them at runtime: `gta4_draw_list_census` now logs `draw-path` lines per phase
(which drawable path ran, the override shader, the caller) and every
override-shader set.

1. **Vtable slots.** The slot 11 call in `sub_821BB6D8` passes drawable,
   matrix, LOD 0, bucket and mask 0: exactly `sub_828CC1A0`'s parameters.
   The slot 8 call passes drawable, matrix, bucket, 0, 0, but `sub_828D41A8`
   takes the matrix in r5 and the LOD in r7. So slot 8 is most likely a thin
   wrapper that tail-calls `sub_828D41A8` (a tail call leaves no frame, which
   is why the profile shows `sub_828D41A8` directly under the command).
   Either way the native slice hooks `sub_828CC1A0` itself, so it does not
   depend on the slot numbers.
2. **Who uses the override.** The override shader is set only through
   `sub_821D5FF8` (one store), called from a generic callback command
   (vtable `8200252C`, Execute `sub_82333800`). In the census that command
   runs in the shadow pass exactly once per shadow list (266 a second = the
   lists a second), and it is not among the reflection phase's top classes.
   It is queued from `sub_822743E8` and `sub_82275B80` (the `0x8227xxxx`
   shadow code, which also owns the shadow pass's `82009628` commands) and
   from `sub_821DC630` (a large list builder, not identified). `sub_827D27D0`
   sets and clears it internally for a special renderer. The new census lines
   show every phase that sets it. The native path is gated on the phase
   anyway: shadow pass only.
3. **Alpha testing.** `sub_828CC1A0` binds no material at all, so casters on
   that path cannot alpha-test with their own textures: they are pure depth
   casters, and the native slice needs no textures. On the normal path the
   override replaces each material's shader too, so its passes bind the
   override's own textures, not the material's. Foliage that needs cut-out
   shadows must come through other command classes; those stay on the old
   path.

Still open: what the fourth matrix (+512) is for. It is uploaded with the
others, so the native path computes and uploads it the same way.

## 4. Testing on the PC instead of the phone

The project also builds for Windows (`CMakePresets.json`: `x64-Clang-Release`),
and this PC has an RTX 4050 with Vulkan.

**Correction (2026-11-29):** the Windows preset builds the old desktop app
(`LibertyRecomp/`), not the gta4-native renderer and hooks. Only macOS and
Android build the RexGlue consumer (`CMakeLists.txt`, the `GRAINE` branches;
`gta4-recomp/CMakeLists.txt` creates the app target only for Apple and
Android). T1 therefore first needs a Windows branch for the gta4-recomp app.
The RexGlue runtime has Windows platform files (`src/core/*_win.cpp`), so it
looks feasible, but nothing has been tried. This PC also has no build tools
yet (the VS 2022 Build Tools folder is empty, no Windows SDK, CMake or Ninja).
Until then, every check runs on the phone.

- [ ] **T1. Windows CI build.** Add a workflow that builds `x64-Clang-Release`
  on a GitHub Windows runner and uploads the game folder as an artifact (no
  local building). First check that today's code runs on Windows with your
  own game files at all.
- [ ] **T2. Path compare mode.** A cvar to switch between the old path and the
  native path while the game runs, plus a key that takes a screenshot on
  each path in back-to-back frames and writes a diff image and a mismatch
  count. Standing still at a fixed save point, two frames differ only where
  pedestrians or cars moved.
- [ ] **T3. Pass-level compare.** For the shadow slice, read back the shadow
  map from both paths in the same frame (old path renders it, native path
  renders a copy) and compare depth values directly. That is an exact,
  automatic check, with no eyeballing.
- The phone is still needed for speed: the Mali driver and ARM cores behave
  differently from an RTX 4050. Use it at milestones, not for every fix.

## Stage 2 progress (2026-11-29)

- **Step 1 (04198f3), measured on the phone (runs 18-20):** every shadow
  geometry is a one-stream `rage::grmGeometryQB`, decoded natively with zero
  mismatches (~2.3 million checked). A shadow geometry costs 5-8 us, of which
  3.5-5.5 us (~70%) is the capture behind DrawIndexedPrimitive; at
  10,000-42,000 geometries a second that is 3-6 ms a frame of capture.
- **Step 2 (mode 4, compact capture):** each caster's DrawIndexedPrimitive is
  marked (`kDrawCommandOriginShadowCaster`). The capture keeps the last fully
  captured caster as a template while only shadow casters and their vertex
  input commands follow it, and a marked caster whose dirty words show only
  constants and its own vertex input (word 2 `0x80000`, word 3 bit 0) reuses
  the template's fixed state and hash, render target and depth descriptors
  and shader usage (only when the template samples no texture). Buffers and
  constants are still captured per draw. `gta4-native-shadow-capture:` logs
  the reuse rate and the capture's parts per draw (constants, fixed state and
  targets, buffers, shaders and textures), which decides the next cut.

- **Step 2 measured (run 21, mode 4 vs run 22, mode 3):** the template was
  reused for 95-98% of casters but saved no measurable time. Per shadow
  draw, the capture function costs 1.7-2.9 us (buffers 0.85-1.6, constants
  0.4-0.7, fixed state and targets ~0.3, shaders and textures ~0.1); the
  rest of SubmitNativeCommand (lock, envelope, command pool, protection,
  staging) another 1.5-2.5 us; outside the capture, the three vertex input
  hooks with their own commands and the translated sub_828BFC00 1.2-1.8 us.
- **Step 3 (mode 5, batched):** a drawable's one-stream geometries go to the
  capture as one `DrawShadowBatchCommand` (up to 64 draws, built from
  sub_828BFC00's arguments). The capture expands it under one lock into the
  same declaration, stream, index buffer and marked draw commands the D3D
  hooks submit, with each draw's stream 0 and index buffer given explicitly
  (the device memory keeps the last draw's). After each batch the device
  gets the last draw's vertex input through the real hooks. Cached list
  recording and the temporal hook keep the unbatched path. Also
  `gta4_native_capture_declared_streams`: every draw (not only shadows)
  captures only the streams its declaration reads, instead of every stream
  slot holding a buffer.

## Upstream's native scene path (checked 2026-11-29)

OZORDI/LibertyRecomp (this fork's source) landed the same idea upstream:
`b9db18242` "Integrate native scene rendering" (226 files, +25k lines) and
`effc58146` (2026-11-29). The title side, `gta4-recomp/src/gta4_scene_*`
(producer, models, level1, phases, materials, identity, visibility, ...),
evaluates RAGE's model passes itself and builds scene packets: "No title
draw/state packet crosses the native scene ABI" (`gta4_scene_producer.h`,
with `DrawCompiled` / `DrawMesh` at the model pass, i.e. level B). Shared
packet and pass-graph types are in `src/graphics/gta4_native/scene/`, with
unit tests under `tools/tests/scene_*`.

But only the Metal renderer consumes it (`gta4_metal/scene_*.mm`; the producer
rejects with "Metal capture" when `SubmitTitleScene` fails). Upstream's
Vulkan `graphics_system.cpp` only unpacks the scene context envelope; on
Vulkan, and so on Android, everything still goes through the D3D capture.
Their shadow work of 2026-11-28/29 is Metal too (sun lighting pass, PCF radii
scaled to the map size; "Vulkan ... unchanged"), except `29d7a155c`: the
shadow distance scale defaulting to 2.0 broke sun shadows, now default 1.0
and clamped. This fork's code default is still 2.0; `default_args.txt` sets
1.0.

So the cheaper route to level B may be porting upstream's producer and
writing a Vulkan consumer of its packets, instead of finishing stage 2 here.
Open questions before deciding: how far upstream's renderer layout (now
`core/`, `draw_state.h`, `scene/`) has drifted from this fork's monolithic
`graphics_system.cpp`, and how much of the producer depends on Metal-side
state.

### Porting check: how much the producer depends on upstream (2026-11-29)

Read from upstream `effc58146`.
- **Size:** the producer is 5,115 lines in 33 `gta4_scene_*` files, plus two
  generated ones (`gta4_scene_procedures.inc`, `gta4_scene_triangle_writers.inc`,
  made by `tools/lower_scene_*.py`), plus 2,193 lines of packet and pass-graph
  types in `src/graphics/gta4_native/scene/` and five new public headers
  (`scene_context.h`, `scene_publication.h`, `scene_resource_stamps.h`,
  `scene_command_requirements.h`, `postfx_resolve.h`).
- **Shared headers barely drifted:** this fork already has upstream's `core/`
  split. `core/geometry.h` and `gpu_pass_origin.h` are identical; `draw_state.h`
  (two Metal constants, an offset argument for `DecodeFixedState`),
  `title_commands.h` (ABI 33 -> 34, `SurfaceDescriptor ==`, a resolve content
  source) and `temporal_commands.h` differ by small additions. The scene types
  depend only on these, so they can be copied over as they are.
- **The producer itself is woven into upstream's `gta4_native_hooks.cpp`:**
  ~20 `#include "gta4_scene_*.inc"` points and 39 `UsesSceneBackend()`
  switches across models, materials, the matrix setter, post-processing,
  rectangles, full-screen passes, deferred lighting, clears and resolves.
  That file differs from this fork's by ~1,580 lines.
- **It is all or nothing:** `UsesSceneBackend()` is true when the renderer's
  `GetTitleSceneAbi()` returns the publication ABI, and then every one of
  those sites sends packets instead of D3D calls. A Vulkan consumer would have
  to draw everything (scene, deferred lighting, post-processing, UI) before
  any frame works. This fork's `IGraphicsSystem` also lacks
  `GetTitleSceneAbi` / `SubmitTitleScene`.
- **Rust:** `gta4_scene_view.rs` (the large-steal-car-4 viewport math) is
  built only for the Apple target; the producer does not need it.

So: the types port cheaply; the producer ports only together with upstream's
hooks file (in effect a rebase of the hooks onto upstream) and a complete
Vulkan consumer. Stage 2 for shadows stays the near-term route, built on the
copied `scene/` types (its command becomes one `scene` packet), so a later
switch to upstream's producer keeps the Vulkan side.

## Where the time really goes, and the change of plan (2026-11-30)

Runs 24-25 (build 39750ab, mode 5): the render thread is busy the whole second
(the phases add up to ~1000 ms/s). Per second: shadows ~280 ms, G-buffer ~210,
DrawScene ~135, water reflection ~70, lights 40-87, environment reflection ~30,
phase 26 (present wait) 55-100.

In the shadow phase, mode 5 measured 4.9-5.8 us per geometry, of which
4.9-5.8 us is **our capture** (SubmitTitleCommand), i.e. ~96%; the game's own
code is the rest. The capture's own timer covers only 2.1 us of it (constants
0.4, fixed state and targets 0.3, buffers 1.2-1.4, textures 0.1); the other
~2.8 us is outside ValidateAndCopyCommand. At ~90k draws a second over all
passes, the capture is likely ~40% of the render thread.

So native walks of the scene (upstream's level C style traversal) would save
little: they cut the game's part, and the game's part is the small one.
(Corrected later the same day: step 4 as written in section 5 bypasses the
capture for opaque scenery, which is the big part, so it is not in that group.)
The plan changes to:

1. **Skip work that is thrown away.** The shadow, water and environment
   reflection intervals were applied after the capture (the shadow) or by the
   recorder (the reflections), so the capture's cost was paid for frames that
   were then dropped. Now (this build):
   - the water and environment reflection intervals are applied in the title
     hooks (`gta4_reflection_cpu_skip`, on): on a skipped frame the draws,
     clears and resolves aimed at the family's surfaces are not submitted, and
     the game's entity/fragment/player/ped prop draw commands for them return
     early. Interval 0 (off) drops the draws only, as before;
   - with sun shadows off (or an interval over 1), the game's caster draw
     commands into the sun map return early as well (`gta4_shadow_cpu_skip`,
     on). Lamp shadow maps keep drawing.
2. **Measure the capture.** `gta4_native_capture_timing` (on with Play (Debug
   Log)) logs `gta4-native-capture-timing:` every 10 s: draws and other
   commands per second, their ms/s, the capture lock wait, and per draw:
   validate (ValidateAndCopyCommand), temporal, texture protection, publish.
3. **Then cut the biggest capture section** for every draw, which helps every
   pass at once (the scenery, peds, water and reflections of steps 4 and 5).

## 5. Build order

**Status (2026-11-29).** Stage 1 of the shadow slice is in
(`gta4-recomp/src/gta4_native_draw_path.cpp`, `gta4_native_draw_path` cvar,
default 0): `sub_828CC1A0`'s loop runs natively, read instruction by
instruction from the generated code. Mode 1 runs the native loop and still
calls the game's matrix setter and per-geometry draw (`sub_828C42F0`), so the
captured draws are unchanged; it saves only the translated loop. Mode 2
(verify) lets the game draw and compares the native loop's geometry list with
the one the game drew, logging `gta4-native-draw-path:` mismatches and a
summary every 10 s. Next, on the phone: a Debug Log run with mode 2 (zero
mismatches proves the walk and the R2 layouts), then mode 1 (same image).
Stage 2 replaces `sub_828C42F0`'s per-geometry D3D path with one compact
command; that is where the ~6 µs per draw goes.

**Stage 2 design (read from the code, 2026-11-29).** Today each shadow caster
runs, per geometry:

```
sub_828C42F0(model, g)  -> geometry vtable slot 2 = sub_828E7000
sub_828E7000(geometry)  -> buffers: +72 double-buffer flag (index from
                           0x831C6214), vertex buffer +12/+16, index buffer
                           +28/+32, declaration +4, index count +44,
                           primitive type u16 +54; +68 a second stream
                           (sub_828BEA58 / sub_828BEAA8 around the draw)
sub_828BFC00(prim, decl, vb, ib, count)
  -> SetVertexDeclaration sub_82A42930 (skipped when unchanged, 0x831C22A8)
  -> SetIndices sub_82A3B7B0, SetStreamSource(0) sub_82A3B690
  -> DrawIndexedPrimitive sub_82A3E348 (hooked): ConsumeNativeDrawDirtyState,
     SubmitNativeCommand -> SubmitTitleCommand -> ValidateAndCopyCommand
```

`ValidateAndCopyCommand` (graphics_system.cpp, draw branch) then, for every
draw: builds the constant delta from the dirty words, decodes and hashes the
fixed-function state, captures 4 render targets and the depth surface, every
vertex stream and the index buffer (`CaptureBufferResource`), the shaders'
texture usage and each used texture fetch and texture. For a shadow caster
only the world matrices (c0-c15, written by `sub_828BD250`), the declaration,
the vertex and index buffers and the index count differ from the previous
caster; everything else is identical.

So stage 2 is a new command type, `kDrawShadowCaster`: matrices, declaration
handle, vertex buffer handle and stride, index buffer handle, primitive type,
index count. The producer reuses the previous full draw's decoded state
(fixed function, targets, textures, shader usage: none change inside the
override pass) and captures only the two buffers; the recorder binds the
buffers, writes c0-c15 into its constant state and draws with the pipeline
the override pass bound. The native loop builds it directly, skipping
`sub_828C42F0`, `sub_828E7000`, `sub_828BFC00`, the D3D runtime calls and
the matrix setter's translated math. Fallback to stage 1 for anything else:
+72 double-buffered or +68 two-stream geometry, a declaration change the
capture has not seen, a non-shadow override shader.

Order: (a) a CPU check on the phone that the device state really is constant
across a shadow list's casters (log the dirty words per draw in mode 2);
(b) the command and the producer's reuse; (c) the recorder side; (d) a
`gta4_native_draw_path=3` mode. A cheaper middle step is possible inside the
capture alone, with no new command: a draw whose dirty words touch only
c0-c15 and the vertex input reuses the previous draw's decoded state. That
helps every pass, not just shadows, and is worth measuring first.

**Middle step, checked against the capture (2026-11-29).** Of the per-draw
work (run12 shares of the game render thread: buffers 8.6%, constant delta
5.0%, textures 4.8%, dirty delta 2.3%, fixed-state hash 1.6%):
- the fixed-state hash can be skipped safely: it is a pure function of the
  decoded state, so an equal state reuses the previous hash. Done:
  `gta4_native_fixed_state_memo` (launcher: Reuse pipeline state), ~0.2-0.4 ms.
- the constant delta and the buffers change on every shadow caster, so they
  stay.
- the textures cannot be reused from the previous draw yet: a resolve, an
  unlock or a texture worker can replace a texture's resource between two
  draws without any device dirty bit, and `CaptureTextureResource` is what
  notices it. Reusing them needs the ownership rework (to-do 1b: generation
  handles), not a capture shortcut.
So the capture-only route is worth well under 1 ms; the real cut is still
stage 2, which skips the D3D runtime and builds a compact command.

1. **R1-R4** (one or two sessions): the function map, object layouts and
   first slice, written into this document.
2. **T1** (a day, plus one run of yours on the PC): Windows build working.
3. **Shadow casters on level B** (2-3 weeks): native depth-only pipeline,
   skinned and alpha-tested casters included or left on the old path,
   T2/T3 compare on the PC, then one phone build to measure.
4. **Opaque static G-buffer geometry** (4-6 weeks): the game's translated
   material shaders are reused; only the per-draw capture is bypassed.
5. **The long tail** (open-ended): skinned peds, alpha, decals, water,
   reflections, particles. Anything not converted stays on the old path, so
   a mixed renderer is fine permanently.

Each step is behind a cvar and launcher switch; the old path stays the
default until a step passes both the PC compare and a phone run.

## 6. Expected result (estimates)

| Setup | Game render thread | Recorder | What you'd see |
|---|---|---|---|
| Today, shadows on | ~25 ms | ~20 ms | 30 FPS with drops |
| Shadow casters native (step 3) | ~20 ms | ~16 ms | 30 FPS, fewer drops |
| + opaque scenery native (step 4) | ~12 ms | ~11 ms | 40 FPS steady |
| + long tail (step 5) | ~8-10 ms | ~8-10 ms | 60 FPS in most places; heat becomes the limit |

## Step 4, slice 0: sizing the drawable-level path (2026-11-30)

**The hook point, from both references.**
- The Rust rewrite's notes (`rust/docs/rendering/drawlists.md`, `visibility.md`) give the per-entity chain:
  - `0x821DC030` (list, bucket) calls `0x821DB3C0` for each entity.
  - `0x822B5688` / `0x822B5590` queue the 96-byte "drawable + matrix" command `0x822AFE98`.
  - On the render thread, that command's run `0x822ACC60` calls `0x822B53B0`, which walks the LODs and mesh groups.
  - Each mesh group is drawn by the material evaluation `0x828C6620` (rigid) or `0x828C66E8` (posed).
- Upstream's `gta4_scene_models.inc` (`effc58146`) replaces the drawable and model loops (`0x828D41A8`, `0x828C4338`, `0x828C4578`) natively. It keeps the material evaluation as the unit of work.
- So the material evaluation is where a native draw replaces the game's shader setup, its state commands and the capture's per-draw validation.

**What this build measures** (draw-list census, Debug Log runs): `gta4-dl-census: material-eval` lines, per kind and phase:
- calls/s;
- ms/s inclusive of capture;
- µs per call;
- draws/s and state commands/s inside;
- distinct (material, model, mesh) keys per 10 s, and calls per key.

**How to read it.**
- The material-eval ms/s, against the phase's list ms/s, is the most step 4 can save in that phase.
- Calls per key says how cacheable the work is. A high value means the same meshes repeat across frames, so a per-key cache of the resolved draw (shader, textures, buffers, material constants) pays off.

**Replay census** (same Debug Log runs, `gta4-native-replay-census:`). Every
8th frame, each indexed draw (keyed by its index buffer, range, base vertex
and its ordinal among equal keys) is compared with the last sampled time it
was drawn. Per phase:
- the share seen before;
- the share with the same shaders, textures, fixed state, vertex buffer and
  pixel constants;
- the vertex and pixel registers changed per draw;
- the share "replayable": everything the same except at most 16 vertex and
  4 pixel registers.

Two more lines give the 24 most-changed vertex and pixel registers, i.e. the
per-instance registers (matrices, fade, tint) a cached draw would patch. A
high replayable share in the shadow (21) and G-buffer phases is what steps 4
and 6 of the build list rely on.

## Run 28 (build 896a087, both reflection intervals 0)

~25-29 FPS, 1% low ~14 FPS.

**Material evaluations: ~280-300 ms of every render-thread second.** This is the time level B at the material level would remove.

| Phase | Kind | Calls/s | ms/s | µs/call | State commands per draw |
|---|---|---|---|---|---|
| G-buffer (31) | rigid | 12,000 | 150 | 12.5 | ~3.8 |
| G-buffer (31) | posed | 630-770 | 16 | 20-25 | ~8 |
| Environment reflection (19) | rigid | 4,700 | 55 | 11.8 | ~3 |
| Draw-scene (15) | rigid | 2,200 | 33 | 14.9 | ~4.2 |
| Sun and lamp shadows (21) | rigid | 800 | 12 | 14.9 | ~3.4 |
| Sun and lamp shadows (21) | posed | 150-335 | 4-7 | 20-25 | ~5-7 |
| Water reflection (17) | rigid | 620 | 8 | 12.3 | ~3.2 |

- Most shadow casters go through the override path (`sub_828CC1A0`), not through material evaluations. That is where mode 5 batches.
- A material call is ~12.5 µs. About 5.3 µs of that is the draw's capture and ~1.5 µs is its ~4 state commands, so the game's own shader setup is the other ~5.7 µs. Level B at this point removes all three.
- Distinct (material, model, mesh) keys are few: 251 in the G-buffer over 10 s, each called ~480 times. A per-mesh cache would stay small.

**Capture per draw:** 5.3-5.9 µs.
- validate 3.5-3.8 µs: constants 0.85, fixed state and targets 0.4, buffers 0.85-1.0, textures 0.8;
- protection 0.75 µs: collect 0.25, queue 0.5;
- lock wait ~25 ms/s.

**The replay census as built was not usable**, for two reasons:
- Its key did not include the phase, so a mesh drawn in several phases was compared against itself in another phase.
- It counted per-frame globals (view matrices, time) as per-mesh changes. The same ~24 registers changed in every comparison, and "replayable" was 0% everywhere.

Fixed in the next build: the key includes the phase, a register counts as "set for the draw" only when it also differs from the previous draw, and the changed fixed-state bytes are logged.

**The reflection skip never matched.**
- With both intervals at 0, phases 17 and 19 still cost ~63 ms/s of material evaluations.
- Their render targets are not the registered reflection surfaces; that's probably why.
- The 48-line diagnostic was used up before the log's first rotated file.

Fixed in the next build: the skip goes by the executing list's retail phase (17 = water, 19 = environment), which the draw-list hook now always decodes. The diagnostics log every 10 s.

## Level B, first pieces (2026-11-30, after run 29)

**Run 29's replay census.**
- When a mesh is drawn again in its phase:
  - shaders, textures and the vertex buffer are the same 98-100% of the time;
  - the fixed state differs only in the clip planes (bytes 24-39), which follow the camera every frame;
  - only 0.6-6 vertex and 0.6-5 pixel registers are set for the draw itself, mostly c0-c11 (the matrices), the same registers in both stages.
- So a cached draw needs one full setup per mesh, then a patch of a few registers and of the per-frame values.

**1. Shadow batch reuse** (`gta4_native_shadow_batch_reuse`, on).
- A mode 5 batch is one drawable's meshes: same matrices, shaders and state.
- The first mesh is captured in full and kept. Each later mesh with the same vertex layout becomes a copy of it, with its own vertex buffer, index buffer and draw words, staged without its vertex input commands or a capture.
- Expected: of ~4.4 meshes per batch, ~3.4 skip a ~5.8 µs capture, so ~80-100 ms/s less at run 29's 20-29k shadow meshes/s.
- `gta4-native-capture-timing` reports batch meshes/s and the share reused.

**2. Material cache, verify mode** (`gta4_native_material_cache` = 1, on in Debug Log runs).
- On every 8th frame each material evaluation's change to the guest device (its entry versus its draw) is recorded per key.
- The next evaluation of the same key is checked against a replay of that change. `gta4-material-cache` lines give, per phase:
  - the share a replay reproduces exactly;
  - where it differs (vs/ps registers, render state, dirty masks);
  - whether the command sequence and draw count match.
- If the exact share is high, mode 2 (on) skips the game's material setup and replays the recorded change plus its state commands. That removes the ~12.5 µs per material call (~225-255 ms/s in the G-buffer).

## Level B, run 31 results and the native pass apply

- Reflections at 0 are now honoured (the FPS guard had been writing "1" over them):
  no material evaluations run in phases 17/19 at all.
- Material cache verify: replaying an evaluation's recorded device change is exact
  for 82% of G-buffer evaluations, 64% in the scene and 50% in shadows. The misses
  are mostly vs c64-c72 and device state +1152..+1172: values that differ per
  object for the same mesh and material.
- Why (Rust notes, `grcprograms.rs`): `sub_828C6620` is begin technique
  (`828C6568`), then per pass apply (`828C8F38`: render states `828E02E8`, program
  binds `828DFF00`/`828DFF28`, and for each variable the pass uses, constants
  `828DFF50`/`828E01E0` copied from the variable's data pointer in the material's
  value block, or a texture `828E0048`), draw geometry (`828C42F0`), end
  (`827BAEE0`). The per-object constants are global variables whose data the game
  rewrites before each object: the pointer is stable, its contents are not.
- So the cache should not replay values. A native pass apply keeps each pass's
  resolved plan (states, programs, register/kind/count/data-pointer per use) and
  copies the current data at draw time, which is right for per-object values.
- First, the split census (`material-eval split` lines) says how the ~12 us per
  evaluation divides between begin, apply (and its leaves), geometry (and its D3D
  draw with the capture) and end, which decides whether the native apply is worth it.
