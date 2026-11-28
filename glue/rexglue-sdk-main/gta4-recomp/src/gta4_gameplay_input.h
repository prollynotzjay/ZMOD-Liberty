#pragma once
#include <cstdint>

struct PPCContext;
namespace rex::input {
struct X_INPUT_GAMEPAD;
}

// Gameplay mods that watch or adjust the controller state the game reads.
// rex::input has a single gamepad filter slot; this registers one filter that
// runs each mod's part in turn.
namespace gta4::gameplay_input {
// Registers the combined filter once (cheap to call every frame).
void EnsureFilter();
}  // namespace gta4::gameplay_input

namespace gta4::quick_throw {
void FilterGamepad(uint32_t user_index, rex::input::X_INPUT_GAMEPAD* pad) noexcept;
}  // namespace gta4::quick_throw

namespace gta4::hold_sprint {
// Hold the sprint button (A) on foot instead of tapping it (gta4_hold_to_sprint).
void FilterGamepad(uint32_t user_index, rex::input::X_INPUT_GAMEPAD* pad) noexcept;
// Game-thread step: decides when the held button may be turned into taps.
void Poll(PPCContext& ctx, uint8_t* base);
}  // namespace gta4::hold_sprint
