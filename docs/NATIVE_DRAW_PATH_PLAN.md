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

- [ ] **R1. Name every function on the path** from `sub_821BB6D8` to
  `sub_82A3E348`: its arguments (geometry, shader or effect, material, matrix,
  bucket), its callers, and how often it runs per frame. Use the generated
  code, the existing hook comments and the profile.
- [ ] **R2. Find RAGE's object layouts** at level B: the geometry object (vertex
  buffer, index buffer, declaration, primitive type and counts), the shader or
  effect object (which Xbox shader pair, which pass), and where its constants
  and textures come from at draw time.
- [ ] **R3. Find what is still set through the Xbox device at level B**: render
  state, samplers, render targets, viewport, clip planes. Those keep their D3D
  hooks; only per-draw work moves.
- [ ] **R4. Decide the first slice.** Most likely shadow casters (phase 21:
  depth-only, simple shaders, ~1,100 draws, ~7 ms of game render thread time,
  measured), then opaque static scenery in the G-buffer pass.

## 4. Testing on the PC instead of the phone

The project also builds for Windows (`CMakePresets.json`: `x64-Clang-Release`),
and this PC has an RTX 4050 with Vulkan. The renderer and hooks are the same
code; only the Android platform layer differs.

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

## 5. Build order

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
