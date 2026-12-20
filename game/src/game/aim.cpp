// LOCAL (ETM): readable, stable aim reticle (research\aim.md). Not built, not run.
// ETM_FIX_RETICLE=0 turns everything off. ETM_AIM_LOG=1 logs reticle jitter stats once a second.
//  - sub_0011CCB0 (draw reticle: point*, state 0..3, size float), cdecl. Wrapper: smooths size, shrinks it on a target.
//  - sub_00110AC0 (world->screen, (in*, out*), out[0..1] = x,y in the 640x480 HUD space). While the reticle draws, the
//    result is run through a critically damped filter (snaps on a big jump = a real target switch).
//  - sub_001B7BE0 (fills the aim record): remembers the current target so etm_aim_stick_bonus() can add hysteresis.
//    lockon.cpp calls etm_aim_stick_bonus() from its 0x1B7950 hook (the only other hook of the score).
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "app/launcher_api.h"
#include "core/log.h"
#include "cpu/x86_ops.h"
#include "fixes_log.h"
#include "kernel/kernel.h"

X86_EXTERN_FUNC(__imp__sub_0011CCB0);
X86_EXTERN_FUNC(__imp__sub_00110AC0);
X86_EXTERN_FUNC(__imp__sub_001B7BE0);

uint32_t etm_aim_smoothing = 60;  // 0-100
uint32_t etm_aim_assist = 1;      // 0 Original, 1 Smooth, 2 Strong
uint32_t etm_reticle_style = 1;   // 0 Original, 1 Steady (smaller on a target, steady size)

namespace {
bool EnvOn(const char* n) { const char* v = std::getenv(n); return !v || std::strcmp(v, "0") != 0; }
bool EnvSet(const char* n) { const char* v = std::getenv(n); return v && *v && std::strcmp(v, "0") != 0; }
float F(uint32_t va) { const uint32_t v = kernel::R32(va); float f; std::memcpy(&f, &v, 4); return f; }
void WF(uint32_t va, float f) { uint32_t v; std::memcpy(&v, &f, 4); kernel::W32(va, v); }
double Now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool g_in_reticle = false;
struct Filter {
    bool valid = false;
    double x = 0, y = 0, vx = 0, vy = 0, t = 0;
    int idle = 0;
} g_f;
float g_size = 0;
bool g_size_valid = false;
uint32_t g_target = 0;  // the player's current target actor (0 none)

// per second stats
struct Stats {
    double start = 0, raw_max = 0, raw_sum = 0, out_max = 0, out_sum = 0;
    uint32_t n = 0, snaps = 0;
} g_s;

void Log(double rawj, double outj, bool snapped) {
    static const bool on = EnvSet("ETM_AIM_LOG");
    if (!on) return;
    const double now = Now();
    if (g_s.start == 0) g_s.start = now;
    g_s.n++;
    g_s.raw_max = std::max(g_s.raw_max, rawj);
    g_s.out_max = std::max(g_s.out_max, outj);
    g_s.raw_sum += rawj;
    g_s.out_sum += outj;
    g_s.snaps += snapped;
    if (now - g_s.start >= 1.0 && g_s.n) {
        LOGI("etm: aim stats: draws %u, raw jump max %.1f mean %.2f, shown jump max %.1f mean %.2f (HUD px), snaps %u, "
             "smoothing %u assist %u style %u", g_s.n, g_s.raw_max, g_s.raw_sum / g_s.n, g_s.out_max, g_s.out_sum / g_s.n,
             g_s.snaps, etm_aim_smoothing, etm_aim_assist, etm_reticle_style);
        g_s = Stats{};
    }
}
}  // namespace

// Candidate bonus for the score (same unit as ETM_LOCKON_WEIGHT: 150 is about 30 degrees of view). Keeps the current
// target until another one is clearly better. Called from lockon.cpp after the original score; only for the player.
float etm_aim_stick_bonus(uint32_t shooter, uint32_t candidate) {
    static const bool on = EnvOn("ETM_FIX_RETICLE");
    if (!on || etm_aim_assist == 0 || !candidate || candidate != g_target) return 0;
    const uint32_t player = kernel::R32(0x376EF0) ? kernel::R32(kernel::R32(0x376EF0) + 0x3C) : 0;
    if (shooter != player) return 0;
    return etm_aim_assist == 2 ? 260.0f : 130.0f;
}

// The aim record fill: after it, record+8 is the target actor (flag bit 1 of record+0).
X86_FUNC(sub_001B7BE0) {
    const uint32_t record = kernel::R32(ctx.esp + 4), shooter = kernel::R32(ctx.esp + 0x14);
    __imp__sub_001B7BE0(ctx, base);
    static const bool on = EnvOn("ETM_FIX_RETICLE");
    if (!on || !record) return;
    const uint32_t pp = kernel::R32(0x376EF0), player = pp ? kernel::R32(pp + 0x3C) : 0;
    if (shooter && shooter == player)
        g_target = (kernel::R32(record) & 1) ? kernel::R32(record + 8) : 0;
}

// world -> screen. Only the call made by the reticle draw is filtered.
X86_FUNC(sub_00110AC0) {
    const uint32_t out = kernel::R32(ctx.esp + 8);
    __imp__sub_00110AC0(ctx, base);
    if (!g_in_reticle || !out) return;
    const float rx = F(out), ry = F(out + 4);
    if (!std::isfinite(rx) || !std::isfinite(ry)) return;
    const double now = Now();
    const double dt = std::clamp(now - g_f.t, 0.0005, 0.1);
    const double gap = now - g_f.t;
    const double tau = double(etm_aim_smoothing) * 0.0012;  // 100 -> 0.12 s time constant
    bool snapped = false;
    double rawj = 0, outj = 0;
    if (!g_f.valid || gap > 0.25 || tau <= 0.0 || etm_aim_smoothing == 0) {
        g_f.x = rx; g_f.y = ry; g_f.vx = g_f.vy = 0; snapped = g_f.valid;
    } else {
        const double dx = rx - g_f.x, dy = ry - g_f.y;
        rawj = std::hypot(dx, dy);  // distance the filter has to cover this frame
        if (std::hypot(dx, dy) > 170.0) {  // about a quarter of the screen: a target switch, take it at once
            g_f.x = rx; g_f.y = ry; g_f.vx = g_f.vy = 0; snapped = true;
        } else {
            const double w = 2.0 / tau, e = std::exp(-w * dt);  // critically damped spring, exact step
            auto step = [&](double& p, double& v, double target) {
                const double d = p - target, tmp = (v + w * d) * dt;
                p = target + (d + tmp) * e;
                v = (v - w * tmp) * e;
            };
            step(g_f.x, g_f.vx, rx);
            step(g_f.y, g_f.vy, ry);
            // bounded lag: never more than 45 HUD pixels behind
            const double lx = rx - g_f.x, ly = ry - g_f.y, l = std::hypot(lx, ly);
            if (l > 45.0) { g_f.x = rx - lx * 45.0 / l; g_f.y = ry - ly * 45.0 / l; }
        }
    }
    g_f.t = now;
    g_f.valid = true;
    outj = std::hypot(g_f.x - rx, g_f.y - ry);
    WF(out, float(g_f.x));
    WF(out + 4, float(g_f.y));
    Log(rawj, outj, snapped);
    EtmFixHit(kFixReticle);
}

// reticle draw: (point*, state, size). state 0 = nothing under it, 2/3 = a target (3 = the spinning one).
// LOCAL (ETM) build44 link fix: ultrawide.cpp owns the X86_FUNC(sub_0011CCB0) hook (HUD anchor scope) and calls this inside it
X86_EXTERN_FUNC(etm_aim_reticle) {
    static const bool on = EnvOn("ETM_FIX_RETICLE");
    if (!on) { __imp__sub_0011CCB0(ctx, base); return; }
    const uint32_t state = kernel::R32(ctx.esp + 8);
    if (etm_reticle_style == 1) {
        float size = F(ctx.esp + 0xC);
        if (std::isfinite(size)) {
            const double a = etm_aim_smoothing ? 1.0 - std::exp(-0.016 / (double(etm_aim_smoothing) * 0.002)) : 1.0;
            g_size = (g_size_valid ? g_size + float(a) * (size - g_size) : size);
            g_size_valid = true;
            size = g_size * (state >= 2 && state <= 3 ? 0.8f : 1.0f);  // on target: tighter
            WF(ctx.esp + 0xC, size);
        }
    }
    g_in_reticle = true;
    __imp__sub_0011CCB0(ctx, base);
    g_in_reticle = false;
}

namespace {
using namespace app::launcher;
RegisterRow r_smooth("Controls", Steps("Aim reticle smoothing", &etm_aim_smoothing, Range(0, 100, 10), Percent,
                                       "Steadies the crosshair so it does not jump between body parts. 0 = the original."));
RegisterRow r_assist("Controls", Choice("Aim assist", &etm_aim_assist, {"Original", "Smooth", "Strong"},
                                        "Smooth/Strong: you stay on your current target until another one is clearly "
                                        "better, so the lock does not flick between enemies."));
RegisterRow r_style("Controls", Choice("Reticle style", &etm_reticle_style, {"Original", "Steady"},
                                       "Steady: constant size, tighter when an enemy is under it."));
struct Defaults {
    Defaults() {
        AddResetter([] { etm_aim_smoothing = 60; etm_aim_assist = 1; etm_reticle_style = 1; });
    }
} g_defaults;
}  // namespace
