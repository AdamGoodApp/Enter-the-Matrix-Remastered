// What happens when the third-person camera is pulled close (research\camera_close.md). Not built or run.
// 1. Hides the player (and what he holds) when the camera is in or against his body, and other characters the camera
//    is inside. Uses the game's own first-person way of not drawing someone. ETM_CAMERA_HIDE=0
// The hold clamp (ETM_CAMERA_HOLD) is in camera.cpp's hook of 0x17DD30.
// Hook: 0x1C7810 (is this actor drawn).
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "camera_bodies.h"  // LOCAL (ETM)
#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"

X86_EXTERN_FUNC(__imp__sub_001C7810);

namespace {

// distances in game units (cm) from the camera to the line feet..head
constexpr float kPlayerHide = 60.0f, kPlayerShow = 75.0f;
constexpr float kOtherHide = 40.0f;

constexpr uint32_t kWorld = 0x376EF0, kLevel = 0x376FD0, kCameraObject = 0x376D30;
constexpr uint32_t kAnimOutput = 0x386480;  // set by the game before 0x18A0C0

float ReadFloat(uint32_t va) {
    float f;
    std::memcpy(&f, kernel::HostPtr(va), 4);
    return f;
}

bool HideOn() {
    static const bool on = [] {
        const char* v = std::getenv("ETM_CAMERA_HIDE");
        return !v || std::strcmp(v, "0") != 0;
    }();
    return on;
}

// distance from the camera to the upright segment through a character
float CameraDistance(uint32_t character) {
    // the camera object's position (+0x1E0): the one camera.cpp's collision moves
    const uint32_t camera = kernel::R32(kCameraObject);
    if (!camera) return 1e9f;
    const uint32_t at = camera + 0x1E0;
    float height = ReadFloat(character + 0x404) - ReadFloat(character + 0x74);  // as camera.cpp
    if (!(height > 0 && height < 250)) height = 100;
    const float x = ReadFloat(at) - ReadFloat(character + 0x70);
    const float y = ReadFloat(at + 4) - ReadFloat(character + 0x74);
    const float z = ReadFloat(at + 8) - ReadFloat(character + 0x78);
    const float dy = y - std::clamp(y, 0.0f, height);
    return std::sqrt(x * x + dy * dy + z * z);
}

bool ShouldHide(uint32_t world, uint32_t actor) {
    const uint32_t level = kernel::R32(kLevel), camera = kernel::R32(kCameraObject);
    // on foot, no cutscene, normal camera (first person has the game's own hiding)
    if (!level || !camera || kernel::R32(level + 0xF8) != 0 || kernel::R32(world + 0x170) ||
        kernel::R32(camera + 0x2D4) != 2)
        return false;
    const uint32_t player = kernel::R32(world + 0x3C);
    if (!player) return false;
    const uint32_t body = kernel::R32(player + 0x188);
    if (!body) return false;

    // the player, and what goes with him: the held item and copies that take their bones from him
    if (actor == player || actor == kernel::R32(player + 0x3C4) || kernel::R32(actor + 0x388) == player) {
        static bool hidden = false;  // hysteresis
        const float d = CameraDistance(body);
        const bool before = hidden;
        hidden = d < (hidden ? kPlayerShow : kPlayerHide);
        static const bool log = std::getenv("ETM_CAMERA_LOG") != nullptr;
        if (log && hidden != before) LOGR("etm camera close: player %s at %.1f", hidden ? "hidden" : "shown", d);
        return hidden;
    }
    const uint32_t character = kernel::R32(actor + 0x188);
    // LOCAL (ETM) QA 2026-12-17: with ETM_CAMERA_ACTORS=1 another character is hidden from a wider whole-body capsule
    // (ETM_CAMERA_OTHER_HIDE cm from the feet..head line, default 70; shown again at +15), so a camera inside or
    // against Seraph's body or a swinging arm does not fill the frame. Off: the old 40.
    static const bool wide = [] { const char* v = std::getenv("ETM_CAMERA_ACTORS"); return v && std::strcmp(v, "0") != 0; }();
    if (!character) return false;
    if (!wide) return CameraDistance(character) < kOtherHide;
    static const float hide = [] { const char* v = std::getenv("ETM_CAMERA_OTHER_HIDE"); return v ? float(std::atof(v)) : 70.0f; }();
    static uint32_t hid[16] = {};
    int slot = -1;
    for (int i = 0; i < 16; i++)
        if (hid[i] == actor) slot = i;
    const float d = CameraDistance(character);
    const bool now = d < (slot >= 0 ? hide + 15.0f : hide);
    if (now && slot < 0) {
        for (int i = 0; i < 16; i++)
            if (!hid[i]) { hid[i] = actor; break; }
        static uint32_t count = 0;
        ++count;
        LOGR("etm camera close: other character hidden at %.1f (%u so far)", d, count);
    } else if (!now && slot >= 0) {
        hid[slot] = 0;
    }
    return now;
}

}  // namespace

// Is the actor drawn, cdecl (world, actor), al. It also marks a drawn actor (+0xD8 |= 0x40000), which is left as it is
// so that game logic does not change.
X86_FUNC(sub_001C7810) {
    const uint32_t world = kernel::R32(ctx.esp + 4), actor = kernel::R32(ctx.esp + 8);
    __imp__sub_001C7810(ctx, base);
    // LOCAL (ETM) 2026-12-18: with ETM_CAMERA_BODIES the camera stays out of people, and camera_bodies.cpp leaves out a
    // body the eye is really in, judged by its limbs this frame; being within 60 cm is no longer a reason to vanish.
    if (!(ctx.eax & 0xFF) || !HideOn() || EtmCameraBodiesOn() || !ShouldHide(world, actor)) return;
    // as the first-person path at 0x1C78FE: keep the skeleton updated, do not draw
    const uint32_t character = kernel::R32(actor + 0x188);
    if (character) {
        const uint32_t ecx = ctx.ecx, edx = ctx.edx;
        kernel::W32(kAnimOutput, kernel::R32(actor + 0x18C));
        ctx.ecx = character;  // thiscall, ret 8
        kernel::CallGuest(ctx, 0x18A0C0, {0u, 0x64u});
        ctx.ecx = ecx;
        ctx.edx = edx;
        EtmTraceHidden(actor);
    }
    ctx.eax &= ~0xFFu;
}
