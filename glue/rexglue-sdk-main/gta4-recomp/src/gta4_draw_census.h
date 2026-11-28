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
}  // namespace gta4::draw_census
