#pragma once
#include <cstdint>
struct PPCContext;
namespace gta4::quick_throw {
// Game-thread step of the quick throw (gta4_quick_throw cvar); called from the
// same per-frame hooks as the quicksave poll.
void Poll(PPCContext& ctx, uint8_t* base);
}  // namespace gta4::quick_throw
