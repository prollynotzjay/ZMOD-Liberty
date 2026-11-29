#pragma once
#include <atomic>
#include <cstdint>

namespace rex::graphics::gta4_native {
// The sun shadow interval (gta4_native_shadow_interval) as the capture applies
// it (SkipShadowCapture), published for the title hooks: the sun shadow map's
// depth surface, and whether the current frame keeps an earlier frame's map.
// With both, the hooks skip the game's own shadow caster draw commands, so the
// skipped frames save the render thread's time too, not only the GPU's.
inline std::atomic<uint32_t> sun_shadow_depth_handle{0};
inline std::atomic<bool> sun_shadow_frame_skipped{false};
}  // namespace rex::graphics::gta4_native
