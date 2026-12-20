// LOCAL (ETM) quick save / quick load on the game's own checkpoint system (research\quicksave.md). Not built, not run.
//
// Enter the Matrix has no mid-level save: progress is kept per "load point" (checkpoint). On entering a load point the
// game copies a small record (health, weapons, script variables) into a static load-request block (0x3781F0, written by
// 0x142980) and keeps a pointer to it in [game+0x2C]. When you die and pick retry, the HUD code at 0x12962F asks for the
// same load point again with that record. We do exactly the same:
//   F9 / Back+R3  quick load: restart at the kept checkpoint (the one F5 kept, else the current one), with the state the
//                 game recorded when you entered it. Same writes as the game's retry (0x12962F..0x129688).
//   F5 / Back+L3  quick save: keep the current checkpoint (level, load point, its entry record and the 0x200 byte global
//                 save block [game+0x1EC]). Reads only; nothing in the game changes.
// So a quick load puts you at the start of a checkpoint section, not at the exact spot where you pressed F5.
// Requests come from the window thread (F5/F9) or the pad hook; they run on the game thread in the hook of 0xE9D70, the
// game's own "pending load point change" check, which the player's script calls once a frame (0xAC479).
// Off: settings.toml quick_save = false, or ETM_QUICKSAVE=0. Pad shortcut off: quick_save_pad = false.
#include <atomic>
#include <cstdarg>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "app/launcher_api.h"
#include "core/input.h"
#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"

bool etm_quick_save = true;      // settings.toml quick_save (game_info.cpp option table)
bool etm_quick_save_pad = true;  // settings.toml quick_save_pad: Back+L3 save, Back+R3 load

X86_EXTERN_FUNC(__imp__sub_000E9D70);

namespace {
// globals, Xbox addresses (PS2 names from research\loading_triggers_sound.md in brackets)
constexpr uint32_t kGame = 0x376EF0;        // game / level state: +4 frames in load point, +0x20 level, +0x24 load point
constexpr uint32_t kWorld = 0x376A00;       // [kWorld]+0x4EC = level state (the retry code reads +0x20/+0x24 there)
constexpr uint32_t kLevelType = 0x376FD0;   // +0xF8 level type (7 = two pads: the retry code refuses it, 0x1296A0)
constexpr uint32_t kHud = 0x3746E0;         // +0x64 fade alpha, +0x68 fade speed (float), +0x6C HUD state, +0xAAC
constexpr uint32_t kFlags = 0x37649C;       // [DAT_00495554] bit 1 change requested, bit 2 back to front end
constexpr uint32_t kSaveFlag = 0x3764AC;    // [DAT_00495564] 1 = offer the save prompt on the change
constexpr uint32_t kLoadMode = 0x3764B0;    // [DAT_00495568] 0 = normal load point change (what retry uses)
constexpr uint32_t kNextLevel = 0x3764B4;   // [DAT_0049556C] -1 = no change pending
constexpr uint32_t kNextPoint = 0x3764B8;   // [DAT_00495570]
constexpr uint32_t kLoadRequest = 0x3764C4; // [DAT_0049557C] record restored on the next load point's first frame
constexpr uint32_t kProfile = 0x3764C8;     // [DAT_00495580] save-game profile in memory (+5 slot)
constexpr uint32_t kRequestBlock = 0x3781F0;  // static load-request block: 7 dwords, then variables from 0x37820C
constexpr uint32_t kFade = 0x118170;        // fade(in, speed, a, b), cdecl [FUN_00199e78]

using Clock = std::chrono::steady_clock;

struct Kept {
    bool valid = false;
    uint32_t level = 0, point = 0, mode = 0;  // +0x20, +0x24, +0x28
    uint32_t profile = 0;
    uint8_t slot = 0;
    bool has_record = false;
    uint32_t record[7] = {};
    std::vector<uint32_t> vars1, vars2;  // record +0x11 count / +0x18 ptr, +0x12 count / +0x14 ptr
    uint8_t globals[0x200] = {};         // [game+0x1EC]
};

std::mutex g_mu;  // guards g_kept and the toast
Kept g_kept;
std::atomic<int> g_request{0};  // 1 save, 2 load
std::atomic<int64_t> g_request_at{0};
std::string g_toast;
Clock::time_point g_toast_at;

bool Enabled() {
    static const bool env_on = [] {
        const char* v = std::getenv("ETM_QUICKSAVE");
        return !v || std::strcmp(v, "0") != 0;
    }();
    return env_on && etm_quick_save;
}

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}

void Toast(const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    LOGR("quicksave: %s", buf);
    std::lock_guard lock(g_mu);
    g_toast = buf;
    g_toast_at = Clock::now();
}

uint8_t R8(uint32_t va) { return *static_cast<const uint8_t*>(kernel::HostPtr(va)); }
float RF(uint32_t va) {
    uint32_t v = kernel::R32(va);
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}

// HUD+0x6C states seen in the HUD code: 0 play, 2/3/4 other HUD modes, 5 pause menu (0x126B52: the previous state goes
// to +0x74 and flag 1 is set), 6 death screen (0x129292). Flag 1 also marks a checkpoint change under way (0xE9DD7).
// LOCAL (ETM) QA 2026-12-17: the in-level pause menu shows HUD state 0 with [0x37649C] bit 0 set and no level change
// pending (build59 log: "hud state 0 flags 00000001 next level -1"); it was taken for a checkpoint change, so a load from
// the pause menu was refused. Count that as paused too.
bool PauseFlag(uint32_t hud) {
    return hud && kernel::R32(hud + 0x6C) == 0 && (kernel::R32(kFlags) & 1) && int32_t(kernel::R32(kNextLevel)) < 0;
}
bool Paused(uint32_t hud) { return hud && (kernel::R32(hud + 0x6C) == 5 || PauseFlag(hud)); }

// why a quick save/load cannot run on this frame, or null when it can. While paused a save runs (it only reads); a load
// waits for the pause menu to close (the pad hook presses Start for it), reason "pause".
const char* NotNow(uint32_t game, uint32_t hud, uint32_t state, int what) {
    if (!game || !hud || !state) return "not in a level";
    const uint32_t lt = kernel::R32(kLevelType);
    if (lt && kernel::R32(lt + 0xF8) == 7) return "not in this mode";
    if (int32_t(kernel::R32(kNextLevel)) >= 0) return "a checkpoint change is already under way";
    const uint32_t flags = kernel::R32(kFlags), hs = kernel::R32(hud + 0x6C);
    if (flags & 2) return "the level is ending";
    if (hs == 5 || PauseFlag(hud)) {  // LOCAL (ETM) QA 2026-12-17: PauseFlag, see Paused()
        if (what != 1) return "pause";
    } else {
        if (flags & 1) return "a checkpoint change is already under way";
        if (hs == 6) return "the death screen is open (use its retry)";
        if (hs != 0) return "a HUD menu is open";
    }
    if (RF(hud + 0x68) != 0.0f || kernel::R32(hud + 0xAAC) != 0) return "the screen is fading";  // 0x118C60
    if (kernel::R32(game + 0x170) != 0) return "a cutscene is playing";
    if (int32_t(kernel::R32(game + 4)) < 60) return "the checkpoint has only just started";
    return nullptr;
}

void DoSave(uint32_t game, uint32_t state) {
    Kept k;
    k.valid = true;
    k.level = kernel::R32(state + 0x20);
    k.point = kernel::R32(state + 0x24);
    k.mode = kernel::R32(game + 0x28);
    k.profile = kernel::R32(kProfile);
    k.slot = k.profile ? R8(k.profile + 5) : 0;
    std::memcpy(k.globals, kernel::HostPtr(game + 0x1EC), sizeof k.globals);
    const uint32_t rec = kernel::R32(game + 0x2C);
    if (rec) {
        const uint32_t id = kernel::R32(rec + 8);  // the load point this record is for, as 0x145420 checks it
        if ((id >> 10 & 0x3F) == k.level && (id >> 4 & 0x3F) == k.point) {
            k.has_record = true;
            for (int i = 0; i < 7; i++) k.record[i] = kernel::R32(rec + 4 * uint32_t(i));
            const uint32_t n1 = R8(rec + 0x11), n2 = R8(rec + 0x12);
            const uint32_t p1 = kernel::R32(rec + 0x18), p2 = kernel::R32(rec + 0x14);
            for (uint32_t i = 0; i < n1 && p1; i++) k.vars1.push_back(kernel::R32(p1 + 4 * i));
            for (uint32_t i = 0; i < n2 && p2; i++) k.vars2.push_back(kernel::R32(p2 + 4 * i));
        }
    }
    const uint32_t level = k.level, point = k.point, mode = k.mode;
    const bool has_record = k.has_record;
    const size_t n1 = k.vars1.size(), n2 = k.vars2.size();
    {
        std::lock_guard lock(g_mu);
        g_kept = std::move(k);
    }
    LOGR("quicksave: kept level %u point %u mode %u record %08X (%s) vars %zu/%zu", level, point, mode, rec,
         has_record ? "used" : "none", n1, n2);
    Toast("Quick save: checkpoint %u-%u kept", level, point);
}

// test_level >= 0: ETM_QS_TEST_LOADPOINT jump, a fresh entry into that load point (no record), nothing restored
void DoLoad(X86Context& ctx, uint32_t game, uint32_t hud, uint32_t state, int test_level = -1, int test_point = -1) {
    const uint32_t cur_level = kernel::R32(state + 0x20), cur_point = kernel::R32(state + 0x24);
    uint32_t level = cur_level, point = cur_point, request = kernel::R32(game + 0x2C);
    bool other = false;
    if (test_level >= 0) {
        level = uint32_t(test_level);
        point = uint32_t(test_point);
        request = 0;
        other = true;
    } else {
        std::lock_guard lock(g_mu);
        const Kept& k = g_kept;
        if (k.valid && (k.level != cur_level || k.point != cur_point)) {
            if (k.mode != kernel::R32(game + 0x28) || k.profile != kernel::R32(kProfile) ||
                (k.profile && k.slot != R8(k.profile + 5))) {
                LOGR("quicksave: kept checkpoint %u-%u is from another game; restarting the current one", k.level, k.point);
            } else {
                other = true;
                level = k.level;
                point = k.point;
                request = 0;
                if (k.has_record) {
                    // what 0x142980 writes, from our copy
                    for (int i = 0; i < 7; i++) kernel::W32(kRequestBlock + 4 * uint32_t(i), k.record[i]);
                    uint32_t p = kRequestBlock + 0x1C;
                    if (!k.vars1.empty()) {
                        kernel::W32(kRequestBlock + 0x18, p);
                        for (uint32_t v : k.vars1) kernel::W32(p, v), p += 4;
                    }
                    if (!k.vars2.empty()) {
                        kernel::W32(kRequestBlock + 0x14, p);
                        for (uint32_t v : k.vars2) kernel::W32(p, v), p += 4;
                    }
                    request = kRequestBlock;
                }
                std::memcpy(kernel::HostPtr(game + 0x1EC), k.globals, sizeof k.globals);
            }
        }
    }
    // the game's retry (0x12962F): ask for the load point again, no save prompt, normal change, restore the record
    kernel::W32(kNextPoint, point);
    kernel::W32(kSaveFlag, 0);
    kernel::W32(kLoadMode, 0);
    kernel::W32(kLoadRequest, request);
    kernel::CallGuest(ctx, kFade, {0u, 0x10u, 0u, 1u});
    kernel::W32(hud + 0x64, 0xFF);
    kernel::W32(hud + 0x68, 0);
    kernel::W32(kNextLevel, level);  // last: 0xE9D70 starts the change once this is not -1
    LOGR("quicksave: load level %u point %u (from %u-%u) request %08X%s", level, point, cur_level, cur_point, request,
         other ? " (kept checkpoint)" : " (current checkpoint)");
    if (test_level >= 0) Toast("TEST: jump to checkpoint %u-%u", level, point);
    else if (other) Toast("Quick load: back to checkpoint %u-%u", level, point);
    else Toast("Quick load: restarting checkpoint %u-%u", level, point);
}

void Request(int what) {
    if (!Enabled()) {
        LOGR("quicksave: off (settings quick_save / ETM_QUICKSAVE)");
        return;
    }
    const int old = g_request.exchange(what);
    if (old) LOGR("quicksave: earlier request %d replaced", old);
    g_request_at = NowMs();
    LOGR("quicksave: %s requested", what == 1 ? "save" : what == 2 ? "load" : "TEST jump");
}

// ETM_QS_TEST_LOADPOINT (builder only): "next" = current load point + 1, "L-P" = that level and load point
// (research\loading_work\levels.txt lists them; Ghost level 1 = 1-9..1-17, Airport Ghost 4-7..4-13). Back+Y asks for it.
bool TestTarget(uint32_t state, int& level, int& point) {
    static const char* v = std::getenv("ETM_QS_TEST_LOADPOINT");
    if (!v || !*v) return false;
    if (!std::strcmp(v, "next")) {
        level = int(kernel::R32(state + 0x20));
        point = int(kernel::R32(state + 0x24)) + 1;
        return true;
    }
    // LOCAL (ETM) QA: a list "4-7,6-9,7-0" takes the next entry on each Back+Y (texture capture / shadow passes)
    static int index = 0;
    const char* at = v;
    for (int i = 0; i < index && at; i++) {
        at = std::strchr(at, ',');
        if (at) at++;
    }
    if (!at || !*at) return false;
    index++;
    return std::sscanf(at, "%d-%d", &level, &point) == 2 && level >= 0 && level < 64 && point >= 0 && point < 64;
}

void QuickSave() { Request(1); }
void QuickLoad() { Request(2); }

struct Reg {
    Reg() {
        input::g_quick_save = QuickSave;
        input::g_quick_load = QuickLoad;
    }
} g_reg;

using namespace app::launcher;
RegisterRow r_qs("Game", Toggle("Quick save / load", &etm_quick_save,
                                "F5 keeps the checkpoint you are in, F9 goes back to it (or restarts the current one). "
                                "It uses the game's own checkpoints: you start at the beginning of that section."));
RegisterRow r_qs_pad("Game", Toggle("Quick save pad shortcut", &etm_quick_save_pad,
                                    "Hold Back (Share/View) and click the left stick to quick save, the right stick to "
                                    "quick load. A Back tap on its own still reaches the game, on release."));
}  // namespace

// 0xE9D70 (ret 4; [esp+4] = game, ecx = the player's actor): the game's per-frame check for a pending load point
// change [FUN_0029d430]. Our request runs first, so the original starts the change on this same frame.
void EtmCheatsTick();  // cheats.cpp
X86_FUNC(sub_000E9D70) {
    EtmCheatsTick();  // LOCAL (ETM) cheats
    // LOCAL (ETM) QA 2026-12-17: ETM_QS_START_LOADPOINT=L-P jumps there once, on the first frame of the first level the
    // game starts (the New Game intro), with no pad chord: tests reach a load point without Back+Y timing.
    static int start_level = -2, start_point = -1;
    if (start_level == -2) {
        start_level = -1;
        if (const char* v = std::getenv("ETM_QS_START_LOADPOINT"))
            if (std::sscanf(v, "%d-%d", &start_level, &start_point) != 2 || start_level < 0 || start_level >= 64 ||
                start_point < 0 || start_point >= 64)
                start_level = -1;
    }
    if (start_level >= 0 && !g_request.load()) {
        const uint32_t game = kernel::R32(ctx.esp + 4), hud = kernel::R32(kHud);
        const uint32_t world = kernel::R32(kWorld), state = world ? kernel::R32(world + 0x4EC) : 0;
        const char* why = NotNow(game, hud, state, 3);
        if (why) LOG_FIRST(1, "quicksave: ETM_QS_START_LOADPOINT waiting (%s)", why);
        if (state && !why) {
            const int l = start_level, p = start_point;
            start_level = -1;
            LOGR("quicksave: ETM_QS_START_LOADPOINT jump to %d-%d", l, p);
            if (const char* who = std::getenv("ETM_QA_CHAR")) kernel::W32(0x3775A4, uint32_t(std::atoi(who)));  // 0 Niobe, 1 Ghost
            DoLoad(ctx, game, hud, state, l, p);
        }
    }
    if (const int what = g_request.load(std::memory_order_acquire)) {
        const int64_t age = NowMs() - g_request_at.load();
        const uint32_t game = kernel::R32(ctx.esp + 4), hud = kernel::R32(kHud);
        const uint32_t world = kernel::R32(kWorld), state = world ? kernel::R32(world + 0x4EC) : 0;
        if (game != kernel::R32(kGame)) LOG_FIRST(1, "quicksave: 0xE9D70 game %08X, [0x376EF0] %08X", game, kernel::R32(kGame));
        const char* why = NotNow(game, hud, state, what);
        const char* name = what == 1 ? "Quick save" : what == 2 ? "Quick load" : "TEST jump";
        // a load from the pause menu gets longer: the menu has to close first
        if (age > (what != 1 && why && !std::strcmp(why, "pause") ? 3000 : 2000)) {
            // pressed in a menu or long ago: never acted on later
            g_request = 0;
            if (why && !std::strcmp(why, "pause")) why = "the pause menu did not close";
            // LOCAL (ETM) QA 2026-12-17: values behind a refusal (pause-menu load was refused as "checkpoint change")
            LOGR("quicksave: refused: hud state %u flags %08X next level %d fade %.2f/%u",
                 hud ? kernel::R32(hud + 0x6C) : 0u, kernel::R32(kFlags), int32_t(kernel::R32(kNextLevel)),
                 hud ? RF(hud + 0x68) : 0.0f, hud ? kernel::R32(hud + 0xAAC) : 0u);
            if (age < 10000) Toast("%s: not now (%s)", name, why ? why : "too late");
            else LOGR("quicksave: request dropped, %lld ms old", static_cast<long long>(age));
        } else if (!why) {
            g_request = 0;
            int tl = -1, tp = -1;
            if (what == 1) DoSave(game, state);
            else if (what == 2) DoLoad(ctx, game, hud, state);
            else if (TestTarget(state, tl, tp)) DoLoad(ctx, game, hud, state, tl, tp);
            else Toast("TEST jump: ETM_QS_TEST_LOADPOINT is not next or L-P");
        }
    }
    __imp__sub_000E9D70(ctx, base);
}

// Pad hook (GameInfo::pad, game_info.cpp).
// 1. A load asked for in the pause menu: press Start (0.15 s, again every 0.7 s) so the game closes the menu through its
//    own code (0x12A4DD: state 5 + the pause press -> resume), then the load runs on the next safe frame.
// 2. Shortcut: Back+L3 save, Back+R3 load, Back+Y TEST jump (only with ETM_QS_TEST_LOADPOINT). While Back is held it is
//    kept from the game; a Back press with no chord is handed over on release for 0.15 s.
void EtmPs2Pad(int port, input::Pad& p);  // LOCAL (ETM) ps2_controls.cpp
void EtmKeyboardMerge(int port, input::Pad& p);  // keyboard.cpp
static void QuickSavePad(int port, input::Pad& p);
bool EtmPaused() { return Paused(kernel::R32(kHud)); }
void EtmQuickSavePad(int port, input::Pad& p) {
    QuickSavePad(port, p);
    EtmPs2Pad(port, p);  // after the Back + L3 shortcut, which reads the real stick click
    EtmKeyboardMerge(port, p);
}
static void QuickSavePad(int port, input::Pad& p) {
    if (port < 0 || port > 3 || !Enabled()) return;
    constexpr uint16_t kStart = 1 << 4, kBack = 1 << 5, kL3 = 1 << 6, kR3 = 1 << 7;
    struct State {
        bool back = false, chord = false, l3 = false, r3 = false, y = false;
        int64_t release_until = 0;
    };
    static State s[4];
    static int64_t start_until = 0, next_start = 0;
    static std::mutex mu;
    std::lock_guard lock(mu);
    const int64_t now = NowMs();
    const int req = g_request.load();
    if ((req == 2 || req == 3) && Paused(kernel::R32(kHud)) && now >= next_start) {
        start_until = now + 150;
        next_start = now + 700;
        LOGR("quicksave: pressing Start to close the pause menu for the load");
    }
    if (now < start_until) p.buttons |= kStart;
    if (!etm_quick_save_pad) return;
    State& st = s[port];
    const bool back = p.buttons & kBack, l3 = p.buttons & kL3, r3 = p.buttons & kR3, y = p.analog[3] > 0x80;
    static const bool test = [] {
        const char* v = std::getenv("ETM_QS_TEST_LOADPOINT");
        return v && *v;
    }();
    if (back) {
        if (!st.back) st.chord = false;
        if (l3 && !st.l3) { st.chord = true; QuickSave(); }
        if (r3 && !st.r3) { st.chord = true; QuickLoad(); }
        if (test && y && !st.y) { st.chord = true; Request(3); }
        p.buttons &= uint16_t(~(kBack | kL3 | kR3));
        if (test) p.analog[3] = 0;
    } else {
        if (st.back && !st.chord) st.release_until = now + 150;
        if (now < st.release_until) p.buttons |= kBack;
        if (st.chord) {  // keep the stick click / Y from the game until it is let go
            if (l3 || r3 || (test && y)) {
                p.buttons &= uint16_t(~(kL3 | kR3));
                if (test) p.analog[3] = 0;
            } else {
                st.chord = false;
            }
        }
    }
    st.back = back;
    st.l3 = l3;
    st.r3 = r3;
    st.y = y;
}

// Host side (game_info.cpp .ui): the line to show now and its age in seconds
bool etm_qs_toast(std::string& text, float& age) {
    std::lock_guard lock(g_mu);
    if (g_toast.empty()) return false;
    age = std::chrono::duration<float>(Clock::now() - g_toast_at).count();
    if (age > 3.0f) {
        g_toast.clear();
        return false;
    }
    text = g_toast;
    return true;
}
