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
}  // namespace gta4::draw_census

namespace gta4 {
// True while a water or environment reflection phase runs on a frame its
// interval drops (gta4_reflection_cpu_skip): the game's geometry draws for it
// (drawables, the override path, material evaluations) return at once.
bool SkipReflectionGeometry();
}  // namespace gta4
