#include <cstdint>
#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <rex/cvar.h>
#include <rex/logging.h>

#include <rex/chrono/clock.h>
#include <rex/audio/handoff_trace.h>
#include <rex/system/kernel_state.h>
#include <rex/memory.h>
#include <rex/diagnostics/gta4_transition.h>
#include <rex/thread.h>

#include <rex/graphics/gta4_native/sun_shadow_skip.h>

#include "gta4_draw_census.h"
#include "gta4_init.h"
#include "gta4_gpu_pass_context.h"
#include "gta4_native_draw_path.h"

namespace {

constexpr uint32_t kLoadingActiveGlobal = 0x831D5335;
constexpr uint32_t kLoadingReadyGlobal = 0x831D5336;
constexpr uint32_t kLoadingCompleteGlobal = 0x831D5337;
constexpr uint32_t kLoadingScreenIndexGlobal = 0x831D5340;
constexpr uint32_t kLoadingAudioGateGlobal = 0x831D5348;
constexpr uint32_t kFrontendStoredStateGlobal = 0x82BFA13C;
// Python-derived from `lis r11,-32076; addi r11,r11,-29864` in the generated
// sub_821BB3D8 body. Selector and cursor are fields +20 and +28.
constexpr uint32_t kCommandArenaStateGlobal = 0x82B38B58;
constexpr uint32_t kCommandArenaSelectorOffset = 20;
constexpr uint32_t kCommandArenaCursorOffset = 28;

thread_local uint32_t g_world_activation_depth = 0;
std::atomic<uint64_t> g_command_arena_generation{0};

uint64_t ReadLoadingStateBits(uint8_t* base) {
  uint64_t bits = REX_LOAD_U8(kLoadingReadyGlobal);
  bits |= uint64_t{REX_LOAD_U8(kLoadingCompleteGlobal)} << 8;
  bits |= uint64_t{REX_LOAD_U8(kLoadingAudioGateGlobal)} << 16;
  return bits;
}

}  // namespace

extern "C" void sub_82144188(PPCContext& ctx, uint8_t* base) {
  rex::diagnostics::gta4_transition::NoteLoadingTick(
      0x82144188, static_cast<uint32_t>(ctx.lr),
      REX_LOAD_U8(kLoadingActiveGlobal) != 0,
      REX_LOAD_U32(kLoadingScreenIndexGlobal), ReadLoadingStateBits(base));
  rex::audio::handoff::Loading(0x82144188,uint32_t(ctx.lr),REX_LOAD_U8(kLoadingActiveGlobal)!=0,REX_LOAD_U32(kLoadingScreenIndexGlobal),ReadLoadingStateBits(base));
  __imp__sub_82144188(ctx, base);
  rex::audio::handoff::Loading(0x82144188,uint32_t(ctx.lr),REX_LOAD_U8(kLoadingActiveGlobal)!=0,REX_LOAD_U32(kLoadingScreenIndexGlobal),ReadLoadingStateBits(base));
  rex::diagnostics::gta4_transition::NoteLoadingTick(
      0x82144188, static_cast<uint32_t>(ctx.lr),
      REX_LOAD_U8(kLoadingActiveGlobal) != 0,
      REX_LOAD_U32(kLoadingScreenIndexGlobal), ReadLoadingStateBits(base));
}

extern "C" void sub_8214B640(PPCContext& ctx, uint8_t* base) {
  const uint32_t caller = static_cast<uint32_t>(ctx.lr);
  const uint32_t stored_state = REX_LOAD_U32(kFrontendStoredStateGlobal);
  rex::diagnostics::gta4_transition::NoteStateDispatch(
      true, 0x8214B640, caller, stored_state);
  __imp__sub_8214B640(ctx, base);
  rex::diagnostics::gta4_transition::NoteStateDispatch(
      false, 0x8214B640, caller, REX_LOAD_U32(kFrontendStoredStateGlobal),
      stored_state);
}

extern "C" void sub_82141F00(PPCContext& ctx, uint8_t* base) {
  rex::audio::handoff::Span handoff_world("world-activation",0x82141F00,ctx.lr,ctx.r3.u32);
  rex::audio::handoff::Record("world",0x82141F00,{ctx.lr,ctx.r3.u32},"begin");
  const uint32_t caller = static_cast<uint32_t>(ctx.lr);
  const uint64_t arguments = uint64_t{ctx.r3.u32} |
                             (uint64_t{ctx.r4.u32} << 32);
  rex::diagnostics::gta4_transition::NoteWorldActivationBegin(
      0x82141F00, caller, arguments);
  ++g_world_activation_depth;
  __imp__sub_82141F00(ctx, base);
  --g_world_activation_depth;
  rex::audio::handoff::Record("world",0x82141F00,{ctx.lr,ctx.r3.u32},"end");
  rex::diagnostics::gta4_transition::NoteWorldActivationEnd(
      0x82141F00, caller, ctx.r3.u64);
}

extern "C" void sub_82145770(PPCContext& ctx, uint8_t* base) {
  const uint32_t caller = static_cast<uint32_t>(ctx.lr);
  const uint64_t argument = ctx.r3.u64;
  const bool is_world_entry_teardown =
      g_world_activation_depth != 0 && (ctx.r3.u32 & 0xFF) == 0;
  if (is_world_entry_teardown) {
    rex::diagnostics::gta4_transition::NoteLoadingTeardown(
        true, 0x82145770, caller, argument);
  }
  rex::audio::handoff::Span handoff_teardown("loading-teardown",0x82145770,caller,argument);
  __imp__sub_82145770(ctx, base);
  if (is_world_entry_teardown) {
    rex::diagnostics::gta4_transition::NoteLoadingTeardown(
        false, 0x82145770, caller, argument);
  }
}

extern "C" void sub_821BB3D8(PPCContext& ctx, uint8_t* base) {
  const uint32_t requested_size = ctx.r3.u32;
  const uint32_t caller = static_cast<uint32_t>(ctx.lr);
  const uint32_t selector_before =
      REX_LOAD_U32(kCommandArenaStateGlobal + kCommandArenaSelectorOffset);
  const uint32_t cursor_before =
      REX_LOAD_U32(kCommandArenaStateGlobal + kCommandArenaCursorOffset);
  const uint32_t base_before = selector_before < 2
                                   ? REX_LOAD_U32(kCommandArenaStateGlobal +
                                                  selector_before * sizeof(uint32_t))
                                   : 0;
  const uint64_t begin_tick = rex::chrono::Clock::QueryHostTickCount();
  rex::diagnostics::gta4_transition::Record(
      rex::diagnostics::gta4_transition::EventSource::kGuest,
      rex::diagnostics::gta4_transition::EventType::kCommandArenaAllocateBegin,
      0x821BB3D8, caller, 0,
      rex::diagnostics::gta4_transition::kFlagBefore,
      (uint64_t{selector_before} << 32) | requested_size,
      (uint64_t{base_before} << 32) | cursor_before,
      g_command_arena_generation.load(std::memory_order_relaxed));

  __imp__sub_821BB3D8(ctx, base);

  const uint32_t returned_pointer = ctx.r3.u32;
  const uint32_t selector_after =
      REX_LOAD_U32(kCommandArenaStateGlobal + kCommandArenaSelectorOffset);
  const uint32_t cursor_after =
      REX_LOAD_U32(kCommandArenaStateGlobal + kCommandArenaCursorOffset);
  const bool wrapped = selector_after != selector_before || cursor_after < cursor_before;
  const uint64_t generation =
      wrapped ? g_command_arena_generation.fetch_add(1, std::memory_order_relaxed) + 1
              : g_command_arena_generation.load(std::memory_order_relaxed);
  const uint64_t elapsed =
      rex::chrono::Clock::QueryHostTickCount() - begin_tick;
  rex::diagnostics::gta4_transition::Record(
      rex::diagnostics::gta4_transition::EventSource::kGuest,
      rex::diagnostics::gta4_transition::EventType::kCommandArenaAllocateEnd,
      0x821BB3D8, caller, 0,
      wrapped ? rex::diagnostics::gta4_transition::kFlagStateChanged
              : rex::diagnostics::gta4_transition::kFlagAfter,
      (uint64_t{selector_after} << 32) | returned_pointer,
      (uint64_t{cursor_before} << 32) | cursor_after,
      (generation << 32) | uint32_t(elapsed));
}

REXCVAR_DEFINE_BOOL(gta4_draw_list_census, false, "GTA IV/Diagnostics",
                    "Log, per render phase, the time its draw lists take and which "
                    "draw commands (DC classes) they run (on in a Debug Log)");

namespace {

std::optional<uint32_t> ReadGuestWordChecked(uint8_t* base, uint32_t address) {
  auto* kernel=REX_KERNEL_STATE();auto* memory=kernel?kernel->memory():nullptr;
  auto* heap=memory?memory->LookupHeap(address):nullptr;
  if(!base||!heap||address>UINT32_MAX-3||heap!=memory->LookupHeap(address+3))return {};
  const auto access=heap->QueryRangeAccess(address,address+3);
  using rex::memory::PageAccess;
  if(access!=PageAccess::kReadOnly&&access!=PageAccess::kReadWrite&&
     access!=PageAccess::kExecuteReadOnly&&access!=PageAccess::kExecuteReadWrite)return {};
  return REX_LOAD_U32(address);
}

// Draw-list census (gta4_draw_list_census). Before a list runs, its DCs are
// walked as sub_821BB2D0 walks them (header word +4: size = (word >> 3) &
// 0x7FF0, id = word >> 18; the DC whose id is the end token is the last) and
// counted by vtable; the run is timed and the draws it submitted counted.
// Every 10 s it logs, per retail phase, lists/DCs/draws/ms per second, then
// the DC classes of the shadow and reflection phases with their Execute
// (vtable slot 1) address, which tells draw DCs from state DCs.
namespace census {
constexpr uint32_t kPhases = 40;
constexpr uint32_t kMaximumWalk = 8192;
struct Phase { uint64_t lists = 0, dcs = 0, draws = 0, ticks = 0, unwalked = 0; };
struct Pending { uint32_t phase = UINT32_MAX; std::vector<uint32_t> vtables; bool walked = false; };
std::mutex mutex;
std::array<Phase, kPhases + 1> phases{};  // [kPhases]: phase unknown
std::unordered_map<uint64_t, uint64_t> classes;  // phase << 32 | vtable -> DCs
// Retail phase of the list running on this thread (UINT32_MAX outside one).
thread_local uint32_t current_phase = UINT32_MAX;
struct DrawKey {
  uint32_t phase, path, override_shader, caller;
  bool operator==(const DrawKey&) const = default;
};
struct DrawKeyHash {
  size_t operator()(const DrawKey& k) const {
    return (size_t(k.phase) * 0x9E3779B1u) ^ (size_t(k.path) << 7) ^ k.override_shader ^
           (size_t(k.caller) << 3);
  }
};
std::unordered_map<DrawKey, uint64_t, DrawKeyHash> model_draws;  // path 0/1, 2 = override set
// Phase 26 (~7 ms a frame, no draws) runs CInsertEndFenceDC (vf1 0x821BCE00,
// the frame's end fence: 0x828BFEA8 -> 0x82A49AB8) and a generic callback
// (T_CB_Generic_NoArgs, vf1 0x821FC590 calls the function at dc + 8). Both are
// timed, the callbacks per phase and target, to tell a wait from work.
struct TimedCalls {
  uint64_t calls = 0, ticks = 0;
};
TimedCalls end_fence;
std::unordered_map<uint64_t, TimedCalls> callbacks;  // phase << 32 | target
// Material evaluations per kind (rigid, posed) and phase; keys are the
// distinct (material, model, mesh index) seen in the window.
struct MaterialEvals {
  uint64_t calls = 0, ticks = 0, draws = 0, commands = 0;
  std::unordered_set<uint64_t> keys;
};
std::array<std::array<MaterialEvals, kPhases + 1>, 2> material_evals{};
struct MaterialSplit {
  uint64_t evals = 0, total = 0;
  uint64_t ticks[gta4::draw_census::kEvalPartCount] = {};
  uint64_t calls[gta4::draw_census::kEvalPartCount] = {};
};
std::array<std::array<MaterialSplit, kPhases + 1>, 2> material_splits{};
uint64_t window_begin = 0;

Pending Walk(uint8_t* base, uint32_t arena, uint32_t offset, uint32_t end_token, uint32_t ordinal,
             uint32_t r13) {
  Pending pending;
  const auto read = [base](uint32_t address) { return ReadGuestWordChecked(base, address); };
  const auto origin = rex::graphics::gta4_native::DecodeExecutedGpuDrawList(
      arena, offset, end_token, ordinal, r13, read);
  if (origin.attributed()) pending.phase = origin.retail_phase;
  const auto selector = read(arena + 16);
  if (!selector || *selector > 1) return pending;
  const auto page = read(arena + *selector * 4);
  if (!page || !*page) return pending;
  uint32_t cursor = offset;
  for (uint32_t count = 0; count < kMaximumWalk; ++count) {
    if (cursor > rex::graphics::gta4_native::kRetailCommandArenaCapacity - 8) return pending;
    const auto vtable = read(*page + cursor);
    const auto word = read(*page + cursor + 4);
    if (!vtable || !word) return pending;
    pending.vtables.push_back(*vtable);
    if ((*word >> 18) == end_token) { pending.walked = true; return pending; }
    const uint32_t size = (*word >> 3) & 0x7FF0;
    if (!size) return pending;
    cursor += size;
  }
  return pending;
}

void Record(uint8_t* base, const Pending& pending, uint64_t draws, uint64_t ticks) {
  std::lock_guard lock(mutex);
  const uint32_t slot = pending.phase < kPhases ? pending.phase : kPhases;
  Phase& phase = phases[slot];
  ++phase.lists;
  phase.dcs += pending.vtables.size();
  phase.draws += draws;
  phase.ticks += ticks;
  if (!pending.walked) ++phase.unwalked;
  for (const uint32_t vtable : pending.vtables) ++classes[(uint64_t{slot} << 32) | vtable];
  const uint64_t now = rex::chrono::Clock::QueryHostTickCount();
  const uint64_t frequency = rex::chrono::Clock::QueryHostTickFrequency();
  if (!window_begin) { window_begin = now; return; }
  if (!frequency || now - window_begin < frequency * 10) return;
  const double seconds = double(now - window_begin) / double(frequency);
  window_begin = now;
  for (uint32_t index = 0; index <= kPhases; ++index) {
    const Phase& p = phases[index];
    if (!p.lists) continue;
    REXLOG_INFO("gta4-dl-census: phase={}({}) lists/s={:.1f} dcs/s={:.0f} draws/s={:.0f} "
                "ms/s={:.1f} unwalked={}",
                index == kPhases ? -1 : int(index),
                index == kPhases ? "unknown" : rex::graphics::gta4_native::RetailGpuPassName(index),
                p.lists / seconds, p.dcs / seconds, p.draws / seconds,
                1000.0 * double(p.ticks) / double(frequency) / seconds, p.unwalked);
  }
  // Shadow (21), reflections (17, 19, 20, 36) and phase 26 (no draws, yet
  // ~7.6 ms a frame in run15: work or a wait?): their top DC classes.
  for (const uint32_t wanted : {21u, 17u, 19u, 20u, 36u, 26u}) {
    std::vector<std::pair<uint64_t, uint32_t>> top;
    for (const auto& [key, count] : classes)
      if ((key >> 32) == wanted) top.emplace_back(count, uint32_t(key));
    std::sort(top.rbegin(), top.rend());
    if (top.size() > 24) top.resize(24);
    for (const auto& [count, vtable] : top) {
      const auto execute = ReadGuestWordChecked(base, vtable + 4);
      REXLOG_INFO("gta4-dl-census: phase={} dc-vtable={:08X} execute={:08X} dcs/s={:.1f}",
                  wanted, vtable, execute.value_or(0), count / seconds);
    }
  }
  // Model draw paths and override shader sets per phase.
  // (Not "draws": that is this function's parameter.)
  std::vector<std::pair<uint64_t, DrawKey>> draw_paths;
  for (const auto& [key, count] : model_draws) draw_paths.emplace_back(count, key);
  std::sort(draw_paths.rbegin(), draw_paths.rend(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
  if (draw_paths.size() > 40) draw_paths.resize(40);
  for (const auto& [count, key] : draw_paths) {
    static const char* const kPath[] = {"normal(828D41A8)", "override(828CC1A0)", "override-set"};
    REXLOG_INFO("gta4-dl-census: draw-path phase={} path={} override={:08X} caller={:08X} "
                "per-s={:.1f}",
                key.phase == UINT32_MAX ? -1 : int(key.phase), kPath[key.path < 3 ? key.path : 0],
                key.override_shader, key.caller, count / seconds);
  }
  model_draws.clear();
  const double ms_per_tick = 1000.0 / double(frequency);
  REXLOG_INFO("gta4-dl-census: end-fence calls/s={:.1f} ms/s={:.1f}", end_fence.calls / seconds,
              double(end_fence.ticks) * ms_per_tick / seconds);
  std::vector<std::pair<uint64_t, uint64_t>> slowest;  // ticks, phase << 32 | target
  for (const auto& [key, timed] : callbacks) slowest.emplace_back(timed.ticks, key);
  std::sort(slowest.rbegin(), slowest.rend());
  if (slowest.size() > 12) slowest.resize(12);
  for (const auto& [ticks, key] : slowest) {
    const TimedCalls& timed = callbacks[key];
    const uint32_t phase = uint32_t(key >> 32);
    REXLOG_INFO("gta4-dl-census: callback phase={} target={:08X} calls/s={:.1f} ms/s={:.1f}",
                phase == UINT32_MAX ? -1 : int(phase), uint32_t(key), timed.calls / seconds,
                double(ticks) * ms_per_tick / seconds);
  }
  {
    uint64_t total_calls = 0, total_ticks = 0;
    for (uint32_t kind = 0; kind < 2; ++kind) {
      for (uint32_t index = 0; index <= kPhases; ++index) {
        const MaterialEvals& m = material_evals[kind][index];
        if (!m.calls) continue;
        total_calls += m.calls;
        total_ticks += m.ticks;
        REXLOG_INFO("gta4-dl-census: material-eval kind={} phase={}({}) calls/s={:.0f} "
                    "ms/s={:.1f} us/call={:.2f} draws/s={:.0f} state-cmds/s={:.0f} keys={} "
                    "calls/key={:.1f}",
                    kind ? "posed" : "rigid", index == kPhases ? -1 : int(index),
                    index == kPhases ? "unknown" : rex::graphics::gta4_native::RetailGpuPassName(index),
                    m.calls / seconds, double(m.ticks) * ms_per_tick / seconds,
                    1000.0 * double(m.ticks) * ms_per_tick / double(m.calls), m.draws / seconds,
                    double(m.commands - std::min(m.commands, m.draws)) / seconds, m.keys.size(),
                    double(m.calls) / double(std::max<size_t>(1, m.keys.size())));
      }
    }
    REXLOG_INFO("gta4-dl-census: material-eval total calls/s={:.0f} ms/s={:.1f}",
                total_calls / seconds, double(total_ticks) * ms_per_tick / seconds);
    for (auto& kind : material_evals)
      for (MaterialEvals& m : kind) m = {};
    namespace dc = gta4::draw_census;
    for (uint32_t kind = 0; kind < 2; ++kind) {
      for (uint32_t index = 0; index <= kPhases; ++index) {
        const MaterialSplit& m = material_splits[kind][index];
        if (!m.evals) continue;
        const double per = 1000.0 * ms_per_tick / double(m.evals);  // us per evaluation
        const auto us = [&](dc::EvalPart part) { return double(m.ticks[part]) * per; };
        const auto n = [&](dc::EvalPart part) { return double(m.calls[part]) / double(m.evals); };
        const double parts = us(dc::kEvalBegin) + us(dc::kEvalApply) + us(dc::kEvalGeometry) +
                             us(dc::kEvalEnd);
        REXLOG_INFO(
            "gta4-dl-census: material-eval split kind={} phase={}({}) sampled={} us/eval: "
            "total={:.2f} begin={:.2f} apply={:.2f} [states={:.2f} vs-bind={:.2f} "
            "ps-bind={:.2f} vs-const={:.2f} ps-const={:.2f} textures={:.2f}] geometry={:.2f} "
            "[d3d-draw={:.2f}] end={:.2f} rest={:.2f} | calls/eval: passes={:.2f} states={:.1f} "
            "vs-const={:.1f} ps-const={:.1f} textures={:.1f} draws={:.2f}",
            kind ? "posed" : "rigid", index == kPhases ? -1 : int(index),
            index == kPhases ? "unknown" : rex::graphics::gta4_native::RetailGpuPassName(index),
            m.evals, double(m.total) * per, us(dc::kEvalBegin), us(dc::kEvalApply),
            us(dc::kEvalRenderStates), us(dc::kEvalVertexBind), us(dc::kEvalPixelBind),
            us(dc::kEvalVertexConstants), us(dc::kEvalPixelConstants), us(dc::kEvalTextures),
            us(dc::kEvalGeometry), us(dc::kEvalD3DDraw), us(dc::kEvalEnd),
            double(m.total) * per - parts, n(dc::kEvalApply), n(dc::kEvalRenderStates),
            n(dc::kEvalVertexConstants), n(dc::kEvalPixelConstants), n(dc::kEvalTextures),
            n(dc::kEvalD3DDraw));
      }
    }
    for (auto& kind : material_splits)
      for (MaterialSplit& m : kind) m = {};
  }
  end_fence = {};
  callbacks.clear();
  phases = {};
  classes.clear();
}
}  // namespace census

}  // namespace

REXCVAR_DEFINE_BOOL(gta4_native_submit_batch, true, "GTA IV/Graphics/Native Renderer",
                    "While a draw list runs, send each draw's state commands (shaders, textures, "
                    "render states, vertex input) to the capture together with the draw, in one "
                    "call under one lock, instead of one call each");

extern "C" void sub_821BB2D0(PPCContext& ctx, uint8_t* base) {
  // This is the real deferred-DC execution boundary. The producer's phase
  // scope may have ended long before this list runs on the consuming thread.
  const gta4::gpu_pass::ScopedExecutedList gpu_pass_scope(
      ctx.r3.u32,ctx.r4.u32,ctx.r5.u32,ctx.r6.u32,ctx.r13.u32,
      [base](uint32_t address) { return ReadGuestWordChecked(base, address); });
  const gta4::gpu_pass::ScopedSubmitBatch submit_batch(REXCVAR_GET(gta4_native_submit_batch));
  const bool census_enabled = REXCVAR_GET(gta4_draw_list_census);
  census::Pending census_list;
  if (census_enabled)
    census_list = census::Walk(base, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r13.u32);
  const uint64_t census_draws = gta4::gpu_pass::submitted_draws;
  const uint32_t caller = static_cast<uint32_t>(ctx.lr);
  const uint32_t argument3 = ctx.r3.u32;
  const uint32_t argument4 = ctx.r4.u32;
  const uint32_t argument5 = ctx.r5.u32;
  const uint32_t argument6 = ctx.r6.u32;
  const uint64_t generation =
      g_command_arena_generation.load(std::memory_order_acquire);
  const uint64_t begin_tick = rex::chrono::Clock::QueryHostTickCount();
  rex::diagnostics::gta4_transition::Record(
      rex::diagnostics::gta4_transition::EventSource::kGuest,
      rex::diagnostics::gta4_transition::EventType::kCommandArenaConsumeBegin,
      0x821BB2D0, caller, 0,
      rex::diagnostics::gta4_transition::kFlagBefore,
      (uint64_t{argument3} << 32) | argument4,
      (uint64_t{argument5} << 32) | argument6,
      (generation << 32) | rex::thread::current_thread_system_id());

  const uint32_t census_previous_phase = census::current_phase;
  // The list's retail phase, always (a few guest reads): the reflection skip
  // and the capture's replay census go by it.
  uint32_t& shared_phase = rex::graphics::gta4_native::CurrentRetailPhase();
  const uint32_t shared_previous_phase = shared_phase;
  uint32_t list_phase = census_list.phase;
  if (!census_enabled) {
    const auto origin = rex::graphics::gta4_native::DecodeExecutedGpuDrawList(
        argument3, argument4, argument5, argument6, ctx.r13.u32,
        [base](uint32_t address) { return ReadGuestWordChecked(base, address); });
    list_phase = origin.attributed() ? origin.retail_phase : UINT32_MAX;
  }
  shared_phase = list_phase;
  if (census_enabled) census::current_phase = census_list.phase;
  __imp__sub_821BB2D0(ctx, base);
  shared_phase = shared_previous_phase;
  if (census_enabled) census::current_phase = census_previous_phase;

  const uint64_t elapsed =
      rex::chrono::Clock::QueryHostTickCount() - begin_tick;
  if (census_enabled)
    census::Record(base, census_list, gta4::gpu_pass::submitted_draws - census_draws, elapsed);
  rex::diagnostics::gta4_transition::Record(
      rex::diagnostics::gta4_transition::EventSource::kGuest,
      rex::diagnostics::gta4_transition::EventType::kCommandArenaConsumeEnd,
      0x821BB2D0, caller, 0,
      rex::diagnostics::gta4_transition::kFlagAfter, ctx.r3.u32, elapsed,
      (g_command_arena_generation.load(std::memory_order_acquire) << 32) |
          rex::thread::current_thread_system_id());
}

namespace {
std::array<char,80> HandoffGuestName(uint8_t* base,uint32_t address) {
  std::array<char,80> text{};
  auto* kernel=REX_KERNEL_STATE();auto* memory=kernel?kernel->memory():nullptr;
  auto* heap=memory?memory->LookupHeap(address):nullptr;
  if(!base||!heap||address>UINT32_MAX-79||heap!=memory->LookupHeap(address+79))return text;
  const auto access=heap->QueryRangeAccess(address,address+79);
  using rex::memory::PageAccess;
  if(access!=PageAccess::kReadOnly&&access!=PageAccess::kReadWrite&&access!=PageAccess::kExecuteReadOnly&&access!=PageAccess::kExecuteReadWrite)return text;
  for(size_t i=0;i+1<text.size();++i) {
    const auto ch=REX_LOAD_U8(address+uint32_t(i));if(!ch)break;
    if(ch<32||ch>=127)break;text[i]=char(ch);
  }
  return text;
}
}
extern "C" void sub_82526268(PPCContext& ctx,uint8_t* base) {
  if(!rex::audio::handoff::Enabled()){__imp__sub_82526268(ctx,base);return;}
  const auto caller=uint32_t(ctx.lr),object=ctx.r3.u32,nameptr=ctx.r4.u32,arg=ctx.r5.u32;
  const auto name=HandoffGuestName(base,nameptr);
  rex::audio::handoff::Span span("cutscene-prepare",0x82526268,caller,object);
  rex::audio::handoff::Record("cutscene",0x82526268,{caller,object,nameptr,arg,0},name.data());
  __imp__sub_82526268(ctx,base);
  rex::audio::handoff::Record("cutscene",0x82526268,{caller,object,nameptr,arg,1,ctx.r3.u32},name.data());
}
extern "C" void sub_82526578(PPCContext& ctx,uint8_t* base) {
  rex::audio::handoff::Span span("cutscene-blocking-prepare",0x82526578,ctx.lr,ctx.r4.u32);
  __imp__sub_82526578(ctx,base);
}
extern "C" void sub_82526058(PPCContext& ctx,uint8_t* base) {
  rex::audio::handoff::Span span("cutscene-stop",0x82526058,ctx.r3.u32,ctx.r4.u32);
  __imp__sub_82526058(ctx,base);
}

namespace gta4::draw_census {
bool Enabled() { return REXCVAR_GET(gta4_draw_list_census); }
void NoteModelDraw(uint32_t path, uint32_t override_shader, uint32_t caller) {
  std::lock_guard lock(census::mutex);
  ++census::model_draws[{census::current_phase, path, override_shader, caller}];
}
void NoteOverrideSet(uint32_t shader, uint32_t caller) {
  std::lock_guard lock(census::mutex);
  ++census::model_draws[{census::current_phase, 2, shader, caller}];
}
void NoteMaterialEval(uint32_t kind, uint32_t material, uint32_t model, uint32_t index,
                      uint64_t draws, uint64_t commands, uint64_t ticks) {
  const uint32_t phase = census::current_phase < census::kPhases ? census::current_phase
                                                                 : census::kPhases;
  std::lock_guard lock(census::mutex);
  census::MaterialEvals& m = census::material_evals[kind & 1][phase];
  ++m.calls;
  m.ticks += ticks;
  m.draws += draws;
  m.commands += commands;
  m.keys.insert((uint64_t{material} << 32) ^ (uint64_t{model} << 8) ^ index);
}
uint64_t SplitNow() { return rex::chrono::Clock::QueryHostTickCount(); }
void NoteMaterialEvalSplit(uint32_t kind, uint64_t total_ticks, const EvalSplit& split) {
  const uint32_t phase = census::current_phase < census::kPhases ? census::current_phase
                                                                 : census::kPhases;
  std::lock_guard lock(census::mutex);
  census::MaterialSplit& m = census::material_splits[kind & 1][phase];
  ++m.evals;
  m.total += total_ticks;
  for (uint32_t part = 0; part < kEvalPartCount; ++part) {
    m.ticks[part] += split.ticks[part];
    m.calls[part] += split.calls[part];
  }
}
}  // namespace gta4::draw_census

// Override path of the drawable draw (no per-material binding): census, then
// the game's code or the native draw path (gta4_native_draw_path).
// Material evaluation split: the pass's leaves (timing only).
extern "C" void sub_828DFF28(PPCContext& ctx, uint8_t* base) {
  gta4::draw_census::ScopedEvalPart part(gta4::draw_census::kEvalPixelBind);
  __imp__sub_828DFF28(ctx, base);
}
extern "C" void sub_828DFF50(PPCContext& ctx, uint8_t* base) {
  gta4::draw_census::ScopedEvalPart part(gta4::draw_census::kEvalVertexConstants);
  __imp__sub_828DFF50(ctx, base);
}
extern "C" void sub_828E01E0(PPCContext& ctx, uint8_t* base) {
  gta4::draw_census::ScopedEvalPart part(gta4::draw_census::kEvalPixelConstants);
  __imp__sub_828E01E0(ctx, base);
}
extern "C" void sub_828E02E8(PPCContext& ctx, uint8_t* base) {
  gta4::draw_census::ScopedEvalPart part(gta4::draw_census::kEvalRenderStates);
  __imp__sub_828E02E8(ctx, base);
}
extern "C" void sub_827BAEE0(PPCContext& ctx, uint8_t* base) {
  gta4::draw_census::ScopedEvalPart part(gta4::draw_census::kEvalEnd);
  __imp__sub_827BAEE0(ctx, base);
}

extern "C" void sub_828CC1A0(PPCContext& ctx, uint8_t* base) {
  if (gta4::SkipReflectionGeometry()) return;
  if (gta4::draw_census::Enabled())
    gta4::draw_census::NoteModelDraw(1, REX_LOAD_U32(gta4::draw_census::kOverrideShaderGlobal),
                                     uint32_t(ctx.lr));
  gta4::native_draw_path::OverrideDraw(ctx, base);
}

// Phase 26's commands, timed for the census (see census::end_fence).
extern "C" void sub_821BCE00(PPCContext& ctx, uint8_t* base) {
  if (!gta4::draw_census::Enabled()) {
    __imp__sub_821BCE00(ctx, base);
    return;
  }
  const uint64_t begin = rex::chrono::Clock::QueryHostTickCount();
  __imp__sub_821BCE00(ctx, base);
  const uint64_t elapsed = rex::chrono::Clock::QueryHostTickCount() - begin;
  std::lock_guard lock(census::mutex);
  ++census::end_fence.calls;
  census::end_fence.ticks += elapsed;
}

extern "C" void sub_821FC590(PPCContext& ctx, uint8_t* base) {
  if (!gta4::draw_census::Enabled()) {
    __imp__sub_821FC590(ctx, base);
    return;
  }
  const uint32_t target = REX_LOAD_U32(ctx.r3.u32 + 8);
  const uint32_t phase = census::current_phase;
  const uint64_t begin = rex::chrono::Clock::QueryHostTickCount();
  __imp__sub_821FC590(ctx, base);
  const uint64_t elapsed = rex::chrono::Clock::QueryHostTickCount() - begin;
  std::lock_guard lock(census::mutex);
  census::TimedCalls& timed = census::callbacks[(uint64_t{phase} << 32) | target];
  ++timed.calls;
  timed.ticks += elapsed;
}

// Sets RAGE's override shader (called through a generic callback command).
extern "C" void sub_821D5FF8(PPCContext& ctx, uint8_t* base) {
  if (gta4::draw_census::Enabled())
    gta4::draw_census::NoteOverrideSet(ctx.r3.u32, uint32_t(ctx.lr));
  __imp__sub_821D5FF8(ctx, base);
}
