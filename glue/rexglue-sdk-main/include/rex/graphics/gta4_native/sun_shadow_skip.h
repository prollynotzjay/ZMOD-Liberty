#pragma once
#include <atomic>
#include <cstdint>

namespace rex::graphics::gta4_native {
// The sun shadow interval (gta4_native_shadow_interval) as the capture applies
// it (SkipShadowCapture), published for the title hooks: the sun shadow map's
// depth surface, and whether the current frame keeps an earlier frame's map.
// With both, the hooks skip the game's own shadow caster draw commands, so the
// skipped frames save the render thread's time too, not only the GPU's.
// Defined in rexruntime (core/options.cpp): the renderer plugin and the title
// are separate libraries, and each would get its own copy of an inline variable.
std::atomic<uint32_t>& SunShadowDepthHandle();
std::atomic<bool>& SunShadowFrameSkipped();
}  // namespace rex::graphics::gta4_native
