#include <rex/graphics/gta4_native/options.h>
#include <rex/graphics/gta4_native/sun_shadow_skip.h>

REXCVAR_DEFINE_BOOL(gta4_native_vector_fonts, true, "GTA IV/Graphics/Text",
                    "Replace stock compressed font atlases with licensed high-resolution atlases")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_BOOL(gta4_trace_vector_fonts, false, "GTA IV/Diagnostics",
                    "Log the native vector-font identification and replacement path")
    .debug_only();

REXCVAR_DEFINE_BOOL(gta4_native_spatial_aa, true, "GTA IV/Graphics/Anti-Aliasing",
                    "Legacy compatibility toggle for the native spatial edge resolve");

REXCVAR_DEFINE_BOOL(gta4_native_output_dither, true, "GTA IV/Graphics/Post-Processing",
                    "Apply stable display-space dithering to reduce output banding");

REXCVAR_DEFINE_BOOL(gta4_native_hdr_high_precision, true, "GTA IV/Graphics/HDR",
                    "Preserve the final display-ready resolve in FP16 while HDR is active");

REXCVAR_DEFINE_STRING(gta4_texture_filtering, "trilinear", "GTA IV/Graphics/Texture Filtering",
                      "Material texture filtering: bilinear or trilinear")
    .allowed({"bilinear", "trilinear"})
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_STRING(gta4_anisotropic_filtering, "1x", "GTA IV/Graphics/Texture Filtering",
                      "Material anisotropic filtering: 1x, 2x, 4x, 8x, or 16x")
    .allowed({"1x", "2x", "4x", "8x", "16x"})
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_STRING(gta4_native_msaa, "4x", "GTA IV/Graphics/Anti-Aliasing",
                      "Legacy deferred-scene multisampling compatibility setting")
    .allowed({"off", "original", "2x", "4x"})
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_STRING(
    gta4_native_light_overrides, "pair", "GTA IV/Graphics/Native Renderer",
    "Shader override selection: stock modules, legacy stage selection, or approved pipeline pairs")
    .allowed({"stock", "stage", "pair"})
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_BOOL(gta4_native_host_sun_shafts, false, "GTA IV/Graphics/Native Renderer",
                    "Legacy compatibility flag; sun shafts now follow gta4_modern_shaders");

REXCVAR_DEFINE_BOOL(gta4_native_host_fog, false, "GTA IV/Graphics/Native Renderer",
                    "Legacy compatibility flag; fog replacements now follow gta4_modern_shaders");

REXCVAR_DEFINE_UINT32(gta4_native_frames_in_flight, 2, "GTA IV/Graphics/Native Renderer",
                      "Native renderer frame-resource slots")
    .range(1, 2)
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

// Read by the renderer plugin and by the title hooks (the hooks apply the
// intervals with gta4_reflection_cpu_skip), so they live here.
REXCVAR_DEFINE_UINT32(gta4_native_water_reflection_interval, 1, "GTA IV/Graphics/Reflections",
                      "Re-render the water reflection every N frames (1 = every frame); in between "
                      "the previous reflection is reused. 0 = off: only the clear remains")
    .range(0, 4);
REXCVAR_DEFINE_BOOL(gta4_reflection_cpu_skip, true, "GTA IV/Graphics/Reflections",
                    "Apply the water and environment reflection intervals in the title hooks: "
                    "on skipped frames the game's reflection draws do not run at all (saves "
                    "render thread time), instead of being drawn and then dropped here");
REXCVAR_DEFINE_UINT32(gta4_native_environment_reflection_interval, 1, "GTA IV/Graphics/Reflections",
                      "Re-render the environment (vehicle) reflection every N frames; the cubemap "
                      "keeps its previous capture in between. 0 = off: only the clear remains")
    .range(0, 4);

namespace rex::graphics::gta4_native {
std::atomic<uint32_t>& SunShadowDepthHandle() {
  static std::atomic<uint32_t> handle{0};
  return handle;
}
std::atomic<bool>& SunShadowFrameSkipped() {
  static std::atomic<bool> skipped{false};
  return skipped;
}
uint32_t& CurrentRetailPhase() {
  static thread_local uint32_t phase = UINT32_MAX;
  return phase;
}
}  // namespace rex::graphics::gta4_native
