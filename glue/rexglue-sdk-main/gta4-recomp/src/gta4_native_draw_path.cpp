// Native draw path (docs/NATIVE_DRAW_PATH_PLAN.md), the shadow casters' slice.
//
// Stage 1. sub_828CC1A0 (rage::rmcDrawable vf 11) draws a drawable while
// RAGE's override shader is set (the sun shadow pass): it sets the world
// matrix, then walks the LOD's models and their geometries and draws each
// geometry with no per-material binding. This file runs that walk natively,
// read straight from the generated code (gta4_recomp.71.cpp, sub_828CC1A0):
//
//   r3 drawable, r4 matrix, r5 LOD, r6 bucket (-1 = all), r7 visibility mask
//   sub_828BD250(*(u32*)0x831C2200, matrix)            set the world matrix
//   list  = *(drawable + (LOD + 16) * 4)               the LOD's model list
//   for m = u16(list + 4) - 1 .. 0:
//     skip if mask && !(*(*mask + (m >> 5) * 4) & (1 << (m & 31)))
//     model = *(*list + m * 4)
//     for g = u16(model + 26) - 1 .. 0:
//       if bucket != -1:
//         shader = *(*(*(drawable + 8) + 8) + u16(*(model + 16) + g * 2) * 4)
//         skip if u8(shader + 9) != bucket
//       sub_828C42F0(model, g)                          draw geometry g
//
// Stage 2, first step: the geometry draw decoded natively. sub_828C42F0
// tail-calls the geometry's vtable slot 2; for rage::grmGeometryQB that is
// sub_828E7000 (gta4_recomp.72.cpp), which calls the indexed draw
// sub_828BFC00(primitive, declaration, vertex buffer, index buffer, count):
//
//   geometry = *(*(model + 4) + g * 4)
//   i        = *(geometry + 72) ? *(u32*)0x831C6214 : 0   double-buffer index
//   primitive = u16(geometry + 54), count = *(geometry + 44)
//   vertex buffer = *(geometry + 12 + 4 i), index buffer = *(geometry + 28 + 4 i)
//   declaration = *(geometry + 4), or *(geometry + 64) with a second stream
//   (*(geometry + 68), set through sub_828BEA58 / sub_828BEAA8 around the draw)
//
// These are the inputs a compact shadow draw needs. Before building one, this
// step proves the decode (verify mode) and measures where a caster's time goes:
// the whole geometry draw, and the part spent in the capture behind
// DrawIndexedPrimitive (SubmitNativeCommand), which a compact draw replaces.
//
// gta4_native_draw_path:
//   0  off: the game's code (default).
//   1  native loop: the loop above; the matrix setter and the per-geometry draw
//      are still the game's (hooked) functions, so the captured draws are the
//      same.
//   2  verify: the game's code draws. The native loop lists the geometries it
//      would draw and they are compared; each geometry's decoded draw is
//      compared with the arguments sub_828BFC00 really receives. Also the
//      device's dirty words at each caster (device + 8 * i, consumed by every
//      draw, so they hold what was set since the previous draw): word 0 vertex
//      constant groups (c0-c15 are the world matrices), word 1 pixel
//      constants, word 2 samplers and fixed state, word 3 texture fetches,
//      word 4 booleans and integers.
//   3  native geometry: as 1, and grmGeometryQB geometries with one stream call
//      sub_828BFC00 directly with the decoded arguments (skipping the
//      translated sub_828C42F0 and sub_828E7000); the others go through
//      sub_828C42F0. Same draws.
//   4  compact capture: as 3, and each caster's DrawIndexedPrimitive is marked
//      (kDrawCommandOriginShadowCaster) so the capture reuses the previous
//      caster's decoded fixed state, targets and shader usage when only
//      vertex input and constants changed in between (graphics_system.cpp,
//      ValidateAndCopyCommand; its timings: gta4-native-shadow-capture:).
//   5  batched: as 4, but a drawable's one-stream geometries go to the capture
//      as one DrawShadowBatchCommand (up to 64 draws), built from sub_828BFC00's
//      arguments: the D3D declaration (*declaration), stream 0 (vertex buffer
//      +28, stride +12), the index buffer (+12), the D3D primitive type (table
//      0x82B0B4F4) and the index count (0 or more than the index buffer's +4
//      means all of it). The capture expands it into the same state commands
//      and marked draws under one lock, skipping the translated draw, the D3D
//      hooks and a submission per command. After each batch the device gets
//      the last draw's vertex input through the real hooks, as sub_828BFC00
//      leaves it (declaration only when RAGE's cache at 0x831C22A8 differs,
//      the stream object at 0x831C2414). Geometries it cannot batch, a cached
//      list being recorded or the temporal hook use mode 4's path.
// Modes 1-3 log a summary every 10 s (gta4-native-draw-path:), with the time
// per geometry and the share of it spent in the capture.

#include "gta4_native_draw_path.h"
#include "gta4_draw_census.h"

#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

#include <rex/chrono/clock.h>
#include <rex/cvar.h>
#include <rex/graphics/gta4_native/title_commands.h>
#include <rex/logging.h>

#include "gta4_init.h"

REXCVAR_DEFINE_UINT32(gta4_native_draw_path, 0, "GTA IV/Graphics/Native Renderer",
                      "Native draw path for the shadow casters (RAGE's override drawable "
                      "draw): 0 = the game's code, 1 = native loop, 2 = verify (the game "
                      "draws, the native loop and geometry decode are compared with it), "
                      "3 = native loop and geometry draw, 4 = as 3 with the compact capture, "
                      "5 = as 4 with each drawable's draws sent as one batch")
    .range(0, 5);

namespace gta4::native_draw_path {
namespace {

// Addresses and offsets from the generated sub_828CC1A0.
constexpr uint32_t kMatrixStateGlobal = 0x831C2200;  // lis r11,-31972; lwz r3,8704(r11)
constexpr uint32_t kModelListsOffset = 16 * 4;      // (LOD + 16) * 4
constexpr uint32_t kListCountOffset = 4;            // u16
constexpr uint32_t kModelGeometriesOffset = 4;      // pointer array (sub_828C42F0)
constexpr uint32_t kModelGeometryCountOffset = 26;  // u16
constexpr uint32_t kModelShaderIndicesOffset = 16;  // pointer to u16 per geometry
constexpr uint32_t kDrawableShaderGroupOffset = 8;  // +8 = shader array
constexpr uint32_t kShaderBucketOffset = 9;         // u8
// Return addresses of the original calls, for hooks that read the caller
// from the link register.
constexpr uint32_t kSetMatrixReturn = 0x828CC1C8;
constexpr uint32_t kDrawGeometryReturn = 0x828CC26C;
constexpr uint32_t kIndexedDrawReturn = 0x828E70A8;  // sub_828E7000's one-stream call
constexpr uint32_t kDeviceGlobal = 0x831C22A4;      // sub_828BFC00: lwz r3,8868(r31)
constexpr uint32_t kDirtyWordCount = 5;
// The geometry, from the generated sub_828E7000 (rage::grmGeometryQB vf 2).
constexpr uint32_t kGeometryQBDraw = 0x828E7000;
constexpr uint32_t kDoubleBufferIndexGlobal = 0x831C6214;  // lis r11,-31972; lwz r30,25108(r11)
constexpr uint32_t kGeometryDeclaration = 4;
constexpr uint32_t kGeometryVertexBuffers = 12;
constexpr uint32_t kGeometryIndexBuffers = 28;
constexpr uint32_t kGeometryIndexCount = 44;
constexpr uint32_t kGeometryPrimitive = 54;  // u16
constexpr uint32_t kGeometryStreamDeclaration = 64;
constexpr uint32_t kGeometrySecondStream = 68;
constexpr uint32_t kGeometryDoubleBuffered = 72;
// sub_828BFC00's reads of the buffer objects and its globals.
constexpr uint32_t kVertexBufferStride = 12;   // lwz r7,12(r30)
constexpr uint32_t kVertexBufferHandle = 28;   // lwz r5,28(r30)
constexpr uint32_t kIndexBufferCount = 4;      // lwz r10,4(r27)
constexpr uint32_t kIndexBufferHandle = 12;    // lwz r4,12(r27)
constexpr uint32_t kPrimitiveTable = 0x82B0B4F4;      // lis r11,-32079; addi r11,r11,-19212
constexpr uint32_t kDeclarationCache = 0x831C22A8;    // -364(0x831C2414)
constexpr uint32_t kStreamObjectGlobal = 0x831C2414;  // stw r30,0(r29)

// One geometry draw: the model and the geometry index (sub_828C42F0's r3, r4).
using Geometry = std::pair<uint32_t, uint32_t>;

// sub_828BFC00's arguments for one geometry.
struct IndexedDraw {
  uint32_t primitive = 0, declaration = 0, vertex_buffer = 0, index_buffer = 0, count = 0;
  uint32_t second_stream = 0;
  bool operator==(const IndexedDraw&) const = default;
};

// Calls fn(model, geometry) for every geometry sub_828CC1A0 draws, in its order.
template <typename Fn>
void Walk(uint8_t* base, uint32_t drawable, uint32_t lod, int32_t bucket, uint32_t mask,
          Fn&& fn) {
  const uint32_t list = REX_LOAD_U32(drawable + kModelListsOffset + lod * 4);
  const int32_t models = int32_t(REX_LOAD_U16(list + kListCountOffset));
  for (int32_t m = models - 1; m >= 0; --m) {
    if (mask) {
      const uint32_t words = REX_LOAD_U32(mask);
      const uint32_t word = REX_LOAD_U32(words + uint32_t(m >> 5) * 4);
      if (!(word & (1u << (uint32_t(m) & 31)))) continue;
    }
    const uint32_t model = REX_LOAD_U32(REX_LOAD_U32(list) + uint32_t(m) * 4);
    const int32_t geometries = int32_t(REX_LOAD_U16(model + kModelGeometryCountOffset));
    for (int32_t g = geometries - 1; g >= 0; --g) {
      if (bucket != -1) {
        const uint32_t indices = REX_LOAD_U32(model + kModelShaderIndicesOffset);
        const uint32_t shader_index = REX_LOAD_U16(indices + uint32_t(g) * 2);
        const uint32_t shaders =
            REX_LOAD_U32(REX_LOAD_U32(drawable + kDrawableShaderGroupOffset) + 8);
        const uint32_t shader = REX_LOAD_U32(shaders + shader_index * 4);
        if (int32_t(REX_LOAD_U8(shader + kShaderBucketOffset)) != bucket) continue;
      }
      fn(model, uint32_t(g));
    }
  }
}

// The indexed draw geometry g of model makes, when it is a grmGeometryQB.
bool DecodeGeometry(uint8_t* base, uint32_t model, uint32_t g, IndexedDraw& out) {
  const uint32_t geometry =
      REX_LOAD_U32(REX_LOAD_U32(model + kModelGeometriesOffset) + g * 4);
  if (!geometry) return false;
  const uint32_t vtable = REX_LOAD_U32(geometry);
  if (!vtable || REX_LOAD_U32(vtable + 8) != kGeometryQBDraw) return false;
  const uint32_t index =
      REX_LOAD_U32(geometry + kGeometryDoubleBuffered) ? REX_LOAD_U32(kDoubleBufferIndexGlobal) : 0;
  out.second_stream = REX_LOAD_U32(geometry + kGeometrySecondStream);
  out.declaration = REX_LOAD_U32(geometry + (out.second_stream ? kGeometryStreamDeclaration
                                                              : kGeometryDeclaration));
  out.vertex_buffer = REX_LOAD_U32(geometry + kGeometryVertexBuffers + index * 4);
  out.index_buffer = REX_LOAD_U32(geometry + kGeometryIndexBuffers + index * 4);
  out.count = REX_LOAD_U32(geometry + kGeometryIndexCount);
  out.primitive = REX_LOAD_U16(geometry + kGeometryPrimitive);
  return true;
}

// Per thread, per sub_828CC1A0 call; folded into g_stats by Flush().
struct CallCounters {
  uint64_t geometries = 0, geometry_ticks = 0, capture_ticks = 0;
  uint64_t direct_draws = 0, fallback_draws = 0, batches = 0;  // modes 3-5
  uint64_t decoded = 0, undecoded = 0, decode_mismatches = 0;  // mode 2
  uint64_t casters_vertex_only = 0;
  uint64_t dirty_or[kDirtyWordCount] = {};
};
thread_local CallCounters g_call;
// Inside a shadow caster's sub_828CC1A0 on this thread (modes 1-3): only its
// geometry draws are measured (sub_828C42F0 also draws every material pass).
thread_local bool g_in_override = false;
// Inside one such geometry draw: its capture time is counted.
thread_local bool g_in_geometry = false;
// Mode 4 for the current sub_828CC1A0 call: its draws are marked.
thread_local bool g_mark_casters = false;
// Verify mode: the geometries the game's own code drew during one call, and
// the decoded draw the current geometry should make.
thread_local bool g_recording = false;
thread_local std::vector<Geometry> g_recorded;
thread_local bool g_expected_valid = false;
thread_local IndexedDraw g_expected;

struct Stats {
  std::mutex mutex;
  uint64_t window_begin = 0;
  uint64_t calls = 0, mismatched_calls = 0, logged = 0, logged_decode = 0;
  CallCounters sum;
};
Stats g_stats;

// Measures one geometry draw (all its game code, D3D calls and capture).
class GeometryScope {
 public:
  GeometryScope() : begin_(rex::chrono::Clock::QueryHostTickCount()) { g_in_geometry = true; }
  ~GeometryScope() {
    g_in_geometry = false;
    ++g_call.geometries;
    g_call.geometry_ticks += rex::chrono::Clock::QueryHostTickCount() - begin_;
  }
  GeometryScope(const GeometryScope&) = delete;
  GeometryScope& operator=(const GeometryScope&) = delete;

 private:
  uint64_t begin_;
};

void LogMismatch(const std::vector<Geometry>& native, const std::vector<Geometry>& game,
                 uint32_t drawable, uint32_t lod, int32_t bucket, uint32_t mask) {
  size_t first = 0;
  while (first < native.size() && first < game.size() && native[first] == game[first]) ++first;
  REXLOG_WARN(
      "gta4-native-draw-path: mismatch drawable={:08X} lod={} bucket={} mask={:08X} "
      "native={} game={} first-difference={} native-at={:08X}/{} game-at={:08X}/{}",
      drawable, lod, bucket, mask, native.size(), game.size(), first,
      first < native.size() ? native[first].first : 0,
      first < native.size() ? native[first].second : 0,
      first < game.size() ? game[first].first : 0, first < game.size() ? game[first].second : 0);
}

// Folds this call's counters into the totals; logs every 10 s.
void Flush(uint32_t mode, bool mismatch, const std::vector<Geometry>* native, uint32_t drawable,
           uint32_t lod, int32_t bucket, uint32_t mask) {
  CallCounters call = g_call;
  g_call = {};
  std::lock_guard lock(g_stats.mutex);
  ++g_stats.calls;
  CallCounters& sum = g_stats.sum;
  sum.geometries += call.geometries;
  sum.geometry_ticks += call.geometry_ticks;
  sum.capture_ticks += call.capture_ticks;
  sum.direct_draws += call.direct_draws;
  sum.fallback_draws += call.fallback_draws;
  sum.batches += call.batches;
  sum.decoded += call.decoded;
  sum.undecoded += call.undecoded;
  sum.decode_mismatches += call.decode_mismatches;
  sum.casters_vertex_only += call.casters_vertex_only;
  for (uint32_t word = 0; word < kDirtyWordCount; ++word) sum.dirty_or[word] |= call.dirty_or[word];
  if (mismatch) {
    ++g_stats.mismatched_calls;
    if (native && g_stats.logged < 32) {
      ++g_stats.logged;
      LogMismatch(*native, g_recorded, drawable, lod, bucket, mask);
    }
  }
  const uint64_t now = rex::chrono::Clock::QueryHostTickCount();
  const uint64_t frequency = rex::chrono::Clock::QueryHostTickFrequency();
  if (!g_stats.window_begin) {
    g_stats.window_begin = now;
    return;
  }
  if (!frequency || now - g_stats.window_begin < frequency * 10) return;
  const double seconds = double(now - g_stats.window_begin) / double(frequency);
  const double geometries = double(sum.geometries);
  const double us_per_tick = 1e6 / double(frequency);
  const double geometry_us = geometries ? double(sum.geometry_ticks) * us_per_tick / geometries : 0;
  const double capture_us = geometries ? double(sum.capture_ticks) * us_per_tick / geometries : 0;
  REXLOG_INFO(
      "gta4-native-draw-path: mode={} calls/s={:.1f} geometries/s={:.1f} "
      "us/geometry={:.2f} capture-us/geometry={:.2f} ms/s={:.1f} capture-ms/s={:.1f} "
      "mismatched-calls={} decoded={} undecoded={} decode-mismatches={} direct={} fallback={} "
      "batches={} "
      "vertex-only-casters={:.1f}% dirty-or={:016X},{:016X},{:016X},{:016X},{:016X}",
      mode, g_stats.calls / seconds, geometries / seconds, geometry_us, capture_us,
      double(sum.geometry_ticks) * us_per_tick / 1000.0 / seconds,
      double(sum.capture_ticks) * us_per_tick / 1000.0 / seconds, g_stats.mismatched_calls,
      sum.decoded, sum.undecoded, sum.decode_mismatches, sum.direct_draws, sum.fallback_draws,
      sum.batches,
      geometries ? 100.0 * double(sum.casters_vertex_only) / geometries : 0.0, sum.dirty_or[0],
      sum.dirty_or[1], sum.dirty_or[2], sum.dirty_or[3], sum.dirty_or[4]);
  g_stats.window_begin = now;
  g_stats.calls = g_stats.mismatched_calls = 0;
  g_stats.sum = {};
}

// Mode 5: the device's vertex input as sub_828BFC00 leaves it after the last
// batched draw, through the real D3D hooks (their commands match what the
// capture already applied, so they change nothing there).
struct LastInput {
  uint32_t declaration = 0, vertex_buffer = 0, index_buffer = 0;
};
void SyncDevice(PPCContext& ctx, uint8_t* base, uint32_t device, const LastInput& last) {
  if (last.declaration && last.declaration != REX_LOAD_U32(kDeclarationCache)) {
    REX_STORE_U32(kDeclarationCache, last.declaration);
    ctx.r3.u64 = device;
    ctx.r4.u64 = REX_LOAD_U32(last.declaration);
    sub_82A42930(ctx, base);
  }
  ctx.r3.u64 = device;
  ctx.r4.u64 = REX_LOAD_U32(last.index_buffer + kIndexBufferHandle);
  sub_82A3B7B0(ctx, base);
  REX_STORE_U32(kStreamObjectGlobal, last.vertex_buffer);
  ctx.r3.u64 = device;
  ctx.r4.u64 = 0;
  ctx.r5.u64 = REX_LOAD_U32(last.vertex_buffer + kVertexBufferHandle);
  ctx.r6.u64 = 0;
  ctx.r7.u64 = REX_LOAD_U32(last.vertex_buffer + kVertexBufferStride);
  ctx.r8.u64 = 1;
  sub_82A3B690(ctx, base);
}

// Mode 5's walk: one-stream grmGeometryQB geometries batched, others drawn
// through sub_828C42F0 after the pending batch.
void BatchedWalk(PPCContext& ctx, uint8_t* base, uint32_t drawable, uint32_t lod,
                 int32_t bucket, uint32_t mask) {
  using rex::graphics::gta4_native::kShadowBatchCapacity;
  using rex::graphics::gta4_native::ShadowBatchEntry;
  const uint32_t device = REX_LOAD_U32(kDeviceGlobal);
  ShadowBatchEntry entries[kShadowBatchCapacity];
  uint32_t count = 0;
  LastInput last;
  const auto flush = [&]() {
    if (!count) return;
    const uint64_t begin = rex::chrono::Clock::QueryHostTickCount();
    SubmitShadowBatch(base, device, entries, count, kDrawGeometryReturn);
    SyncDevice(ctx, base, device, last);
    const uint64_t elapsed = rex::chrono::Clock::QueryHostTickCount() - begin;
    g_call.capture_ticks += elapsed;
    g_call.geometry_ticks += elapsed;
    ++g_call.batches;
    count = 0;
  };
  Walk(base, drawable, lod, bucket, mask, [&](uint32_t model, uint32_t g) {
    IndexedDraw draw;
    if (device && DecodeGeometry(base, model, g, draw) && !draw.second_stream &&
        draw.declaration && draw.vertex_buffer && draw.index_buffer) {
      const uint64_t begin = rex::chrono::Clock::QueryHostTickCount();
      ShadowBatchEntry& entry = entries[count++];
      entry.declaration = REX_LOAD_U32(draw.declaration);
      entry.vertex_buffer = REX_LOAD_U32(draw.vertex_buffer + kVertexBufferHandle);
      entry.stride = REX_LOAD_U32(draw.vertex_buffer + kVertexBufferStride);
      entry.index_buffer = REX_LOAD_U32(draw.index_buffer + kIndexBufferHandle);
      const int32_t available = int32_t(REX_LOAD_U32(draw.index_buffer + kIndexBufferCount));
      int32_t indices = int32_t(draw.count);
      if (indices == 0 || indices > available) indices = available;
      entry.index_count = uint32_t(indices);
      entry.primitive_type = REX_LOAD_U32(kPrimitiveTable + draw.primitive * 4);
      last = {draw.declaration, draw.vertex_buffer, draw.index_buffer};
      ++g_call.geometries;
      ++g_call.direct_draws;
      g_call.geometry_ticks += rex::chrono::Clock::QueryHostTickCount() - begin;
      if (count == kShadowBatchCapacity) flush();
      return;
    }
    flush();
    ++g_call.fallback_draws;
    ctx.r3.u64 = model;
    ctx.r4.u64 = g;
    ctx.lr = kDrawGeometryReturn;
    sub_828C42F0(ctx, base);  // its hook measures the geometry
  });
  flush();
}

}  // namespace

void OverrideDraw(PPCContext& ctx, uint8_t* base) {
  const uint32_t mode = REXCVAR_GET(gta4_native_draw_path);
  if (mode == 0 || g_recording || g_in_override) {
    __imp__sub_828CC1A0(ctx, base);
    return;
  }
  struct OverrideScope {
    explicit OverrideScope(bool mark) {
      g_in_override = true;
      g_mark_casters = mark;
    }
    ~OverrideScope() {
      g_in_override = false;
      g_mark_casters = false;
    }
  } override_scope(mode >= 4);
  const uint32_t drawable = ctx.r3.u32;
  const uint32_t matrix = ctx.r4.u32;
  const uint32_t lod = ctx.r5.u32;
  const int32_t bucket = ctx.r6.s32;
  const uint32_t mask = ctx.r7.u32;

  if (mode == 2) {
    std::vector<Geometry> native;
    Walk(base, drawable, lod, bucket, mask,
         [&native](uint32_t model, uint32_t geometry) { native.emplace_back(model, geometry); });
    g_recorded.clear();
    g_recording = true;
    __imp__sub_828CC1A0(ctx, base);
    g_recording = false;
    g_expected_valid = false;
    Flush(mode, native != g_recorded, &native, drawable, lod, bucket, mask);
    return;
  }

  // Modes 1 and 3: the native loop. Guest nonvolatile registers are untouched
  // here and preserved by the callees, as the caller expects.
  ctx.r3.u64 = REX_LOAD_U32(kMatrixStateGlobal);
  ctx.r4.u64 = matrix;
  ctx.lr = kSetMatrixReturn;
  sub_828BD250(ctx, base);
  if (mode == 5 && ShadowBatchAllowed()) {
    BatchedWalk(ctx, base, drawable, lod, bucket, mask);
    Flush(mode, false, nullptr, drawable, lod, bucket, mask);
    return;
  }
  Walk(base, drawable, lod, bucket, mask, [&ctx, base, mode](uint32_t model, uint32_t g) {
    IndexedDraw draw;
    if (mode >= 3 && DecodeGeometry(base, model, g, draw) && !draw.second_stream) {
      GeometryScope scope;
      ++g_call.direct_draws;
      ctx.r3.u64 = draw.primitive;
      ctx.r4.u64 = draw.declaration;
      ctx.r5.u64 = draw.vertex_buffer;
      ctx.r6.u64 = draw.index_buffer;
      ctx.r7.u64 = draw.count;
      ctx.lr = kIndexedDrawReturn;
      sub_828BFC00(ctx, base);
      return;
    }
    if (mode >= 3) ++g_call.fallback_draws;
    ctx.r3.u64 = model;
    ctx.r4.u64 = g;
    ctx.lr = kDrawGeometryReturn;
    sub_828C42F0(ctx, base);  // its hook measures the geometry
  });
  Flush(mode, false, nullptr, drawable, lod, bucket, mask);
}

bool MarkShadowCaster() { return g_in_geometry && g_mark_casters; }

uint64_t CaptureBegin() {
  return g_in_geometry ? rex::chrono::Clock::QueryHostTickCount() : 0;
}

void CaptureEnd(uint64_t begin) {
  if (begin) g_call.capture_ticks += rex::chrono::Clock::QueryHostTickCount() - begin;
}

void NoteIndexedDraw(uint32_t primitive, uint32_t declaration, uint32_t vertex_buffer,
                     uint32_t index_buffer, uint32_t count) {
  if (!g_recording || !g_expected_valid) return;
  g_expected_valid = false;
  const IndexedDraw seen{primitive, declaration, vertex_buffer, index_buffer, count,
                         g_expected.second_stream};
  if (seen == g_expected) return;
  ++g_call.decode_mismatches;
  std::lock_guard lock(g_stats.mutex);
  if (g_stats.logged_decode < 32) {
    ++g_stats.logged_decode;
    REXLOG_WARN(
        "gta4-native-draw-path: decode-mismatch primitive={}/{} declaration={:08X}/{:08X} "
        "vertex-buffer={:08X}/{:08X} index-buffer={:08X}/{:08X} count={}/{} (decoded/game)",
        g_expected.primitive, primitive, g_expected.declaration, declaration,
        g_expected.vertex_buffer, vertex_buffer, g_expected.index_buffer, index_buffer,
        g_expected.count, count);
  }
}

}  // namespace gta4::native_draw_path

// One geometry draw: measured in modes 1-3; in verify mode also recorded, its
// decoded draw set up for NoteIndexedDraw, and the device's dirty words read.
extern "C" void sub_828C42F0(PPCContext& ctx, uint8_t* base) {
  gta4::draw_census::ScopedEvalPart split_part(gta4::draw_census::kEvalGeometry);
  namespace ndp = gta4::native_draw_path;
  if (!ndp::g_in_override) {
    __imp__sub_828C42F0(ctx, base);
    return;
  }
  if (ndp::g_recording) {
    ndp::g_recorded.emplace_back(ctx.r3.u32, ctx.r4.u32);
    if (ndp::DecodeGeometry(base, ctx.r3.u32, ctx.r4.u32, ndp::g_expected)) {
      ++ndp::g_call.decoded;
      ndp::g_expected_valid = true;
    } else {
      ++ndp::g_call.undecoded;
      ndp::g_expected_valid = false;
    }
    if (const uint32_t device = REX_LOAD_U32(ndp::kDeviceGlobal)) {
      bool vertex_only = true;
      for (uint32_t word = 0; word < ndp::kDirtyWordCount; ++word) {
        const uint64_t bits = REX_LOAD_U64(device + word * 8);
        ndp::g_call.dirty_or[word] |= bits;
        if (word && bits) vertex_only = false;
      }
      if (vertex_only) ++ndp::g_call.casters_vertex_only;
    }
  }
  ndp::GeometryScope scope;
  __imp__sub_828C42F0(ctx, base);
}
