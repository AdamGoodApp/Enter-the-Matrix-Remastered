// LOCAL (ETM): shadows for more than the player (research\shadows.md). NOT built or run by the author.
// Finding (read from the disassembly): sub_001BEF10 does not pick "the player only". For each of the 2 lights near the
// camera it calls sub_001BEA60(world, zone, light, bit, out), which walks the world's actor list (+0x50, next +0xD0) and
// marks every actor that is (a) in the player's zone (+0x1B4), (b) drawn this frame (+0xD8 & 0x40000), (c) has
// [[actor+0x154]] & 2 and (d) whose bounding sphere (+0x144 xyz, +0x150 r) touches the light volume (light+0x100, test
// sub_00179160). Marking = actor+0x350 |= bit (u16), actor+0xDC |= 8, and out = union of the casters' spheres.
// Which of (a)-(d) keeps AI out is NOT known; this hook logs the reject reasons per second so the first run tells.
// Change: after the original, actors that pass (a),(b),(d) and are characters (actor+0x188 != 0) but fail only (c), or
// that fail (a) only if ETM_SHADOWS_ZONE=1, are marked too (nearest first, at most `shadow_casters` extra per call).
// Switches: ETM_SHADOWS_ALL=0 off. ETM_SHADOWS_ALL_MAX=n caps extra casters (first test: 1). Setting/launcher row:
// shadow_casters 0..8 (0 = off, default 4). ETM_SHADOWS_LOG=1 (or XBE_PERF=1) logs a line per second.
// Hook: 0x1BEA60 (cdecl, 5 args, returns the caster count in eax).
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "app/launcher_api.h"
#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

X86_EXTERN_FUNC(__imp__sub_001BEA60);
X86_EXTERN_FUNC(__imp__sub_001BE9F0);
X86_EXTERN_FUNC(__imp__sub_001BEF10);
X86_EXTERN_FUNC(__imp__sub_001BEE40);

uint32_t etm_shadow_casters = 8;  // extra casters per light, 0..8 (0 = original behaviour)

namespace {

float F(uint32_t va) {
    float f;
    std::memcpy(&f, kernel::HostPtr(va), 4);
    return f;
}
void SetF(uint32_t va, float f) { std::memcpy(kernel::HostPtr(va), &f, 4); }

bool EnvSet(const char* n) { const char* v = std::getenv(n); return v && *v && std::strcmp(v, "0") != 0; }

bool Off() {
    static const bool off = [] {
        const char* v = std::getenv("ETM_SHADOWS_ALL");
        return v && std::strcmp(v, "0") == 0;
    }();
    return off;
}
uint32_t EnvMax() {
    static const uint32_t m = [] {
        const char* v = std::getenv("ETM_SHADOWS_ALL_MAX");
        return v ? uint32_t(std::clamp(std::atoi(v), 0, 8)) : 8u;
    }();
    return m;
}
bool LogOn() {
    static const bool on = EnvSet("ETM_SHADOWS_LOG") || EnvSet("XBE_PERF");
    return on;
}
bool ZoneAny() {
    static const bool on = EnvSet("ETM_SHADOWS_ZONE");
    return on;
}

double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// per-second stats
struct Stats {
    uint32_t calls = 0, orig = 0, extra = 0;
    uint32_t seen = 0, not_zone = 0, not_drawn = 0, no_flag2 = 0, no_char = 0, not_in_light = 0;
    uint32_t max_extra = 0;
    // the player (world+0x3C): why he was not a caster, per call
    uint32_t intensity_forced = 0;
    uint32_t widened = 0, widen_ret = 0;
    float widen_push = 0;
    uint32_t p_ok = 0, p_zone = 0, p_drawn = 0, p_flag = 0, p_light = 0, p_forced = 0;
    double start = 0;
} g_s;

void Flush() {
    const double now = Now();
    if (g_s.start == 0) g_s.start = now;
    if (now - g_s.start < 1.0) return;
    if (LogOn())
        LOGI("etm: shadow casters %.1f per call (original %u, extra %u, calls %u, max extra in a call %u) | actors seen %u: "
             "other zone %u, not drawn %u, flag154&2 missing %u (of those not characters %u), outside light %u",
             g_s.calls ? double(g_s.orig + g_s.extra) / g_s.calls : 0.0, g_s.orig, g_s.extra, g_s.calls, g_s.max_extra,
             g_s.seen, g_s.not_zone, g_s.not_drawn, g_s.no_flag2, g_s.no_char, g_s.not_in_light);
    if (LogOn())
        LOGI("etm: shadow player: caster %u, miss: zone %u, not drawn %u, flag154&2 %u, outside light %u | forced %u",
             g_s.p_ok, g_s.p_zone, g_s.p_drawn, g_s.p_flag, g_s.p_light, g_s.p_forced);
    if (LogOn()) {
        // slot intensities written by sub_001BEF10 (0 = invisible), the light count and the shadow slots' light pointers
        const uint32_t world = kernel::R32(0x376EF0), S = world ? kernel::R32(world + 0x1C8) : 0;
        if (S)
            LOGI("etm: shadow slots (intensity forced %u slots/s): count %u, intensity %.3f / %.3f, light %08X / %08X | widen calls %u (receivers/caster hits "
                 "returned %u, max plane push %.0f)",
                 g_s.intensity_forced, kernel::R32(S + 8), F(S + 0x1C4), F(S + 0x3AC), kernel::R32(S + 0x1F0), kernel::R32(S + 0x3D8), g_s.widened,
                 g_s.widen_ret, g_s.widen_push);
    }
    g_s = Stats{};
    g_s.start = now;
}

// ETM_SHADOWS_MIN=n (0..200, default 140): the lowest slot intensity while the player casts; lower = fainter far shadows
// LOCAL (ETM) QA 2026-12-17: default 200 -> 140 (coordinator: far shadows were long and fully dark)
float MinIntensity() {
    static const float v = [] { const char* e = std::getenv("ETM_SHADOWS_MIN"); return e ? std::clamp(float(std::atof(e)), 0.0f, 200.0f) : 140.0f; }();
    return v;
}

bool g_player_forced = false;  // set by the sub_001BEA60 hook, read/cleared by the sub_001BEF10 hook

// LOCAL (ETM) 2026-12-17 floor-strip fix. ETM_SHADOWS_STRIPFIX=0 restores the old behaviour. Read from the disassembly of
// 0x1BF050..0x1BF2BB: per slot i the game computes intensity = 200 * (cone fade of the player vs the light direction) *
// (distance fade between light+0x24/+0x28), so a light the player is not under is faded to 0 ON PURPOSE (the projector is
// then at a grazing angle and every caster of that light, pillars included, would throw a very long shadow). The old hook
// (a) raised BOTH slots to >= ETM_SHADOWS_MIN whenever the player was merely in the zone and drawn (true every frame),
// (b) widened the receiver light volume by 400+ units around the player, adding floor outside the projector frustum
// (stretched / back-projected texture), (c) let extra AI casters force the intensity too. With the fix: no widening, the
// player is forced only into a light whose volume he is inside, and only ONE slot (the player's lit slot with the
// highest game intensity) gets the minimum intensity; slots the player is not lit by keep the game's fade.
bool StripFix() {
    static const bool on = [] { const char* v = std::getenv("ETM_SHADOWS_STRIPFIX"); return !v || std::strcmp(v, "0") != 0; }();
    return on;
}
uint32_t g_player_lit_bits = 0;  // LOCAL (ETM): slot bits (1 << slot) whose light volume holds the player, this sub_001BEF10 call

struct Cand {
    uint32_t actor;
    float dist;
};

// mark an actor as the game does and merge its bounding sphere into out (x, y, z, r); `first` = out is still empty
void MarkCaster(uint32_t a, uint32_t bit, uint32_t out, bool first) {
    kernel::W16(a + 0x350, uint16_t(kernel::R16(a + 0x350) | uint16_t(bit)));
    kernel::W32(a + 0xDC, kernel::R32(a + 0xDC) | 8);
    const float ax = F(a + 0x144), ay = F(a + 0x148), az = F(a + 0x14C), ar = F(a + 0x150);
    if (first) {
        SetF(out, ax); SetF(out + 4, ay); SetF(out + 8, az); SetF(out + 12, ar);
        return;
    }
    const float ox = F(out), oy = F(out + 4), oz = F(out + 8), orad = F(out + 12);
    const float dx = ax - ox, dy = ay - oy, dz = az - oz;
    const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (d + ar > orad) {
        const float nr = (d + ar + orad) * 0.5f;
        const float t = d > 1e-4f ? (nr - orad) / d : 0.0f;
        SetF(out, ox + dx * t); SetF(out + 4, oy + dy * t); SetF(out + 8, oz + dz * t);
        SetF(out + 12, nr);
    }
}

// ETM_SHADOWS_PLAYER=0: do not force the player. 1: force when only the model flag fails. 2 (default): also when the
// player is outside the light volume; the volume (6 planes at light+0x100, tested by sub_00179160) is then widened for
// the receiver walk (sub_001BE9F0) and the caster walk (sub_001BEA60) of that light, so receivers exist around him
int PlayerMode() {
    // LOCAL (ETM) QA 2026-12-17: default 2 (coordinator decision): mode 1 never forced in the lobby test, the light-volume
    // test was the failing one 43% of the time (runs\20261217_16*_r5_shadow_p0/p1/p2)
    static const int m = [] { const char* v = std::getenv("ETM_SHADOWS_PLAYER"); return v ? std::atoi(v) : 2; }();
    return m;
}

// the light volume is 6 planes (16 bytes: normal xyz, d) at light+0x100; sub_00179160 keeps a sphere that is inside all six.
// Adding a large d to each makes every sphere pass. Restored by the destructor.
struct WidenVolume {
    uint32_t planes = 0;
    float saved[6] = {};
    // push each plane out just far enough that a sphere at (cx,cy,cz) is inside, plus `margin` game units, so only
    // geometry near the player becomes a receiver (not the whole zone)
    void Widen(uint32_t light, float cx, float cy, float cz, float margin) {
        planes = light + 0x100;
        for (int i = 0; i < 6; i++) {
            const uint32_t pl = planes + i * 16;
            saved[i] = F(pl + 12);
            const float dist = F(pl) * cx + F(pl + 4) * cy + F(pl + 8) * cz + saved[i];
            if (dist < margin) SetF(pl + 12, saved[i] + (margin - dist));
        }
    }
    ~WidenVolume() {
        if (planes) for (int i = 0; i < 6; i++) SetF(planes + i * 16 + 12, saved[i]);
    }
};

// LOCAL (ETM) 2026-12-17 "near light" mode, on top of the strip fix. ETM_SHADOWS_NEAR=0 = strip fix only (build61).
// Read from 0x1BF050..: slot i (stride 0x1E8) in S = [world+0x1C8]: light ptr S+0x1F0, intensity S+0x1C4, and 1BEE40 fills
// both light ptrs before the slot loop, so the receiver/caster hooks of slot 0 already see slot 1's light. Light position =
// light+4/+8/+0xC (copied by the rep movsd at 0x1BF070, player minus [copy+4..]); y is up.
// Per frame ONE light is chosen: the nearest to the player that is not grazing: height above the player > 10 and the
// horizontal distance <= ETM_SHADOWS_GRAZE (default 1.5) x height, i.e. the shadow is at most 1.5x the caster's height
// (light >= ~34 deg above the floor), and 3D distance <= ETM_SHADOWS_NEAR_DIST (default 1200). For that light only:
//  - receivers: if the player is outside its volume, the volume is widened by his radius + ETM_SHADOWS_NEAR_MARGIN
//    (default 60, not the old 400+) so the floor under him receives;
//  - casters: the player is forced in; if the slot needed help (game intensity < ETM_SHADOWS_MIN, or widened), every other
//    caster of that slot is removed and the projector sphere is the player's alone ("solo"), so pillars/props never get
//    the raised intensity; ETM_SHADOWS_NEAR_SOLO=0 keeps the others;
//  - intensity: raised to ETM_SHADOWS_MIN. The other slot is never touched.
int NearMode() {
    static const int m = [] { const char* v = std::getenv("ETM_SHADOWS_NEAR"); return v ? std::atoi(v) : 1; }();
    return StripFix() ? m : 0;
}
float EnvF(const char* n, float def, float lo, float hi) {
    const char* v = std::getenv(n);
    return v && *v ? std::clamp(float(std::atof(v)), lo, hi) : def;
}
float Graze() { static const float v = EnvF("ETM_SHADOWS_GRAZE", 1.5f, 0.1f, 20.0f); return v; }
float NearDist() { static const float v = EnvF("ETM_SHADOWS_NEAR_DIST", 1200.0f, 50.0f, 20000.0f); return v; }
float NearMargin() { static const float v = EnvF("ETM_SHADOWS_NEAR_MARGIN", 60.0f, 0.0f, 1000.0f); return v; }
bool NearSolo() { static const bool v = [] { const char* e = std::getenv("ETM_SHADOWS_NEAR_SOLO"); return !e || std::strcmp(e, "0") != 0; }(); return v; }

struct NearPick {
    int slot = -1;
    uint32_t light = 0;
    float dist = 0, height = 0, horiz = 0;
};
struct NearStats {
    uint32_t picked = 0, none = 0, rej_graze = 0, rej_below = 0, rej_far = 0, widened = 0, solo = 0, removed = 0, raised = 0;
    float last_dist = 0, last_h = 0, last_horiz = 0;
    int last_slot = -1;
} g_n;

NearPick PickNear(uint32_t world, bool count, uint32_t prefer = 0) {
    NearPick best;
    float bestKey = 0;
    const uint32_t S = world ? kernel::R32(world + 0x1C8) : 0, player = world ? kernel::R32(world + 0x3C) : 0;
    if (!S || !player) return best;
    const float px = F(player + 0xFC), py = F(player + 0x100), pz = F(player + 0x104);
    for (int i = 0; i < 2; i++) {
        const uint32_t L = kernel::R32(S + 0x1F0 + 0x1E8 * i);
        if (!L) continue;
        // |h|: y is up per research\pending\fixes2.cpp; the sign is not trusted (a light under the floor is not expected)
        const float dx = F(L + 4) - px, h = std::fabs(F(L + 8) - py), dz = F(L + 0xC) - pz;
        const float horiz = std::sqrt(dx * dx + dz * dz), d = std::sqrt(horiz * horiz + h * h);
        if (h <= 10.0f) { if (count) g_n.rej_below++; continue; }
        if (horiz > Graze() * h) { if (count) g_n.rej_graze++; continue; }
        if (d > NearDist()) { if (count) g_n.rej_far++; continue; }
        const float key = L == prefer ? d * 0.7f : d;  // prefer: the tilt's current light (no flip-flop); 0 = plain nearest
        if (best.slot < 0 || key < bestKey) best = {i, L, d, h, horiz}, bestKey = key;
    }
    return best;
}

// LOCAL (ETM) 2026-12-18 player shadow tilt. ETM_SHADOWS_TILT=0 = build68 exactly; default 1. NOT built or run by the author.
// When the near light is so steep that the player's shadow hides under him, the projector of that slot is moved (same
// horizontal side as the real light, same distance) until the shadow is ETM_SHADOWS_TILT_LEN (0.5..0.9, default 0.9) x his
// height long. A light that already gives at least that length is not moved. The camera is never used.
// Where (read from 0x1BF050..0x1BF29F): each frame the game copies the light into the slot (S+0x1F4, 0x1B8 bytes), computes
// the fade, calls the receiver walk and the caster walk, and only then builds direction, distance, cone, view and the
// combined matrix (slot+0x2A8) from the COPY's position (slot+0x1F8) and the caster sphere (slot+0x1E0). The silhouette
// pass (0x207CBB) and the floor pass (0x201D42) both use that one matrix. So writing the copy's position at the end of the
// caster walk moves both together; the light object itself is never written (its planes are swapped for a box around the
// player and his shadow during the receiver walk only, and put back).
int TiltMode() {
    static const int m = [] { const char* v = std::getenv("ETM_SHADOWS_TILT"); return v ? std::atoi(v) : 1; }();
    return NearMode() >= 1 && PlayerMode() >= 2 && !Off() ? m : 0;
}
float TiltLen() { static const float v = EnvF("ETM_SHADOWS_TILT_LEN", 0.9f, 0.5f, 0.9f); return v; }
constexpr uint32_t kSlotStride = 0x1E8, kSlotIntensity = 0x1C4, kSlotLight = 0x1F0, kSlotCopyPos = 0x1F8;
constexpr float kHidden = 25.0f;     // slot intensity with zero alpha: (v / 255 - 0.1) * 1.11 (0x201E46)
constexpr float kTurnRate = 0.79f;   // rad/s: how fast the shadow may turn
constexpr float kLenRate = 0.8f;     // heights/s
constexpr float kDistRate = 600.0f;  // units/s
constexpr float kFadeRate = 700.0f;  // slot intensity/s (0 to 140 in 0.2 s)

struct Tilt {
    bool active = false;      // the near slot's projector is ours
    bool leaving = false;     // no usable light any more: fade out, then let go
    bool switching = false;   // the light is on another side: fade out, turn, fade in (never sweep round)
    uint32_t light = 0;
    float dx = 0, dz = 0;     // unit horizontal direction, player to light
    float len = 0, dist = 0;  // shadow length in player heights; projector distance
    float shown = 0;          // slot intensity last written
    float side_time = 0;      // how long the light has been on another side
    float c[3] = {}, r = 0;   // the player's sphere this frame
    float off[3] = {};        // projector position relative to c this frame
    double last = 0;
    float dt = 0;
    uint32_t handed_over = 0;  // light we left for another one this frame: its own shadow fades in from nothing
} g_t;
// per slot: what the game computed and what we showed. The game smooths from the slot's last value, so its own is put back
// before it runs; ours is then eased toward the goal, never set at once
uint32_t g_prev_light[2] = {};
float g_prev_shown[2] = {}, g_game_value[2] = {};
bool g_managed[2] = {};
struct TiltStats { uint32_t frames = 0, engaged = 0, released = 0, turned = 0, left = 0; float real = 0; } g_ts;

float Toward(float v, float to, float step) { return v < to ? std::min(v + step, to) : std::max(v - step, to); }

// returns the light this frame's near slot uses (0 = none); updates g_t
uint32_t UpdateTilt(uint32_t world, const NearPick& p) {
    Tilt& t = g_t;
    const double now = Now();
    const bool stale = now - t.last > 0.5;
    t.dt = stale ? 0.0f : std::clamp(float(now - t.last), 0.0f, 0.1f);
    t.last = now;
    t.leaving = false;
    t.handed_over = 0;
    const uint32_t player = kernel::R32(world + 0x3C), S = kernel::R32(world + 0x1C8), level = kernel::R32(0x376FD0);
    // on foot, drawn, no cutscene (as camera_close.cpp); otherwise the near mode works as in build68
    if (!player || !S || !level || kernel::R32(level + 0xF8) || kernel::R32(world + 0x170) || !kernel::R32(player + 0x188) ||
        !(kernel::R32(player + 0xD8) & 0x40000)) {
        t.active = false;
        return p.light;
    }
    const float c[3] = {F(player + 0x144), F(player + 0x148), F(player + 0x14C)};
    const float jump = std::fabs(c[0] - t.c[0]) + std::fabs(c[1] - t.c[1]) + std::fabs(c[2] - t.c[2]);
    if (stale || jump > 400.0f) t.active = false;  // level load, teleport
    std::memcpy(t.c, c, sizeof(c));
    t.r = F(player + 0x150);  // 90 in every log: half his height
    if (!(t.r > 30.0f && t.r < 200.0f)) t.r = 90.0f;

    // the real light seen from his centre; length = horizontal / (height above the head), in player heights
    uint32_t use = p.light;
    float lx = 0, ly = 0, lz = 0, h = 0, real = 0;
    auto look = [&](uint32_t L) {
        lx = F(L + 4) - c[0]; ly = F(L + 8) - c[1]; lz = F(L + 0xC) - c[2];
        h = std::sqrt(lx * lx + lz * lz);
        if (!(ly > 2.4f * t.r)) return false;  // beside or below him: nothing to tilt
        real = h / (ly - t.r);
        return true;
    };
    const bool usable = use && look(use);
    if (!t.active) {
        if (!usable || real >= TiltLen()) return p.light;
        // start from the real shadow if it is on screen now, so it grows out instead of jumping
        const float before = g_prev_light[p.slot] == use ? g_prev_shown[p.slot] : 0.0f;
        t.len = before > kHidden ? real : TiltLen();
        const bool side = real > 0.12f;  // straight overhead has no side: a fixed world direction, never the camera's
        t.dx = side ? lx / h : 0.7071f;
        t.dz = side ? lz / h : 0.7071f;
        t.dist = std::sqrt(h * h + ly * ly);
        t.shown = before;
        t.side_time = 0;
        t.switching = false;
        t.active = true;
        t.light = use;
        g_ts.engaged++;
        static bool first = true;
        if (first) { first = false; LOGI("etm: FIX FIRED shadows-tilt, light %08X gives %.2f heights, tilted to %.2f", use, real, TiltLen()); }
    } else if (!usable) {
        // fade out on the light we have, if the game still holds it in a slot
        bool held = false;
        for (uint32_t i = 0; i < 2; i++) held |= kernel::R32(S + kSlotLight + kSlotStride * i) == t.light;
        if (!held || t.shown <= kHidden) {
            t.active = false;
            g_ts.left++;
            return p.light;
        }
        t.leaving = true;
        use = t.light;
    } else {
        if (use != t.light) { t.handed_over = t.light; t.light = use; }  // the shadow itself carries on unchanged
        const float want = std::max(real, TiltLen()), full = std::sqrt(h * h + ly * ly);
        const bool side = real > 0.12f;
        const float rx = side ? lx / h : t.dx, rz = side ? lz / h : t.dz;
        const float angle = std::atan2(t.dx * rz - t.dz * rx, t.dx * rx + t.dz * rz);
        if (std::fabs(angle) > 1.05f) {  // > 60 degrees: wait, then fade, turn unseen, fade in
            t.side_time += t.dt;
            if (t.side_time > 0.5f) t.switching = true;
        } else {
            t.side_time = 0;
            t.switching = false;
            const float a = std::clamp(angle, -kTurnRate * t.dt, kTurnRate * t.dt), ca = std::cos(a), sa = std::sin(a);
            const float nx = t.dx * ca - t.dz * sa, nz = t.dx * sa + t.dz * ca, n = std::sqrt(nx * nx + nz * nz);
            t.dx = nx / n;
            t.dz = nz / n;
        }
        if (t.switching && t.shown <= kHidden) {
            t.dx = rx; t.dz = rz; t.len = want; t.dist = full;
            t.switching = false;
            t.side_time = 0;
            g_ts.turned++;
        }
        t.len = Toward(t.len, want, kLenRate * t.dt);
        t.dist = Toward(t.dist, full, kDistRate * t.dt);
        // the real light does the job again and we are on top of it: let go, nothing moves
        if (real > TiltLen() + 0.15f && std::fabs(angle) < 0.03f && std::fabs(t.len - real) < 0.03f && std::fabs(t.dist - full) < 8.0f) {
            t.active = false;
            g_ts.released++;
            return use;
        }
    }
    if (usable) g_ts.real = real;
    g_ts.frames++;
    // projector position: distance R, angle from straight up so that the tip is len heights from the feet:
    // R sin(a) = len (R cos(a) - r). The game's far plane is light+0x20 (slot+0x214)
    const float far_ = F(use + 0x20);
    float R = std::max(t.dist, 2.4f * t.r);
    if (far_ > 4.0f * t.r) R = std::min(R, far_ * 0.95f - t.r);
    const float a = std::atan(t.len) - std::asin(std::clamp(t.len * t.r / (R * std::sqrt(1.0f + t.len * t.len)), 0.0f, 0.9f));
    t.off[0] = t.dx * std::sin(a) * R;
    t.off[1] = std::cos(a) * R;
    t.off[2] = t.dz * std::sin(a) * R;
    return use;
}

// receiver walk of the tilted slot: the light's six planes become a box round the player and his shadow (+ a drop of 250,
// for steps and ledges); all 24 floats are put back by the destructor
struct ShadowBox {
    uint32_t planes;
    float saved[24];
    explicit ShadowBox(uint32_t light) : planes(light + 0x100) {
        for (int i = 0; i < 24; i++) saved[i] = F(planes + i * 4);
        const float side = g_t.r + NearMargin(), drop = 250.0f, reach = g_t.len * (2.0f * g_t.r + drop);
        const float tx = -g_t.dx * reach, tz = -g_t.dz * reach;  // the shadow falls away from the light
        const float lo[3] = {g_t.c[0] + std::min(tx, 0.0f) - side, g_t.c[1] - g_t.r - drop, g_t.c[2] + std::min(tz, 0.0f) - side};
        const float hi[3] = {g_t.c[0] + std::max(tx, 0.0f) + side, g_t.c[1] + side, g_t.c[2] + std::max(tz, 0.0f) + side};
        for (int k = 0; k < 3; k++) {
            Plane(k * 2, k, 1.0f, -lo[k]);
            Plane(k * 2 + 1, k, -1.0f, hi[k]);
        }
    }
    ~ShadowBox() { for (int i = 0; i < 24; i++) SetF(planes + i * 4, saved[i]); }
    ShadowBox(const ShadowBox&) = delete;
    ShadowBox& operator=(const ShadowBox&) = delete;
    void Plane(int i, int axis, float n, float d) {  // inside: n.p + d >= -radius (0x179160)
        for (int k = 0; k < 3; k++) SetF(planes + i * 16 + k * 4, k == axis ? n : 0.0f);
        SetF(planes + i * 16 + 12, d);
    }
};

bool g_near_valid = false;     // g_near_light picked this frame (cleared in the sub_001BEF10 hook, picked at the first walk)
uint32_t g_near_light = 0;     // light chosen this frame
uint32_t NearLight(uint32_t world) {
    if (!g_near_valid) {
        g_near_valid = true;
        const NearPick p = PickNear(world, true, TiltMode() && g_t.active ? g_t.light : 0);
        g_near_light = TiltMode() ? UpdateTilt(world, p) : p.light;
        if (p.slot >= 0) { g_n.picked++; g_n.last_dist = p.dist; g_n.last_h = p.height; g_n.last_horiz = p.horiz; g_n.last_slot = p.slot; }
        else g_n.none++;
    }
    return g_near_light;
}
uint32_t g_near_helped = 0;    // slot bits where the near light was widened (receivers)
uint32_t g_near_cast_bits = 0; // slot bits where the player is a caster of the near light

// end of the caster walk for the near light: remember the slot, and make it player-only when we have to help it
uint32_t NearFinish(uint32_t world, uint32_t light, uint32_t bit, uint32_t out, uint32_t count) {
    if (NearMode() < 1 || PlayerMode() < 2 || !world || light != NearLight(world)) return count;
    const uint32_t player = kernel::R32(world + 0x3C), S = kernel::R32(world + 0x1C8);
    if (!player || !S || !(kernel::R16(player + 0x350) & uint16_t(bit))) return count;
    g_near_cast_bits |= bit;
    const uint32_t slot = bit == 2 ? 1 : 0;  // bit = 1 << slot (shl ebp, cl at 0x1BF187)
    const bool tilted = TiltMode() && g_t.active;  // LOCAL (ETM) tilt: always player-only
    const bool helped = tilted || (g_near_helped & bit) || F(S + 0x1C4 + 0x1E8 * slot) < MinIntensity();
    if (!helped || !(NearSolo() || tilted)) return count;
    for (uint32_t a = kernel::R32(world + 0x50), g = 0; a && g < 4096; a = kernel::R32(a + 0xD0), g++) {
        if (a == player || !(kernel::R16(a + 0x350) & uint16_t(bit))) continue;
        kernel::W16(a + 0x350, uint16_t(kernel::R16(a + 0x350) & ~uint16_t(bit)));
        g_n.removed++;
    }
    SetF(out, F(player + 0x144)); SetF(out + 4, F(player + 0x148)); SetF(out + 8, F(player + 0x14C)); SetF(out + 12, F(player + 0x150));
    g_n.solo++;
    if (tilted)  // the slot's own copy of the light position; the game rewrites it from the light every frame
        for (uint32_t k = 0; k < 3; k++) SetF(S + kSlotCopyPos + kSlotStride * slot + k * 4, g_t.c[k] + g_t.off[k]);
    static bool first = true;
    if (first) { first = false; LOGI("etm: FIX FIRED shadows-near solo (slot %u, light %08X)", slot, light); }
    return 1;
}

// before sub_001BEF10: remember what was on screen and give the game its own smoothing value back
void TiltBegin(uint32_t world) {
    const uint32_t S = world ? kernel::R32(world + 0x1C8) : 0;
    static uint32_t lastS = 0;
    const bool fresh = !S || S != lastS || Now() - g_t.last > 0.5;
    lastS = S;
    for (uint32_t i = 0; i < 2; i++) {
        const uint32_t at = S + kSlotStride * i;
        g_prev_light[i] = fresh ? 0 : kernel::R32(at + kSlotLight);
        g_prev_shown[i] = fresh ? 0.0f : F(at + kSlotIntensity);
        if (fresh) g_managed[i] = false;
        if (g_managed[i]) SetF(at + kSlotIntensity, g_game_value[i]);
    }
}
// after it: ease the near slot (and one we just let go of) toward its goal
void TiltEnd(uint32_t world) {
    const uint32_t S = world ? kernel::R32(world + 0x1C8) : 0;
    if (!S) return;
    g_t.last = Now();  // also without a near light, so that only a real gap counts as one
    for (uint32_t i = 0; i < 2; i++) {
        const uint32_t at = S + kSlotStride * i, L = kernel::R32(at + kSlotLight);
        const bool near_ = L && (g_near_cast_bits & (1u << i));
        if (!L || (!near_ && !g_managed[i])) { g_managed[i] = false; continue; }
        const float game = F(at + kSlotIntensity);
        float from = L == g_prev_light[i] ? g_prev_shown[i] : 0.0f;
        if (near_ && g_t.active && g_t.handed_over) from = g_t.shown;  // the same shadow, now in this slot
        if (!near_ && L == g_t.handed_over) from = 0.0f;                // its own direction is back: fade in
        float goal = game;
        if (near_) goal = g_t.active && (g_t.leaving || g_t.switching) ? 0.0f : std::max(game, MinIntensity());
        const float v = Toward(from, goal, kFadeRate * g_t.dt);
        SetF(at + kSlotIntensity, v);
        g_game_value[i] = game;
        g_managed[i] = near_ || v != game;
        if (near_) {
            if (g_t.active) g_t.shown = v;
            if (v > game) { g_n.raised++; g_s.intensity_forced++; }
        }
    }
    static double lastLog = 0;
    if (LogOn() && Now() - lastLog > 1.0) {
        lastLog = Now();
        LOGI("etm: shadow tilt: %s frames %u engaged %u released %u turned %u left %u | light %08X real %.2f shown %.2f heights, side %.2f,%.2f, "
             "distance %.0f, intensity %.0f%s%s",
             g_t.active ? "ON" : "off", g_ts.frames, g_ts.engaged, g_ts.released, g_ts.turned, g_ts.left, g_t.light, g_ts.real, g_t.len, g_t.dx,
             g_t.dz, g_t.dist, g_t.shown, g_t.leaving ? " leaving" : "", g_t.switching ? " switching" : "");
        g_ts = TiltStats{};
    }
}

// LOCAL (ETM) 2026-12-18 fixed shadow (the user's design): one shadow per character, always there, always the same way and
// the same strength, whatever the lamps do. ETM_SHADOWS_FIXED=0 = the lamp modes above. On foot only; cutscenes and
// driving keep the game's own.
// How: the game's two slots get two lights of ours instead of the lamps near the camera (sub_001BEE40 fills the slots'
// light pointers). Group 0 is the player alone, group 1 the characters near him. Each light stands far off in one fixed
// world direction from its group, so the game's own projection lays the shadow over floors, steps and walls.
constexpr float kFixedDist = 3000.0f;                      // far, so the direction hardly differs across a group
constexpr float kFixedSide = 0.70710678f;
// group 1: how far from the player, how wide a group. Wide (it was 400), so people far away keep their shadow; the shadow
// target is finer to match (EtmShadowRes in gpu/d3d12.cpp)
constexpr float kOthersNear = 3000.0f, kOthersSpan = 1400.0f;
float OthersSpan() { static const float v = EnvF("ETM_SHADOWS_SPAN", kOthersSpan, 100.0f, 4000.0f); return v; }

bool FixedMode() {
    static const bool on = [] { const char* v = std::getenv("ETM_SHADOWS_FIXED"); return !v || std::strcmp(v, "0") != 0; }();
    return on && !Off();
}
// shadow length in body heights (1 = a light 45 degrees up)
float FixedLen() { static const float v = EnvF("ETM_SHADOWS_FIXED_LEN", 0.7f, 0.1f, 2.0f); return v; }

struct Group {
    uint32_t actor[8] = {};
    uint32_t n = 0;
    float c[3] = {}, r = 0;
    bool Add(uint32_t a, float span) {  // false: the group would get wider than span
        const float p[3] = {F(a + 0x144), F(a + 0x148), F(a + 0x14C)}, ar = F(a + 0x150);
        if (!(ar > 1.0f && ar < 1000.0f) || n == 8) return false;
        if (!n) {
            std::memcpy(c, p, sizeof c);
            r = ar;
        } else {
            const float d[3] = {p[0] - c[0], p[1] - c[1], p[2] - c[2]};
            const float l = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            if (l + ar > r) {
                const float nr = std::max((l + ar + r) * 0.5f, ar);
                if (nr > span) return false;
                const float t = l > 1e-4f ? (nr - r) / l : 0.0f;
                for (int k = 0; k < 3; k++) c[k] += d[k] * t;
                r = nr;
            }
        }
        actor[n++] = a;
        return true;
    }
};
struct Fixed {
    bool on = false, slots_set = false;  // this call of sub_001BEF10 is ours; the slots have been filled
    uint32_t lights = 0;                 // two lights of 0x200 bytes
    Group g[2];
    uint32_t groups = 0;
    uint32_t frames = 0, with_player = 0, bailed = 0;
    double log = 0;
} g_f;

int FixedSlot(uint32_t light) {
    for (uint32_t i = 0; g_f.on && i < g_f.groups; i++)
        if (light == g_f.lights + i * 0x200) return int(i);
    return -1;
}

void FixedLight(uint32_t L, const Group& g) {
    const float n = std::sqrt(1.0f + FixedLen() * FixedLen());
    const float dist = std::max(kFixedDist, 6.0f * g.r);  // a wide group from close by would lean its shadows apart
    const float side = FixedLen() / n * kFixedSide * dist, up = dist / n;
    kernel::W32(L, 0x15);  // on, a shadow light
    SetF(L + 4, g.c[0] + side); SetF(L + 8, g.c[1] + up); SetF(L + 0xC, g.c[2] + side);
    SetF(L + 0x1C, dist * 2); SetF(L + 0x20, dist * 2);  // no fade with distance; the second is the far plane
    SetF(L + 0x2C, 0.5f); SetF(L + 0x30, 0.9f);
    // which floor and wall pieces can take the shadow: a box round the group and where its shadow falls, with a drop for steps
    const float wide = g.r + NearMargin(), drop = 250.0f, reach = FixedLen() * (2.0f * g.r + drop) * kFixedSide;
    const float lo[3] = {g.c[0] - reach - wide, g.c[1] - g.r - drop, g.c[2] - reach - wide};
    const float hi[3] = {g.c[0] + wide, g.c[1] + wide, g.c[2] + wide};
    for (uint32_t k = 0; k < 6; k++) {
        const uint32_t pl = L + 0x100 + k * 16, axis = k / 2;
        for (uint32_t j = 0; j < 3; j++) SetF(pl + j * 4, j == axis ? (k & 1 ? -1.0f : 1.0f) : 0.0f);
        SetF(pl + 12, k & 1 ? hi[axis] : -lo[axis]);
    }
}

// before sub_001BEF10: who casts this frame. false: leave it to the lamps
bool FixedBegin(uint32_t world) {
    g_f.on = g_f.slots_set = false;
    const uint32_t S = world ? kernel::R32(world + 0x1C8) : 0, player = world ? kernel::R32(world + 0x3C) : 0;
    const uint32_t level = kernel::R32(0x376FD0);
    const bool use = FixedMode() && S && player && level && !kernel::R32(level + 0xF8) && !kernel::R32(world + 0x170) &&
                     kernel::R32(player + 0x188);
    if (!use) {
        // never leave a pointer to our lights behind for the game's own slot cache
        for (uint32_t i = 0; S && g_f.lights && i < 2; i++) {
            const uint32_t at = S + kSlotLight + kSlotStride * i, L = kernel::R32(at);
            if (L >= g_f.lights && L < g_f.lights + 0x400) kernel::W32(at, 0);
        }
        return false;
    }
    if (!g_f.lights) {
        g_f.lights = mem::AllocSystem(0x400, 64);
        if (!g_f.lights) return false;
        std::memset(kernel::HostPtr(g_f.lights), 0, 0x400);
        LOGI("etm: FIX FIRED shadows-fixed, lights at %08X, length %.2f", g_f.lights, FixedLen());
    }
    g_f.groups = 0;
    auto drawn = [](uint32_t a) { return (kernel::R32(a + 0xD8) & 0x40000) != 0; };
    Group own;
    if (drawn(player) && own.Add(player, 1000.0f)) g_f.g[g_f.groups++] = own, g_f.with_player++;
    std::vector<Cand> near_;
    const uint32_t zone = kernel::R32(player + 0x1B4);
    for (uint32_t a = kernel::R32(world + 0x50), i = 0; a && i < 4096; a = kernel::R32(a + 0xD0), i++) {
        if (a == player || !kernel::R32(a + 0x188) || !drawn(a) || kernel::R32(a + 0x1B4) != zone) continue;
        const float x = F(a + 0x144) - F(player + 0x144), y = F(a + 0x148) - F(player + 0x148), z = F(a + 0x14C) - F(player + 0x14C);
        const float d = std::sqrt(x * x + y * y + z * z);
        if (d < kOthersNear) near_.push_back({a, d});
    }
    std::sort(near_.begin(), near_.end(), [](const Cand& l, const Cand& r) { return l.dist < r.dist; });
    Group others;
    const uint32_t most = std::min(std::min(etm_shadow_casters, 8u), EnvMax());
    for (const Cand& c : near_)
        if (others.n < most) others.Add(c.actor, OthersSpan());
    if (others.n) g_f.g[g_f.groups++] = others;
    for (uint32_t i = 0; i < g_f.groups; i++) FixedLight(g_f.lights + i * 0x200, g_f.g[i]);
    g_f.on = true;
    g_f.frames++;
    return true;
}

void FixedEnd(uint32_t S) {
    for (uint32_t i = 0; g_f.slots_set && i < 2; i++) SetF(S + kSlotIntensity + kSlotStride * i, i < g_f.groups ? MinIntensity() : 0.0f);
    if (!g_f.slots_set) g_f.bailed++;
    if (LogOn() && Now() - g_f.log > 1.0) {
        g_f.log = Now();
        LOGI("etm: shadow fixed: frames %u, with the player %u, refused by the game %u | groups %u: %u caster(s) r %.0f, %u caster(s) r %.0f | slots %u",
             g_f.frames, g_f.with_player, g_f.bailed, g_f.groups, g_f.groups ? g_f.g[0].n : 0, g_f.groups ? g_f.g[0].r : 0.0f,
             g_f.groups > 1 ? g_f.g[1].n : 0, g_f.groups > 1 ? g_f.g[1].r : 0.0f, kernel::R32(S + 8));
        g_f.frames = g_f.with_player = g_f.bailed = 0;
    }
    g_f.on = false;
}

}  // namespace

// sub_001BEE40(S, lights[2]), cdecl: gives the lamps found near the camera to the two slots
X86_FUNC(sub_001BEE40) {
    if (!g_f.on) return __imp__sub_001BEE40(ctx, base);
    const uint32_t S = kernel::R32(ctx.esp + 4);
    for (uint32_t i = 0; i < 2; i++) kernel::W32(S + kSlotLight + kSlotStride * i, i < g_f.groups ? g_f.lights + i * 0x200 : 0);
    g_f.slots_set = true;
    ctx.esp += 4;
}

// receiver walk: sub_001BE9F0(world, zone ptr, light, bit, flags), cdecl
X86_FUNC(sub_001BE9F0) {
    if (g_f.on) return __imp__sub_001BE9F0(ctx, base);  // LOCAL (ETM) fixed shadow: our light has its own box
    const uint32_t world = kernel::R32(ctx.esp + 4), light = kernel::R32(ctx.esp + 12);
    // zone here is a pointer; the player's zone id is compared in the caster walk, so only the light matters
    const uint32_t player = world ? kernel::R32(world + 0x3C) : 0;
    bool widen = false;
    if (!Off() && !StripFix() && PlayerMode() >= 2 && player && light) {  // LOCAL (ETM): no widening with the strip fix
        const X86Context saved = ctx;
        widen = !(kernel::CallGuest(ctx, 0x179160, {light + 0x100, player + 0x144, 6u, 0u}) & 0xFF);
        ctx = saved;
    }
    // LOCAL (ETM) tilt: receivers for the moved projector (NearLight first: it decides this frame's tilt)
    if (TiltMode() && player && light && light == NearLight(world) && g_t.active) {
        ShadowBox box(light);
        __imp__sub_001BE9F0(ctx, base);
        return;
    }
    // LOCAL (ETM) near mode: a small widening, only for the chosen non-grazing light, only when the player is outside it
    float margin = 400.0f;
    if (!Off() && NearMode() >= 1 && PlayerMode() >= 2 && player && light && light == NearLight(world)) {
        const X86Context saved = ctx;
        widen = !(kernel::CallGuest(ctx, 0x179160, {light + 0x100, player + 0x144, 6u, 0u}) & 0xFF);
        ctx = saved;
        margin = NearMargin();
        if (widen) { g_near_helped |= kernel::R32(ctx.esp + 16); g_n.widened++; }
    }
    if (widen) {
        WidenVolume w;
        w.Widen(light, F(player + 0x144), F(player + 0x148), F(player + 0x14C), margin + F(player + 0x150));
        static bool first = true;
        if (first) { first = false; LOGI("etm: FIX FIRED shadows-widen, light volume widened for the player's receivers"); }
        float push = 0;
        for (int i = 0; i < 6; i++) push = std::max(push, F(w.planes + i * 16 + 12) - w.saved[i]);
        __imp__sub_001BE9F0(ctx, base);
        g_s.widened++;
        g_s.widen_ret += ctx.eax;
        g_s.widen_push = std::max(g_s.widen_push, push);
        return;
    }
    __imp__sub_001BE9F0(ctx, base);
}

namespace {

}  // namespace

X86_FUNC(sub_001BEA60) {
    const uint32_t esp = ctx.esp;
    const uint32_t world = kernel::R32(esp + 4), zone = kernel::R32(esp + 8), light = kernel::R32(esp + 12);
    const uint32_t bit = kernel::R32(esp + 16), out = kernel::R32(esp + 20);
    if (const int slot = FixedSlot(light); slot >= 0) {  // LOCAL (ETM) fixed shadow: exactly our group casts
        const Group& g = g_f.g[slot];
        for (uint32_t a = kernel::R32(world + 0x50), i = 0; a && i < 4096; a = kernel::R32(a + 0xD0), i++)
            if (kernel::R16(a + 0x350) & uint16_t(bit)) kernel::W16(a + 0x350, uint16_t(kernel::R16(a + 0x350) & ~uint16_t(bit)));
        for (uint32_t i = 0; i < g.n; i++) MarkCaster(g.actor[i], bit, out, i == 0);
        for (uint32_t k = 0; k < 3; k++) SetF(out + k * 4, g.c[k]);
        SetF(out + 12, g.r);
        ctx.eax = g.n;
        ctx.esp += 4;
        return;
    }
    uint32_t original;
    __imp__sub_001BEA60(ctx, base);
    original = ctx.eax;
    // (B) A/B switch for the black floor strips: ETM_SHADOWS_NOAI=1 removes every caster except the player, and
    // ETM_SHADOWS_LOG=1 lists the game's own casters (type id, sphere) once a second
    if (!Off() && world && (EnvSet("ETM_SHADOWS_NOAI") || LogOn())) {
        static double lastList = 0;
        const bool list = LogOn() && Now() - lastList > 1.0;
        if (list) lastList = Now();
        const uint32_t pl = kernel::R32(world + 0x3C);
        for (uint32_t a = kernel::R32(world + 0x50), g = 0; a && g < 4096; a = kernel::R32(a + 0xD0), g++) {
            if (!(kernel::R16(a + 0x350) & uint16_t(bit))) continue;
            if (list)
                LOGI("etm: shadow caster %08X%s type %u zone %08X sphere %.0f,%.0f,%.0f r %.0f +D8 %08X light %08X", a,
                     a == pl ? " (player)" : "", kernel::R32(a + 0x154) ? kernel::R32(kernel::R32(a + 0x154) + 0x20) : 0,
                     kernel::R32(a + 0x1B4), F(a + 0x144), F(a + 0x148), F(a + 0x14C), F(a + 0x150), kernel::R32(a + 0xD8), light);
            if (a != pl && EnvSet("ETM_SHADOWS_NOAI") && kernel::R32(a + 0x1B4) == zone) {
                kernel::W16(a + 0x350, uint16_t(kernel::R16(a + 0x350) & ~uint16_t(bit)));
                if (original) original--;
            }
        }
    }
    const uint32_t maxExtra = std::min<uint32_t>(std::min(etm_shadow_casters, 8u), EnvMax());
    g_s.calls++;
    g_s.orig += original;
    if (Off() || !world || !zone || !out) {
        ctx.eax = original;
        Flush();
        return;
    }

    const X86Context saved = ctx;  // CallGuest below runs guest code
    const uint32_t player = kernel::R32(world + 0x3C);
    float px = 0, py = 0, pz = 0;
    uint32_t added = 0;
    if (player) {
        px = F(player + 0xFC);
        py = F(player + 0x100);
        pz = F(player + 0x104);
        // the player must always cast his shadow: run the game's four tests on him, count the first that fails, and
        // mark him anyway when only the model flag (or, with ETM_SHADOWS_PLAYER=2, the light volume) fails
        const uint32_t model = kernel::R32(player + 0x154);
        const bool inZone = kernel::R32(player + 0x1B4) == zone;
        const bool drawn = (kernel::R32(player + 0xD8) & 0x40000) != 0;
        const bool flag2 = model && (kernel::R32(model) & 2);
        bool lit = kernel::CallGuest(ctx, 0x179160, {light + 0x100, player + 0x144, 6u, 0u}) & 0xFF;
        ctx = saved;
        if (inZone && drawn) g_player_forced = true;  // he is a caster now or forced below: keep his shadow visible
        if (inZone && drawn && lit) g_player_lit_bits |= bit;  // LOCAL (ETM) strip fix: only these slots may be raised
        if (inZone && drawn && flag2 && lit) {
            g_s.p_ok++;
        } else {
            const char* why = !inZone ? "zone" : !drawn ? "not drawn" : !flag2 ? "flag154&2" : "outside light";
            (!inZone ? g_s.p_zone : !drawn ? g_s.p_drawn : !flag2 ? g_s.p_flag : g_s.p_light)++;
            static const char* last = nullptr;
            static double lastLog = 0;
            if (LogOn() && (why != last || Now() - lastLog > 5.0)) {  // on a change, and at most every 5 s
                last = why;
                lastLog = Now();
                LOGI("etm: shadow player NOT a caster: %s (zone %08X vs %08X, +D8 %08X, +DC %08X, +350 %04X, model %08X "
                     "flags %08X type %u, char %08X)",
                     why, kernel::R32(player + 0x1B4), zone, kernel::R32(player + 0xD8), kernel::R32(player + 0xDC),
                     kernel::R16(player + 0x350), model, model ? kernel::R32(model) : 0, model ? kernel::R32(model + 0x20) : 0,
                     kernel::R32(player + 0x188));
            }
            // LOCAL (ETM) strip fix: never force him into a light whose volume he is outside (that gave the 2nd long shadow)
            // LOCAL (ETM) near mode: also into the chosen near, non-grazing light (its receivers were widened a little)
            const bool nearForce = NearMode() >= 1 && PlayerMode() >= 2 && light == NearLight(world);
            const bool force = PlayerMode() >= 1 && inZone && drawn && (lit || (PlayerMode() >= 2 && !StripFix()) || nearForce);
            if (force) {
                MarkCaster(player, bit, out, original + added == 0);
                added++;
                g_s.p_forced++;
                g_player_forced = true;
                static bool first = true;
                if (first) {
                    first = false;
                    LOGI("etm: FIX FIRED shadows-player, player forced as shadow caster (%s)", why);
                }
            }
        }
    }
    const uint32_t playerAdded = added;
    if (maxExtra == 0) {
        g_s.extra += added;
        ctx.eax = NearFinish(world, light, bit, out, original + added);  // LOCAL (ETM) near mode
        Flush();
        return;
    }

    std::vector<Cand> cands;
    for (uint32_t a = kernel::R32(world + 0x50), guard = 0; a && guard < 4096; a = kernel::R32(a + 0xD0), guard++) {
        g_s.seen++;
        if (a == player) continue;  // handled above
        const bool inZone = kernel::R32(a + 0x1B4) == zone;
        if (!inZone && !ZoneAny()) { g_s.not_zone++; continue; }
        if (!(kernel::R32(a + 0xD8) & 0x40000)) { g_s.not_drawn++; continue; }
        const uint32_t model = kernel::R32(a + 0x154);
        const bool flag2 = model && (kernel::R32(model) & 2);
        const bool character = kernel::R32(a + 0x188) != 0;
        if (flag2 && inZone) continue;  // the game already took it (counted in `original`)
        if (!flag2) {
            g_s.no_flag2++;
            if (!character) { g_s.no_char++; continue; }
        }
        // sphere vs the light volume, as the game does: sub_00179160(light + 0x100, actor + 0x144, 6, 0)
        const uint32_t r = kernel::CallGuest(ctx, 0x179160, {light + 0x100, a + 0x144, 6u, 0u});
        if (!(r & 0xFF)) { g_s.not_in_light++; continue; }
        const float dx = F(a + 0x144) - px, dy = F(a + 0x148) - py, dz = F(a + 0x14C) - pz;
        cands.push_back({a, dx * dx + dy * dy + dz * dz});
    }
    ctx = saved;

    std::sort(cands.begin(), cands.end(), [](const Cand& l, const Cand& r) { return l.dist < r.dist; });
    if (cands.size() > maxExtra) cands.resize(maxExtra);

    for (const Cand& c : cands) {
        MarkCaster(c.actor, bit, out, original + added == 0);
        added++;
    }
    if (added > playerAdded) g_player_forced = true;  // keep the slot visible for the AI casters too
    if (added > playerAdded) {
        static bool first = true;
        if (first) {
            first = false;
            LOGI("etm: FIX FIRED shadows-all, %u extra caster(s) marked (first call; zone %08X bit %X, original %u)", added - playerAdded,
                 zone, bit, original);
        }
    }
    g_s.extra += added;
    g_s.max_extra = std::max(g_s.max_extra, added);
    ctx.eax = NearFinish(world, light, bit, out, original + added);  // LOCAL (ETM) near mode
    Flush();
}

namespace {
using namespace app::launcher;
RegisterRow r_shadows("Graphics", Steps("Shadow casters (characters)", &etm_shadow_casters, Range(0, 8, 1),
                                        [](uint32_t v) { return v ? std::to_string(v) : std::string("Original"); },
                                        "How many more characters than the game's own can cast a shadow near a light. "
                                        "0 = the original."));
struct Defaults {
    Defaults() { AddResetter([] { etm_shadow_casters = 8; }); }
} g_defaults;
}  // namespace

// sub_001BEF10(world), cdecl. It sets each light slot's intensity (S+0x1C4 + 0x1E8*slot, S = [world+0x1C8]) to a distance fade of
// the player to the light times 200 (smoothed 0.8 toward the target); sub_00201B90 turns it into alpha (v/255 - 0.1) * 1.11.
// Measured: it drops to 0 when the player walks away from the light and the shadow vanishes. When the player was forced as
// a caster this call, raise the slot's intensity to 200 (the game's own maximum). ETM_SHADOWS_PLAYER=2 (default) only.
X86_FUNC(sub_001BEF10) {
    const uint32_t world = kernel::R32(ctx.esp + 4);
    if (FixedBegin(world)) {  // LOCAL (ETM) fixed shadow
        const uint32_t S = kernel::R32(world + 0x1C8), count = kernel::R32(S + 8);
        kernel::W32(S + 8, 1);  // with no lamp near the camera and 0 here the game would stop before the slots
        __imp__sub_001BEF10(ctx, base);
        if (!g_f.slots_set) kernel::W32(S + 8, count);
        FixedEnd(S);
        return;
    }
    g_player_forced = false;
    g_player_lit_bits = 0;
    g_near_valid = false;  // LOCAL (ETM) near mode: re-picked at this frame's first walk
    g_near_light = 0;
    g_near_helped = g_near_cast_bits = 0;
    if (TiltMode()) TiltBegin(world);  // LOCAL (ETM) tilt
    __imp__sub_001BEF10(ctx, base);
    if (TiltMode()) TiltEnd(world);
    if (Off() || PlayerMode() < 2 || !world || !g_player_forced) return;
    const uint32_t S = kernel::R32(world + 0x1C8);
    if (!S) return;
    const uint32_t n = std::min<uint32_t>(kernel::R32(S + 8), 2);
    if (NearMode() >= 1) {
        // LOCAL (ETM) near mode: raise only the near light's slot, and only if the player casts in it
        static double lastLog = 0;
        if (LogOn() && Now() - lastLog > 1.0) {
            lastLog = Now();
            LOGI("etm: shadow near: picked %u none %u | reject graze %u below %u far %u | widened %u solo %u (removed %u) raised %u | "
                 "last slot %d dist %.0f height %.0f horiz %.0f (ratio %.2f, max %.2f) | intensity %.0f / %.0f",
                 g_n.picked, g_n.none, g_n.rej_graze, g_n.rej_below, g_n.rej_far, g_n.widened, g_n.solo, g_n.removed, g_n.raised,
                 g_n.last_slot, g_n.last_dist, g_n.last_h, g_n.last_horiz, g_n.last_h > 0 ? g_n.last_horiz / g_n.last_h : 0.0f, Graze(),
                 F(S + 0x1C4), F(S + 0x3AC));
            g_n = NearStats{};
        }
        for (uint32_t i = 0; i < 2 && !TiltMode(); i++) {  // LOCAL (ETM) tilt: TiltEnd has done it, eased
            if (!(g_near_cast_bits & (1u << i))) continue;
            const uint32_t at = S + 0x1C4 + 0x1E8 * i;
            if (F(at) < MinIntensity()) {
                SetF(at, MinIntensity());
                g_s.intensity_forced++;
                g_n.raised++;
                static bool first = true;
                if (first) { first = false; LOGI("etm: FIX FIRED shadows-intensity (near mode: slot %u)", i); }
            }
        }
        return;
    }
    if (StripFix()) {
        // LOCAL (ETM): one slot only, the player's lit slot the game itself rates brightest; the other keeps the game's fade
        int best = -1;
        for (uint32_t i = 0; i < n; i++)
            if ((g_player_lit_bits & (1u << i)) && (best < 0 || F(S + 0x1C4 + 0x1E8 * i) > F(S + 0x1C4 + 0x1E8 * best))) best = int(i);
        if (best < 0) return;
        const uint32_t at = S + 0x1C4 + 0x1E8 * uint32_t(best);
        if (F(at) < MinIntensity()) {
            SetF(at, MinIntensity());
            g_s.intensity_forced++;
            static bool first = true;
            if (first) { first = false; LOGI("etm: FIX FIRED shadows-intensity (strip fix: slot %d only, lit bits %X)", best, g_player_lit_bits); }
        }
        return;
    }
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t at = S + 0x1C4 + 0x1E8 * i;
        if (F(at) < MinIntensity()) {
            SetF(at, MinIntensity());
            g_s.intensity_forced++;
        }
    }
    static bool first = true;
    if (first && g_s.intensity_forced) {
        first = false;
        LOGI("etm: FIX FIRED shadows-intensity, slot intensity raised to 200 for the forced player");
    }
}
