#pragma once
#include <cstdint>

// Draw-list census extras (gta4_draw_list_census, Debug Log runs): which
// render phases set RAGE's override shader and which model draw path runs
// under it. Answers the open questions of docs/NATIVE_DRAW_PATH_PLAN.md R4.
namespace gta4::draw_census {
// Override shader global (sub_828C4078 returns it; sub_821D5FF8 sets it).
inline constexpr uint32_t kOverrideShaderGlobal = 0x831C2F54;
bool Enabled();
// path: 0 = normal drawable draw (sub_828D41A8), 1 = override path (sub_828CC1A0).
void NoteModelDraw(uint32_t path, uint32_t override_shader, uint32_t caller);
void NoteOverrideSet(uint32_t shader, uint32_t caller);
// One material evaluation (kind 0 = rigid sub_828C6620, 1 = posed sub_828C66E8):
// the game's shader setup and draw of one mesh group, timed inclusive of the
// capture of what it submits. Sizes the drawable-level native path (step 4).
void NoteMaterialEval(uint32_t kind, uint32_t material, uint32_t model, uint32_t index,
                      uint64_t draws, uint64_t commands, uint64_t ticks);

// Where a material evaluation's time goes (every 8th frame, census runs):
// sub_828C6620 / sub_828C66E8 begin the technique (sub_828C6568), apply each
// pass (sub_828C8F38: render states sub_828E02E8, program binds sub_828DFF00 /
// sub_828DFF28, constants sub_828DFF50 / sub_828E01E0, textures sub_828E0048),
// draw the geometry (sub_828C42F0, its D3D draw sub_82A3E348) and end the pass
// (sub_827BAEE0). Inclusive times: the leaves are inside apply or geometry.
enum EvalPart : uint32_t {
  kEvalBegin,
  kEvalApply,
  kEvalRenderStates,
  kEvalVertexBind,
  kEvalPixelBind,
  kEvalVertexConstants,
  kEvalPixelConstants,
  kEvalTextures,
  kEvalGeometry,
  kEvalD3DDraw,
  kEvalEnd,
  kEvalPartCount
};
struct EvalSplit {
  bool sampling = false;
  uint64_t ticks[kEvalPartCount] = {};
  uint32_t calls[kEvalPartCount] = {};
};
inline thread_local EvalSplit eval_split;
uint64_t SplitNow();
void NoteMaterialEvalSplit(uint32_t kind, uint64_t total_ticks, const EvalSplit& split);
class ScopedEvalPart {
 public:
  explicit ScopedEvalPart(EvalPart part) : part_(part) {
    if (eval_split.sampling) begin_ = SplitNow();
  }
  ~ScopedEvalPart() {
    if (!begin_ || !eval_split.sampling) return;
    eval_split.ticks[part_] += SplitNow() - begin_;
    ++eval_split.calls[part_];
  }
  ScopedEvalPart(const ScopedEvalPart&) = delete;
  ScopedEvalPart& operator=(const ScopedEvalPart&) = delete;

 private:
  EvalPart part_;
  uint64_t begin_ = 0;
};
}  // namespace gta4::draw_census

namespace gta4 {
// True while a water or environment reflection phase runs on a frame its
// interval drops (gta4_reflection_cpu_skip): the game's geometry draws for it
// (drawables, the override path, material evaluations) return at once.
bool SkipReflectionGeometry();
}  // namespace gta4
