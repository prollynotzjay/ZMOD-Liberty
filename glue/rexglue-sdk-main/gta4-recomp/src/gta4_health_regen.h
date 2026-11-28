#pragma once
#include <cstdint>
struct PPCContext;
namespace gta4::health_regen {
// Game-thread step of the health regeneration (gta4_health_regen cvar); called
// from the same per-frame hooks as the quicksave poll.
void Poll(PPCContext& ctx, uint8_t* base);
}  // namespace gta4::health_regen
