// Modern aim assist for free aim on foot (optional, off by default).
//
// While the player free-aims (the aim camera's stick mode), the nearest valid
// target is picked: alive, hostile (or any non-friendly ped with
// gta4_aim_assist_targets=all), in range and in sight. Each target is a body
// capsule (from the ped's origin at the hips up to its head bone) with a
// bubble of a fixed world size around it, so the assist area shrinks with
// distance like the target does (clamped to a minimum and maximum angle).
//  - Slowdown: the look speed drops near the body. It eases off when the
//    player steers away from the target, so leaving it stays easy.
//  - Pull: the aim turns a share of the way onto the nearest point of the
//    body (none once the crosshair is on it), so a head aim is not dragged
//    down to the chest. Only while the player looks around or moves.
//  - Tracking: while near a target, the aim follows the target's movement
//    seen from the player (the target running, or the player strafing).
//    Also only while the player looks around or moves.
//  - Snap: for a moment after aiming starts, a strong pull onto the target
//    nearest the crosshair (GTA V style), whatever the input.
// The game's own hard lock-on (full trigger press) is left alone, and nothing
// runs in a vehicle.
//
// Hook points (CCamAimWeapon, the aim camera):
//  - vf4 0x82533CD0, the camera's process, run every frame while aiming. The
//    pull and tracking are written into the aim's stored angles (+0x1F8
//    pitch, +0x1FC heading) before the original runs; the process builds the
//    frame's rows from them, so they show the same frame. After it runs, the
//    angles' change is the player's own look motion (stick, mouse, touch).
//    The rows (+0x10 right, +0x20 forward), place (+0x40), field of view
//    (+0x60) and reticle (+0x224 / +0x228) read before it are last frame's.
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
// sight test (range then a line test raised 0.75 m), 0x822FC408(ped, out,
// tag) a bone's 64-byte matrix (its +0x30 the position; head tag 0x4B5),
// called once a frame for the picked target only.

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
                      "Aim assist: share of the angle to the target's body closed per 1/30 s "
                      "while the player looks around or moves (0 no pull, 1 snaps)")
    .range(0.0, 1.0);
REXCVAR_DEFINE_DOUBLE(gta4_aim_assist_bubble, 1.0, "GTA IV/Gameplay",
                      "Aim assist: metres around the target's body inside which the assist "
                      "works (the angle shrinks with distance, within the two radius limits)")
    .range(0.1, 5.0);
REXCVAR_DEFINE_DOUBLE(gta4_aim_assist_radius, 9.0, "GTA IV/Gameplay",
                      "Aim assist: largest assist cone around the body, in degrees at the "
                      "normal field of view (narrower when zoomed)")
    .range(0.5, 45.0);
REXCVAR_DEFINE_DOUBLE(gta4_aim_assist_radius_min, 2.0, "GTA IV/Gameplay",
                      "Aim assist: smallest assist cone around the body (far targets), in "
                      "degrees at the normal field of view")
    .range(0.0, 45.0);
REXCVAR_DEFINE_DOUBLE(gta4_aim_assist_slow_bubble, 0.4, "GTA IV/Gameplay",
                      "Aim assist: metres around the target's body where the look speed is "
                      "fully slowed")
    .range(0.0, 5.0);
REXCVAR_DEFINE_DOUBLE(gta4_aim_assist_slow_radius, 4.0, "GTA IV/Gameplay",
                      "Aim assist: largest fully slowed cone around the body, in degrees")
    .range(0.0, 45.0);
REXCVAR_DEFINE_DOUBLE(gta4_aim_assist_slowdown, 0.55, "GTA IV/Gameplay",
                      "Aim assist: look speed on a target (1 no slowdown, 0.2 a fifth)")
    .range(0.05, 1.0);
REXCVAR_DEFINE_DOUBLE(gta4_aim_assist_release, 0.6, "GTA IV/Gameplay",
                      "Aim assist: how much of the slowdown is dropped while steering away "
                      "from the target (0 none, 1 all)")
    .range(0.0, 1.0);
REXCVAR_DEFINE_DOUBLE(gta4_aim_assist_tracking, 0.6, "GTA IV/Gameplay",
                      "Aim assist: share of a target's movement (seen from the player) the "
                      "aim follows while on it and the player looks around or moves")
    .range(0.0, 1.0);
REXCVAR_DEFINE_DOUBLE(gta4_aim_assist_idle, 0.0, "GTA IV/Gameplay",
                      "Aim assist: share of the pull and tracking kept while the player "
                      "neither looks around nor moves (0: the crosshair never drifts by itself)")
    .range(0.0, 1.0);
REXCVAR_DEFINE_BOOL(gta4_aim_assist_snap, true, "GTA IV/Gameplay",
                    "Aim assist: when aiming starts, the crosshair snaps onto the target "
                    "nearest to it (GTA V style)");
REXCVAR_DEFINE_UINT32(gta4_aim_assist_snap_ms, 200, "GTA IV/Gameplay",
                      "Aim assist: how long the snap pulls after aiming starts")
    .range(0, 2000);
REXCVAR_DEFINE_DOUBLE(gta4_aim_assist_snap_strength, 0.45, "GTA IV/Gameplay",
                      "Aim assist: share of the angle the snap closes per 1/30 s")
    .range(0.0, 1.0);
REXCVAR_DEFINE_DOUBLE(gta4_aim_assist_range, 40.0, "GTA IV/Gameplay",
                      "Aim assist: farthest target, in metres")
    .range(2.0, 150.0);
REXCVAR_DEFINE_STRING(gta4_aim_assist_bone, "nearest", "GTA IV/Gameplay",
                      "Aim assist: where the crosshair is pulled: nearest (the nearest point of "
                      "the body), chest or head")
    .allowed({"nearest", "chest", "head"});
REXCVAR_DEFINE_BOOL(gta4_aim_assist_bones, true, "GTA IV/Gameplay",
                    "Aim assist: read the target's head bone (crouching, leaning, falling) "
                    "instead of a fixed height above the ped");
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
constexpr uint32_t kCamForward = 0x20, kCamPlace = 0x40, kCamFov = 0x60;
constexpr uint32_t kCamFlags1A8 = 0x1A8, kCamPed = 0x1E4;
constexpr uint32_t kCamPitch = 0x1F8, kCamHeading = 0x1FC;
constexpr uint32_t kCamReticleX = 0x224, kCamReticleY = 0x228;
constexpr uint8_t kModeMask = 0x30, kModeLock = 0x20;
// Peds.
constexpr uint32_t kPedMatrix = 0x20, kPedPlaceable = 0x10, kMatrixPos = 0x30;
constexpr uint32_t kPedHealth = 0x1E4, kPedDeathState = 0x9C4, kPedIntelligence = 0x21C;
constexpr uint32_t kPedFlags23C = 0x23C, kPedVehicle = 0xA80, kInVehicleBit = 0x20000000;
constexpr uint32_t kIntelNearbyPeds = 0x168, kNearbyPedCount = 16;
constexpr uint32_t kHeadBone = 0x4B5;
// The gameplay frame step (seconds).
constexpr uint32_t kFrameStep = 0x82C6C2AC;
// The stick readers' return addresses inside the stick step 0x825337F0.
constexpr uint32_t kLookLeftReturn = 0x82533860, kLookUpReturn = 0x8253387C;

constexpr double kPi = 3.14159265358979323846;
constexpr double kDeg = kPi / 180.0;
constexpr double kAspect = 16.0 / 9.0;  // reticle angle only; the pull is closed-loop
constexpr double kHeadLift = 0.62;      // head above the ped's origin without the bone
constexpr double kChestShare = 0.55;    // chest: this far from the hips to the head
constexpr double kBodyRadius = 0.22;    // the body capsule's radius, metres
constexpr double kLookActiveSpeed = 0.35;  // rad/s of look motion that counts as full input
constexpr double kMoveActiveSpeed = 1.5;   // m/s of player movement that counts as full input
constexpr uint64_t kAimRestartMs = 300;    // the aim camera idle this long: a new aim

thread_local double g_look_scale = 1.0;

struct Vec3 {
  double x = 0, y = 0, z = 0;
};
Vec3 Lerp(const Vec3& a, const Vec3& b, double t) {
  return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t};
}
double Dist(const Vec3& a, const Vec3& b) {
  return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
}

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
double SmoothStep(double edge0, double edge1, double x) {
  if (edge1 <= edge0) return x < edge0 ? 0.0 : 1.0;
  const double t = std::clamp((x - edge0) / (edge1 - edge0), 0.0, 1.0);
  return t * t * (3 - 2 * t);
}

uint64_t NowMs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

// A game function on its own frame below the hook's (the aim process has not
// started, so nothing below r1 is live). The 0x100 bytes just under r1 are
// left for an out buffer. Returns r3.
uint32_t Call(PPCContext& parent, uint8_t* base, void (*fn)(PPCContext&, uint8_t*), uint32_t r3,
              uint32_t r4, uint32_t r5) {
  PPCContext call = parent;
  call.r1.u32 = (parent.r1.u32 - 0x200u) & ~15u;
  call.r3.u64 = r3;
  call.r4.u64 = r4;
  call.r5.u64 = r5;
  call.lr = 0x82533CD0;
  fn(call, base);
  return call.r3.u32;
}
bool CallBool(PPCContext& parent, uint8_t* base, void (*fn)(PPCContext&, uint8_t*), uint32_t r3,
              uint32_t r4, uint32_t r5) {
  return (Call(parent, base, fn, r3, r4, r5) & 0xFF) != 0;
}
uint32_t OutBuffer(const PPCContext& parent) { return (parent.r1.u32 - 0xC0u) & ~15u; }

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

// The head bone's world position, or false when it looks wrong (no skeleton,
// a missing tag, or far from the ped).
bool HeadBone(PPCContext& ctx, uint8_t* base, uint32_t ped, const Vec3& origin, Vec3* out) {
  const uint32_t buffer = OutBuffer(ctx);
  for (uint32_t i = 0; i < 0x40; i += 4) StoreF32(base, buffer + i, 0.0f);
  Call(ctx, base, sub_822FC408, ped, buffer, kHeadBone);
  *out = V3(base, buffer + kMatrixPos);
  if (!Finite(*out)) return false;
  const double d = Dist(*out, origin);
  return d > 0.15 && d < 1.6;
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

// Heading and pitch of a direction, the camera's convention: forward =
// (-sin h cos p, cos h cos p, sin p).
void Angles(const Vec3& d, double* heading, double* pitch) {
  *heading = std::atan2(-d.x, d.y);
  *pitch = std::atan2(d.z, std::hypot(d.x, d.y));
}

// Angles on the view, around the reticle ray: u to the left (heading),
// v up (pitch), both in radians of arc.
struct Uv {
  double u = 0, v = 0;
  double Length() const { return std::hypot(u, v); }
};

struct View {
  Vec3 place;
  double ray_heading = 0, ray_pitch = 0, cos_pitch = 1;
  Uv Of(const Vec3& p) const {
    double h = 0, pt = 0;
    Angles({p.x - place.x, p.y - place.y, p.z - place.z}, &h, &pt);
    return {WrapPi(h - ray_heading) * cos_pitch, pt - ray_pitch};
  }
};

enum class Aim { kNearest, kChest, kHead };

struct Candidate {
  uint32_t ped = 0;
  Vec3 hips, head;
  double distance = 0;
  Uv nearest;      // the point of the body the pull goes to
  Uv center;       // the body's middle
  double gap = 0;  // angle from the reticle to the body (0 on it)
  bool hostile = false;
};

// The body capsule from the hips to the head, on the view.
void Shape(const View& view, Aim aim, Candidate* c) {
  const Vec3 mid = Lerp(c->hips, c->head, 0.5);
  c->distance = Dist(view.place, mid);
  c->center = view.Of(mid);
  if (aim != Aim::kNearest) {
    c->nearest = view.Of(aim == Aim::kHead ? c->head : Lerp(c->hips, c->head, kChestShare));
    c->gap = c->nearest.Length();
    return;
  }
  const Uv a = view.Of(c->hips), b = view.Of(c->head);
  const double abu = b.u - a.u, abv = b.v - a.v;
  const double len2 = abu * abu + abv * abv;
  const double t = len2 > 1e-12 ? std::clamp(-(a.u * abu + a.v * abv) / len2, 0.0, 1.0) : 0.0;
  const Uv n{a.u + abu * t, a.v + abv * t};
  const double radius = std::atan(kBodyRadius / std::max(c->distance, 0.5));
  const double len = n.Length();
  c->gap = std::max(0.0, len - radius);
  // The pull stops at the body's edge.
  c->nearest = len > 1e-9 ? Uv{n.u * (c->gap / len), n.v * (c->gap / len)} : Uv{};
}

struct State {
  uint32_t camera = 0;
  uint32_t target = 0;
  uint64_t last_run = 0;
  uint64_t aim_start = 0;
  uint32_t frames = 0;  // since the aim started
  uint64_t last_log = 0;
  // Tracking: the target's middle seen from the player, last frame.
  bool track_valid = false;
  double track_heading = 0, track_pitch = 0;
  // Input: the player's position and the look motion of last frame.
  bool player_valid = false;
  Vec3 player_pos;
  double look_speed = 0;   // rad/s, from the game's own angle change
  Uv look_motion;          // its direction on the view
  double cos_pitch = 1;     // of last frame's reticle ray, for the look motion
} g_state;

void Assist(PPCContext& ctx, uint8_t* base) {
  const uint32_t cam = ctx.r3.u32;
  if (!Plausible(cam)) return;
  const uint64_t now = NowMs();
  const bool log = REXCVAR_GET(gta4_aim_assist_log);
  if (cam != g_state.camera || now - g_state.last_run > kAimRestartMs) {  // a new aim
    const uint64_t keep_log = g_state.last_log;
    g_state = {};
    g_state.camera = cam;
    g_state.aim_start = now;
    g_state.last_log = keep_log;
  }
  g_state.last_run = now;
  ++g_state.frames;

  const uint8_t mode = *(base + cam + kCamFlags1A8) & kModeMask;
  const uint32_t player = U32(base, cam + kCamPed);
  if (mode != 0 || !Plausible(player) || Dead(base, player) || InVehicle(base, player)) {
    if (g_state.target && log)
      REXLOG_INFO("gta4-aim-assist: released target {:08X} ({})", g_state.target,
                  mode == kModeLock ? "game lock-on" : mode ? "close aim" : "player state");
    g_state.target = 0;
    g_state.track_valid = false;
    return;
  }
  const uint32_t intel = U32(base, player + kPedIntelligence);
  const Vec3 place = V3(base, cam + kCamPlace);
  const Vec3 fwd = V3(base, cam + kCamForward);
  const double fov = F32(base, cam + kCamFov);
  const double rx = (double(F32(base, cam + kCamReticleX)) - 0.5) * 2.0;
  const double ry = (0.5 - double(F32(base, cam + kCamReticleY))) * 2.0;
  Vec3 player_pos;
  float step = F32(base, kFrameStep);
  if (!Plausible(intel) || !Finite(place) || !Finite(fwd) || !(fov > 1 && fov < 150) ||
      !std::isfinite(rx) || !std::isfinite(ry) || !PedPosition(base, player, &player_pos) ||
      !(step > 0.0f) || !std::isfinite(step))
    return;
  step = std::min(step, 0.1f);

  // Input: the player moving (position change) or looking around (measured
  // after last frame's process).
  double move_speed = 0;
  if (g_state.player_valid) move_speed = Dist(player_pos, g_state.player_pos) / step;
  g_state.player_pos = player_pos;
  g_state.player_valid = true;
  const double activity = std::clamp(std::max(g_state.look_speed / kLookActiveSpeed,
                                              std::min(move_speed, 20.0) / kMoveActiveSpeed),
                                     0.0, 1.0);
  const double idle = REXCVAR_GET(gta4_aim_assist_idle);
  const double gate = idle + (1.0 - idle) * activity;

  // The reticle ray: the camera's heading less the reticle's x angle, its
  // pitch plus the y angle (as the process aims the head at the reticle).
  const double half = std::tan(fov * 0.5 * kDeg);
  const double x_angle = std::atan(half * std::clamp(rx, -1.0, 1.0));
  const double y_angle = std::atan(half / kAspect * std::clamp(ry, -1.0, 1.0));
  double cam_heading = 0, cam_pitch = 0;
  Angles(fwd, &cam_heading, &cam_pitch);
  View view;
  view.place = place;
  view.ray_heading = cam_heading - x_angle;
  view.ray_pitch = cam_pitch + y_angle;
  view.cos_pitch = std::max(std::cos(view.ray_pitch), 0.2);
  g_state.cos_pitch = view.cos_pitch;

  // Cones: a world-size bubble around the body, clamped (the clamps narrow
  // with the zoom; the bubble already does, being world-size).
  const double zoom = fov / 45.0;
  const double max_cone = REXCVAR_GET(gta4_aim_assist_radius) * kDeg * zoom;
  const double min_cone = std::min(REXCVAR_GET(gta4_aim_assist_radius_min) * kDeg * zoom, max_cone);
  const double max_slow = REXCVAR_GET(gta4_aim_assist_slow_radius) * kDeg * zoom;
  const double bubble = REXCVAR_GET(gta4_aim_assist_bubble);
  const double slow_bubble = REXCVAR_GET(gta4_aim_assist_slow_bubble);
  auto outer_cone = [&](double distance) {
    return std::clamp(std::atan(bubble / std::max(distance, 0.5)), min_cone, max_cone);
  };
  auto slow_cone = [&](double distance, double outer) {
    return std::min(std::clamp(std::atan(slow_bubble / std::max(distance, 0.5)), min_cone * 0.5,
                               std::max(max_slow, min_cone * 0.5)),
                    outer);
  };

  const double range = REXCVAR_GET(gta4_aim_assist_range);
  const bool any_ped = std::string_view(REXCVAR_GET(gta4_aim_assist_targets)) == "all";
  const std::string_view aim_name = REXCVAR_GET(gta4_aim_assist_bone);
  const Aim aim = aim_name == "head" ? Aim::kHead : aim_name == "chest" ? Aim::kChest : Aim::kNearest;
  const bool line_of_sight = REXCVAR_GET(gta4_aim_assist_line_of_sight);
  const bool snapping = REXCVAR_GET(gta4_aim_assist_snap) && g_state.frames >= 2 &&
                        now - g_state.aim_start < REXCVAR_GET(gta4_aim_assist_snap_ms);

  // Candidates inside their cone (a held target keeps a wider one; the snap
  // looks a little wider too). The head is a fixed height here; the picked
  // target's head bone is read below.
  std::array<Candidate, kNearbyPedCount> found{};
  size_t count = 0;
  for (uint32_t i = 0; i < kNearbyPedCount; ++i) {
    const uint32_t ped = U32(base, intel + kIntelNearbyPeds + i * 4);
    if (!ped) break;
    if (!Plausible(ped) || ped == player || Dead(base, ped)) continue;
    Candidate c;
    c.ped = ped;
    if (!PedPosition(base, ped, &c.hips)) continue;
    c.head = {c.hips.x, c.hips.y, c.hips.z + kHeadLift};
    if (Dist(c.hips, player_pos) > range) continue;
    Shape(view, aim, &c);
    if (!(c.distance > 0.5)) continue;
    const double cone =
        outer_cone(c.distance) * (ped == g_state.target ? 1.3 : 1.0) * (snapping ? 1.5 : 1.0);
    if (c.gap > cone) continue;
    found[count++] = c;
  }
  auto score = [&](const Candidate& c) {
    return c.gap * (c.ped == g_state.target ? 0.6 : 1.0) + c.center.Length() * 0.1 +
           c.distance * 0.0005;
  };
  std::sort(found.begin(), found.begin() + count,
            [&](const Candidate& a, const Candidate& b) { return score(a) < score(b); });

  Candidate* pick = nullptr;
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

  if (!pick) {
    if (g_state.target && log) REXLOG_INFO("gta4-aim-assist: lost target {:08X}", g_state.target);
    g_state.target = 0;
    g_state.track_valid = false;
    return;
  }
  bool bone = false;
  if (REXCVAR_GET(gta4_aim_assist_bones)) {
    Vec3 head;
    if (HeadBone(ctx, base, pick->ped, pick->hips, &head)) {
      pick->head = head;
      Shape(view, aim, pick);
      bone = true;
    }
  }
  const bool new_target = pick->ped != g_state.target;
  if (new_target && log)
    REXLOG_INFO("gta4-aim-assist: target {:08X} ({}) at {:.1f} m, {:.2f} deg off the body, "
                "head {}{}",
                pick->ped, pick->hostile ? "hostile" : "ped", pick->distance, pick->gap / kDeg,
                bone ? "bone" : "estimated", snapping ? ", snap" : "");
  g_state.target = pick->ped;

  const double outer = outer_cone(pick->distance) * (snapping ? 1.5 : 1.0);
  const double slow_zone = slow_cone(pick->distance, outer);

  // Slowdown: full near the body, easing back to 1 at the cone's edge; eased
  // off while steering away from the target.
  const double slow = REXCVAR_GET(gta4_aim_assist_slowdown);
  double scale = slow + (1.0 - slow) * SmoothStep(slow_zone, outer, pick->gap);
  const Uv toward = pick->gap > 0 ? pick->nearest : pick->center;
  const double motion = g_state.look_motion.Length(), toward_len = toward.Length();
  double away = 0;
  if (motion > 1e-6 && toward_len > 1e-6)
    away = std::max(0.0, -(g_state.look_motion.u * toward.u + g_state.look_motion.v * toward.v) /
                             (motion * toward_len));
  scale += (1.0 - scale) * away * REXCVAR_GET(gta4_aim_assist_release);
  g_look_scale = scale;

  // Pull onto the body, fading out toward the cone's edge so a target
  // entering it does not jerk the aim. The snap ignores the input gate.
  const double strength = snapping ? REXCVAR_GET(gta4_aim_assist_snap_strength)
                                   : REXCVAR_GET(gta4_aim_assist_strength);
  const double edge = snapping ? 1.0 : 1.0 - SmoothStep(outer * 0.7, outer, pick->gap);
  const double share = (1.0 - std::pow(1.0 - std::min(strength, 0.999), double(step) * 30.0)) *
                       edge * (snapping ? 1.0 : gate);
  Uv pull{pick->nearest.u * share, pick->nearest.v * share};

  // Tracking: follow the target's middle as seen from the player (its own
  // movement and the player's strafing; not the camera's swing) while near.
  double track_h = 0, track_p = 0;
  {
    double h = 0, p = 0;
    const Vec3 mid = Lerp(pick->hips, pick->head, 0.5);
    Angles({mid.x - player_pos.x, mid.y - player_pos.y, mid.z - player_pos.z}, &h, &p);
    if (g_state.track_valid && !new_target) {
      const double dh = WrapPi(h - g_state.track_heading), dp = p - g_state.track_pitch;
      if (std::abs(dh) < 0.15 && std::abs(dp) < 0.15) {
        const double near = 1.0 - SmoothStep(slow_zone, outer, pick->gap);
        const double k = REXCVAR_GET(gta4_aim_assist_tracking) * near * gate;
        track_h = dh * k;
        track_p = dp * k;
      }
    }
    g_state.track_valid = true;
    g_state.track_heading = h;
    g_state.track_pitch = p;
  }

  const float heading = F32(base, cam + kCamHeading);
  const float pitch = F32(base, cam + kCamPitch);
  if (!std::isfinite(heading) || !std::isfinite(pitch)) return;
  const double add_h = pull.u / view.cos_pitch + track_h, add_p = pull.v + track_p;
  const float new_heading = float(heading + add_h), new_pitch = float(pitch + add_p);
  StoreF32(base, cam + kCamHeading, new_heading);
  StoreF32(base, cam + kCamPitch, new_pitch);

  if (log && now - g_state.last_log >= 500) {
    g_state.last_log = now;
    REXLOG_INFO("gta4-aim-assist: target {:08X} {:.1f} m off {:.2f} deg (cone {:.2f}, slow {:.2f}), "
                "pull {:.3f} deg, track h {:.3f} p {:.3f} deg, look x{:.2f} (away {:.2f}), input "
                "{:.2f} (look {:.2f} rad/s, move {:.1f} m/s){}",
                pick->ped, pick->distance, pick->gap / kDeg, outer / kDeg, slow_zone / kDeg,
                pull.Length() / kDeg, track_h / kDeg, track_p / kDeg, scale, away, gate,
                g_state.look_speed, move_speed, snapping ? ", snap" : "");
  }
}

// After the process: the angles' change from what went in (after the
// assist's own write) is the player's own look motion.
void Measure(uint8_t* base, uint32_t cam, uint8_t mode_before, float heading_in, float pitch_in) {
  const float step = std::min(F32(base, kFrameStep), 0.1f);
  const double dh = WrapPi(double(F32(base, cam + kCamHeading)) - heading_in);
  const double dp = double(F32(base, cam + kCamPitch)) - pitch_in;
  if (cam != g_state.camera || !(step > 0.0f) || !std::isfinite(dh) || !std::isfinite(dp) ||
      mode_before != 0) {
    g_state.look_speed = 0;
    g_state.look_motion = {};
    return;
  }
  g_state.look_motion = {dh * g_state.cos_pitch, dp};
  g_state.look_speed = g_state.look_motion.Length() / step;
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
  const uint32_t cam = ctx.r3.u32;
  g_look_scale = 1.0;
  if (ctx.r1.u32 >= 0x1000) Assist(ctx, base);
  const bool valid = Plausible(cam);
  const uint8_t mode = valid ? (*(base + cam + kCamFlags1A8) & kModeMask) : 0xFF;
  const float heading_in = valid ? F32(base, cam + kCamHeading) : 0.0f;
  const float pitch_in = valid ? F32(base, cam + kCamPitch) : 0.0f;
  struct Reset {
    ~Reset() { g_look_scale = 1.0; }
  } reset;
  __imp__sub_82533CD0(ctx, base);
  if (valid) Measure(base, cam, mode, heading_in, pitch_in);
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
