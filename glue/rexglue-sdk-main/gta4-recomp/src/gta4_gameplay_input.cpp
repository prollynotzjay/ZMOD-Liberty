#include "gta4_gameplay_input.h"

#include <atomic>

#include <rex/input/absolute_pointer.h>
#include <rex/input/input.h>

namespace gta4::gameplay_input {
namespace {

std::atomic<bool> g_registered{false};

void Filter(uint32_t user_index, rex::input::X_INPUT_GAMEPAD* pad) noexcept {
  gta4::quick_throw::FilterGamepad(user_index, pad);
  gta4::hold_sprint::FilterGamepad(user_index, pad);
}

}  // namespace

void EnsureFilter() {
  if (!g_registered.exchange(true, std::memory_order_relaxed))
    rex::input::SetGamepadFilter(&Filter);
}

}  // namespace gta4::gameplay_input
