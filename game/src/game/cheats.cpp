// LOCAL (ETM): built-in cheats (research\cheats.md). Not built, not run.
// Infinite health / focus: the player character's floats are put back to their max each tick (clamp, not a damage block).
//   health [obj+0x354] / max [obj+0x358]   (read: HUD 0x128830, pad_feedback.cpp; "HEALTH n%")
//   focus  [obj+0x364] / max [obj+0x368]   (GUESS from the second HUD bar in 0x128830 / bar code 0x128B65; verified by the log line)
// Infinite ammo: the game's own cheat bit 0 of [[0x376EF0]+0x1E4] (handler 0x1656E0), set/cleared here.
// Called from the HUD update hook (pad_feedback.cpp, EtmCheatsPlayer, before the original so the HUD never shows a dip)
// and from the 0xE9D70 hook (quicksave.cpp, EtmCheatsTick, before the original) with the player cached from the HUD call.
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "app/launcher_api.h"
#include "core/log.h"
#include "kernel/kernel.h"

bool etm_cheat_health = false, etm_cheat_focus = false, etm_cheat_ammo = false;  // settings.toml cheat_* (game_info.cpp)

namespace {
constexpr uint32_t kGame = 0x376EF0, kLevel = 0x376FD0;
bool g_we_set_ammo = false;   // the bit 0 is ours (so an in-game CHEAT command's own bit is never cleared)
uint32_t g_player = 0;        // last player character seen by the HUD hook
uint32_t g_seen_tick = 0, g_tick = 0;
uint32_t g_seen_level = 0, g_seen_frames = 0;  // LOCAL (ETM) QA: level object + [game+4] checkpoint frame count at the HUD call
bool g_env_done = false;
uint32_t g_fix_h = 0, g_fix_f = 0;

bool Ptr(uint32_t p) { return p >= 0x10000 && p < 0x08000000 && !(p & 3); }
float F(uint32_t va) {
    const uint32_t v = kernel::R32(va);
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}
void SetF(uint32_t va, float f) {
    uint32_t v;
    std::memcpy(&v, &f, 4);
    kernel::W32(va, v);
}
bool EnvOn(const char* n, bool& v) {
    const char* e = std::getenv(n);
    if (e && *e && std::strcmp(e, "0")) v = true;
    return v;
}
void ApplyEnvOnce() {
    if (g_env_done) return;
    g_env_done = true;
    EnvOn("ETM_CHEAT_HEALTH", etm_cheat_health);
    EnvOn("ETM_CHEAT_FOCUS", etm_cheat_focus);
    EnvOn("ETM_CHEAT_AMMO", etm_cheat_ammo);
    if (etm_cheat_health || etm_cheat_focus || etm_cheat_ammo)
        LOGR("etm: cheat enabled at start: health %d focus %d ammo %d", etm_cheat_health, etm_cheat_focus, etm_cheat_ammo);
}

void Ammo() {
    const uint32_t game = kernel::R32(kGame);
    if (!Ptr(game)) return;
    uint32_t m = kernel::R32(game + 0x1E4);
    if (etm_cheat_ammo) {
        if (!(m & 1)) {
            kernel::W32(game + 0x1E4, m | 1);
            g_we_set_ammo = true;
            LOGR("etm: cheat ammo on (mask %X)", m | 1);
        }
    } else if (g_we_set_ammo) {
        g_we_set_ammo = false;
        kernel::W32(game + 0x1E4, m & ~1u);
        LOGR("etm: cheat ammo off (mask %X)", m & ~1u);
    }
}

void Player(uint32_t obj) {
    if (!Ptr(obj)) return;
    if (etm_cheat_health) {
        const float hp = F(obj + 0x354), max = F(obj + 0x358);
        if (std::isfinite(max) && max > 0.0f && max < 1.0e6f && (!std::isfinite(hp) || hp < max)) {
            SetF(obj + 0x354, max);
            if (g_fix_h++ < 3 || g_fix_h % 600 == 0) LOGR("etm: cheat health restored %.1f -> %.1f (object %08X, %u times)", double(hp), double(max), obj, g_fix_h);
        }
    }
    if (etm_cheat_focus) {
        const float f = F(obj + 0x364), max = F(obj + 0x368);
        if (std::isfinite(max) && max > 0.0f && max < 1.0e6f && (!std::isfinite(f) || f < max)) {
            SetF(obj + 0x364, max);
            if (g_fix_f++ < 3 || g_fix_f % 600 == 0) LOGR("etm: cheat focus restored %.1f -> %.1f (object %08X, %u times)", double(f), double(max), obj, g_fix_f);
        }
    }
}
}  // namespace

// bits of the cheat mask that came from our toggles: achievements.cpp must not count them as a hacking-system cheat
uint32_t EtmCheatOwnedBits() { return g_we_set_ammo ? 1u : 0u; }

// HUD update 0x12A1F0 (pad_feedback.cpp), before the original; obj = the player character
void EtmCheatsPlayer(uint32_t obj) {
    ApplyEnvOnce();
    const uint32_t level = Ptr(kernel::R32(kLevel)) ? kernel::R32(kLevel) : 0;
    const uint32_t type = level ? kernel::R32(level + 0xF8) : 0;
    if (type == 4 || type == 5) {  // driving / multiplayer: another object, never touched
        g_player = 0;
        return;
    }
    g_player = obj;
    g_seen_tick = g_tick;
    g_seen_level = level;
    { const uint32_t game = kernel::R32(kGame); g_seen_frames = Ptr(game) ? kernel::R32(game + 4) : 0; }
    Player(obj);
    Ammo();
}

// 0xE9D70 hook (quicksave.cpp), before the original: runs in the game's own tick, so damage taken since the HUD call is
// undone before the death check. Uses the cached player only while the HUD hook keeps confirming it.
void EtmCheatsTick() {
    ApplyEnvOnce();
    g_tick++;
    // LOCAL (ETM) QA 2026-12-17: the cached player is only used while the same level object is loaded and the checkpoint
    // frame count has not restarted. A checkpoint/level change frees the old player; writing its health then corrupted
    // the new level (crash C0000005 at the 7-3 load with ETM_CHEAT_HEALTH=1, runs\20261217_181752_crash73_cheat).
    const uint32_t game = kernel::R32(kGame);
    const uint32_t level = Ptr(kernel::R32(kLevel)) ? kernel::R32(kLevel) : 0;
    const uint32_t frames = Ptr(game) ? kernel::R32(game + 4) : 0;
    if (g_player && (level != g_seen_level || frames < g_seen_frames)) g_player = 0;
    if (g_player && g_tick - g_seen_tick < 120) Player(g_player);
    else g_player = 0;
    Ammo();
}

namespace {
using namespace app::launcher;
RegisterRow r_h("Mods", Toggle("Infinite health", &etm_cheat_health, "Your health stays full. Shortcut Ctrl+F2."));
RegisterRow r_f("Mods", Toggle("Infinite focus", &etm_cheat_focus, "Focus (bullet time) never runs out. Shortcut Ctrl+F4."));
RegisterRow r_a("Mods", Toggle("Infinite ammo", &etm_cheat_ammo,
                                 "Uses the game's own unlimited ammo cheat. Shortcut Ctrl+F6. These switches do not unlock "
                                 "the Root Access achievement."));
}  // namespace
