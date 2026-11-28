// Health regeneration, GTA V style: after a few seconds without damage the
// player's health slowly refills, up to half the bar (or the full bar).
// Armour is never touched, a dead player is never revived, and it is off in
// multiplayer.
//
// Runs on the game thread from the same per-frame hooks as the quicksave poll,
// at most every 250 ms, and calls natives through
// gta4::quicksave::InvokeNative. Off (the default), it returns at once.
//
// GTA IV's player health runs from 100 (dead) to 200 (full bar); the first
// reading of a session is logged so the scale can be confirmed on a device.

#include "gta4_health_regen.h"
#include "gta4_quicksave_hooks.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>

#include <rex/cvar.h>
#include <rex/logging.h>

REXCVAR_DEFINE_STRING(gta4_health_regen, "off", "GTA IV/Gameplay",
                      "Health regeneration after a few seconds without damage: off, half (up to "
                      "half the bar, like GTA V) or full")
    .allowed({"off", "half", "full"});
REXCVAR_DEFINE_UINT32(gta4_health_regen_delay_ms, 5000, "GTA IV/Gameplay",
                      "Health regeneration: time without damage before it starts")
    .range(0, 60000);
REXCVAR_DEFINE_UINT32(gta4_health_regen_per_second, 2, "GTA IV/Gameplay",
                      "Health regeneration: percent of the health bar restored per second")
    .range(1, 50);

namespace gta4::health_regen {
namespace {

constexpr uint32_t kDeadHealth = 100;  // the bar is empty here
constexpr uint32_t kFullHealth = 200;  // and full here
constexpr uint64_t kIntervalMs = 250;

struct State {
  uint64_t next_poll = 0;
  uint64_t last_damage = 0;
  uint32_t ped = 0;
  uint32_t last_health = 0;  // 0 = no reading yet for this ped
  double pending = 0.0;      // fractional health not yet applied
  bool scale_logged = false;
  bool regen_logged = false;
} g_state;

thread_local bool g_inside_poll = false;

uint64_t Now() {
  return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

void Forget() {
  g_state.ped = 0;
  g_state.last_health = 0;
  g_state.pending = 0.0;
}

}  // namespace

void Poll(PPCContext& ctx, uint8_t* base) {
  if (g_inside_poll) return;
  const uint64_t now = Now();
  if (now < g_state.next_poll) return;
  g_state.next_poll = now + kIntervalMs;
  const std::string_view mode = REXCVAR_GET(gta4_health_regen);
  if (mode != "half" && mode != "full") {
    Forget();
    return;
  }
  struct Scope {
    Scope() { g_inside_poll = true; }
    ~Scope() { g_inside_poll = false; }
  } scope;
  using gta4::quicksave::InvokeNative;

  const uint32_t player = gta4::quicksave::CurrentPlayerIndex(base);
  const auto network = InvokeNative(ctx, base, "IS_NETWORK_GAME_RUNNING");
  const auto playing =
      player == UINT32_MAX ? std::nullopt : InvokeNative(ctx, base, "IS_PLAYER_PLAYING", {player});
  if (!network || *network || !playing || !*playing) {
    Forget();
    return;
  }
  const auto ped = InvokeNative(ctx, base, "GET_PLAYER_CHAR", {player, 0}, 1);
  const auto dead = ped && *ped ? InvokeNative(ctx, base, "IS_CHAR_DEAD", {*ped}) : std::nullopt;
  const auto health =
      dead && !*dead ? InvokeNative(ctx, base, "GET_CHAR_HEALTH", {*ped, 0}, 1) : std::nullopt;
  if (!health || *health > 0x7FFFFFFFu) {
    Forget();
    return;
  }
  if (!g_state.scale_logged) {
    g_state.scale_logged = true;
    REXLOG_INFO("gta4-health-regen: mode={} first player health reading={} (expected {}..{})",
                mode, *health, kDeadHealth, kFullHealth);
  }
  if (*ped != g_state.ped || !g_state.last_health) {
    // New ped (respawn, episode switch): start the wait afresh.
    g_state.ped = *ped;
    g_state.last_health = *health;
    g_state.last_damage = now;
    g_state.pending = 0.0;
    return;
  }
  if (*health < g_state.last_health) {
    g_state.last_damage = now;  // damage: wait again
    g_state.pending = 0.0;
  }
  g_state.last_health = *health;

  const uint32_t cap = mode == "full" ? kFullHealth : (kDeadHealth + kFullHealth) / 2;
  if (*health <= kDeadHealth || *health >= cap ||
      now - g_state.last_damage < REXCVAR_GET(gta4_health_regen_delay_ms)) {
    g_state.pending = 0.0;
    return;
  }
  // percent of the bar per second -> health units for this interval
  g_state.pending += double(REXCVAR_GET(gta4_health_regen_per_second)) *
                     double(kFullHealth - kDeadHealth) / 100.0 * double(kIntervalMs) / 1000.0;
  const uint32_t step = uint32_t(g_state.pending);
  if (!step) return;
  g_state.pending -= double(step);
  const uint32_t target = std::min(cap, *health + step);
  if (!InvokeNative(ctx, base, "SET_CHAR_HEALTH", {*ped, target})) return;
  g_state.last_health = target;  // our own increase is not damage
  if (!g_state.regen_logged) {
    g_state.regen_logged = true;
    REXLOG_INFO("gta4-health-regen: regenerating health={} -> {} (cap {})", *health, target, cap);
  }
}

}  // namespace gta4::health_regen
