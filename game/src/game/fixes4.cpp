// LOCAL (ETM): fourth batch of fixes for the game's own bugs (default.xbe). Notes: research\bugs_fixes4.md
// Whole functions are wrapped with X86_FUNC (no new [[hook]] entries). Each fix has a switch; proof is the log line
// "etm: FIX FIRED <name>" (fixes_log.h). Nothing here was built or run by the author.
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "fixes_log.h"

X86_EXTERN_FUNC(__imp__sub_00159B50);
X86_EXTERN_FUNC(__imp__sub_001C3AE0);
X86_EXTERN_FUNC(__imp__sub_0020F230);
X86_EXTERN_FUNC(__imp__sub_00210770);
X86_EXTERN_FUNC(__imp__sub_002013D0);  // LOCAL (ETM) 2026-12-16: mesh vertex pack guard

namespace {

// on unless the variable is "0"
bool On(const char* name) {
    const char* v = std::getenv(name);
    return !v || std::strcmp(v, "0") != 0;
}

// off unless the variable is "1"
bool OptIn(const char* name) {
    const char* v = std::getenv(name);
    return v && std::strcmp(v, "1") == 0;
}

uint32_t Deref(uint32_t va) { return va >= 0x10000 ? kernel::R32(va) : 0; }

float ReadFloat(uint32_t va) {
    float f;
    std::memcpy(&f, kernel::HostPtr(va), 4);
    return f;
}

uint8_t ReadByte(uint32_t va) { return *static_cast<const uint8_t*>(kernel::HostPtr(va)); }

std::string GuestString(uint32_t va, size_t limit = 400) {
    if (va < 0x10000) return "(null)";
    std::string s;
    while (s.size() < limit) {
        char c = char(ReadByte(va++));
        if (!c) break;
        s += c;
    }
    return s;
}

using Clock = std::chrono::steady_clock;

// ---- Low Gravity cheat (B10/B12 family) -------------------------------------------------------------------------
// Cheat toggle 0x159B50 (thiscall, cheat id on the stack, ret 4). Case 0x21 (Low Gravity, flag 0x400 at game+0x1E4)
// XORs 0x400 twice, so the flag never changes, then sets the gravity global [0x33BF10] to 0.2 if ANY cheat flag is
// set, else 0.7. Result: the terminal always says "Cheat Disabled" (0x16597B tests 0x400); with no other cheat the
// cheat does nothing; with any other cheat on, low gravity switches on and can never be switched off again.
// Fix: after the original, if case 0x21 ran, really toggle 0x400 and set gravity from it. ETM_FIX_LOWGRAVITY=0
constexpr uint32_t kGravity = 0x33BF10, kGravityNormal = 0x3F333333 /* 0.7 */, kGravityLow = 0x3E4CCCCD /* 0.2 */;
constexpr uint32_t kSentinel = 0xC640E400;  // -12345.0f, never a real gravity

// ---- Trigger crossing after skipped tests (B4) ------------------------------------------------------------------
// Trigger test 0x1C3AE0(actor), one caller 0x1C7126. The caller SKIPS it while the actor's state has flag 0x80010
// in [state+4] or 0x2000 in [state] (state = [actor+0x178]), but still copies the position into the previous
// position actor+0x108 every tick (0x1C71B2). Door/plane triggers (type 4) fire on the CROSSING from +0x108 to
// +0x120, so a door passed during a skipped move is never seen. Fix: for the player, when tests were skipped
// (the previous position moved away from the last tested position), test the crossing from the last tested
// position instead. Only during the call; +0x108 is put back. ETM_FIX_TRIGGERSWEEP=0
struct TriggerMemo {
    uint32_t actor = 0;
    float pos[3] = {};
    Clock::time_point when{};
} g_trig;
constexpr float kSkipGap = 24.0f;     // units the previous position moved without a test (radius is 40)
constexpr float kMaxTravel = 600.0f;  // farther than this = teleport, respawn or new level: leave it alone
constexpr auto kMaxAge = std::chrono::milliseconds(2500);

float Dist(const float* a, const float* b) {
    float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

void ReadVec(uint32_t va, float* out) {
    for (int i = 0; i < 3; i++) out[i] = ReadFloat(va + 4 * i);
}

// ---- Developer error screen as an overlay (ETM_ERROR_OVERLAY=1) -------------------------------------------------
// 0x20F230(text) clears the screen, draws "<text>\n\nPress L1 to try to recover", presents once and loops reading
// the pad until action 0xA, 0xD or 8, then RETURNS: every caller is built to carry on. Callers: 0x1332F0 (error
// printf), 0x133380 (assert) and 0x2259A1 ("Out of GPU memory"). Returning at once = pressing the button at once.
struct ErrorLine {
    std::string text;
    uint32_t caller = 0, count = 0;
    Clock::time_point when{};
};
std::mutex g_err_mu;
ErrorLine g_err[8];
int g_err_n = 0;
constexpr float kErrorShow = 6.0f;

bool OverlayOn() {
    static const bool on = OptIn("ETM_ERROR_OVERLAY");
    return on;
}

void PushError(const std::string& text, uint32_t caller) {
    std::lock_guard<std::mutex> lk(g_err_mu);
    auto now = Clock::now();
    if (g_err_n && g_err[g_err_n - 1].text == text) {  // the same message again (often every frame): one line
        g_err[g_err_n - 1].count++;
        g_err[g_err_n - 1].when = now;
        return;
    }
    if (g_err_n == 8) {
        for (int i = 1; i < 8; i++) g_err[i - 1] = g_err[i];
        g_err_n--;
    }
    g_err[g_err_n++] = {text, caller, 1, now};
}

}  // namespace

X86_FUNC(sub_00159B50) {
    static const bool on = On("ETM_FIX_LOWGRAVITY");
    const uint32_t id = kernel::R32(ctx.esp + 4);
    if (!on || id != 0x21) {
        __imp__sub_00159B50(ctx, base);
        return;
    }
    const uint32_t before = kernel::R32(kGravity);
    kernel::W32(kGravity, kSentinel);  // tells whether the cheat case ran (it is refused while the terminal is busy)
    __imp__sub_00159B50(ctx, base);
    if (kernel::R32(kGravity) == kSentinel) {
        kernel::W32(kGravity, before);
        return;
    }
    const uint32_t game = kernel::R32(0x376EF0);
    if (!game) {
        kernel::W32(kGravity, before);
        return;
    }
    const uint32_t flags = kernel::R32(game + 0x1E4) ^ 0x400;
    kernel::W32(game + 0x1E4, flags);
    kernel::W32(kGravity, (flags & 0x400) ? kGravityLow : kGravityNormal);
    EtmFixHit(kFixLowGravity);
    LOGI("etm: Low Gravity cheat %s (gravity %s)", (flags & 0x400) ? "on" : "off", (flags & 0x400) ? "0.2" : "0.7");
}

X86_FUNC(sub_001C3AE0) {
    static const bool on = On("ETM_FIX_TRIGGERSWEEP");
    const uint32_t actor = kernel::R32(ctx.esp + 4);
    const uint32_t game = kernel::R32(0x376EF0);
    const uint32_t player = game ? Deref(game + 0x3C) : 0;
    if (!on || !actor || actor != player || kernel::R32(actor + 0x1A4)) {
        __imp__sub_001C3AE0(ctx, base);
        return;
    }
    float cur[3], prev[3];
    ReadVec(actor + 0x120, cur);
    ReadVec(actor + 0x108, prev);
    const auto now = Clock::now();
    bool swap = false;
    float gap = 0, travel = 0;
    if (g_trig.actor == actor && now - g_trig.when < kMaxAge) {
        gap = Dist(prev, g_trig.pos);
        travel = Dist(cur, g_trig.pos);
        swap = gap > kSkipGap && travel < kMaxTravel && std::isfinite(gap) && std::isfinite(travel);
    }
    uint32_t saved[3] = {};
    if (swap) {
        for (int i = 0; i < 3; i++) {
            saved[i] = kernel::R32(actor + 0x108 + 4 * i);
            uint32_t v;
            std::memcpy(&v, &g_trig.pos[i], 4);
            kernel::W32(actor + 0x108 + 4 * i, v);
        }
        EtmFixHit(kFixTriggerSweep);
        const uint32_t state = Deref(actor + 0x178);
        LOG_FIRST(16, "etm: trigger test resumed after a skip, crossing checked over %.0f units (state %08X/%08X)",
                  travel, state ? kernel::R32(state) : 0, state ? kernel::R32(state + 4) : 0);
    }
    __imp__sub_001C3AE0(ctx, base);
    if (swap)
        for (int i = 0; i < 3; i++) kernel::W32(actor + 0x108 + 4 * i, saved[i]);
    g_trig.actor = actor;
    ReadVec(actor + 0x120, g_trig.pos);  // after the callbacks, which may move the player
    g_trig.when = now;
}

X86_FUNC(sub_0020F230) {
    if (!OverlayOn()) {
        __imp__sub_0020F230(ctx, base);
        return;
    }
    const uint32_t caller = kernel::R32(ctx.esp);
    std::string text = GuestString(kernel::R32(ctx.esp + 4));
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    LOGE("etm: game error (overlay, not blocking) from %08X: %s", caller, text.c_str());
    EtmFixHit(kFixErrorOverlay);
    PushError(text, caller);
    ctx.esp += 4;  // cdecl ret: the caller pops the argument
}

// [0x377594] = 0x210770, called by 0x1332F0 before the error screen: stops the loading-screen thread so the screen
// can draw. With the overlay nothing is drawn by the game, so the loading screen keeps going. [0x375AC8] = 1 only
// inside 0x1332F0; every other call (loading ends) runs as before.
X86_FUNC(sub_00210770) {
    if (OverlayOn() && ReadByte(0x375AC8)) {
        ctx.esp += 4;
        return;
    }
    __imp__sub_00210770(ctx, base);
}

// Host side (game_info.cpp .ui): copy of the lines to show now, oldest first, with their age in seconds.
int etm_error_overlay(std::string* text, uint32_t* count, float* age, int max) {
    if (!OverlayOn()) return 0;
    std::lock_guard<std::mutex> lk(g_err_mu);
    auto now = Clock::now();
    int keep = 0;
    for (int i = 0; i < g_err_n; i++)
        if (std::chrono::duration<float>(now - g_err[i].when).count() < kErrorShow) g_err[keep++] = g_err[i];
    g_err_n = keep;
    int n = 0;
    for (int i = 0; i < g_err_n && n < max; i++, n++) {
        text[n] = g_err[i].text;
        count[n] = g_err[i].count;
        age[n] = std::chrono::duration<float>(now - g_err[i].when).count();
    }
    return n;
}

// LOCAL (ETM) 2026-12-16: crash of 2026-12-16 20:37 (research\crash_2026-12-16.md). 0x2013D0(mesh) (cdecl, 1 arg) packs a
// mesh's vertex arrays ([+0xE0] positions, [+0xE4] normals, [+0xE8] colours if [+0x12C]&2, [+0xEC] uv if [+0xA4] >= 1,
// each [+0x84] entries) into a GPU buffer, called from the level-load callback 0x204B30 (via 0x2017F0). On a bad mesh
// (array pointer not mapped, e.g. 0x46A5B878 = a float where a pointer belongs) the game read it and the port crashed.
// Guard: when any array is not committed, log it and treat the mesh as empty (count = 0, the game's own "no vertices"
// path) instead of crashing. Good meshes run untouched. ETM_FIX_MESHGUARD=0 turns it off.
namespace {
bool RangeOk(uint32_t va, uint64_t len) {
    if (va < mem::kUserLow || !len) return false;
    uint64_t end = uint64_t(va) + len - 1;
    if (end >= mem::kUserHigh) return false;
    for (uint64_t p = va & ~uint64_t(mem::kPage - 1); p <= end; p += mem::kPage)
        if (!mem::IsCommitted(uint32_t(p))) return false;
    return true;
}
}  // namespace

X86_FUNC(sub_002013D0) {
    static const bool on = On("ETM_FIX_MESHGUARD");
    const uint32_t mesh = kernel::R32(ctx.esp + 4);
    static const bool dbg = [] { const char* v = std::getenv("ETM_CRASH_LOG"); return !v || v[0] != '0';  /* LOCAL (ETM) QA: on by default, =0 off */ }();
    static int dbg_n = 0;
    if (dbg && mesh && RangeOk(mesh, 0x130) && dbg_n++ < 20000) {
        // alloc sizes: where each array lives (AllocationSize = rest of its reservation / pool block)
        LOGR("etm meshpack: mesh %08X (alloc %X) n %u flags %08X uv %u arrays %08X(%X) %08X(%X) %08X(%X) %08X(%X)", mesh,
             mem::AllocationSize(mesh), kernel::R32(mesh + 0x84), kernel::R32(mesh + 0x12C), kernel::R32(mesh + 0xA4),
             kernel::R32(mesh + 0xE0), mem::AllocationSize(kernel::R32(mesh + 0xE0)), kernel::R32(mesh + 0xE4),
             mem::AllocationSize(kernel::R32(mesh + 0xE4)), kernel::R32(mesh + 0xE8), mem::AllocationSize(kernel::R32(mesh + 0xE8)),
             kernel::R32(mesh + 0xEC), mem::AllocationSize(kernel::R32(mesh + 0xEC)));
    }
    if (on && mesh && RangeOk(mesh, 0x130)) {
        const uint32_t n = kernel::R32(mesh + 0x84);
        if (n) {
            const uint32_t flags = kernel::R32(mesh + 0x12C), uvs = kernel::R32(mesh + 0xA4);
            const uint32_t a0 = kernel::R32(mesh + 0xE0), a1 = kernel::R32(mesh + 0xE4), a2 = kernel::R32(mesh + 0xE8),
                           a3 = kernel::R32(mesh + 0xEC);
            const bool ok = n < 0x1000000 && RangeOk(a0, uint64_t(n) * 12) && RangeOk(a1, uint64_t(n) * 12) &&
                            (!(flags & 2) || RangeOk(a2, uint64_t(n) * 4)) &&
                            (int32_t(uvs) < 1 || RangeOk(a3, uint64_t(n) * 8));
            if (!ok) {
                EtmFixHit(kFixLoadStuck);  // closest existing counter; the line below names it
                LOGE("etm: FIX FIRED meshguard: mesh %08X bad vertex data (n %u flags %08X arrays %08X %08X %08X %08X uv %u), "
                     "skipped",
                     mesh, n, flags, a0, a1, a2, a3, uvs);
                kernel::W32(mesh + 0x84, 0);
                ctx.esp += 4;  // cdecl: return to the caller
                return;
            }
        }
    }
    __imp__sub_002013D0(ctx, base);
}
