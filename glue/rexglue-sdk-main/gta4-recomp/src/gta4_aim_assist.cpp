// Modern aim assist for free aim on foot (optional, off by default).
//
// While the player free-aims (the aim camera's stick mode), the nearest valid
// target inside a cone around the reticle is picked: alive, hostile (or any
// non-friendly ped with gta4_aim_assist_targets=all), in range and in sight.
// Then:
//  - slowdown: the look speed drops while the reticle is near the target;
//  - pull: the aim's stored heading and pitch turn a fraction of the way
//    toward the target's chest (or head) each frame.
// The game's own hard lock-on (full trigger press) is left alone, and nothing
// runs in a vehicle.
//
// Hook points (CCamAimWeapon, the aim camera):
//  - vf4 0x82533CD0, the camera's process, run every frame while aiming. The
//    pull is written into the aim's stored angles (+0x1F8 pitch, +0x1FC
//    heading) before the original runs; the process builds the frame's rows
//    from them, so the pull shows the same frame. The rows (+0x10 right, +0x20
//    forward, +0x30 up), place (+0x40), field of view (+0x60) and reticle
//    (+0x224 / +0x228) read here are the previous frame's.
//  - the stick step 0x825337F0 reads the right stick through 0x822B7A50
//    (LOOK_LEFT, returns at 0x82533860) and 0x822B7AE0 (LOOK_UP, returns at
//    0x8253387C); those two call sites get the slowdown. Mouse and touch look
//    are scaled through LookScale() in TakeMouseRotation.
//  - the mode of the previous frame is the camera's +0x1A8 bits 0x30: 0 the
//    stick (free aim), 0x10 the close step, 0x20 the game's lock-on.
//
// Targets come from the player's nearby-ped list (intelligence +0x150, the
// ped scanner; its 16 entity words at +0x18, i.e. intelligence +0x168).
// Ped fields: +0x20 the matrix (its +0x30 the position; without one the
// placeable's +0x10), +0x1E4 health, +0x9C4 death state (1 or 2 dying/dead),
// +0x21C intelligence, +0x23C bit 0x20000000 with +0xA80 in a vehicle.
// Game helpers called: 0x823C1458(intelligence, other, 1) hostile,
// 0x823C1328(intelligence, other) friend, 0x822F43F0(looker, target, 1) the
// sight test (range then a line test raised 0.75 m).

#include "gta4_aim_assist.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string_view>

#include <rex/cvar.h>
#include <rex/logging.h>

#include "gta4_init.h"

REXCVAR_DEFINE_BOOL(gta4_aim_assist, false, "GTA IV/Gameplay",
                    "Aim assist for free aim on foot: the aim slows near an enemy and the "
                    "crosshair is pulled onto them. The game's own lock-on is unchanged");
REXCVAR_DEFINE_DOUBLE(gta4_aim_assist_strength, 0.12, "GTA IV/Gameplay",
                      "Aim assist: share of the angle to the target closed per 1/30 s "
                      "(0 no pull, 1 snaps)")
    .range(0.0, 1.0);
REXCVAR_DEFINE_DOUBLE(gta4_aim_assist_radius, 9.0, "GTA IV/Gameplay",
                      "Aim assist: cone around the crosshair, in degrees at the normal field of "
                      "view (narrower when zoomed), inside which a target is picked and pulled")
    .range(0.5, 45.0);
REXCVAR_DEFINE_DOUBLE(gta4_aim_assist_slow_radius, 4.0, "GTA IV/Gameplay",
                      "Aim assist: inner cone, in degrees, where the look speed is slowed")
    .range(0.0, 45.0);
REXCVAR_DEFINE_DOUBLE(gta4_aim_assist_slowdown, 0.55, "GTA IV/Gameplay",
                      "Aim assist: look speed on a target (1 no slowdown, 0.2 a fifth)")
    .range(0.05, 1.0);
REXCVAR_DEFINE_DOUBLE(gta4_aim_assist_range, 40.0, "GTA IV/Gameplay",
                      "Aim assist: farthest target, in metres")
    .range(2.0, 150.0);
REXCVAR_DEFINE_STRING(gta4_aim_assist_bone, "chest", "GTA IV/Gameplay",
                      "Aim assist: where the crosshair is pulled (chest or head)")
    .allowed({"chest", "head"});
REXCVAR_DEFINE_STRING(gta4_aim_assist_targets, "hostile", "GTA IV/Gameplay",
                      "Aim assist: hostile (peds hostile to the player or that the player is "
                      "hostile to) or all (any living ped that is not a friend)")
    .allowed({"hostile", "all"});
REXCVAR_DEFINE_BOOL(gta4_aim_assist_line_of_sight, true, "GTA IV/Gameplay",
                    "Aim assist: skip targets behind walls (the game's sight test)");
REXCVAR_DEFINE_BOOL(gta4_aim_assist_log, false, "GTA IV/Gameplay",
                    "Aim assist: log the picked target and the pull applied");

namespace gta4::aim_assist {
namespace {

// The aim camera (CCamAimWeapon) fields.
constexpr uint32_t kCamRight = 0x10, kCamForward = 0x20, kCamPlace = 0x40, kCamFov = 0x60;
constexpr uint32_t kCamFlags1A8 = 0x1A8, kCamPed = 0x1E4;
constexpr uint32_t kCamPitch = 0x1F8, kCamHeading = 0x1FC;
constexpr uint32_t kCamReticleX = 0x224, kCamReticleY = 0x228;
constexpr uint8_t kModeMask = 0x30, kModeLock = 0x20;
// Peds.
constexpr uint32_t kPedMatrix = 0x20, kPedPlaceable = 0x10, kMatrixPos = 0x30;
constexpr uint32_t kPedHealth = 0x1E4, kPedDeathState = 0x9C4, kPedIntelligence = 0x21C;
constexpr uint32_t kPedFlags23C = 0x23C, kPedVehicle = 0xA80, kInVehicleBit = 0x20000000;
constexpr uint32_t kIntelNearbyPeds = 0x168, kNearbyPedCount = 16;
// The gameplay frame step (seconds).
constexpr uint32_t kFrameStep = 0x82C6C2AC;
// The stick readers' return addresses inside the stick step 0x825337F0.
constexpr uint32_t kLookLeftReturn = 0x82533860, kLookUpReturn = 0x8253387C;

constexpr double kDeg = 3.14159265358979323846 / 180.0;
constexpr double kPi = 3.14159265358979323846;
constexpr double kAspect = 16.0 / 9.0;  // reticle angle only; the pull is closed-loop
constexpr double kChestLift = 0.30, kHeadLift = 0.62;  // metres above the ped's origin

thread_local double g_look_scale = 1.0;

struct Vec3 {
  double x = 0, y = 0, z = 0;
};

uint32_t U32(uint8_t* base, uint32_t a) {
  return __builtin_bswap32(*reinterpret_cast<volatile uint32_t*>(base + a));
}
float F32(uint8_t* base, uint32_t a) { return std::bit_cast<float>(U32(base, a)); }
void StoreF32(uint8_t* base, uint32_t a, float v) {
  *reinterpret_cast<volatile uint32_t*>(base + a) = __builtin_bswap32(std::bit_cast<uint32_t>(v));
}
Vec3 V3(uint8_t* base, uint32_t a) { return {F32(base, a), F32(base, a + 4), F32(base, a + 8)}; }

// A guest heap or image pointer, word aligned.
bool Plausible(uint32_t p) { return p >= 0x40000000u && p < 0xF0000000u && (p & 3) == 0; }

bool Finite(const Vec3& v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

double WrapPi(double a) {
  while (a > kPi) a -= 2 * kPi;
  while (a < -kPi) a += 2 * kPi;
  return a;
}

uint64_t NowMs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

// A game function returning a bool in r3's low byte, on its own frame below
// the hook's (the aim process has not started, so nothing below r1 is live).
bool CallBool(PPCContext& parent, uint8_t* base, void (*fn)(PPCContext&, uint8_t*), uint32_t r3,
              uint32_t r4, uint32_t r5) {
  if (parent.r1.u32 < 0x1000) return false;
  PPCContext call = parent;
  call.r1.u32 = (parent.r1.u32 - 0x100u) & ~15u;
  call.r3.u64 = r3;
  call.r4.u64 = r4;
  call.r5.u64 = r5;
  call.lr = 0x82533CD0;
  fn(call, base);
  return (call.r3.u32 & 0xFF) != 0;
}

bool Dead(uint8_t* base, uint32_t ped) {
  const float health = F32(base, ped + kPedHealth);
  const uint32_t state = U32(base, ped + kPedDeathState);
  return !(health > 0.0f) || state == 1 || state == 2;
}

bool InVehicle(uint8_t* base, uint32_t ped) {
  return (U32(base, ped + kPedFlags23C) & kInVehicleBit) && U32(base, ped + kPedVehicle);
}

bool PedPosition(uint8_t* base, uint32_t ped, Vec3* out) {
  const uint32_t matrix = U32(base, ped + kPedMatrix);
  *out = Plausible(matrix) ? V3(base, matrix + kMatrixPos) : V3(base, ped + kPedPlaceable);
  return Finite(*out) && (out->x != 0 || out->y != 0 || out->z != 0);
}

// A small sight-test cache: the line test runs at most every 120 ms a target.
struct SightEntry {
  uint32_t ped = 0;
  uint64_t at = 0;
  bool seen = false;
};
std::array<SightEntry, 6> g_sight{};

bool Seen(PPCContext& ctx, uint8_t* base, uint32_t player, uint32_t ped, uint64_t now) {
  SightEntry* oldest = &g_sight[0];
  for (auto& e : g_sight) {
    if (e.ped == ped && now - e.at < 120) return e.seen;
    if (e.at < oldest->at) oldest = &e;
  }
  const bool seen = CallBool(ctx, base, sub_822F43F0, player, ped, 1);
  *oldest = {ped, now, seen};
  return seen;
}

struct Candidate {
  uint32_t ped = 0;
  double dh = 0, dp = 0;  // heading and pitch from the reticle ray to the aim point (radians)
  double angle = 0;       // their length (radians)
  double distance = 0;
  bool hostile = false;
};

struct State {
  uint32_t camera = 0;
  uint32_t target = 0;
  uint64_t last_log = 0;
} g_state;

// Heading and pitch of a direction, the camera's convention: forward =
// (-sin h cos p, cos h cos p, sin p).
void Angles(const Vec3& d, double* heading, double* pitch) {
  *heading = std::atan2(-d.x, d.y);
  *pitch = std::atan2(d.z, std::hypot(d.x, d.y));
}

double SmoothStep(double edge0, double edge1, double x) {
  if (edge1 <= edge0) return x < edge0 ? 0.0 : 1.0;
  const double t = std::clamp((x - edge0) / (edge1 - edge0), 0.0, 1.0);
  return t * t * (3 - 2 * t);
}

void Assist(PPCContext& ctx, uint8_t* base) {
  const uint32_t cam = ctx.r3.u32;
  if (!Plausible(cam)) return;
  if (cam != g_state.camera) {  // a new aim camera: start over
    g_state = {};
    g_state.camera = cam;
  }
  const uint8_t mode = *(base + cam + kCamFlags1A8) & kModeMask;
  const uint32_t player = U32(base, cam + kCamPed);
  if (mode != 0 || !Plausible(player) || Dead(base, player) || InVehicle(base, player)) {
    if (g_state.target && REXCVAR_GET(gta4_aim_assist_log))
      REXLOG_INFO("gta4-aim-assist: released target {:08X} ({})", g_state.target,
                  mode == kModeLock ? "game lock-on" : mode ? "close aim" : "player state");
    g_state.target = 0;
    return;
  }
  const uint32_t intel = U32(base, player + kPedIntelligence);
  const Vec3 place = V3(base, cam + kCamPlace);
  const Vec3 fwd = V3(base, cam + kCamForward);
  const double fov = F32(base, cam + kCamFov);
  const double rx = (double(F32(base, cam + kCamReticleX)) - 0.5) * 2.0;
  const double ry = (0.5 - double(F32(base, cam + kCamReticleY))) * 2.0;
  if (!Plausible(intel) || !Finite(place) || !Finite(fwd) || !(fov > 1 && fov < 150) ||
      !std::isfinite(rx) || !std::isfinite(ry))
    return;

  // The reticle ray: the camera's heading less the reticle's x angle, its
  // pitch plus the y angle (as the process aims the head at the reticle).
  const double half = std::tan(fov * 0.5 * kDeg);
  const double x_angle = std::atan(half * std::clamp(rx, -1.0, 1.0));
  const double y_angle = std::atan(half / kAspect * std::clamp(ry, -1.0, 1.0));
  double cam_heading = 0, cam_pitch = 0;
  Angles(fwd, &cam_heading, &cam_pitch);
  const double ray_heading = cam_heading - x_angle;
  const double ray_pitch = cam_pitch + y_angle;

  const double zoom = fov / 45.0;
  const double radius = REXCVAR_GET(gta4_aim_assist_radius) * kDeg * zoom;
  const double slow_radius =
      std::min(REXCVAR_GET(gta4_aim_assist_slow_radius) * kDeg * zoom, radius);
  const double range = REXCVAR_GET(gta4_aim_assist_range);
  const bool any_ped = std::string_view(REXCVAR_GET(gta4_aim_assist_targets)) == "all";
  const bool head = std::string_view(REXCVAR_GET(gta4_aim_assist_bone)) == "head";
  const bool line_of_sight = REXCVAR_GET(gta4_aim_assist_line_of_sight);
  const double lift = head ? kHeadLift : kChestLift;
  const uint64_t now = NowMs();

  // Candidates inside the cone (a held target keeps a wider one).
  std::array<Candidate, kNearbyPedCount> found{};
  size_t count = 0;
  for (uint32_t i = 0; i < kNearbyPedCount; ++i) {
    const uint32_t ped = U32(base, intel + kIntelNearbyPeds + i * 4);
    if (!ped) break;
    if (!Plausible(ped) || ped == player || Dead(base, ped)) continue;
    Vec3 at;
    if (!PedPosition(base, ped, &at)) continue;
    at.z += lift;
    const Vec3 d{at.x - place.x, at.y - place.y, at.z - place.z};
    const double distance = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
    if (!(distance > 0.5) || distance > range + 4.0) continue;  // camera sits ~4 m back
    double h = 0, p = 0;
    Angles(d, &h, &p);
    Candidate c;
    c.ped = ped;
    c.dh = WrapPi(h - ray_heading);
    c.dp = p - ray_pitch;
    c.angle = std::hypot(c.dh, c.dp);
    c.distance = distance;
    const double cone = ped == g_state.target ? radius * 1.3 : radius;
    if (c.angle > cone) continue;
    found[count++] = c;
  }
  // Nearest to the reticle first, the held target slightly preferred.
  auto score = [&](const Candidate& c) {
    return c.angle * (c.ped == g_state.target ? 0.6 : 1.0) + c.distance * 0.0005;
  };
  std::sort(found.begin(), found.begin() + count,
            [&](const Candidate& a, const Candidate& b) { return score(a) < score(b); });

  const Candidate* pick = nullptr;
  int tests = 0;
  for (size_t i = 0; i < count && tests < 4; ++i) {
    Candidate& c = found[i];
    const uint32_t other_intel = U32(base, c.ped + kPedIntelligence);
    if (!Plausible(other_intel)) continue;
    const bool hostile = CallBool(ctx, base, sub_823C1458, other_intel, player, 1) ||
                         CallBool(ctx, base, sub_823C1458, intel, c.ped, 1);
    if (!hostile && (!any_ped || CallBool(ctx, base, sub_823C1328, intel, c.ped, 0))) continue;
    ++tests;
    if (line_of_sight && !Seen(ctx, base, player, c.ped, now)) continue;
    c.hostile = hostile;
    pick = &c;
    break;
  }

  const bool log = REXCVAR_GET(gta4_aim_assist_log);
  if (!pick) {
    if (g_state.target && log)
      REXLOG_INFO("gta4-aim-assist: lost target {:08X}", g_state.target);
    g_state.target = 0;
    return;
  }
  if (pick->ped != g_state.target && log)
    REXLOG_INFO("gta4-aim-assist: target {:08X} ({}) at {:.1f} m, {:.2f} deg off the crosshair",
                pick->ped, pick->hostile ? "hostile" : "ped", pick->distance,
                pick->angle / kDeg);
  g_state.target = pick->ped;

  // Slowdown: full inside the inner cone, easing back to 1 at the outer one.
  const double slow = REXCVAR_GET(gta4_aim_assist_slowdown);
  const double ease = SmoothStep(slow_radius, radius, pick->angle);
  g_look_scale = slow + (1.0 - slow) * ease;

  // Pull: a share of the remaining angle each frame (frame-rate independent),
  // fading out toward the cone's edge so a target entering it does not jerk.
  float step = F32(base, kFrameStep);
  if (!(step > 0.0f) || !std::isfinite(step)) return;
  step = std::min(step, 0.1f);
  const double strength = REXCVAR_GET(gta4_aim_assist_strength);
  const double edge = 1.0 - SmoothStep(radius * 0.7, radius, pick->angle);
  const double share = (1.0 - std::pow(1.0 - std::min(strength, 0.999), double(step) * 30.0)) * edge;
  if (!(share > 0)) return;
  const float heading = F32(base, cam + kCamHeading);
  const float pitch = F32(base, cam + kCamPitch);
  if (!std::isfinite(heading) || !std::isfinite(pitch)) return;
  const double pull_h = pick->dh * share, pull_p = pick->dp * share;
  StoreF32(base, cam + kCamHeading, float(heading + pull_h));
  StoreF32(base, cam + kCamPitch, float(pitch + pull_p));

  if (log && now - g_state.last_log >= 500) {
    g_state.last_log = now;
    REXLOG_INFO("gta4-aim-assist: target {:08X} off {:.2f} deg (h {:.2f} p {:.2f}), pull h {:.3f} "
                "p {:.3f} deg, look x{:.2f}, fov {:.1f}",
                pick->ped, pick->angle / kDeg, pick->dh / kDeg, pick->dp / kDeg, pull_h / kDeg,
                pull_p / kDeg, g_look_scale, fov);
  }
}

}  // namespace

double LookScale() noexcept { return g_look_scale; }

}  // namespace gta4::aim_assist

// CCamAimWeapon vf4: the aim camera's process.
extern "C" void sub_82533CD0(PPCContext& ctx, uint8_t* base) {
  using namespace gta4::aim_assist;
  if (!REXCVAR_GET(gta4_aim_assist)) {
    __imp__sub_82533CD0(ctx, base);
    return;
  }
  g_look_scale = 1.0;
  Assist(ctx, base);
  struct Reset {
    ~Reset() { g_look_scale = 1.0; }
  } reset;
  __imp__sub_82533CD0(ctx, base);
}

// The right stick's readers: scaled only at the aim stick step's two calls.
extern "C" void sub_822B7A50(PPCContext& ctx, uint8_t* base) {
  const uint32_t from = uint32_t(ctx.lr);
  __imp__sub_822B7A50(ctx, base);
  const double scale = gta4::aim_assist::g_look_scale;
  if (scale != 1.0 && from == gta4::aim_assist::kLookLeftReturn)
    ctx.f1.f64 = double(float(ctx.f1.f64 * scale));
}
extern "C" void sub_822B7AE0(PPCContext& ctx, uint8_t* base) {
  const uint32_t from = uint32_t(ctx.lr);
  __imp__sub_822B7AE0(ctx, base);
  const double scale = gta4::aim_assist::g_look_scale;
  if (scale != 1.0 && from == gta4::aim_assist::kLookUpReturn)
    ctx.f1.f64 = double(float(ctx.f1.f64 * scale));
}
