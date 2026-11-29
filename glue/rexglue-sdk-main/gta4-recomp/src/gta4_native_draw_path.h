#pragma once
#include <cstdint>

struct PPCContext;

// Native draw path (docs/NATIVE_DRAW_PATH_PLAN.md), stage 1: RAGE's override
// drawable draw (sub_828CC1A0, the shadow casters' path) run natively.
namespace gta4::native_draw_path {
// Runs sub_828CC1A0 with ctx's arguments: the game's code, the native loop or
// both compared, depending on gta4_native_draw_path.
void OverrideDraw(PPCContext& ctx, uint8_t* base);
}  // namespace gta4::native_draw_path
