// Hold to sprint: GTA IV sprints while the sprint button (A) is tapped
// repeatedly. With gta4_hold_to_sprint on, holding A on foot is turned into
// those taps in the controller state the game reads (60 ms pressed, 60 ms
// released, ~8 taps a second).
//
// Only where A means sprint: on foot, out of vehicles, player in control, no
// pause menu and no phone out (there A selects, and taps would repeat it).
// The game-thread Poll checks that every 100 ms through natives; the input
// filter only reads the resulting flag. Off (the default), neither does
// anything beyond one atomic load.

#include "gta4_gameplay_input.h"
#include "gta4_quicksave_hooks.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <optional>

#include <rex/cvar.h>
#include <rex/input/input.h>
#include <rex/system/xmemory.h>

REXCVAR_DEFINE_BOOL(gta4_hold_to_sprint, false, "GTA IV/Gameplay",
                    "Sprint by holding the sprint button (A) instead of tapping it, on foot");

namespace gta4::hold_sprint {
namespace {

constexpr uint32_t kPhoneCreatedAddress = 0x831D4DD4;  // as gta4_input_hooks.cpp
constexpr uint64_t kIntervalMs = 100;
constexpr uint64_t kTapHalfPeriodMs = 60;

std::atomic<bool> g_enabled{false};
std::atomic<bool> g_allowed{false};  // A may be turned into taps right now
uint64_t g_next_poll = 0;
thread_local bool g_inside_poll = false;

uint64_t Now() {
  return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

bool IsTrue(const std::optional<uint32_t>& value) { return value && *value != 0; }
bool IsFalse(const std::optional<uint32_t>& value) { return value && *value == 0; }

}  // namespace

void FilterGamepad(uint32_t user_index, rex::input::X_INPUT_GAMEPAD* pad) noexcept {
  (void)user_index;
  if (!g_enabled.load(std::memory_order_relaxed) || !g_allowed.load(std::memory_order_relaxed))
    return;
  const uint16_t buttons = static_cast<uint16_t>(pad->buttons);
  if (!(buttons & rex::input::X_INPUT_GAMEPAD_A)) return;
  // Released in every other half period: the game sees fresh presses.
  if ((Now() / kTapHalfPeriodMs) & 1)
    pad->buttons = uint16_t(buttons & ~uint16_t(rex::input::X_INPUT_GAMEPAD_A));
}

void Poll(PPCContext& ctx, uint8_t* base) {
  if (g_inside_poll) return;
  const uint64_t now = Now();
  if (now < g_next_poll) return;
  g_next_poll = now + kIntervalMs;
  const bool enabled = REXCVAR_GET(gta4_hold_to_sprint);
  g_enabled.store(enabled, std::memory_order_relaxed);
  if (!enabled) {
    g_allowed.store(false, std::memory_order_relaxed);
    return;
  }
  gta4::gameplay_input::EnsureFilter();
  struct Scope {
    Scope() { g_inside_poll = true; }
    ~Scope() { g_inside_poll = false; }
  } scope;
  using gta4::quicksave::InvokeNative;
  bool allowed = false;
  const uint32_t player = gta4::quicksave::CurrentPlayerIndex(base);
  const bool phone_out = *rex::memory::GuestPtr(base, kPhoneCreatedAddress) != 0;
  if (player != UINT32_MAX && !phone_out &&
      IsTrue(InvokeNative(ctx, base, "IS_PLAYER_PLAYING", {player})) &&
      IsTrue(InvokeNative(ctx, base, "IS_PLAYER_CONTROL_ON", {player})) &&
      IsFalse(InvokeNative(ctx, base, "IS_PAUSE_MENU_ACTIVE"))) {
    const auto ped = InvokeNative(ctx, base, "GET_PLAYER_CHAR", {player, 0}, 1);
    allowed = ped && *ped && IsFalse(InvokeNative(ctx, base, "IS_CHAR_DEAD", {*ped})) &&
              IsTrue(InvokeNative(ctx, base, "IS_CHAR_ON_FOOT", {*ped})) &&
              IsFalse(InvokeNative(ctx, base, "IS_CHAR_IN_ANY_CAR", {*ped}));
  }
  g_allowed.store(allowed, std::memory_order_relaxed);
}

}  // namespace gta4::hold_sprint
