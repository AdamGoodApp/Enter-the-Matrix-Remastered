// Lock-on and aim that follow the free camera (research\lockon.md). Not compiled, not run.
// Switches (ETM_LOCKON=0 turns all off):
//   ETM_LOCKON_CAMERA  prefer the enemy the camera faces          (hook 0x1B7950)
//   ETM_LOCKON_FLICK   flick the right stick to change target     (etm_lockon::Tick)
//   ETM_LOCKON_AIM     with no target, shoot where the camera looks (mid hook 0x1B87DC)
//   ETM_LOCKON_TURN    face the camera when attacking             (etm_lockon::Tick)
//   ETM_LOCKON_WEIGHT  extra score for the enemy in the middle of the view (150, 0 = none)
// Tick is called from camera.cpp's hook of 0x193190 (that function must not be hooked twice).
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "core/input.h"
#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"
#include "ps2_controls.h"
#include "keyboard.h"

X86_EXTERN_FUNC(__imp__sub_001B7950);
float etm_aim_stick_bonus(uint32_t shooter, uint32_t candidate);  // LOCAL (ETM): aim.cpp target hysteresis

// camera.cpp: the collided camera position (camera + 0x1E0), valid while a third person camera ticks
extern float etm_camera_pos[3];
extern bool etm_camera_pos_valid;
namespace {
float ReadFloatRaw(uint32_t va) { float f; std::memcpy(&f, kernel::HostPtr(va), 4); return f; }
float CamX() { return etm_camera_pos_valid ? etm_camera_pos[0] : ReadFloatRaw(0x376CD8); }
float CamZ() { return etm_camera_pos_valid ? etm_camera_pos[2] : ReadFloatRaw(0x376CE0); }
}  // namespace

namespace etm_lockon {
// same declaration as in camera.cpp
struct Result {
    bool eat_look;        // the right stick is choosing a target: do not move the camera with it
    bool own_body;        // the game or the aim owns the body: no camera-relative movement
    bool camera_follows;  // the camera turns with the body, as without free movement
};
Result Tick(X86Context& ctx, uint32_t bits_va, uint32_t character, const input::Pad& pad, float camera_yaw, float dt,
            bool free_move);
}  // namespace etm_lockon

namespace {

constexpr float kDeg = 57.2957795f;
constexpr uint32_t kBitLock = 0x8000000, kBitFire = 0x40000, kBitKick = 0x10000, kBitPunch = 0x20000;
constexpr uint32_t kBitsTurn = 0x10 | 0x20 | 0x200, kBitStrafeLeft = 0x4, kBitStrafeRight = 0x8;
constexpr uint32_t kActorPlayer = 0x20000, kActorLocking = 0x400;

bool On(const char* name) {
    const char* all = std::getenv("ETM_LOCKON");
    const char* v = std::getenv(name);
    return (!all || std::strcmp(all, "0") != 0) && (!v || std::strcmp(v, "0") != 0);
}

float ReadFloat(uint32_t va) {
    float f;
    std::memcpy(&f, kernel::HostPtr(va), 4);
    return f;
}
void WriteFloat(uint32_t va, float f) { std::memcpy(kernel::HostPtr(va), &f, 4); }
uint8_t Byte(uint32_t va) { return *static_cast<const uint8_t*>(kernel::HostPtr(va)); }
uint16_t Half(uint32_t va) {
    uint16_t h;
    std::memcpy(&h, kernel::HostPtr(va), 2);
    return h;
}
float Wrap(float a) { return std::remainder(a, 360.0f); }

// the player's actor while the normal third person camera is up on foot, else 0
uint32_t ThirdPersonPlayer() {
    uint32_t level = kernel::R32(0x376FD0), game = kernel::R32(0x376EF0), camera = kernel::R32(0x376D30);
    if (!level || !game || !camera) return 0;
    if (kernel::R32(level + 0xF8) != 0 || kernel::R32(game + 0x170) != 0 || kernel::R32(camera + 0x2D4) != 2) return 0;
    return kernel::R32(game + 0x3C);
}

// horizontal camera direction, from the globals the game's own first person aim reads (0x1B8B09)
bool CameraForward(float& x, float& z) {
    x = ReadFloat(0x376C4C);
    z = ReadFloat(0x376C6C);
    const float length = std::sqrt(x * x + z * z);
    if (!(length > 0.1f)) return false;
    x /= length;
    z /= length;
    return true;
}

// the filters of the game's candidate loop (0x1B8410-0x1B8456)
bool Targetable(uint32_t actor) {
    if (!actor || (Byte(actor + 0xD8) & 0x14)) return false;
    const uint32_t type = kernel::R32(actor + 0x154), ai = kernel::R32(actor + 0x178);
    return type && ai && (Byte(type) & 2) && !(Byte(ai + 4) & 0x80);
}

// The next enemy to the right (side +1) or left (-1) of the current one, as seen from the camera; wraps around.
uint32_t NextTarget(uint32_t shooter, uint32_t current, int side) {
    const uint32_t ai = kernel::R32(shooter + 0x178);
    if (!ai) return 0;
    const float cx = CamX(), cz = CamZ();
    auto bearing = [&](uint32_t a) { return std::atan2(ReadFloat(a + 0x144) - cx, ReadFloat(a + 0x14C) - cz) * kDeg; };
    const float from = bearing(current);
    const uint32_t count = std::min(kernel::R32(ai + 0x2C), 20u);
    uint32_t best = 0;
    float best_step = 360.0f;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t actor = kernel::R32(ai + 0x30 + i * 8);
        const uint16_t flags = Half(ai + 0x34 + i * 8);
        if (!flags || (flags & 1) || actor == current || actor == shooter || !Targetable(actor)) continue;
        float step = Wrap(bearing(actor) - from) * side;  // larger bearing is further right, as camera.cpp's yaw
        if (step <= 0) step += 360.0f;                     // nothing left on that side: go round
        if (step < best_step) {
            best_step = step;
            best = actor;
        }
    }
    return best;
}

void Turn(X86Context& ctx, uint32_t character, float degrees) {
    uint32_t bits;
    std::memcpy(&bits, &degrees, 4);
    const uint32_t ecx = ctx.ecx;
    ctx.ecx = character;  // thiscall
    kernel::CallGuest(ctx, 0x186210, {bits});
    ctx.ecx = ecx;
}

}  // namespace

namespace etm_lockon {

Result Tick(X86Context& ctx, uint32_t bits_va, uint32_t character, const input::Pad& pad, float camera_yaw, float dt,
            bool free_move) {
    static bool flick_armed = true;
    static uint32_t before = 0;
    Result result{false, false, false};
    uint32_t bits = kernel::R32(bits_va);
    // LOCAL (ETM) PS2 layout: L2 / R2 side-step, both together hold the target (R2 alone does that in the Xbox layout)
    const bool l2 = EtmPs2On() && pad.analog[6] > 100, r2 = EtmPs2On() && pad.analog[7] > 100;
    if (l2 && r2) kernel::W32(bits_va, bits |= kBitLock);
    const uint32_t pressed = bits & ~before;
    before = bits;

    const uint32_t player = ThirdPersonPlayer();
    if (!player) return result;
    const uint32_t record = kernel::R32(player + 0x374);
    const uint32_t target = record ? kernel::R32(record + 8) : 0;
    const bool locked = (bits & kBitLock) && target &&
                        (kernel::R32(player + 0xD8) & (kActorPlayer | kActorLocking)) == (kActorPlayer | kActorLocking);

    static int lines = 0;
    static uint32_t logged[3];
    const uint32_t now[3] = {bits & (kBitLock | kBitFire), target, kernel::R32(player + 0xD8) & kActorLocking};
    if (std::memcmp(now, logged, sizeof(now)) && lines < 300) {
        std::memcpy(logged, now, sizeof(now));
        lines++;
        LOGR("etm lockon: bits %08X target %08X d8 %08X record %08X", bits, target, kernel::R32(player + 0xD8), record);
    }

    float rx = std::clamp(pad.rx / 32767.0f, -1.0f, 1.0f);
    if (const float mouse = EtmMouseStick(); std::fabs(mouse) > std::fabs(rx)) rx = mouse;  // LOCAL (ETM)
    if (std::fabs(rx) < 0.3f) flick_armed = true;
    if (locked) {
        result.own_body = result.camera_follows = true;
        if (On("ETM_LOCKON_FLICK")) {
            result.eat_look = true;
            if (flick_armed && std::fabs(rx) > 0.7f) {
                flick_armed = false;
                const uint32_t next = NextTarget(player, target, rx > 0 ? 1 : -1);
                if (next) kernel::W32(record + 8, next);  // the game keeps what is here while the lock is held
                LOGR("etm lockon: flick %d %08X -> %08X", rx > 0 ? 1 : -1, target, next);
            }
        }
        return result;
    }

    if (!free_move || !On("ETM_LOCKON_TURN")) return result;
    const float lx = std::clamp(pad.lx / 32767.0f, -1.0f, 1.0f), ly = std::clamp(pad.ly / 32767.0f, -1.0f, 1.0f);
    const bool moving = std::sqrt(lx * lx + ly * ly) > 0.25f;
    const float body = std::atan2(-ReadFloat(character + 0x48), ReadFloat(character + 0x40)) * kDeg;
    const float delta = Wrap(camera_yaw - body);
    if ((bits & kBitFire) || l2 != r2) {
        // gun held: face the view, the left stick strafes (tank bits, so the camera stays put)
        const float step = 1500.0f * dt;
        Turn(ctx, character, std::clamp(delta, -step, step));
        bits &= ~kBitsTurn;
        if (lx < -0.5f) bits |= kBitStrafeLeft;
        if (lx > 0.5f) bits |= kBitStrafeRight;
        kernel::W32(bits_va, bits);
        kernel::W32(bits_va + 4, 0);  // turn
        result.own_body = true;
    } else if ((pressed & (kBitKick | kBitPunch)) && !moving) {
        // with the stick held the player already aims the blow; else it goes where the camera looks
        Turn(ctx, character, delta);
    }
    return result;
}

}  // namespace etm_lockon

// Candidate score, cdecl (weapon, weapon2, shooter, float dir[2]*, float*, candidate), float in ST0. dir is the
// shooter's +0x60/+0x68 (points backwards); the score's largest term is the angle between it and the candidate.
// Give it the camera's direction instead.
X86_FUNC(sub_001B7950) {
    const uint32_t shooter = kernel::R32(ctx.esp + 0xC), dir = kernel::R32(ctx.esp + 0x10);
    const uint32_t candidate = kernel::R32(ctx.esp + 0x18);
    float fx, fz;
    if (!On("ETM_LOCKON_CAMERA") || !shooter || shooter != ThirdPersonPlayer() || !CameraForward(fx, fz)) {
        __imp__sub_001B7950(ctx, base);
        return;
    }
    const float old_x = ReadFloat(dir), old_z = ReadFloat(dir + 4);
    WriteFloat(dir, -fx);
    WriteFloat(dir + 4, -fz);
    __imp__sub_001B7950(ctx, base);
    WriteFloat(dir, old_x);
    WriteFloat(dir + 4, old_z);

    static const float weight = [] {
        const char* v = std::getenv("ETM_LOCKON_WEIGHT");
        return v && *v ? float(std::atof(v)) : 150.0f;
    }();
    if (X87_ST(0) > 0) X87_ST(0) += etm_aim_stick_bonus(shooter, candidate);  // LOCAL (ETM): aim.cpp, keep the current target
    const float x = ReadFloat(candidate + 0x144) - CamX();
    const float z = ReadFloat(candidate + 0x14C) - CamZ();
    const float length = std::sqrt(x * x + z * z);
    if (!(length > 1) || !(X87_ST(0) > 0)) return;  // what the game rejects stays rejected
    const float angle = std::acos(std::clamp((x * fx + z * fz) / length, -1.0f, 1.0f)) * kDeg;
    X87_ST(0) += weight * std::max(0.0f, 1.0f - angle / 30.0f);
}

// Mid-function hook at 0x1B87DC (target selection found no enemy; edi = camera mode, esi = the player). True takes the
// first person branch: a ray from the camera gives the aim point.
bool etm_camera_ray(X86Context& ctx, uint8_t*) {
    if (!On("ETM_LOCKON_AIM") || ctx.edi != 2) return false;
    const uint32_t level = kernel::R32(0x376FD0);
    return level && kernel::R32(level + 0xF8) == 0;
}
