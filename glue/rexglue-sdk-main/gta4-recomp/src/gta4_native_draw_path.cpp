// Native draw path, stage 1 (docs/NATIVE_DRAW_PATH_PLAN.md, R4 first slice).
//
// sub_828CC1A0 draws a drawable while RAGE's override shader is set (the sun
// shadow pass): it sets the world matrix, then walks the LOD's models and
// their geometries and draws each geometry with no per-material binding. This
// file runs that walk natively, read straight from the generated code
// (gta4_recomp.71.cpp, sub_828CC1A0):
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
// gta4_native_draw_path:
//   0  off: the game's code (default).
//   1  native: the loop above; the matrix setter and the per-geometry draw are
//      still the game's (hooked) functions, so the captured draws are the same.
//   2  verify: the game's code draws; the native loop only lists the
//      geometries it would draw, and the two lists are compared. Mismatches
//      and a summary every 10 s are logged (gta4-native-draw-path:).
//      Also stage 2's first check: which device state changed before each
//      caster's draw. The device's dirty words (device + 8 * i, consumed and
//      cleared by every draw) are read when the geometry draw starts, so they
//      hold everything set since the previous draw: word 0 vertex constant
//      groups (c0-c15 are the world matrices), word 1 pixel constants, word 2
//      samplers and fixed state, word 3 texture fetches, word 4 booleans and
//      integers. If words 1-4 stay 0 across casters, a compact command that
//      carries only the matrices and the vertex input is enough.
//
// Stage 2 replaces sub_828C42F0's per-geometry D3D path with one compact
// command (matrices, declaration, buffers, index count); that is where the
// CPU time goes. Stage 1 proves the walk and the layouts first.

#include "gta4_native_draw_path.h"

#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

#include <rex/chrono/clock.h>
#include <rex/cvar.h>
#include <rex/logging.h>

#include "gta4_init.h"

REXCVAR_DEFINE_UINT32(gta4_native_draw_path, 0, "GTA IV/Graphics/Native Renderer",
                      "Native draw path stage 1, RAGE's override drawable draw (shadow "
                      "casters): 0 = the game's code, 1 = native loop, 2 = verify (the game "
                      "draws, the native loop is compared with it and mismatches are logged)")
    .range(0, 2);

namespace gta4::native_draw_path {
namespace {

// Addresses and offsets from the generated sub_828CC1A0.
constexpr uint32_t kMatrixStateGlobal = 0x831C2200;  // lis r11,-31972; lwz r3,8704(r11)
constexpr uint32_t kModelListsOffset = 16 * 4;      // (LOD + 16) * 4
constexpr uint32_t kListCountOffset = 4;            // u16
constexpr uint32_t kModelGeometryCountOffset = 26;  // u16
constexpr uint32_t kModelShaderIndicesOffset = 16;  // pointer to u16 per geometry
constexpr uint32_t kDrawableShaderGroupOffset = 8;  // +8 = shader array
constexpr uint32_t kShaderBucketOffset = 9;         // u8
// Return addresses of the original's two calls, for hooks that read the
// caller from the link register.
constexpr uint32_t kSetMatrixReturn = 0x828CC1C8;
constexpr uint32_t kDrawGeometryReturn = 0x828CC26C;
constexpr uint32_t kDeviceGlobal = 0x831C22A4;  // sub_828BFC00: lwz r3,8868(r31)
constexpr uint32_t kDirtyWordCount = 5;

// One geometry draw: the model and the geometry index (sub_828C42F0's r3, r4).
using Geometry = std::pair<uint32_t, uint32_t>;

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

// Verify mode: the geometries the game's own code drew during one call.
thread_local bool g_recording = false;
thread_local std::vector<Geometry> g_recorded;
// Dirty words seen at the casters' draws during one call (verify mode).
thread_local uint64_t g_dirty_or[kDirtyWordCount] = {};
thread_local uint64_t g_casters_vertex_only = 0;  // words 1-4 all 0

struct Stats {
  std::mutex mutex;
  uint64_t window_begin = 0;
  uint64_t calls = 0, geometries = 0, mismatched_calls = 0, logged = 0;
  uint64_t casters_vertex_only = 0;
  uint64_t dirty_or[kDirtyWordCount] = {};
};
Stats g_stats;

void NoteVerify(size_t geometries, bool mismatch, const std::vector<Geometry>& native,
                const std::vector<Geometry>& game, uint32_t drawable, uint32_t lod,
                int32_t bucket, uint32_t mask) {
  std::lock_guard lock(g_stats.mutex);
  ++g_stats.calls;
  g_stats.geometries += geometries;
  g_stats.casters_vertex_only += g_casters_vertex_only;
  for (uint32_t word = 0; word < kDirtyWordCount; ++word) g_stats.dirty_or[word] |= g_dirty_or[word];
  if (mismatch) {
    ++g_stats.mismatched_calls;
    if (g_stats.logged < 32) {
      ++g_stats.logged;
      size_t first = 0;
      while (first < native.size() && first < game.size() && native[first] == game[first])
        ++first;
      REXLOG_WARN(
          "gta4-native-draw-path: mismatch drawable={:08X} lod={} bucket={} mask={:08X} "
          "native={} game={} first-difference={} native-at={:08X}/{} game-at={:08X}/{}",
          drawable, lod, bucket, mask, native.size(), game.size(), first,
          first < native.size() ? native[first].first : 0,
          first < native.size() ? native[first].second : 0,
          first < game.size() ? game[first].first : 0,
          first < game.size() ? game[first].second : 0);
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
  REXLOG_INFO(
      "gta4-native-draw-path: verify calls/s={:.1f} geometries/s={:.1f} "
      "mismatched-calls={} vertex-only-casters={:.1f}% dirty-or={:016X},{:016X},{:016X},"
      "{:016X},{:016X}",
      g_stats.calls / seconds, g_stats.geometries / seconds, g_stats.mismatched_calls,
      g_stats.geometries ? 100.0 * double(g_stats.casters_vertex_only) / double(g_stats.geometries)
                         : 0.0,
      g_stats.dirty_or[0], g_stats.dirty_or[1], g_stats.dirty_or[2], g_stats.dirty_or[3],
      g_stats.dirty_or[4]);
  g_stats.window_begin = now;
  g_stats.calls = g_stats.geometries = g_stats.mismatched_calls = 0;
  g_stats.casters_vertex_only = 0;
  for (uint64_t& word : g_stats.dirty_or) word = 0;
}

}  // namespace

void OverrideDraw(PPCContext& ctx, uint8_t* base) {
  const uint32_t mode = REXCVAR_GET(gta4_native_draw_path);
  if (mode == 0 || g_recording) {
    __imp__sub_828CC1A0(ctx, base);
    return;
  }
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
    g_casters_vertex_only = 0;
    for (uint64_t& word : g_dirty_or) word = 0;
    g_recording = true;
    __imp__sub_828CC1A0(ctx, base);
    g_recording = false;
    NoteVerify(g_recorded.size(), native != g_recorded, native, g_recorded, drawable, lod,
               bucket, mask);
    return;
  }

  // mode 1: the native loop. Guest nonvolatile registers are untouched here
  // and preserved by the callees, as the caller expects.
  ctx.r3.u64 = REX_LOAD_U32(kMatrixStateGlobal);
  ctx.r4.u64 = matrix;
  ctx.lr = kSetMatrixReturn;
  sub_828BD250(ctx, base);
  Walk(base, drawable, lod, bucket, mask, [&ctx, base](uint32_t model, uint32_t geometry) {
    ctx.r3.u64 = model;
    ctx.r4.u64 = geometry;
    ctx.lr = kDrawGeometryReturn;
    sub_828C42F0(ctx, base);
  });
}

}  // namespace gta4::native_draw_path

// Verify mode: note each geometry the game's own sub_828CC1A0 draws.
extern "C" void sub_828C42F0(PPCContext& ctx, uint8_t* base) {
  namespace ndp = gta4::native_draw_path;
  if (ndp::g_recording) {
    ndp::g_recorded.emplace_back(ctx.r3.u32, ctx.r4.u32);
    // What was set since the previous draw (stage 2's check, see the top).
    if (const uint32_t device = REX_LOAD_U32(ndp::kDeviceGlobal)) {
      bool vertex_only = true;
      for (uint32_t word = 0; word < ndp::kDirtyWordCount; ++word) {
        const uint64_t bits = REX_LOAD_U64(device + word * 8);
        ndp::g_dirty_or[word] |= bits;
        if (word && bits) vertex_only = false;
      }
      if (vertex_only) ++ndp::g_casters_vertex_only;
    }
  }
  __imp__sub_828C42F0(ctx, base);
}
