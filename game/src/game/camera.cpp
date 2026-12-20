// Third-person camera on the right stick and camera-relative movement on the left (research\free_movement.md).
// Settings file: free_camera, free_movement, invert_look_y, invert_look_x, camera_sensitivity (percent).
// ETM_FREE_CAMERA=0 and ETM_FREE_MOVEMENT=0 switch them off too.
// Movement polish (research\movement_polish.md): ETM_SMOOTH_MOVEMENT=0 gives the first version of free movement,
// ETM_LEAN=0 stops passing a turn value to the animation scripts, ETM_AIR_STICK=0 keeps tank bits in the air.
// Camera collision (research\camera_collision.md): ETM_CAMERA_COLLISION=0 leaves the game's own.
// Clipping fixes (research\camera_clipping.md): ETM_CAMERA_RAYFIX=0, ETM_CAMERA_SMALLBALL=0, ETM_CAMERA_RAYS=0,
// ETM_CAMERA_CLEARANCE=0 (or =units, default 10) switch the parts off; ETM_CAMERA_LOG=1 logs which test set the limit.
// Hooks: 0x193190 (pad to action bits), 0x17A9D0 (ideal camera), 0x17DD30 (camera update) and 0x138890 (world sweep,
// only to note where the camera was before the game's own collision). Calls 0x186210 (rotate character) and 0x138890.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iterator>

#include "camera_bodies.h"  // LOCAL (ETM)
#include "core/input.h"
#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"

// in game_info.cpp's option table
bool etm_free_camera = true;
float etm_camera_pos[3] = {};  // LOCAL (ETM): the collided camera position, read by lockon.cpp
bool etm_camera_pos_valid = false;
bool etm_free_movement = true;
bool etm_invert_look_y = false;
bool etm_invert_look_x = false;
uint32_t etm_camera_sensitivity = 100;

X86_EXTERN_FUNC(__imp__sub_00193190);
X86_EXTERN_FUNC(__imp__sub_0017A9D0);
X86_EXTERN_FUNC(__imp__sub_0017DD30);
X86_EXTERN_FUNC(__imp__sub_00138890);

#include "ps2_controls.h"
#include "keyboard.h"

namespace etm_lockon {
struct Result { bool eat_look, own_body, camera_follows; };
Result Tick(X86Context& ctx, uint32_t bits_va, uint32_t character, const input::Pad& pad, float camera_yaw, float dt,
            bool free_move);
}

namespace {

constexpr float kRad = 0.01745329252f;
constexpr float kYawSpeed = 190.0f, kPitchSpeed = 120.0f;  // degrees per second, stick fully over
constexpr float kPitchDown = -50.0f, kPitchUp = 30.0f;
constexpr float kTurnSpeed = 800.0f, kReverseSpeed = 1500.0f;  // body toward the stick, degrees per second
constexpr float kLookDeadZone = 0.15f, kMoveDeadZone = 0.25f, kRunFrom = 0.75f;
constexpr float kMousePitch = 0.5f;  // LOCAL (ETM): first person, look value for a degree of mouse in one tick
constexpr uint16_t kRightThumb = 0x80;

constexpr uint32_t kBitForward = 0x1, kBitRun = 0x40, kBitWalk = 0x80, kBitNewDirection = 0x100, kBitLook = 0x20000000;
// back, strafe, turn, fast turn, strafe side
constexpr uint32_t kBitsTank = 0x2 | 0x4 | 0x8 | 0x10 | 0x20 | 0x200 | 0x400000 | 0x800000;
// character +0x2EC: the game's own first person mask, plus hiding (0x80) and in the air (0x800)
constexpr uint32_t kStateBusy = 0x100067C | 0x80 | 0x800;
constexpr uint32_t kStateInAir = 0x800, kStateJumping = 0x400, kContactWall = 0x8000;
constexpr uint32_t kBitJump = 0x400, kBitKick = 0x10000, kBitPunch = 0x20000;

// Polished movement. Stick values are after the radial dead zone, 0..1.
constexpr float kKeepMoving = 0.18f;    // dead zone to stop; kMoveDeadZone to start
constexpr float kWalkBelow = 0.60f;     // run -> walk; kRunFrom for walk -> run
constexpr float kStartWalk = 0.08f;     // a stick on its way to full gets this long before a walk starts, seconds
constexpr float kDropToWalk = 0.12f;    // the stick must stay low this long
constexpr float kRelease = 0.09f;       // a stick crossing the centre does not stop the character
constexpr float kRateStart = 900.0f, kRateWalk = 420.0f, kRateRun = 540.0f, kRateReverse = 720.0f;  // degrees per second
constexpr float kTurnAccel = 5000.0f;   // degrees per second squared
constexpr float kTurnGain = 12.0f;      // rate per degree left, so the turn eases out
constexpr float kFullLean = 450.0f;     // turn rate that gives the scripts a full turn value

struct State {
    bool have = false;  // yaw and pitch hold a camera
    bool live = false;  // the last tick was a third person tick on foot
    bool r3 = false;
    float yaw = 0, pitch = 0, body = 0;
    std::chrono::steady_clock::time_point last{};
} g;

struct Motion {
    int gait = 0;  // 0 standing, 1 walk, 2 run
    float rate = 0;  // turn rate, degrees per second, positive right
    float starting = 0, low = 0, released = 0;  // seconds
    float side = 0;  // direction of the last turn, -1 or 1
} m;
// sign of the game's turn value with the stick to the right; learnt from what it computes itself
float g_turn_sign = 1;

float ReadFloat(uint32_t va) {
    float f;
    std::memcpy(&f, kernel::HostPtr(va), 4);
    return f;
}
void WriteFloat(uint32_t va, float f) { std::memcpy(kernel::HostPtr(va), &f, 4); }

float Wrap(float a) { return std::remainder(a, 360.0f); }

bool Enabled(bool setting, const char* variable) {
    const char* v = std::getenv(variable);
    return setting && (!v || std::strcmp(v, "0") != 0);
}
bool CameraOn() { return Enabled(etm_free_camera, "ETM_FREE_CAMERA"); }
// movement needs a camera that does not follow the body
bool MovementOn() { return CameraOn() && Enabled(etm_free_movement, "ETM_FREE_MOVEMENT"); }
bool SmoothOn() { return Enabled(true, "ETM_SMOOTH_MOVEMENT"); }

// walk/run/stop with hysteresis and short delays, so that the game's start and stop animations are not set off by noise
void UpdateGait(bool held, float move, float dt) {
    if (!held) {
        m.starting = m.low = 0;
        m.released += dt;
        if (m.released >= kRelease) m.gait = 0;
        return;
    }
    m.released = 0;
    const bool run = move >= (m.gait == 2 ? kWalkBelow : kRunFrom);
    if (m.gait == 0) {
        m.starting += dt;
        if (run) m.gait = 2;
        else if (m.starting >= kStartWalk) m.gait = 1;
    } else if (run) {
        m.gait = 2;
        m.low = 0;
    } else if (m.gait == 2) {
        m.low += dt;
        if (m.low >= kDropToWalk) m.gait = 1;
    }
    if (m.gait) m.starting = 0;
}

// How far to turn the body this tick. delta: degrees left to the stick's direction. scripted: what the animation
// scripts turned it since the last tick, which counts towards the same turn.
float TurnStep(float delta, float scripted, float dt) {
    // near 180 the shorter way flips with stick noise: keep turning the way we were
    if (std::fabs(delta) > 150.0f && m.side != 0 && delta * m.side < 0) delta += 360.0f * m.side;
    if (std::fabs(delta) > 5.0f) m.side = delta > 0 ? 1.0f : -1.0f;
    float top = m.gait == 0 ? kRateStart : m.gait == 1 ? kRateWalk : kRateRun;
    if (std::fabs(delta) > 135.0f) top = std::max(top, kRateReverse);
    const float want = std::clamp(delta * kTurnGain, -top, top);
    m.rate += std::clamp(want - m.rate, -kTurnAccel * dt, kTurnAccel * dt);
    float step = m.rate * dt;
    if (step * delta > 0 && std::fabs(step) > std::fabs(delta)) step = delta;
    if (step * scripted > 0) step = std::copysign(std::max(std::fabs(step) - std::fabs(scripted), 0.0f), step);
    return step;
}

uint32_t Deref(uint32_t va) { return va ? kernel::R32(va) : 0; }

struct World {
    uint32_t level_type, cutscene, mode, character;
};

// false while the objects are not there (menus, loading)
bool ReadWorld(World& w) {
    uint32_t level = kernel::R32(0x376FD0), game = kernel::R32(0x376EF0), camera = kernel::R32(0x376D30);
    if (!level || !game || !camera) return false;
    uint32_t player = Deref(game + 0x3C);
    w.level_type = kernel::R32(level + 0xF8);
    w.cutscene = kernel::R32(game + 0x170);
    w.mode = kernel::R32(camera + 0x2D4);
    w.character = player ? kernel::R32(player + 0x188) : 0;
    return w.character != 0;
}

// character matrix +0x40: rows right, up, forward 0x10 apart. Heading as 0x183850 has it; larger turns right.
float Heading(uint32_t character) {
    return std::atan2(-ReadFloat(character + 0x48), ReadFloat(character + 0x40)) / kRad;
}

void Turn(X86Context& ctx, uint32_t character, float degrees) {
    uint32_t bits;
    std::memcpy(&bits, &degrees, 4);
    const uint32_t ecx = ctx.ecx;
    ctx.ecx = character;  // thiscall
    kernel::CallGuest(ctx, 0x186210, {bits});
    ctx.ecx = ecx;
}

// radial dead zone, rescaled to 0..1
float Stick(int16_t x, int16_t y, float dead, float& out_x, float& out_y) {
    float fx = std::clamp(x / 32767.0f, -1.0f, 1.0f), fy = std::clamp(y / 32767.0f, -1.0f, 1.0f);
    float length = std::sqrt(fx * fx + fy * fy);
    out_x = out_y = 0;
    if (length <= dead) return 0;
    float scaled = std::min((length - dead) / (1.0f - dead), 1.0f);
    out_x = fx / length * scaled;
    out_y = fy / length * scaled;
    return scaled;
}

// one line per change of what the new behaviour is gated on
void LogGates(const World& w, uint32_t fighting, uint32_t latched, bool movement) {
    uint32_t state = kernel::R32(w.character + 0x2EC), contact = kernel::R32(w.character + 0x2C4);
    uint32_t attached = kernel::R32(w.character + 0x338), invert = kernel::R32(0x376FE4);
    const uint32_t now[] = {w.level_type, w.cutscene, w.mode, fighting, latched, state, contact & 0x1C000, attached,
                            uint32_t(movement)};
    static uint32_t before[std::size(now)];
    static int lines = 0;
    if (!std::memcmp(now, before, sizeof(now)) || lines >= 600) return;
    std::memcpy(before, now, sizeof(now));
    lines++;
    LOGR("etm camera: level %u cutscene %u mode %X fighting %u latched %u state %08X contact %08X attached %X "
         "gameinvert %u freemove %d",
         w.level_type, w.cutscene, w.mode, fighting, latched, state, contact, attached, invert, int(movement));
}

// Camera collision. The game's own is a ray with no width, which leaves the near plane's corners in the wall, and it
// pulls the camera along a line from the look-at point rather than along the line it tested.
constexpr float kMinRadius = 14.0f, kMaxRadius = 30.0f;  // the character keeps 40 from walls
constexpr float kSoftExtra = 12.0f, kSoftMax = 38.0f;    // a wider cast that starts the pull-in early (door frames)
constexpr float kSoftInRate = 14.0f, kOutRate = 4.0f;    // per second
constexpr float kHold = 0.20f;                           // seconds clear before the camera goes back out
// LOCAL (ETM) near distance = [0x387434] (1.0, from 0x33D70C), read by the projection builder 0x176EA0; 0x376A34 (0.01)
// is something else (research\camera_pipeline.md). Half angles: 0x376A44 is passed to 0x177D00, 0x376A48 = its +0x44.
constexpr uint32_t kViewNear = 0x387434, kViewHalfH = 0x376A48 - 4, kViewHalfV = 0x376A48;  // main view, 0x376A04

struct Boom {
    bool live = false;
    float part = 1.0f;  // share of the full length in use
    float raise = 0;    // 0 to 1, how far the boom is tilted up to clear an obstacle
    float clear = 0;    // seconds since something last wanted it shorter
    float swing = 0, swing_target = 0;  // LOCAL (ETM) degrees about the vertical, round an obstacle behind the player
    bool snap = false;  // LOCAL (ETM) next tick takes the new boom length at once (a swing cut past an obstacle)
    float pivot[3] = {};
    std::chrono::steady_clock::time_point last{};
} boom;

struct Capture {
    uint32_t camera = 0, cache = 0;
    bool have = false;
    float position[3];
};
thread_local Capture g_capture;

bool CollisionOn() { return CameraOn() && Enabled(true, "ETM_CAMERA_COLLISION"); }

void ReadVec(uint32_t va, float* v) {
    for (int i = 0; i < 3; i++) v[i] = ReadFloat(va + 4 * i);
}
float Distance(const float* a, const float* b) {
    return std::sqrt((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]));
}

// LOCAL (ETM) research\camera_clipping.md. 0x138890 repeats "cast; 0x135130 moves the start to the contact and, with
// most hits != 0, slides the end along the surface; cast again" until a cast is clear or its hit counter equals the
// most-hits argument. The counter ([esp+0x1C] in the 3-push frame, set to -1 at 0x1388C8) starts at -1 for balls and
// rays alike and is 0 after the first hit, so most hits 0 (what the game's camera passes) = exactly one cast, and 1 =
// a second cast along the slid line, whose t (of a new, shorter line) or 1.0 is what +0xD0 then holds. The first
// hit's t is also kept at +0xE0 (0x1351D5, -1 = none). Build 35 showed rays with most hits 1 or [0x377144]+1: almost
// all came back t = 1 with the hit flag set. ETM_CAMERA_RAYFIX=0: the old call (most hits 1).
bool RayFixOn() {
    static const bool on = Enabled(true, "ETM_CAMERA_RAYFIX");
    return on;
}
struct SweepStats {
    uint32_t rays = 0, ray_hits = 0, ray_flag_only = 0;  // flag only: +0xBC bit 0 set (hit) but t = 1
} g_sweep_stats;

// How far a ball of this radius (0: a ray) gets from a to b, 0..1, through the level and the moving objects.
// 0x138890, cdecl: from*, to* (both written back), radius, 0, 0, most hits, cache (0: the shared one), materials to
// pass through, use cache, only check cache, set up only, rays test moving objects too. Returns the cache; +0xD0 = t.
// Faces are one-sided and a face is skipped when the start is less than the radius in front of its plane (0x137BB4).
float Sweep(X86Context& ctx, const float* a, const float* b, float radius) {
    if (Distance(a, b) < 0.5f) return 1.0f;
    const uint32_t esp = ctx.esp;
    ctx.esp -= 0x20;
    const uint32_t from = ctx.esp, to = ctx.esp + 0x10;
    for (int i = 0; i < 3; i++) {
        WriteFloat(from + 4 * i, a[i]);
        WriteFloat(to + 4 * i, b[i]);
    }
    uint32_t r;
    std::memcpy(&r, &radius, 4);
    const bool ray = radius == 0.0f;
    const uint32_t hits = RayFixOn() ? 0 : 1;  // balls too: their old result was the slid second cast's
    const uint32_t result = kernel::CallGuest(ctx, 0x138890, {from, to, r, 0, 0, hits, 0, 0, 0, 0, 0, 1});
    ctx.esp = esp;
    float t = ReadFloat(result + 0xD0);
    if (RayFixOn()) {
        // the first hit, whatever the loop did after it
        const float first = ReadFloat(result + 0xE0);
        if (first >= 0.0f && first < 1.0f) t = std::min(t >= 0.0f ? t : 1.0f, first);
    }
    const bool hit = t >= 0.0f && t < 1.0f;
    if (ray) {
        g_sweep_stats.rays++;
        if (hit) g_sweep_stats.ray_hits++;
        else if (kernel::R32(result + 0xBC) & 1) g_sweep_stats.ray_flag_only++;
    }
    return hit ? t : 1.0f;
}

void Cross(const float* a, const float* b, float* out) {
    out[0] = a[1] * b[2] - a[2] * b[1];
    out[1] = a[2] * b[0] - a[0] * b[2];
    out[2] = a[0] * b[1] - a[1] * b[0];
}
bool Normalize(float* v) {
    const float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l < 1e-4f) return false;
    for (int i = 0; i < 3; i++) v[i] /= l;
    return true;
}
// sideways and up across the boom from a to b (y is up)
void Across(const float* a, const float* b, float* right, float* up) {
    float d[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
    if (!Normalize(d)) d[0] = 1, d[1] = d[2] = 0;
    const float world_up[3] = {0, 1, 0};
    Cross(world_up, d, right);
    if (!Normalize(right)) right[0] = 1, right[1] = right[2] = 0;  // straight up or down
    Cross(d, right, up);
    Normalize(up);
}

// LOCAL (ETM) switches for the parts added against clipping (research\camera_clipping.md)
bool PartOn(const char* variable) {
    const char* v = std::getenv(variable);
    return !v || std::strcmp(v, "0") != 0;
}
// Room around the eye that must be clear: rays out from the camera to the sides, up and down. They start where the
// boom tests just found clear, so (unlike balls from the head) they see a wall the head stands in the plane of, as in
// a doorway. ETM_CAMERA_CLEARANCE=0 off, =units to change it.
float ClearanceRadius() {
    static const float r = [] {
        const char* v = std::getenv("ETM_CAMERA_CLEARANCE");
        return v && *v ? std::clamp(float(std::atof(v)), 0.0f, 40.0f) : 10.0f;
    }();
    return r;
}
// smallest clear share of the probes, 1 = nothing within the radius
float Clearance(X86Context& ctx, const float* at, const float* right, const float* up, float r) {
    float worst = 1.0f;
    const float* axes[2] = {right, up};
    for (const float* axis : axes)
        for (float s : {1.0f, -1.0f}) {
            float end[3];
            for (int i = 0; i < 3; i++) end[i] = at[i] + axis[i] * r * s;
            worst = std::min(worst, Sweep(ctx, at, end, 0.0f));
        }
    return worst;
}

// distance from the eye to a corner of the near plane, plus a little
float NearRadius() {
    const float near_z = ReadFloat(kViewNear), h = ReadFloat(kViewHalfH), v = ReadFloat(kViewHalfV);
    if (!(near_z > 0 && near_z < 100 && h > 1 && h < 85 && v > 1 && v < 85)) return 20.0f;
    const float th = std::tan(h * kRad), tv = std::tan(v * kRad);
    const float corner = near_z * std::sqrt(1 + th * th + tv * tv);
    static float logged = 0;
    if (std::fabs(corner - logged) > 1.0f) {
        logged = corner;
        LOGR("etm camera: near %.2f half fov %.1f x %.1f, near corner %.2f", near_z, h, v, corner);
    }
    return std::clamp(corner + 2.0f, kMinRadius, kMaxRadius);
}

// pulls the camera in along the line from the character's head; position is where the camera would be
void Collide(X86Context& ctx, uint32_t character, float* position) {
    float origin[3], anchor[3], pivot[3];
    ReadVec(character + 0x70, origin);
    float height = ReadFloat(character + 0x404) - origin[1];  // as in the ideal camera hook
    if (!(height > 0 && height < 250)) height = 100;
    pivot[0] = origin[0];
    pivot[1] = origin[1] + height;
    pivot[2] = origin[2];
    // the point the game casts its own camera ray from: inside the body, so never inside a wall or ceiling
    ReadVec(character + 0x3F4, anchor);
    if (!(Distance(anchor, origin) < 250)) {
        anchor[0] = origin[0];
        anchor[1] = origin[1] + height * 0.5f;
        anchor[2] = origin[2];
    }
    const float radius = NearRadius();

    // LOCAL (ETM) research\camera_clipping.md: a ball skips every face whose plane is closer to the start than its
    // radius (14..30 here), e.g. the wall the player stands in the plane of in a doorway, or a ceiling just over the
    // head. A small ball and (now working) rays cover those. ETM_CAMERA_SMALLBALL=0, ETM_CAMERA_RAYS=0 switch them off.
    static const bool small_ball = PartOn("ETM_CAMERA_SMALLBALL"), corner_rays = PartOn("ETM_CAMERA_RAYS");
    constexpr float kSmallBall = 4.0f;
    const float rise = Distance(anchor, pivot);
    if (rise >= 0.5f) {  // a low ceiling or a lintel over the head
        float t = Sweep(ctx, anchor, pivot, radius);
        t = std::min(t, Sweep(ctx, anchor, pivot, 0.0f));
        if (small_ball) t = std::min(t, Sweep(ctx, anchor, pivot, kSmallBall));
        if (t < 1.0f) {
            // keep the ball's radius (or at least a few units) under the surface
            const float part = std::max(t - std::max(kSmallBall, 1.0f) / rise, 0.0f);
            for (int i = 0; i < 3; i++) pivot[i] = anchor[i] + (pivot[i] - anchor[i]) * part;
        }
    }

    // LOCAL (ETM) swing: when the boom collapses, the camera is moved round the player (about the vertical through the
    // head) to where there is room, instead of sitting in his head; the view keeps its direction, so this reads as an
    // over-the-shoulder view. The collision below still runs on the swung line. ETM_CAMERA_SWING=0 off.
    static const bool swing_on = PartOn("ETM_CAMERA_SWING");
    auto rotate_y = [&](float* p, float degrees) {
        const float s = std::sin(degrees * kRad), c = std::cos(degrees * kRad);
        const float dx = p[0] - pivot[0], dz = p[2] - pivot[2];
        p[0] = pivot[0] + dx * c - dz * s;
        p[2] = pivot[2] + dx * s + dz * c;
    };
    const bool was_live = boom.live && std::chrono::duration<float>(std::chrono::steady_clock::now() - boom.last).count() <= 0.25f;
    // only the third person camera swings: the fight / lock-on camera (mode 1) and blends keep their aim
    const uint32_t cam_object = kernel::R32(0x376D30);
    const bool swing_mode = cam_object && kernel::R32(cam_object + 0x2D4) == 2;
    if (!was_live || !swing_on || !swing_mode) boom.swing = boom.swing_target = 0, boom.snap = false;
    float wanted[3];
    std::memcpy(wanted, position, sizeof(wanted));
    if (std::fabs(boom.swing) > 0.5f) rotate_y(position, boom.swing);

    // LOCAL (ETM) height band (user screenshot, build 44: camera at knee height looking steeply up at Niobe in a
    // corridor). Nothing in the collision lowers the camera; the right stick's pitch does: kPitchUp 30 with a 229 boom
    // puts the eye ~115 below the head, about knee height. The original third person has no pitch at all. So in
    // third person the eye is kept between ETM_CAMERA_MIN_HEIGHT (default 0.5) and ETM_CAMERA_MAX_HEIGHT (default 2.0)
    // times the head height above the feet, by SHORTENING the boom along its own line: the view direction and the
    // character's place on screen stay, the camera just comes closer instead of lower. 0 = no limit.
    static const float min_height = [] {
        const char* v = std::getenv("ETM_CAMERA_MIN_HEIGHT");
        return v && *v ? std::clamp(float(std::atof(v)), 0.0f, 1.0f) : 0.5f;
    }();
    static const float max_height = [] {
        const char* v = std::getenv("ETM_CAMERA_MAX_HEIGHT");
        return v && *v ? std::max(float(std::atof(v)), 0.0f) : 2.0f;
    }();
    if (swing_mode) {
        const float drop = pivot[1] - position[1];  // > 0: eye below the head
        const float low = origin[1] + height * min_height, high = origin[1] + height * max_height;
        float f = 1.0f;
        if (min_height > 0.0f && position[1] < low && drop > 1.0f) f = std::max(pivot[1] - low, 0.0f) / drop;
        if (max_height > 0.0f && position[1] > high && -drop > 1.0f && pivot[1] < high)
            f = std::min(f, (high - pivot[1]) / -drop);
        if (f < 1.0f) {
            f = std::max(f, 0.15f);  // never all the way into the head; the clearance probes keep it off the floor
            for (int i = 0; i < 3; i++) position[i] = pivot[i] + (position[i] - pivot[i]) * f;
            std::memcpy(wanted, position, sizeof(wanted));  // the swing search works on the same line
            if (std::fabs(boom.swing) > 0.5f) rotate_y(wanted, -boom.swing);
        }
    }

    const float length = Distance(pivot, position);
    if (length < 1.0f) return;
    const float skin = 1.0f / length;
    float hard = 1.0f, soft = 1.0f;
    int limiter = 0;  // for the log: which test set the hard limit
    auto cap = [&](float part, int which) {
        part = std::max(part, 0.0f);
        if (part < hard) hard = part, limiter = which;
    };
    float t = Sweep(ctx, pivot, position, radius);
    if (t < 1.0f) cap(t - skin, 1);
    // a ray too: the ball misses a face it already overlaps at the start
    t = Sweep(ctx, pivot, position, 0.0f);
    if (t < 1.0f) cap(t - radius / length, 2);
    if (small_ball) {
        t = Sweep(ctx, pivot, position, kSmallBall);
        if (t < 1.0f) cap(t - radius / length, 3);
    }
    float right[3], up[3];
    Across(pivot, position, right, up);
    if (corner_rays) {
        // four rays from the head to the edges of the eye's surroundings: what slips past the centre line (pillar
        // edges, door frames, railings)
        const float* axes[2] = {right, up};
        for (const float* axis : axes)
            for (float s : {1.0f, -1.0f}) {
                float end[3];
                for (int i = 0; i < 3; i++) end[i] = position[i] + axis[i] * radius * s;
                t = Sweep(ctx, pivot, end, 0.0f);
                if (t < 1.0f) cap(t - 2.0f * skin, 4);
            }
    }
    // the eye's own surroundings, where the boom stops: walk it in until the sides are clear, or keep the place with
    // the most room
    const float clearance = ClearanceRadius();
    if (clearance > 0.5f && hard > 0.0f) {
        float best_part = hard, best_room = -1.0f, p = hard;
        for (int step = 0; step < 6 && p * length > 2.0f; step++) {
            float at[3];
            for (int i = 0; i < 3; i++) at[i] = pivot[i] + (position[i] - pivot[i]) * p;
            const float room = Clearance(ctx, at, right, up, clearance);
            if (room > best_room + 0.05f) best_room = room, best_part = p;
            if (room >= 0.999f) break;
            p *= 0.75f;
        }
        if (best_room >= 0.0f) cap(best_part, 5);
    }
    // The wide cast starts the pull-in early at door frames. Build 35: it also caught walls beside the line (not between
    // head and camera) and held the boom at 0.10 for a minute. Now it only counts when a hard test hit something too,
    // and it may not take the boom under kSoftFloor. ETM_CAMERA_SOFT=0 off.
    static const bool soft_on = PartOn("ETM_CAMERA_SOFT");
    constexpr float kSoftFloor = 0.5f;
    if (soft_on && hard < 1.0f) {
        t = Sweep(ctx, pivot, position, std::min(radius + kSoftExtra, kSoftMax));
        if (t < 1.0f) soft = std::max(t - skin, std::min(kSoftFloor, hard));
    }
    const float want = std::min(hard, soft);
    etm_camera_tick.flags |= uint32_t(limiter) << 24;  // LOCAL (ETM) which test, for the trace

    const auto now = std::chrono::steady_clock::now();
    const float dt = std::clamp(std::chrono::duration<float>(now - boom.last).count(), 0.0f, 0.05f);
    // new after a gap (another mode, a load) or a teleport
    const bool fresh = !boom.live || std::chrono::duration<float>(now - boom.last).count() > 0.25f ||
                       Distance(boom.pivot, pivot) > 300.0f || boom.snap;
    boom.snap = false;
    boom.last = now;
    boom.live = true;
    std::memcpy(boom.pivot, pivot, sizeof(pivot));
    if (fresh) {
        boom.part = want;
        boom.clear = 0;
    } else if (want < boom.part - 0.002f) {
        boom.part += (want - boom.part) * (1.0f - std::exp(-kSoftInRate * dt));
        boom.clear = 0;
    } else {
        boom.clear += dt;
        if (boom.clear >= kHold) boom.part += (want - boom.part) * (1.0f - std::exp(-kOutRate * dt));
    }
    boom.part = std::min(boom.part, hard);  // never behind a surface: in at once
    // LOCAL (ETM) ETM_CAMERA_AVOID=0 off: with the boom under 40% (a pillar behind the player) the camera rises over
    // the shoulder instead of filling the screen with the wall, and eases back when the boom is long again
    static const bool avoid = !std::getenv("ETM_CAMERA_AVOID") || std::atoi(std::getenv("ETM_CAMERA_AVOID")) != 0;
    const float target = avoid && boom.part < 0.4f ? std::min((0.4f - boom.part) / 0.3f, 1.0f) : 0.0f;
    boom.raise += (target - boom.raise) * (1.0f - std::exp(-(target > boom.raise ? 6.0f : 2.0f) * dt));
    float dir[3];
    for (int i = 0; i < 3; i++) dir[i] = (position[i] - pivot[i]) * boom.part;
    if (boom.raise > 0.01f) {
        const float len = std::sqrt(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
        // tilt the boom toward straight up by up to ~50 degrees, keeping its length
        dir[1] += len * 0.9f * boom.raise;
        const float nl = std::sqrt(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
        if (nl > 0.001f) for (float& d : dir) d *= len / nl;
        float lifted[3] = {pivot[0] + dir[0], pivot[1] + dir[1], pivot[2] + dir[2]};
        float ts = Sweep(ctx, pivot, lifted, radius);
        ts = std::min(ts, Sweep(ctx, pivot, lifted, 0.0f));  // LOCAL (ETM) the ball skips a ceiling close overhead
        if (small_ball) ts = std::min(ts, Sweep(ctx, pivot, lifted, kSmallBall));
        if (ts < 1.0f) for (float& d : dir) d *= std::max(ts - skin, 0.0f);  // a ceiling: stay under it
        // LOCAL (ETM) and room round the lifted eye
        if (clearance > 0.5f) {
            float lr[3], lu[3];
            for (int step = 0; step < 4; step++) {
                for (int i = 0; i < 3; i++) lifted[i] = pivot[i] + dir[i];
                Across(pivot, lifted, lr, lu);
                if (Distance(pivot, lifted) < 2.0f || Clearance(ctx, lifted, lr, lu, clearance) >= 0.999f) break;
                for (float& d : dir) d *= 0.75f;
            }
        }
    }
    for (int i = 0; i < 3; i++) position[i] = pivot[i] + dir[i];

    // LOCAL (ETM) QA 2026-12-17: the world sweep (0x138890) only sees level geometry, so the eye could sit inside another
    // character (13-6 Seraph fight: a frame filled by Seraph's face). Walk the actor list ([[0x376EF0]+0x50], next +0xD0;
    // drawn +0xD8 & 0x40000; characters +0x188; body sphere +0x144 xyz, +0x150 r, as research\shadows.md) and pull the eye
    // in along the boom until it is outside every other character's sphere. ETM_CAMERA_ACTORS=0 off.
    {
        // LOCAL (ETM) QA 2026-12-17 build66: OFF by default (opt in with ETM_CAMERA_ACTORS=1). The 13-6 A/B (b65 on vs off,
        // 68 shots each) showed no clear gain: about 6 vs 9 frames with a character filling the view, and b64's pull-in
        // version made more frames of a bare wall.
        static const bool actors_on = [] { const char* v = std::getenv("ETM_CAMERA_ACTORS"); return v && std::strcmp(v, "0") != 0; }();
        const uint32_t game = kernel::R32(0x376EF0);
        if (actors_on && game) {
            const uint32_t player = kernel::R32(game + 0x3C);
            // LOCAL (ETM) QA 2026-12-17 build67: whole-body capsules (feet character+0x70.., height +0x404 - +0x74, as
            // camera_close.cpp), radius ETM_CAMERA_ACTOR_R (default 75 cm, arms out). Spheres (b64/b65) missed arms and legs.
            static const float cap_r = [] { const char* v = std::getenv("ETM_CAMERA_ACTOR_R"); return v ? float(std::atof(v)) : 75.0f; }();
            struct Ball { float c[3], h, r; };
            Ball balls[16];
            int nb = 0;
            for (uint32_t a = kernel::R32(game + 0x50), guard = 0; a && guard < 4096 && nb < 16; a = kernel::R32(a + 0xD0), guard++) {
                const uint32_t ch = kernel::R32(a + 0x188);
                if (a == player || !(kernel::R32(a + 0xD8) & 0x40000) || ch < 0x10000) continue;
                Ball b{{ReadFloat(ch + 0x70), ReadFloat(ch + 0x74), ReadFloat(ch + 0x78)}, ReadFloat(ch + 0x404) - ReadFloat(ch + 0x74), cap_r};
                if (!(b.h > 0 && b.h < 250)) b.h = 180.0f;
                if (!std::isfinite(b.c[0])) continue;
                if (Distance(b.c, position) > b.h + b.r + 400.0f) continue;
                balls[nb++] = b;
            }
            auto axis = [&](int k, const float* p, float* q) {  // closest point on the feet..head line
                q[0] = balls[k].c[0];
                q[1] = std::clamp(p[1], balls[k].c[1], balls[k].c[1] + balls[k].h);
                q[2] = balls[k].c[2];
            };
            if (std::getenv("ETM_CAMERA_LOG")) {  // LOCAL (ETM) QA 2026-12-17: what the actor test sees, once a second
                static auto dl = std::chrono::steady_clock::now();
                if (std::chrono::steady_clock::now() - dl > std::chrono::seconds(1)) {
                    dl = std::chrono::steady_clock::now();
                    uint32_t all = 0, drawn = 0, chars = 0;
                    for (uint32_t a = kernel::R32(game + 0x50), g2 = 0; a && g2 < 4096; a = kernel::R32(a + 0xD0), g2++) {
                        all++;
                        if (kernel::R32(a + 0xD8) & 0x40000) drawn++;
                        if (kernel::R32(a + 0x188) >= 0x10000) chars++;
                    }
                    float best = 1e9f, br = 0;
                    for (int k = 0; k < nb; k++)
                        if (Distance(balls[k].c, position) < best) best = Distance(balls[k].c, position), br = balls[k].r;
                    LOGR("etm camera actors: list %u, drawn %u, characters %u, near balls %d, closest %.0f (r %.0f), eye %.0f,%.0f,%.0f",
                         all, drawn, chars, nb, best, br, position[0], position[1], position[2]);
                }
            }
            auto inside = [&](const float* p) {
                float q[3];
                for (int k = 0; k < nb; k++) {
                    axis(k, p, q);
                    if (Distance(q, p) < balls[k].r) return true;
                }
                return false;
            };
            // LOCAL (ETM) QA 2026-12-17 build67: the eye is pushed sideways out of the capsule (if no wall is in the way)
            // and the push is blended in and out over ~0.2 s, so it does not jump. No pull-in any more (b64 ended at the
            // player's head). What is still inside is hidden by camera_close.cpp (other character, wider capsule).
            {
                static float sm[3] = {0, 0, 0};
                static uint32_t pulls = 0, asides = 0, left = 0;
                float t[3] = {0, 0, 0};
                if (nb && inside(position)) {
                    float p[3], q[3];
                    std::memcpy(p, position, sizeof(p));
                    for (int pass = 0; pass < 3; pass++)
                        for (int k = 0; k < nb; k++) {
                            axis(k, p, q);
                            if (Distance(q, p) >= balls[k].r) continue;
                            float v[3] = {p[0] - q[0], 0.0f, p[2] - q[2]};
                            float len = std::sqrt(v[0] * v[0] + v[2] * v[2]);
                            if (len < 1.0f) { v[0] = -dir[2], v[2] = dir[0]; len = std::sqrt(v[0] * v[0] + v[2] * v[2]); }
                            if (len < 0.001f) continue;
                            const float dy = p[1] - q[1];
                            const float need = std::sqrt(std::max(balls[k].r * balls[k].r - dy * dy, 0.0f)) + 2.0f;
                            for (int i : {0, 2}) p[i] = q[i] + v[i] / len * need;
                        }
                    const bool ok = !inside(p) && Sweep(ctx, pivot, p, radius) >= 1.0f;
                    if (ok) {
                        for (int i = 0; i < 3; i++) t[i] = p[i] - position[i];
                        ++asides;
                    } else {
                        ++left;
                    }
                    ++pulls;
                    LOG_FIRST(8, "etm camera actors: eye inside a character, %s (%u so far, %u aside, %u left)",
                              ok ? "pushed aside" : "left (hidden instead)", pulls, asides, left);
                    static auto last = std::chrono::steady_clock::now();
                    if (std::chrono::steady_clock::now() - last > std::chrono::seconds(1)) {
                        last = std::chrono::steady_clock::now();
                        LOGR("etm camera actors: %u inside so far (%u pushed aside, %u left)", pulls, asides, left);
                    }
                }
                const float k = 1.0f - std::exp(-15.0f * dt);  // ~95% in 0.2 s
                for (int i = 0; i < 3; i++) sm[i] += (t[i] - sm[i]) * k;
                if (std::fabs(sm[0]) + std::fabs(sm[1]) + std::fabs(sm[2]) > 0.5f) {
                    float p[3] = {position[0] + sm[0], position[1] + sm[1], position[2] + sm[2]};
                    if (Sweep(ctx, pivot, p, radius) >= 1.0f) std::memcpy(position, p, sizeof(p));
                }
            }
        }
    }

    // LOCAL (ETM) choose the swing for the next frames
    if (swing_on && swing_mode) {
        const float full = Distance(pivot, wanted);
        const float useful = std::min(80.0f, 0.45f * full);  // shorter than this counts as collapsed
        auto reach = [&](float yaw) {
            float end[3];
            std::memcpy(end, wanted, sizeof(end));
            rotate_y(end, yaw);
            float r = Sweep(ctx, pivot, end, radius);
            r = std::min(r, Sweep(ctx, pivot, end, 0.0f));
            if (small_ball) r = std::min(r, Sweep(ctx, pivot, end, kSmallBall));
            return r;
        };
        const bool collapsed = boom.part * length < useful;
        const float last_target = boom.swing_target;
        if (collapsed || boom.swing_target != 0.0f) {
            const float straight = reach(0.0f);
            if (straight >= 0.6f) {
                boom.swing_target = 0;  // room straight behind again
            } else if (collapsed) {
                float best = boom.swing_target, best_score = -1.0f;
                for (float yaw : {0.0f, 35.0f, -35.0f, 70.0f, -70.0f}) {
                    float score = (yaw == 0.0f ? straight : reach(yaw)) - std::fabs(yaw) / 700.0f;
                    if (yaw != 0.0f && yaw * boom.swing_target > 0) score += 0.1f;  // keep the side it went
                    if (score > best_score) best_score = score, best = yaw;
                }
                if (best != 0.0f && best_score > straight + 0.15f) boom.swing_target = best;
                else if (best == 0.0f) boom.swing_target = 0;
            }
        }
        // QA build 37/38: twice the camera sat at the player's head after a swing (log: part 0.15, swing 30->70). The
        // swing eased round at 3/s, so the boom passed through the pillar on the way and collapsed, then took ~0.5 s
        // (hold + ease out) to come back out. Now a new target is checked along the way; if the path is blocked the
        // camera cuts straight to it, and the next tick takes the target's boom length at once (snap).
        if (boom.swing_target != last_target && std::fabs(boom.swing_target - boom.swing) > 5.0f) {
            bool blocked = false;
            for (float f : {0.33f, 0.66f}) {
                const float yaw = boom.swing + (boom.swing_target - boom.swing) * f;
                if (reach(yaw) * full < useful) {
                    blocked = true;
                    break;
                }
            }
            if (blocked) {
                boom.swing = boom.swing_target;
                boom.snap = true;
            }
        }
        boom.swing += (boom.swing_target - boom.swing) * (1.0f - std::exp(-3.0f * dt));
        // swung but still short (the side it went closed up): let the ease out run without the hold
        if (boom.swing_target != 0.0f && std::fabs(boom.swing - boom.swing_target) < 2.0f &&
            boom.part * length < useful && reach(boom.swing) * full >= useful + 10.0f)
            boom.snap = true;
    }

    static const bool log = std::getenv("ETM_CAMERA_LOG") != nullptr;
    static int ticks = 0;
    if (log && ++ticks % 60 == 0) {
        static const char* const names[] = {"none", "ball", "ray", "small ball", "edge ray", "clearance"};
        LOGR("etm camera clip: hard %.2f by %s, soft %.2f, part %.2f raise %.2f swing %.0f->%.0f | rays %u hit %u "
             "flag-only %u (with RAYFIX on, flag-only should be 0)",
             hard, names[limiter], soft, boom.part, boom.raise, boom.swing, boom.swing_target, g_sweep_stats.rays,
             g_sweep_stats.ray_hits, g_sweep_stats.ray_flag_only);
        g_sweep_stats = SweepStats{};
    }
}

// LOCAL (ETM): ETM_MOVE_LOG=1. Once per pad tick reads the player actor position (+0x120, as fixes4 does); logs a
// summary per second and any single-tick jump over ETM_MOVE_JUMP units (default 40; a run is about 3-5 per tick).
void MoveLog(const World& w, const input::Pad& pad, uint32_t bits, uint32_t previous, bool free_move, bool air) {
    static const bool on = std::getenv("ETM_MOVE_LOG") != nullptr;
    if (!on) return;
    static const float limit = std::getenv("ETM_MOVE_JUMP") ? float(std::atof(std::getenv("ETM_MOVE_JUMP"))) : 40.0f;
    static float last[3] = {}, max_jump = 0, sum = 0;
    static bool have = false;
    static uint32_t ticks = 0, total = 0, actor_prev = 0;
    static auto stamp = std::chrono::steady_clock::now();
    const uint32_t game = kernel::R32(0x376EF0), actor = game ? Deref(game + 0x3C) : 0;
    if (!actor) { have = false; return; }
    float cur[3] = {ReadFloat(actor + 0x120), ReadFloat(actor + 0x124), ReadFloat(actor + 0x128)};
    total++;
    ticks++;
    if (have && actor == actor_prev) {
        const float dx = cur[0] - last[0], dy = cur[1] - last[1], dz = cur[2] - last[2];
        const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
        sum += d;
        max_jump = std::max(max_jump, d);
        if (d > limit)
            LOGR("etm move JUMP %.1f units in one tick #%u: pos %.1f %.1f %.1f -> %.1f %.1f %.1f | stick raw %d,%d | "
                 "bits %08X<-%08X free %d air %d | cam yaw %.1f body %.1f heading %.1f | state %08X contact %08X "
                 "dt-since-last-log %.3f s",
                 d, total, last[0], last[1], last[2], cur[0], cur[1], cur[2], int(pad.lx), int(pad.ly), bits, previous,
                 free_move, air, g.yaw, g.body, Heading(w.character), kernel::R32(w.character + 0x2EC),
                 kernel::R32(w.character + 0x2C4),
                 std::chrono::duration<float>(std::chrono::steady_clock::now() - stamp).count());
    }
    actor_prev = actor;
    have = true;
    std::memcpy(last, cur, sizeof last);
    const auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration<float>(now - stamp).count() >= 1.0f) {
        LOGR("etm move: %u ticks/s, avg step %.2f, max step %.1f | stick in %d,%d (%d%%) out bits %08X | yaw %.1f "
             "heading %.1f gait %d rate %.0f | free %d air %d | tick %u",
             ticks, ticks ? sum / ticks : 0.0f, max_jump, int(pad.lx), int(pad.ly), 0, bits, g.yaw, Heading(w.character),
             m.gait, m.rate, free_move, air, total);
        ticks = 0; sum = 0; max_jump = 0; stamp = now;
    }
}

}  // namespace

// Pad to action bits, cdecl (pad, bits*, turn*, lookX*, lookY*, 1, fighting, playerHeading, cameraHeading, angle*,
// firstPersonOrCar, mode*, extra*)
X86_FUNC(sub_00193190) {
    auto arg = [&](int i) { return kernel::R32(ctx.esp + 4 + 4 * i); };
    const uint32_t bits_va = arg(1), turn_va = arg(2), look_x_va = arg(3), look_y_va = arg(4), angle_va = arg(9);
    const uint32_t fighting = arg(6), mode_va = arg(11);
    const uint32_t previous = kernel::R32(bits_va);
    {
        EtmPs2Config config;  // LOCAL (ETM): PS2 layout = the game's Config C strafing (ps2_controls.cpp)
        __imp__sub_00193190(ctx, base);
    }
    if (bits_va == 0x3764D0) EtmPs2Log(kernel::R32(bits_va));

    // which way round the game's turn value goes, before we overwrite it
    if (bits_va == 0x3764D0) {
        const input::Pad raw = input::Poll(0);
        const float turn = ReadFloat(turn_va);
        if (std::abs(int(raw.lx)) > 20000 && raw.ly >= 0 && std::fabs(turn) > 0.2f)
            g_turn_sign = (turn > 0) == (raw.lx > 0) ? 1.0f : -1.0f;
    }

    World w;
    if (bits_va != 0x3764D0 || !CameraOn() || !ReadWorld(w)) {  // player one only
        if (bits_va == 0x3764D0) {
            g.live = g.have = false;
            m = Motion{};
        }
        return;
    }
    const bool on_foot = w.level_type == 0 && !w.cutscene;
    const bool third = on_foot && w.mode == 2;
    const bool first = on_foot && (w.mode == 3 || w.mode == 4);
    const uint32_t latched = kernel::R32(mode_va);
    bool free_move = third && MovementOn() && !(fighting & 0xFF) && !latched &&
                           !(kernel::R32(w.character + 0x2EC) & kStateBusy) && !kernel::R32(w.character + 0x338);
    LogGates(w, fighting & 0xFF, latched, free_move);
    // in the air (not along a wall) after or during free movement
    const uint32_t state = kernel::R32(w.character + 0x2EC);
    const bool air = third && !free_move && SmoothOn() && MovementOn() && Enabled(true, "ETM_AIR_STICK") &&
                     (state & kStateInAir) && !(state & kStateBusy & ~(kStateInAir | kStateJumping)) &&
                     !(kernel::R32(w.character + 0x2C4) & kContactWall) && !(fighting & 0xFF) && !latched &&
                     !kernel::R32(w.character + 0x338);

    auto now = std::chrono::steady_clock::now();
    float dt = std::clamp(std::chrono::duration<float>(now - g.last).count(), 0.0f, 0.05f);
    g.last = now;
    // The camera turns in whole 60 Hz ticks, as the game and the display step: by the wall clock the steps are uneven.
    // What is left over is carried, so the speed stays right.
    static float owed = 0;
    owed += dt;
    const long ticks = std::max(std::lround(owed * 60.0f), 0L);
    owed -= ticks / 60.0f;
    const float look_dt = ticks / 60.0f;
    const input::Pad pad = input::Poll(0);
    const bool r3 = (pad.buttons & kRightThumb) != 0, r3_pressed = r3 && !g.r3;
    g.r3 = r3;

    float look_x, look_y;
    float look = Stick(pad.rx, pad.ry, kLookDeadZone, look_x, look_y);
    // a little finer near the centre
    float curve = std::sqrt(look);
    look_x *= curve * (etm_invert_look_x ? -1.0f : 1.0f);
    look_y *= curve * (etm_invert_look_y ? -1.0f : 1.0f);
    const float sensitivity = std::clamp(etm_camera_sensitivity, 10u, 400u) / 100.0f;

    float mouse_x, mouse_y;  // LOCAL (ETM): degrees
    EtmMouseLook(mouse_x, mouse_y);
    if (etm_invert_look_x) mouse_x = -mouse_x;
    if (etm_invert_look_y) mouse_y = -mouse_y;

    if (first) {
        g.live = false;
        m = Motion{};
        uint32_t bits = kernel::R32(bits_va) & ~kBitLook;
        if (r3) bits |= kBitLook;  // a new press leaves first person
        kernel::W32(bits_va, bits);
        // Look Y positive looks up. The game's left stick is positive held down (flight style), turned over again by its
        // own menu option (0x376FE4). invert_look_y alone decides, for the left stick too.
        if ((kernel::R32(0x376FE4) != 0) == etm_invert_look_y) WriteFloat(look_y_va, -ReadFloat(look_y_va));
        if (look > 0) {
            WriteFloat(look_x_va, std::clamp(look_x * sensitivity, -1.0f, 1.0f));
            WriteFloat(look_y_va, std::clamp(look_y * sensitivity, -1.0f, 1.0f));
        }
        if (mouse_x != 0) Turn(ctx, w.character, mouse_x);
        if (mouse_y != 0) WriteFloat(look_y_va, std::clamp(mouse_y * kMousePitch, -1.0f, 1.0f));
        return;
    }
    if (!third) {
        g.live = false;
        m = Motion{};
        return;
    }

    float body = Heading(w.character);
    if (!g.live) {  // start behind the body
        g.yaw = g.body = body;
        g.pitch = 0;
        g.live = g.have = true;
    }
    // without free movement (tank controls, jumps, climbing) the camera turns with the body, as the original does
    const auto lock = etm_lockon::Tick(ctx, bits_va, w.character, pad, g.yaw, dt, free_move);
    // (and with a lock-on)
    if ((!free_move && !air) || lock.camera_follows) g.yaw = Wrap(g.yaw + Wrap(body - g.body));
    if (lock.own_body) {
        free_move = false;
        m = Motion{};
    }
    if (lock.eat_look) look_x = look_y = mouse_x = mouse_y = 0;
    g.yaw = Wrap(g.yaw + look_x * kYawSpeed * sensitivity * look_dt + mouse_x);
    g.pitch = std::clamp(g.pitch + look_y * kPitchSpeed * sensitivity * look_dt + mouse_y, kPitchDown, kPitchUp);

    uint32_t bits = kernel::R32(bits_va) & ~kBitLook;  // the right stick no longer means first person
    if (r3) bits |= kBitLook;

    float move_x, move_y;
    float move = Stick(pad.lx, pad.ly, kMoveDeadZone, move_x, move_y);
    const bool smooth = SmoothOn();
    float keep_x, keep_y;  // the same stick with the smaller dead zone that keeps a movement going
    const bool held = move > 0 || (m.gait && Stick(pad.lx, pad.ly, kKeepMoving, keep_x, keep_y) > 0);
    if (held && move == 0) move_x = keep_x, move_y = keep_y;
    if (smooth && (free_move || air)) UpdateGait(held, move, dt);
    else m = Motion{};

    if (smooth && free_move && (held || m.gait)) {
        const float scripted = Wrap(body - g.body);
        float delta = held ? Wrap(g.yaw + std::atan2(move_x, move_y) / kRad - body) : 0.0f;
        const uint32_t pressed = bits & ~previous;
        float step = 0;
        if (held && (pressed & (kBitJump | kBitKick | kBitPunch))) {
            // jumps and blows go where the body faces when they start: face the stick now
            step = delta;
            m.rate = 0;
        } else if (held) {
            step = TurnStep(delta, scripted, dt);
        } else {
            m.rate = 0;
        }
        if (step != 0) Turn(ctx, w.character, step);
        bits &= ~(kBitsTank | kBitRun | kBitWalk | kBitNewDirection);
        if (m.gait) bits |= kBitForward | (m.gait == 2 ? kBitRun : kBitWalk);
        if ((bits ^ previous) & 0xF) bits |= kBitNewDirection;
        // The scripts lean the body by this (0x18F602) and may turn it a little too, which TurnStep takes off.
        float turn = 0;
        if (m.gait && std::fabs(m.rate) > 30.0f && Enabled(true, "ETM_LEAN"))
            turn = g_turn_sign * std::clamp(m.rate / kFullLean, -1.0f, 1.0f);
        WriteFloat(turn_va, turn);
        WriteFloat(angle_va, 0);
    } else if (air && (held || m.gait)) {
        // no tank "back" or "turn" from a stick that means a direction: keep going the way the jump started
        bits &= ~(kBitsTank | kBitRun | kBitWalk | kBitNewDirection);
        if (m.gait) bits |= kBitForward | (m.gait == 2 ? kBitRun : kBitWalk);
        WriteFloat(turn_va, 0);
        WriteFloat(angle_va, 0);
    } else if (!smooth && free_move && move > 0) {
        float delta = Wrap(g.yaw + std::atan2(move_x, move_y) / kRad - body);
        float step = (std::fabs(delta) > 135.0f ? kReverseSpeed : kTurnSpeed) * dt;
        Turn(ctx, w.character, std::clamp(delta, -step, step));
        bits &= ~(kBitsTank | kBitRun | kBitWalk | kBitNewDirection);
        bits |= kBitForward | (move >= kRunFrom ? kBitRun : kBitWalk);
        if ((bits ^ previous) & 0xF) bits |= kBitNewDirection;
        WriteFloat(turn_va, 0);
        WriteFloat(angle_va, 0);
    } else if (free_move && r3_pressed) {
        Turn(ctx, w.character, Wrap(g.yaw - body));  // first person looks where the camera did
    }
    kernel::W32(bits_va, bits);
    g.body = Heading(w.character);
    MoveLog(w, pad, bits, previous, free_move, air);
}

// Ideal camera, thiscall, 9 stack arguments: position*, target*, ..., 5th the character, 6th the mode. Mode 2 places
// the camera by the character's matrix, so it gets ours for the length of the call. Called for the current mode and,
// during a blend, the previous one.
X86_FUNC(sub_0017A9D0) {
    const uint32_t position = kernel::R32(ctx.esp + 4), character = kernel::R32(ctx.esp + 0x14);
    const uint32_t mode = kernel::R32(ctx.esp + 0x18);
    World w;
    if (mode != 2 || !g.have || !CameraOn() || !ReadWorld(w) || w.level_type != 0 || w.cutscene ||
        character != w.character) {
        __imp__sub_0017A9D0(ctx, base);
        return;
    }
    const float sy = std::sin(g.yaw * kRad), cy = std::cos(g.yaw * kRad);
    const float sp = std::sin(g.pitch * kRad), cp = std::cos(g.pitch * kRad);
    const float basis[3][3] = {{cy, 0, -sy}, {-sy * sp, cp, -cy * sp}, {sy * cp, sp, cy * cp}};
    float saved[3][3];
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) {
            uint32_t va = character + 0x40 + r * 0x10 + c * 4;
            saved[r][c] = ReadFloat(va);
            WriteFloat(va, basis[r][c]);
        }
    __imp__sub_0017A9D0(ctx, base);
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) WriteFloat(character + 0x40 + r * 0x10 + c * 4, saved[r][c]);

    // the pitched basis turns about the character's origin; move the pivot up to the point the camera looks at
    float height = ReadFloat(character + 0x404) - ReadFloat(character + 0x74);
    if (!(height > 0 && height < 250)) height = 100;
    WriteFloat(position, ReadFloat(position) - height * basis[1][0]);
    WriteFloat(position + 4, ReadFloat(position + 4) + height * (1 - basis[1][1]));
    WriteFloat(position + 8, ReadFloat(position + 8) - height * basis[1][2]);
}

// World sweep. The camera update's first cast with its own cache comes before it has moved the camera for walls.
X86_FUNC(sub_00138890) {
    if (g_capture.camera && !g_capture.have && kernel::R32(ctx.esp + 4 + 4 * 6) == g_capture.cache) {
        ReadVec(g_capture.camera + 0x1E0, g_capture.position);
        g_capture.have = true;
    }
    __imp__sub_00138890(ctx, base);
}

// LOCAL (ETM) camera pipeline (research\camera_pipeline.md). Proven order: driver 0x1472A0 (from the main loop via
// 0x146EE0, ecx = 0x376C38) calls 0x17DD30(character, 0x376CD4 fov, 0x376CD8 position), then copies the camera's 4x4
// (rows +0/+0x10/+0x20, translation +0x30) to 0x376C44 (0x18560); the main loop builds the view from 0x376C44
// (0x176170 at 0x13FF7F) and the sector from 0x376CD8 (0x141DF0). Nothing in between moves the camera, so what this hook
// leaves in +0x30 and the position out argument is what is drawn. Which ticks get the collision:
//   mode 2 (third person)                         full
//   mode 1 (fight / lock-on camera)               full      ETM_CAMERA_COLLIDE_FIGHT=0: the game's own ray only
//   a blend out of mode 2 (+0x2D8 = 2, +0x2EC < 1) ETM_CAMERA_COLLIDE_BLEND=0: off. The blend starts from mode 2's
//       uncollided ideal (0x17DEC8), so without this R3 or a fight start shows one or more frames from behind the wall.
//       Into a mode the game does not collide (first person 3/4/6, 8, 9, 0xA: 0x17E3AB) the push fades out with the
//       blend's own curve, so the last frame is exactly the game's eye.
// Other modes (5, 0xC, 0xD, 0x103-0x105 and the car's) are left alone.
namespace {
constexpr uint32_t kCamMode = 0x2D4, kCamPrevMode = 0x2D8, kCamBlend = 0x2EC;
bool CollideFightOn() {
    static const bool on = Enabled(true, "ETM_CAMERA_COLLIDE_FIGHT");
    return on;
}
bool CollideBlendOn() {
    static const bool on = Enabled(true, "ETM_CAMERA_COLLIDE_BLEND");
    return on;
}
// modes 0x17DD30 skips its wall casts for (0x17E3AB-0x17E3FA)
bool GameSkipsCollision(uint32_t mode) {
    return mode == 3 || mode == 4 || mode == 6 || mode == 8 || mode == 9 || mode == 0xA;
}
// share of this module's collision to apply this tick, 0 = leave the game's result
float CollisionWeight(uint32_t camera) {
    const uint32_t mode = kernel::R32(camera + kCamMode), previous = kernel::R32(camera + kCamPrevMode);
    const float t = ReadFloat(camera + kCamBlend);  // 1 = no blend; 0x17DEBD weights the current mode by (3 - 2t)t^2
    const bool blending = t >= 0.0f && t < 1.0f;
    if (mode == 2) return 1.0f;
    if (blending && previous == 2 && CollideBlendOn()) {
        if (!GameSkipsCollision(mode)) return mode == 1 && !CollideFightOn() ? 0.0f : 1.0f;
        return 1.0f - t * t * (3.0f - 2.0f * t);
    }
    if (mode == 1 && CollideFightOn()) return 1.0f;
    return 0.0f;
}

// Moves the eye out of everyone's way, the player included. The view keeps its direction.
void AvoidBodies(X86Context& ctx, uint32_t camera, float* position, EtmCameraTick& tick) {
    static etm_resolve::Solver solver;
    static std::chrono::steady_clock::time_point last{};
    const auto now = std::chrono::steady_clock::now();
    const float gap = std::chrono::duration<float>(now - last).count();
    last = now;
    if (gap > 0.25f) solver.Reset();
    static etm_resolve::Cap caps[etm_resolve::kLimbCount * 16];
    const int n = EtmBodyCaps(position, caps, int(std::size(caps)));
    etm_resolve::Frame f;
    std::memcpy(f.eye, position, sizeof(f.eye));
    std::memcpy(f.pivot, boom.pivot, sizeof(f.pivot));
    for (int i = 0; i < 3; i++) {  // the view matrix's columns
        f.right[i] = ReadFloat(camera + 0x10 * i);
        f.up[i] = ReadFloat(camera + 0x10 * i + 4);
        f.fwd[i] = ReadFloat(camera + 0x10 * i + 8);
    }
    const float h = ReadFloat(kViewHalfH), v = ReadFloat(kViewHalfV);
    if (h > 5 && h < 85 && v > 5 && v < 85) f.tan_h = std::tan(std::max(h, v) * kRad), f.tan_v = std::tan(std::min(h, v) * kRad);
    f.dt = std::clamp(gap, 0.004f, 0.05f);
    const float radius = NearRadius();
    const auto r = solver.Solve(f, caps, n, [&](const float* eye, bool strict) {
        // strict: the same tests a camera place passes in Collide (ball, ray and small ball from the head, room round the
        // eye). Otherwise the ray, the small ball and 4 units of room, three times what the near plane's corners need.
        if (Sweep(ctx, f.pivot, eye, 0.0f) < 1.0f || Sweep(ctx, f.pivot, eye, 4.0f) < 1.0f) return false;
        if (strict && Sweep(ctx, f.pivot, eye, radius) < 1.0f) return false;
        const float room = strict ? ClearanceRadius() : 4.0f;
        if (room < 0.5f) return true;
        float right[3], up[3];
        Across(f.pivot, eye, right, up);
        return Clearance(ctx, eye, right, up, room) >= 0.999f;
    });
    if (static const bool log = std::getenv("ETM_CAMERA_LOG") != nullptr; log) {
        static double worst = 0, sum = 0;
        static int ticks = 0, worst_walls = 0;
        const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - now).count();
        worst = std::max(worst, us), sum += us, worst_walls = std::max(worst_walls, r.walls);
        if (++ticks == 300) {
            LOGR("etm camera bodies: %d limbs, solver mean %.0f us, worst %.0f us, most wall tests in a tick %d", n, sum / ticks, worst, worst_walls);
            worst = sum = 0, ticks = worst_walls = 0;
        }
    }
    std::memcpy(position, r.eye, sizeof(r.eye));
    tick.path = 2;
    tick.flags |= uint32_t(r.state) << 8 | uint32_t(std::min(r.walls, 255)) << 16;
}
}  // namespace

// Camera update, thiscall (character, out*, position out*), ret 0xC. Leaves the position at +0x1E0, the view's rows at
// +0, +0x10, +0x20 and its translation at +0x30.
X86_FUNC(sub_0017DD30) {
    const uint32_t camera = ctx.ecx, character = kernel::R32(ctx.esp + 4), position_out = kernel::R32(ctx.esp + 12);
    // g.have is not needed here: the fight camera and blends must collide even before a third person tick
    const bool on = camera && CollisionOn();
    g_capture = Capture{};
    if (on) {
        g_capture.camera = camera;
        g_capture.cache = kernel::R32(camera + 0x310);
    }
    __imp__sub_0017DD30(ctx, base);
    const Capture capture = g_capture;
    g_capture = Capture{};

    // After a wall or door pushed the camera in, +0x320 = 350 ticks during which it does not move back out: shortened
    // (research\camera_close.md). ETM_CAMERA_HOLD=ticks, 350 = original.
    static const uint32_t hold = [] {
        const char* v = std::getenv("ETM_CAMERA_HOLD");
        return v && *v ? uint32_t(std::max(std::atoi(v), 0)) : 30u;
    }();
    if (camera && kernel::R32(camera + 0x2D4) == 2 && kernel::R32(camera + 0x320) > hold)
        kernel::W32(camera + 0x320, hold);

    // LOCAL (ETM) for the per-frame trace (camera_bodies.cpp)
    EtmCameraTick& tick = etm_camera_tick;
    tick = EtmCameraTick{};
    if (camera) {
        tick.mode = kernel::R32(camera + kCamMode);
        tick.prev = kernel::R32(camera + kCamPrevMode);
        tick.blend = ReadFloat(camera + kCamBlend);
        ReadVec(camera + 0x1E0, tick.own);
        for (int i = 0; i < 3; i++) tick.raw[i] = tick.walls[i] = tick.final[i] = tick.own[i];
    }

    World w;
    const float weight = on ? CollisionWeight(camera) : 0.0f;
    if (weight <= 0.0f || !ReadWorld(w) || w.level_type != 0 || w.cutscene || character != w.character) {
        boom.live = false;
        etm_camera_pos_valid = false;
        return;
    }
    float game_own[3];  // the game's result this tick (after its own collision), for the log
    ReadVec(camera + 0x1E0, game_own);
    float raw[3];  // before any wall test: after the game's smoothing and blend
    if (capture.have)
        std::memcpy(raw, capture.position, sizeof(raw));
    else
        std::memcpy(raw, game_own, sizeof(raw));
    float position[3];
    std::memcpy(position, raw, sizeof(position));
    Collide(ctx, character, position);
    if (weight < 1.0f)
        for (int i = 0; i < 3; i++) position[i] = raw[i] + (position[i] - raw[i]) * weight;
    tick.path = 1;
    tick.weight = weight;
    std::memcpy(tick.raw, raw, sizeof(raw));
    std::memcpy(tick.walls, position, sizeof(position));
    // LOCAL (ETM) 2026-12-18 keep out of people (research\\camera_characters.md): the last change to the eye
    if (weight >= 1.0f && EtmCameraBodiesOn()) AvoidBodies(ctx, camera, position, tick);
    if (EtmCameraTracing() && boom.live) {  // for the trace: is there a wall between the head and the eye, or touching it
        const float* head = boom.pivot;
        if (Sweep(ctx, head, position, 0.0f) < 1.0f) tick.flags |= 8;
        if (Sweep(ctx, head, position, 2.0f) < 1.0f) tick.flags |= 16;
    }
    std::memcpy(tick.final, position, sizeof(position));
    std::memcpy(etm_camera_pos, position, sizeof(position));
    etm_camera_pos_valid = true;
    for (int i = 0; i < 3; i++) {
        WriteFloat(camera + 0x1E0 + 4 * i, position[i]);
        if (position_out) WriteFloat(position_out + 4 * i, position[i]);
    }
    // translation = -(position * rows), as at 0x17EF3D
    for (int c = 0; c < 3; c++)
        WriteFloat(camera + 0x30 + 4 * c, -(position[0] * ReadFloat(camera + 4 * c) +
                                            position[1] * ReadFloat(camera + 0x10 + 4 * c) +
                                            position[2] * ReadFloat(camera + 0x20 + 4 * c)));
    // After the writes: "drawn" should read 0.0 when position out is 0x376CD8 (the driver's normal path). The old line
    // compared before the write, so it measured the game's own collision, not what was drawn.
    static const bool log = std::getenv("ETM_CAMERA_LOG") != nullptr;
    static int ticks = 0;
    if (log && ++ticks % 60 == 0)
        LOGR("etm camera boom: mode %X prev %X blend %.2f weight %.2f part %.2f distance %.1f, game's own %.1f away, "
             "drawn 0x376CD8 off by %.1f, out %08X",
             kernel::R32(camera + kCamMode), kernel::R32(camera + kCamPrevMode), ReadFloat(camera + kCamBlend), weight,
             boom.part, Distance(boom.pivot, position), Distance(position, game_own),
             Distance(position, reinterpret_cast<const float*>(kernel::HostPtr(0x376CD8))), position_out);
}
