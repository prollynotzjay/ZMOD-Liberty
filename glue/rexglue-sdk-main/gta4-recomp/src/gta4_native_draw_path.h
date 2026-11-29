#pragma once
#include <cstdint>

struct PPCContext;
namespace rex::graphics::gta4_native {
struct ShadowBatchEntry;
}

// Native draw path (docs/NATIVE_DRAW_PATH_PLAN.md), stage 1: RAGE's override
// drawable draw (sub_828CC1A0, the shadow casters' path) run natively.
namespace gta4::native_draw_path {
// Runs sub_828CC1A0 with ctx's arguments: the game's code, the native loop or
// both compared, depending on gta4_native_draw_path.
void OverrideDraw(PPCContext& ctx, uint8_t* base);
// Around DrawIndexedPrimitive's capture: measures it while a shadow caster's
// geometry is drawn (CaptureBegin returns 0 otherwise).
uint64_t CaptureBegin();
// Mode 4: DrawIndexedPrimitive inside a shadow caster's geometry is marked
// kDrawCommandOriginShadowCaster for the compact capture.
bool MarkShadowCaster();
// Mode 5 (gta4_native_hooks.cpp): whether a batch may be sent now, and the
// batch itself (one shadow drawable's draws, at most kShadowBatchCapacity).
bool ShadowBatchAllowed();
bool SubmitShadowBatch(uint8_t* base, uint32_t device,
                       const rex::graphics::gta4_native::ShadowBatchEntry* entries, uint32_t count,
                       uint32_t caller);
void CaptureEnd(uint64_t begin);
// sub_828BFC00's arguments (verify mode compares them with the decoded draw).
void NoteIndexedDraw(uint32_t primitive, uint32_t declaration, uint32_t vertex_buffer,
                     uint32_t index_buffer, uint32_t count);
}  // namespace gta4::native_draw_path
