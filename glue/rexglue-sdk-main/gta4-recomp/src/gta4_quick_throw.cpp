// Quick throw: a GTA V-style quick grenade throw, ported from the PC IV-SDK .NET
// script QuickThrowIV (its "Pad" method) to this port.
//
// While aiming (on foot, out of cover), press the chosen controller button.
// Niko swaps to the first throwable he carries (grenade, pipe bomb, molotov),
// throws it with the game's own aimed throw (the fire trigger is held inside
// the controller state the game reads, for as long as the button is held, so
// the hold sets the throw strength), and swaps back to the previous weapon.
// A fire trigger still held afterwards is handed back to the game as a fresh
// press, so Niko carries on shooting.
//
// Two halves:
//  - Filter (input thread, rex::input gamepad filter): watches the button and
//    the aim trigger, keeps the button from the game while aiming or throwing,
//    and applies the fire-trigger override. One atomic load when off.
//  - Poll (game thread, after the same per-frame hooks as quicksave): the state
//    machine, calling game natives through gta4::quicksave::InvokeNative. Idle,
//    it only checks a flag; natives run only during a throw (~1 s).

#include "gta4_quick_throw.h"
#include "gta4_quicksave_hooks.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>

#include <rex/cvar.h>
#include <rex/input/absolute_pointer.h>
#include <rex/input/input.h>
#include <rex/logging.h>

REXCVAR_DEFINE_STRING(gta4_quick_throw, "off", "GTA IV/Gameplay",
                      "Quick throw button while aiming (off, dpad_down, dpad_up, dpad_left, "
                      "dpad_right, lb, rb, a, b, x, y, ls, rs): swap to a throwable, throw it, "
                      "swap back. Hold the button longer for a stronger throw")
    .allowed({"off", "dpad_down", "dpad_up", "dpad_left", "dpad_right", "lb", "rb", "a", "b", "x",
              "y", "ls", "rs"});
REXCVAR_DEFINE_UINT32(gta4_quick_throw_max_hold_ms, 3000, "GTA IV/Gameplay",
                      "Quick throw: holding the button this long (or longer) = full strength")
    .range(100, 10000);

namespace gta4::quick_throw {
namespace {

using rex::input::X_INPUT_GAMEPAD;

// Throwables in order of preference: grenade, pipe bomb (TLAD), molotov.
// 36 (sticky bomb, TBoGT) is recognised but not thrown, as in the PC script.
constexpr uint32_t kThrowables[] = {4, 28, 5};
constexpr uint32_t kKnownThrowables[] = {4, 5, 28, 36};
constexpr uint8_t kAimThreshold = 64;      // left trigger counts as aiming from here
constexpr uint64_t kMinFireHoldMs = 60;    // shortest fire press (a tap)
constexpr uint64_t kEquipDelayMs = 120;    // let the aim pose settle after the swap
constexpr uint64_t kThrowTimeoutMs = 1500; // give up if nothing was thrown
constexpr uint64_t kRestoreDelayMs = 500;  // let the throw animation finish
constexpr uint64_t kRefireDelayMs = 100;   // then hand the fire trigger back

// ---- shared between the input filter and the game-thread poll ----
std::atomic<uint16_t> g_button_mask{0};    // 0 = feature off
std::atomic<bool> g_button_down{false};
std::atomic<bool> g_aiming{false};
std::atomic<uint64_t> g_pressed_ms{0};     // time of a rising edge while aiming, consumed by Poll
std::atomic<bool> g_active{false};         // a throw is in progress
std::atomic<int> g_fire_override{-1};      // -1 untouched, 0 released, 255 pressed

uint16_t ButtonMask(std::string_view name) {
  using namespace rex::input;
  if (name == "dpad_down") return X_INPUT_GAMEPAD_DPAD_DOWN;
  if (name == "dpad_up") return X_INPUT_GAMEPAD_DPAD_UP;
  if (name == "dpad_left") return X_INPUT_GAMEPAD_DPAD_LEFT;
  if (name == "dpad_right") return X_INPUT_GAMEPAD_DPAD_RIGHT;
  if (name == "lb") return X_INPUT_GAMEPAD_LEFT_SHOULDER;
  if (name == "rb") return X_INPUT_GAMEPAD_RIGHT_SHOULDER;
  if (name == "a") return X_INPUT_GAMEPAD_A;
  if (name == "b") return X_INPUT_GAMEPAD_B;
  if (name == "x") return X_INPUT_GAMEPAD_X;
  if (name == "y") return X_INPUT_GAMEPAD_Y;
  if (name == "ls") return X_INPUT_GAMEPAD_LEFT_THUMB;
  if (name == "rs") return X_INPUT_GAMEPAD_RIGHT_THUMB;
  return 0;
}

uint64_t Now() {
  return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

void Filter(uint32_t user_index, X_INPUT_GAMEPAD* pad) noexcept {
  (void)user_index;
  const uint16_t mask = g_button_mask.load(std::memory_order_relaxed);
  if (!mask) return;
  const uint16_t buttons = static_cast<uint16_t>(pad->buttons);
  const bool down = (buttons & mask) != 0;
  const bool aiming = pad->left_trigger >= kAimThreshold;
  const bool was_down = g_button_down.exchange(down, std::memory_order_relaxed);
  g_aiming.store(aiming, std::memory_order_relaxed);
  if (down && !was_down && aiming) g_pressed_ms.store(Now(), std::memory_order_relaxed);
  // The button is the quick throw while aiming (and during a throw); its normal
  // action is kept otherwise.
  if (down && (aiming || g_active.load(std::memory_order_relaxed)))
    pad->buttons = uint16_t(buttons & ~mask);
  const int fire = g_fire_override.load(std::memory_order_relaxed);
  if (fire >= 0) pad->right_trigger = uint8_t(fire);
}

enum class State { kIdle, kEquipping, kCharging, kWaitingForThrow, kRecovering };

struct Throw {
  State state = State::kIdle;
  uint64_t state_begin = 0;
  uint64_t hold_begin = 0;
  bool button_released = false;
  uint32_t ped = 0;
  uint32_t player = 0;
  int64_t previous_weapon = -1;
  uint32_t throwable = 0;
  uint32_t ammo_before = 0;
  bool release_pending = false;  // keep fire released a moment after the swap back
  uint64_t release_begin = 0;
} g_throw;

thread_local bool g_inside_poll = false;
uint64_t g_next_update = 0;  // the hooks can run more than once a frame
bool g_filter_registered = false;
uint64_t g_next_config = 0;

std::optional<uint32_t> Call(PPCContext& ctx, uint8_t* base, std::string_view name,
                             std::initializer_list<uint32_t> values = {}, int output = -1) {
  return gta4::quicksave::InvokeNative(ctx, base, name, values, output);
}
bool IsTrue(const std::optional<uint32_t>& value) { return value && *value != 0; }
bool IsFalse(const std::optional<uint32_t>& value) { return value && *value == 0; }

// The local player and his ped handle, if alive and playing.
bool PlayerPed(PPCContext& ctx, uint8_t* base, uint32_t* player, uint32_t* ped) {
  *player = gta4::quicksave::CurrentPlayerIndex(base);
  if (*player == UINT32_MAX || !IsTrue(Call(ctx, base, "IS_PLAYER_PLAYING", {*player})))
    return false;
  const auto handle = Call(ctx, base, "GET_PLAYER_CHAR", {*player, 0}, 1);
  if (!handle || !*handle) return false;
  *ped = *handle;
  return IsFalse(Call(ctx, base, "IS_CHAR_DEAD", {*ped}));
}

// On foot, not in or entering a vehicle, not in cover, player in control, no pause menu.
bool CanQuickThrow(PPCContext& ctx, uint8_t* base, uint32_t player, uint32_t ped) {
  return IsFalse(Call(ctx, base, "IS_PAUSE_MENU_ACTIVE")) &&
         IsTrue(Call(ctx, base, "IS_PLAYER_CONTROL_ON", {player})) &&
         IsTrue(Call(ctx, base, "IS_CHAR_ON_FOOT", {ped})) &&
         IsFalse(Call(ctx, base, "IS_CHAR_IN_ANY_CAR", {ped})) &&
         IsFalse(Call(ctx, base, "IS_CHAR_GETTING_IN_TO_A_CAR", {ped})) &&
         IsFalse(Call(ctx, base, "IS_PED_IN_COVER", {ped}));
}

std::optional<uint32_t> CurrentWeapon(PPCContext& ctx, uint8_t* base, uint32_t ped) {
  return Call(ctx, base, "GET_CURRENT_CHAR_WEAPON", {ped, 0}, 1);
}
std::optional<uint32_t> Ammo(PPCContext& ctx, uint8_t* base, uint32_t ped, uint32_t weapon) {
  return Call(ctx, base, "GET_AMMO_IN_CHAR_WEAPON", {ped, weapon, 0}, 2);
}

void SetState(State state) {
  g_throw.state = state;
  g_throw.state_begin = Now();
}

// Single cleanup path: gives the previous weapon back and arranges for the
// fire trigger to be handed back to the game.
void Finish(PPCContext& ctx, uint8_t* base, bool restore_weapon) {
  bool restored = false;
  if (restore_weapon && g_throw.previous_weapon >= 0 && g_throw.ped &&
      IsFalse(Call(ctx, base, "IS_CHAR_DEAD", {g_throw.ped}))) {
    const uint32_t previous = uint32_t(g_throw.previous_weapon);
    if (previous == 0 || IsTrue(Call(ctx, base, "HAS_CHAR_GOT_WEAPON", {g_throw.ped, previous}))) {
      restored = Call(ctx, base, "SET_CURRENT_CHAR_WEAPON", {g_throw.ped, previous, 1}).has_value();
    }
  }
  if (restored) {
    g_fire_override.store(0, std::memory_order_relaxed);
    g_throw.release_pending = true;
    g_throw.release_begin = Now();
  } else {
    g_fire_override.store(-1, std::memory_order_relaxed);
    g_throw.release_pending = false;
  }
  g_active.store(false, std::memory_order_relaxed);
  g_throw.state = State::kIdle;
  g_throw.previous_weapon = -1;
  g_throw.throwable = 0;
}

void TryStart(PPCContext& ctx, uint8_t* base) {
  uint32_t player = 0, ped = 0;
  if (!g_aiming.load(std::memory_order_relaxed) || !PlayerPed(ctx, base, &player, &ped) ||
      !CanQuickThrow(ctx, base, player, ped))
    return;
  const auto current = CurrentWeapon(ctx, base, ped);
  if (!current ||
      std::find(std::begin(kKnownThrowables), std::end(kKnownThrowables), *current) !=
          std::end(kKnownThrowables))
    return;  // unknown, or already holding a throwable
  uint32_t throwable = 0, ammo = 0;
  for (const uint32_t weapon : kThrowables) {
    if (!IsTrue(Call(ctx, base, "HAS_CHAR_GOT_WEAPON", {ped, weapon}))) continue;
    const auto count = Ammo(ctx, base, ped, weapon);
    if (count && *count > 0 && *count < 0x80000000u) {
      throwable = weapon;
      ammo = *count;
      break;
    }
  }
  if (!throwable) return;  // nothing to throw
  if (!Call(ctx, base, "SET_CURRENT_CHAR_WEAPON", {ped, throwable, 1})) return;
  g_throw.player = player;
  g_throw.ped = ped;
  g_throw.previous_weapon = *current;
  g_throw.throwable = throwable;
  g_throw.ammo_before = ammo;
  g_throw.hold_begin = Now();
  g_throw.button_released = false;
  g_throw.release_pending = false;
  g_fire_override.store(0, std::memory_order_relaxed);  // fire held "released" for the throw
  g_active.store(true, std::memory_order_relaxed);
  SetState(State::kEquipping);
  REXLOG_INFO("gta4-quick-throw: throwing weapon={} previous={} ammo={}", throwable, *current,
              ammo);
}

void Update(PPCContext& ctx, uint8_t* base) {
  const uint64_t now = Now();
  if (!g_throw.button_released && !g_button_down.load(std::memory_order_relaxed))
    g_throw.button_released = true;
  const bool aiming = g_aiming.load(std::memory_order_relaxed);
  uint32_t player = 0, ped = 0;
  if (!PlayerPed(ctx, base, &player, &ped) || ped != g_throw.ped) {
    Finish(ctx, base, false);  // died / ped changed: just clean up
    return;
  }
  if (!CanQuickThrow(ctx, base, player, ped)) {
    Finish(ctx, base, true);  // car, cover, menu, cutscene...
    return;
  }
  const uint64_t elapsed = now - g_throw.state_begin;
  switch (g_throw.state) {
    case State::kEquipping: {
      if (!aiming || elapsed > kThrowTimeoutMs) {
        Finish(ctx, base, true);
        return;
      }
      const auto current = CurrentWeapon(ctx, base, ped);
      if (!current || *current != g_throw.throwable || elapsed < kEquipDelayMs) return;
      g_fire_override.store(255, std::memory_order_relaxed);  // hold fire: the aimed throw
      SetState(State::kCharging);
      return;
    }
    case State::kCharging: {
      const uint64_t max_hold = REXCVAR_GET(gta4_quick_throw_max_hold_ms);
      if (elapsed >= max_hold || (g_throw.button_released && elapsed >= kMinFireHoldMs) ||
          !aiming) {
        g_fire_override.store(0, std::memory_order_relaxed);
        SetState(State::kWaitingForThrow);
      }
      return;
    }
    case State::kWaitingForThrow: {
      // Ammo going down: the throwable left the hand.
      const auto ammo = Ammo(ctx, base, ped, g_throw.throwable);
      if (ammo && *ammo < g_throw.ammo_before) {
        SetState(State::kRecovering);
      } else if (elapsed > kThrowTimeoutMs) {
        REXLOG_INFO("gta4-quick-throw: no throw happened; restoring the weapon");
        Finish(ctx, base, true);
      }
      return;
    }
    case State::kRecovering:
      if (elapsed >= kRestoreDelayMs) Finish(ctx, base, true);
      return;
    case State::kIdle:
      return;
  }
}

}  // namespace

void Poll(PPCContext& ctx, uint8_t* base) {
  if (g_inside_poll) return;
  struct Scope {
    Scope() { g_inside_poll = true; }
    ~Scope() { g_inside_poll = false; }
  } scope;
  const uint64_t now = Now();
  if (now >= g_next_config) {
    g_next_config = now + 500;
    const uint16_t mask = ButtonMask(REXCVAR_GET(gta4_quick_throw));
    g_button_mask.store(mask, std::memory_order_relaxed);
    if (!g_filter_registered && mask) {
      rex::input::SetGamepadFilter(&Filter);
      g_filter_registered = true;
    }
  }
  if (g_throw.state == State::kIdle) {
    // After a throw: keep fire released until the gun is back, then hand the
    // real trigger back (a trigger still held becomes a fresh press).
    if (g_throw.release_pending && now - g_throw.release_begin >= kRefireDelayMs) {
      g_fire_override.store(-1, std::memory_order_relaxed);
      g_throw.release_pending = false;
    }
    // Idle: no natives unless the button was just pressed while aiming (a press
    // older than 300 ms, e.g. from before a pause, is dropped).
    const uint64_t pressed = g_pressed_ms.exchange(0, std::memory_order_relaxed);
    if (!pressed || (now > pressed && now - pressed > 300) ||
        !g_button_mask.load(std::memory_order_relaxed))
      return;
    TryStart(ctx, base);
    g_next_update = now + 10;
    return;
  }
  if (now < g_next_update) return;
  g_next_update = now + 10;
  Update(ctx, base);
}

}  // namespace gta4::quick_throw
