#pragma once

namespace gta4::aim_assist {
// The look speed multiplier the aim assist wants for the aim camera's stick
// step this frame (1 outside the aim camera or with the assist off). The mouse
// and touch look path (TakeMouseRotation) multiplies its rotation by it; the
// controller stick is scaled inside gta4_aim_assist.cpp.
double LookScale() noexcept;
}  // namespace gta4::aim_assist
