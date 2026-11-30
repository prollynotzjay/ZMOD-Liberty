#pragma once
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string_view>
struct PPCContext;
namespace gta4::quicksave {
// Calls a registered game script native by name on the calling guest thread
// (own PPC stack frame, the game's native context layout). Only natives in the
// table in gta4_quicksave_hooks.cpp resolve. output_argument: index of an
// argument replaced by the address of the result slot (natives that return
// through a pointer). nullopt when the native is unknown or the call failed.
std::optional<uint32_t> InvokeNative(PPCContext& parent, uint8_t* base, std::string_view name,
                                     std::initializer_list<uint32_t> values = {},
                                     int output_argument = -1);
// The local player's index (0-3), or UINT32_MAX before a player exists.
uint32_t CurrentPlayerIndex(uint8_t* base);
// Called by the single existing native registrar / text resolver owners.
void ObserveNativeRegistration(PPCContext& context, uint8_t* base);
bool ResolveText(PPCContext& context, uint8_t* base);
}  // namespace gta4::quicksave
