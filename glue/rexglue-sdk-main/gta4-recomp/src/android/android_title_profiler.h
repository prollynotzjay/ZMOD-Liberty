#pragma once
// Title thread profiler (gta4_title_profiler): the guest call sites the game's
// main loop thread spends its slow frames in.

namespace gta4::android {

// Called on the title thread each time the game submits a frame (the frame
// wait hook); the first call starts the sampler.
void TitleProfilerFrame() noexcept;

}  // namespace gta4::android
