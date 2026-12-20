// LOCAL (ETM): solid AI against walls (kicks, knockback, launches, dead bodies). Notes: research\ai_collision.md
// Wraps the people-movement function 0x1C2810 (cdecl, actor [esp+4], byte flag [esp+8]). After the game moved a
// non-player actor, the straight line from its sphere centre before (actor+0x120, last tick) to after is checked
// with the game's own trace 0x138890 (a ray and a small ball); if it crosses geometry the actor is pulled back to
// before the wall, its velocity is zeroed and the character (+0x70/+0x80 via 0x1864B0) is moved with it.
// Switch ETM_FIX_AICOLLIDE=0 (off). ETM_AICOLLIDE_LOG=1: one stats line per second. ETM_AICOLLIDE_MAXSTEP=<units>:
// optional hard cap on one tick's displacement (0 = off, default). Never built or run by the author.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "fixes_log.h"

X86_EXTERN_FUNC(__imp__sub_001C2810);

namespace {

bool On(const char* name) {
    const char* v = std::getenv(name);
    return !v || std::strcmp(v, "0") != 0;
}
bool OptIn(const char* name) {
    const char* v = std::getenv(name);
    return v && std::strcmp(v, "1") == 0;
}
float EnvFloat(const char* name, float def) {
    const char* v = std::getenv(name);
    return v ? float(std::atof(v)) : def;
}

float RF(uint32_t va) {
    float f;
    std::memcpy(&f, kernel::HostPtr(va), 4);
    return f;
}
void WF(uint32_t va, float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    kernel::W32(va, u);
}

constexpr uint32_t kGame = 0x376EF0, kLevelInfo = 0x376FD0, kSectionsVisible = 0x376D58;
constexpr uint32_t kMaterialPass = 0x80000;  // what the game's own people-movement call passes (0x1C2BED)
constexpr float kMinStepRisky = 2.0f;        // flying / dead / dying: check every tick this far
constexpr float kMinStepNormal = 14.0f;      // walking: the game's own sweep is enough below this (radius 42.5)
constexpr float kTeleport = 500.0f;          // farther in one tick = warp or respawn: leave alone

struct Stats {
    uint32_t checked = 0, casts = 0, corrections = 0, windowCorrections = 0, windowChecked = 0;
    float maxClamped = 0, windowMax = 0;
    std::chrono::steady_clock::time_point last{};
} g_stats;

// Fraction 0..1 of the way from a to b a ball of this radius (0 = ray) gets. normal receives cache+0x7C when hit.
float Cast(X86Context& ctx, const float* a, const float* b, float radius, float* normal) {
    const uint32_t esp = ctx.esp;
    ctx.esp -= 0x20;
    const uint32_t from = ctx.esp, to = ctx.esp + 0x10;
    for (int i = 0; i < 3; i++) {
        WF(from + 4 * i, a[i]);
        WF(to + 4 * i, b[i]);
    }
    uint32_t r;
    std::memcpy(&r, &radius, 4);
    // from, to, radius, 0, 0, most hits 0 (one cast), cache 0 (shared), pass materials, use cache 0, 0, 0, rays test moving
    const uint32_t result = kernel::CallGuest(ctx, 0x138890, {from, to, r, 0, 0, 0, 0, kMaterialPass, 0, 0, 0, 1});
    ctx.esp = esp;
    g_stats.casts++;
    float t = RF(result + 0xD0);
    const float first = RF(result + 0xE0);
    if (first >= 0.0f && first < 1.0f) t = std::min(t >= 0.0f ? t : 1.0f, first);
    if (!(t >= 0.0f && t < 1.0f)) return 1.0f;
    for (int i = 0; i < 3; i++) normal[i] = RF(result + 0x7C + 4 * i);
    return t;
}

bool Eligible(uint32_t actor) {
    const uint32_t game = kernel::R32(kGame);
    if (!game || actor == kernel::R32(game + 0x3C)) return false;  // never the player
    const uint32_t flags = kernel::R32(actor + 0xD8);
    if (!(flags & 0x20000000)) return false;                       // not updated this tick (the game skips it too)
    if (flags & 0x20001) return false;                             // player controlled or no collision
    const uint32_t ch = kernel::R32(actor + 0x188);
    if (ch < 0x10000) return false;
    if (kernel::R32(actor + 0x3C4)) return false;                  // holding / grabbing: the game moves it directly
    if (kernel::R32(actor + 0x1A0) || kernel::R32(actor + 0x1A4)) return false;  // vehicle
    const uint32_t lvl = kernel::R32(kLevelInfo);
    if (lvl && kernel::R32(lvl + 0x164)) return false;             // the game's own no-collision case (0x1C2849)
    if (!kernel::R32(kSectionsVisible)) return false;
    return true;
}

}  // namespace

X86_FUNC(sub_001C2810) {
    static const bool on = On("ETM_FIX_AICOLLIDE");
    static const bool logging = OptIn("ETM_AICOLLIDE_LOG");
    static const float maxStep = EnvFloat("ETM_AICOLLIDE_MAXSTEP", 0.0f);
    const uint32_t actor = kernel::R32(ctx.esp + 4);
    float p0[3] = {};
    bool watch = false;
    if (on && actor && Eligible(actor)) {
        for (int i = 0; i < 3; i++) p0[i] = RF(actor + 0x120 + 4 * i);
        watch = std::isfinite(p0[0]) && std::isfinite(p0[1]) && std::isfinite(p0[2]);
    }
    __imp__sub_001C2810(ctx, base);
    if (logging) {
        const auto now = std::chrono::steady_clock::now();
        if (now - g_stats.last >= std::chrono::seconds(1)) {
            if (g_stats.windowChecked || g_stats.windowCorrections)
                LOGI("etm: aicollide 1s: checked %u, corrections %u, max clamped %.1f (total %u corrections, max %.1f, casts %u)",
                     g_stats.windowChecked, g_stats.windowCorrections, g_stats.windowMax, g_stats.corrections,
                     g_stats.maxClamped, g_stats.casts);
            g_stats.windowChecked = g_stats.windowCorrections = 0;
            g_stats.windowMax = 0;
            g_stats.last = now;
        }
    }
    if (!watch) return;

    const uint32_t ch = kernel::R32(actor + 0x188);
    if (ch < 0x10000) return;
    // LOCAL (ETM) QA 2026-12-17: ETM_AICOLLIDE_TEST=<units> (self-test only): every 2 s shove one AI this far along +x
    // and +z in one tick (a fake knockback), so the wall check below can be seen to fire. Off by default.
    {
        static const float shove = EnvFloat("ETM_AICOLLIDE_TEST", 0.0f);
        static auto last = std::chrono::steady_clock::time_point{};
        const auto now = std::chrono::steady_clock::now();
        if (shove > 0 && shove < 450 && now - last > std::chrono::seconds(2)) {
            last = now;
            const float d[3] = {shove * 0.7071f, 0.0f, shove * 0.7071f};
            for (int i = 0; i < 3; i++) {
                WF(actor + 0x120 + 4 * i, RF(actor + 0x120 + 4 * i) + d[i]);
                WF(actor + 0xFC + 4 * i, RF(actor + 0xFC + 4 * i) + d[i]);
            }
            const uint32_t esp = ctx.esp, ecx = ctx.ecx;
            ctx.esp -= 0x10;
            for (int i = 0; i < 3; i++) WF(ctx.esp + 4 * i, d[i]);
            ctx.ecx = ch;
            kernel::CallGuest(ctx, 0x1864B0, {ctx.esp});
            ctx.ecx = ecx;
            ctx.esp = esp;
            LOGR("etm: aicollide TEST shove actor %08X by %.0f", actor, shove);
        }
    }
    float p1[3];
    for (int i = 0; i < 3; i++) p1[i] = RF(actor + 0x120 + 4 * i);
    const float dx = p1[0] - p0[0], dy = p1[1] - p0[1], dz = p1[2] - p0[2];
    const float len = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (!std::isfinite(len) || len > kTeleport) return;
    const uint32_t state = kernel::R32(ch + 0x2EC);
    const bool risky = (state & (0x800 | 0x200 | 0x1000000)) || (kernel::R32(actor + 0xD8) & 0x10);
    if (len < (risky ? kMinStepRisky : kMinStepNormal) && !(maxStep > 0 && len > maxStep)) return;
    float r = RF(ch + 0xE4);
    if (!(r > 1.0f && r < 200.0f)) r = 42.5f;
    g_stats.checked++;
    g_stats.windowChecked++;

    // how far the centre may travel from p0 along the line
    float allowed = len;
    float n[3] = {0, 0, 0};
    if (maxStep > 0 && allowed > maxStep) allowed = maxStep;
    float nr[3] = {0, 0, 0}, nb[3] = {0, 0, 0};
    const float tr = Cast(ctx, p0, p1, 0.0f, nr);
    const float rb = 0.25f * r;
    const float tb = Cast(ctx, p0, p1, rb, nb);
    if (tr < 1.0f) {
        allowed = std::min(allowed, std::max(0.0f, tr * len - (r + 1.0f)));
        std::memcpy(n, nr, sizeof n);
    }
    if (tb < 1.0f) {
        const float a = std::max(0.0f, tb * len - (r - rb + 1.0f));
        if (a < allowed) {
            allowed = a;
            std::memcpy(n, nb, sizeof n);
        }
    }
    if (allowed >= len - 0.01f) return;  // nothing crossed

    const float k = allowed / len;
    const float c[3] = {p0[0] + dx * k - p1[0], p0[1] + dy * k - p1[1], p0[2] + dz * k - p1[2]};
    const float clamped = std::sqrt(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]);
    for (int i = 0; i < 3; i++) {
        WF(actor + 0x120 + 4 * i, p1[i] + c[i]);
        WF(actor + 0xFC + 4 * i, RF(actor + 0xFC + 4 * i) + c[i]);  // actor position, copied from char+0x70 at 0x1C32C7
    }
    if (kernel::R32(actor + 0xD8) & 0x200000)
        for (int i = 0; i < 3; i++) WF(actor + 0x12C + 4 * i, RF(actor + 0x12C + 4 * i) + c[i]);  // upper sphere
    {   // character position: thiscall 0x1864B0(vec*)
        const uint32_t esp = ctx.esp, ecx = ctx.ecx;
        ctx.esp -= 0x10;
        for (int i = 0; i < 3; i++) WF(ctx.esp + 4 * i, c[i]);
        ctx.ecx = ch;
        kernel::CallGuest(ctx, 0x1864B0, {ctx.esp});
        ctx.ecx = ecx;
        ctx.esp = esp;
    }
    // kill the speed into the wall (the game does the same on a wall hit, 0x1C2C4F), keep animation and vertical speed
    const float nl = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    float vx = RF(actor + 0x138), vz = RF(actor + 0x140);
    if (nl > 0.5f && nl < 1.5f && std::isfinite(nl)) {
        const float into = (vx * n[0] + vz * n[2]) / nl;
        if (into < 0.0f) {  // normal points out of the wall; remove only the part going into it
            vx -= into * n[0] / nl;
            vz -= into * n[2] / nl;
        }
    } else {
        vx = 0.0f;
        vz = 0.0f;
    }
    WF(actor + 0x138, vx);
    WF(actor + 0x140, vz);
    const uint32_t c2c4 = kernel::R32(ch + 0x2C4);
    kernel::W32(ch + 0x2C4, c2c4 | 0x8000);  // wall contact, as the game sets it

    g_stats.corrections++;
    g_stats.windowCorrections++;
    g_stats.maxClamped = std::max(g_stats.maxClamped, len - allowed);
    g_stats.windowMax = std::max(g_stats.windowMax, len - allowed);
    EtmFixHit(kFixAiCollide);
    LOG_FIRST(8, "etm: aicollide actor %08X state %08X moved %.1f, allowed %.1f (ray t %.2f ball t %.2f)", actor, state, len,
              allowed, tr, tb);
}
