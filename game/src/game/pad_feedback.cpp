// LOCAL (ETM): controller feedback from the game (research\input_pad.md). Not built, not run.
// Health: the HUD update 0x12A1F0 (cdecl, arg 1 = the player character) hands the same object to the health/focus HUD
// 0x128830 (and 0x127EF0 in level type 7). Both draw "HEALTH n%" as [obj+0x354] / [obj+0x358] * 100 (constant
// 0x31F794 = 100.0) and flash below 0.25 (0x336B88). So +0x354 = current health (float), +0x358 = max (float).
// Level types 4/5 take another path (0x127A70) with another object: skipped there.
// We read them after the original and hand the fraction to input.cpp, which colours a PlayStation light bar.
// Also the Controls page rows for rumble strength, health light bar and active-controller follow.
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "app/launcher_api.h"
#include "core/diag.h"
#include "core/input.h"
#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"

// sdk/runtime/core/input.cpp
extern uint32_t etm_pad_rumble, etm_pad_deadzone_left, etm_pad_deadzone_right;
extern bool etm_pad_health_light, etm_pad_follow;

X86_EXTERN_FUNC(__imp__sub_0012A1F0);
void EtmCheatsPlayer(uint32_t obj);  // cheats.cpp

namespace {
float ReadF(uint32_t va) {
    const uint32_t v = kernel::R32(va);
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}
}  // namespace

X86_FUNC(sub_0012A1F0) {
    const uint32_t obj = kernel::R32(ctx.esp + 4);
    EtmCheatsPlayer(obj);  // LOCAL (ETM) cheats
    __imp__sub_0012A1F0(ctx, base);
    if (!obj) return;
    const uint32_t level = kernel::R32(0x376FD0);
    const uint32_t type = level ? kernel::R32(level + 0xF8) : 0;
    if (type == 4 || type == 5) return;
    const float hp = ReadF(obj + 0x354), max = ReadF(obj + 0x358);
    if (!std::isfinite(hp) || !std::isfinite(max) || max <= 0.0f || max > 1.0e6f) return;
    const float f = std::fmin(std::fmax(hp / max, 0.0f), 1.0f);
    input::SetHealth(f);
    // feedback log (XBE_PERF or ETM_PAD_LOG=1): each health change, proves the hook runs and the offsets are right
    static const bool log = diag::Perf() || (std::getenv("ETM_PAD_LOG") && std::strcmp(std::getenv("ETM_PAD_LOG"), "0"));
    static float logged = -1.0f;
    if (log && std::fabs(f - logged) >= 0.005f) {
        logged = f;
        LOGR("pad: health %.3f (%.1f of %.1f, object %08X, level type %u)", double(f), double(hp), double(max), obj, type);
    }
}

namespace {
using namespace app::launcher;
RegisterRow r_rumble("Controls", Steps("Rumble strength", &etm_pad_rumble, Range(0, 100, 10), Percent,
                                       "How strong the controller vibrates. 0 turns it off. DualSense: its haptic motors."));
RegisterRow r_health("Controls", Toggle("Health light bar", &etm_pad_health_light,
                                        "PlayStation pads: the light bar goes from Matrix green to red as you lose health, "
                                        "and pulses when it is low. Off: always green."));
RegisterRow r_follow("Controls", Toggle("Use last controller", &etm_pad_follow,
                                        "With several controllers on, the one you last used plays. Off: each keeps its own port."));
RegisterRow r_dzl("Controls", Steps("Left stick dead zone", &etm_pad_deadzone_left, Range(0, 30, 1), Percent,
                                    "Ignores small left stick movement. Raise it if the character walks by itself (stick drift)."));
RegisterRow r_dzr("Controls", Steps("Right stick dead zone", &etm_pad_deadzone_right, Range(0, 30, 1), Percent,
                                    "Ignores small right stick movement. Raise it if the camera turns by itself (stick drift)."));
struct Defaults {
    Defaults() {
        AddResetter([] {
            etm_pad_rumble = 100;
            etm_pad_health_light = etm_pad_follow = true;
            etm_pad_deadzone_left = etm_pad_deadzone_right = 10;
        });
    }
} g_defaults;
}  // namespace
