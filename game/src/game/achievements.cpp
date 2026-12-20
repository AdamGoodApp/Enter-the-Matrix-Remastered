// LOCAL (ETM): achievements (research\achievements.md). Not built, not run.
// Detection: the mission stats page (0x123B90, thiscall) is built when a mission's results are shown. It prints the
// mission statistics straight from globals 0x3770A8..0x3770DC (order proven from the format strings), so we call the
// original, then read them. Progress (cumulative counters + unlocked set) lives in achievements.json beside the
// settings file; a toast is drawn by the host (game_info.cpp -> etm_ach_toast).
// Optional RecompLauncher: build with -DETM_USE_RL_ACH and the rl-achievements library to also fire rl_ach_event(id).
// Off switches: settings.toml `achievements = false`, or ETM_ACHIEVEMENTS=0.
// LOCAL (ETM) 2026-12-16: level start hook (0xE5320, level + loadpoint), character (0x3775A4), cheats ([0x376EF0]+0x1E4);
// unlocks log "etm: ACHIEVEMENT <id>" (Report level, so release logs show it); ETM_ACH_TEST=<id> force-unlocks one id
// for testing the toast. Proven/guessed list in research\achievements.md.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"

#ifdef ETM_USE_RL_ACH
#include <rl_achievements.h>
#endif

bool etm_achievements = true;  // for game_info.cpp's option table

X86_EXTERN_FUNC(__imp__sub_00123B90);
X86_EXTERN_FUNC(__imp__sub_000E5320);

uint32_t EtmCheatOwnedBits();  // cheats.cpp
namespace {
// stat slots, addresses proven by the 0x123B90 formatting code
enum Stat {
    S_TIME_H, S_TIME_M, S_FOCUS_H, S_FOCUS_M, S_SHOTS, S_ACC, S_STRIKES, S_CONTACT, S_MILES, S_COLL, S_STEALTH,
    S_KILLS, S_CIVKILLS, S_BONUS, S_COUNT
};
constexpr uint32_t kStatBase = 0x3770A8;  // 14 dwords, one per Stat in this order

// counters kept across missions
enum Counter {
    C_MISSIONS, C_KILLS, C_CIV, C_SHOTS, C_STRIKES, C_MILES, C_FOCUS_MIN, C_PLAY_MIN, C_BEST_KILLS, C_BEST_ACC,
    C_BEST_STEALTH, C_MAX_STRIKES, C_STEALTH_FULL, C_CLEAN, C_FOCUS_MISSIONS, C_DRIVE_MISSIONS, C_ZERO_COLL,
    // LOCAL (ETM) 2026-12-16: bit masks. chars: bit0 Niobe, bit1 Ghost. levels*: bit L = level index L started
    // (0x37C828 table order). cheats: OR of the hacking-system cheat bits seen.
    C_CHARS, C_LEVELS, C_LEVELS_N, C_LEVELS_G, C_CHEATS, C_LEVEL_LOADS, C_COUNT
};
const char* kCounterName[C_COUNT] = {"missions", "kills", "civ", "shots", "strikes", "miles", "focus_min", "play_min",
                                     "best_kills", "best_acc", "best_stealth", "max_strikes", "stealth_full", "clean",
                                     "focus_missions", "drive_missions", "zero_coll",
                                     "chars", "levels", "levels_n", "levels_g", "cheats", "level_loads"};

// An achievement unlocks when counter[c] >= n (GE), or for the bit-mask counters when all bits of n are set (ALL) /
// any bit of n is set (ANY). Original names/text. "best" counters are maxima, the rest sums.
enum Mode { GE, ALL, ANY };
struct Ach { const char* id; const char* title; const char* text; Counter c; int64_t n; Mode m = GE; };
constexpr int64_t Lv(int l) { return int64_t(1) << l; }
// level indices (static table 0x37C828, stride 0x170, title = Stc text bank id): 1 0x58 Post Office, 2 City Driving,
// 3 City Rooftops, 4 Airport, 5 Aqueduct, 6 Sewers, 7 Chateau, 8 Under the City, 9 Zen Garden, 10 Freeway,
// 12 Power Plant, 13 Chinatown, 14 Skyscraper, 15 Logos, 16 Secret; 0 multiplayer; 11 and 17 have no title.
const Ach kAch[] = {
    {"first_results", "Welcome to the Real World", "See your first mission results screen.", C_MISSIONS, 1},
    {"missions_3", "Getting the Hang of It", "Finish 3 missions.", C_MISSIONS, 3},
    {"missions_10", "Operator on Call", "Finish 10 missions.", C_MISSIONS, 10},
    {"missions_25", "Veteran of the Nebuchadnezzar", "Finish 25 missions.", C_MISSIONS, 25},
    {"missions_50", "Long Road Home", "Finish 50 missions.", C_MISSIONS, 50},
    {"kills_1", "First Blood", "Defeat an enemy.", C_KILLS, 1},
    {"kills_25", "Crowd Control", "Defeat 25 enemies in total.", C_KILLS, 25},
    {"kills_100", "Agent Smudge", "Defeat 100 enemies in total.", C_KILLS, 100},
    {"kills_250", "System Cleanup", "Defeat 250 enemies in total.", C_KILLS, 250},
    {"kills_500", "Anomaly Eliminator", "Defeat 500 enemies in total.", C_KILLS, 500},
    {"kills_mission_20", "Busy Afternoon", "Defeat 20 enemies in a single mission.", C_BEST_KILLS, 20},
    {"kills_mission_50", "Lobby Shootout", "Defeat 50 enemies in a single mission.", C_BEST_KILLS, 50},
    {"civ_clean", "Bystanders Spared", "Finish a mission with no civilian casualties after a fight.", C_CLEAN, 1},
    {"civ_clean_5", "Protect and Serve", "Do it in 5 missions.", C_CLEAN, 5},
    {"shots_100", "Warm Barrels", "Fire 100 shots in total.", C_SHOTS, 100},
    {"shots_1000", "Spray and Pray", "Fire 1000 shots in total.", C_SHOTS, 1000},
    {"shots_5000", "Ammunition Budget", "Fire 5000 shots in total.", C_SHOTS, 5000},
    {"acc_60", "Steady Hands", "Finish a mission with 60% accuracy or better.", C_BEST_ACC, 60},
    {"acc_80", "Sharpshooter", "Finish a mission with 80% accuracy or better.", C_BEST_ACC, 80},
    {"acc_95", "There Is No Spoon, Only Aim", "Finish a mission with 95% accuracy or better.", C_BEST_ACC, 95},
    {"strikes_50", "Fists of Fury", "Land 50 strikes in total.", C_STRIKES, 50},
    {"strikes_500", "Martial Artist", "Land 500 strikes in total.", C_STRIKES, 500},
    {"strikes_2000", "Kung Fu Download Complete", "Land 2000 strikes in total.", C_STRIKES, 2000},
    {"strikes_mission_100", "Flurry", "Land 100 strikes in a single mission.", C_MAX_STRIKES, 100},
    {"focus_first", "Time Bends", "Use Focus in a mission.", C_FOCUS_MISSIONS, 1},
    {"focus_5", "Slow Motion Regular", "Use Focus in 5 missions.", C_FOCUS_MISSIONS, 5},
    {"focus_30min", "Bullet Time Aficionado", "Spend 30 minutes in Focus in total.", C_FOCUS_MIN, 30},
    {"stealth_50", "Light Footed", "Finish a mission with 50% stealth or better.", C_BEST_STEALTH, 50},
    {"stealth_100", "Ghost in the Machine", "Finish a mission with 100% stealth.", C_STEALTH_FULL, 1},
    {"drive_first", "Take the Wheel", "Finish a mission that includes driving or flying.", C_DRIVE_MISSIONS, 1},
    {"drive_5", "Road Runner", "Finish 5 missions that include driving or flying.", C_DRIVE_MISSIONS, 5},
    {"miles_10", "Joyride", "Travel 10 miles in vehicles.", C_MILES, 10},
    {"miles_100", "Long Haul", "Travel 100 miles in vehicles.", C_MILES, 100},
    {"clean_drive", "Defensive Driver", "Finish a driving mission with no collisions.", C_ZERO_COLL, 1},
    {"play_60", "Down the Rabbit Hole", "Spend an hour in missions.", C_PLAY_MIN, 60},
    {"play_300", "Red Pill, Fully Swallowed", "Spend five hours in missions.", C_PLAY_MIN, 300},
    // LOCAL (ETM) 2026-12-16: character / level / cheat events
    {"char_niobe", "Captain's Chair", "Start a mission as Niobe.", C_CHARS, 1, ANY},
    {"char_ghost", "Calm Before the Storm", "Start a mission as Ghost.", C_CHARS, 2, ANY},
    {"char_both", "Two Sides of the Story", "Play missions as both Niobe and Ghost.", C_CHARS, 3, ALL},
    {"reach_airport", "Departures Lounge", "Reach the Airport.", C_LEVELS, Lv(4), ANY},
    {"reach_chateau", "House Guest", "Reach the Chateau.", C_LEVELS, Lv(7), ANY},
    {"reach_freeway", "Fast Lane", "Reach the Freeway.", C_LEVELS, Lv(10), ANY},
    {"reach_powerplant", "Live Wire", "Reach the Power Plant.", C_LEVELS, Lv(12), ANY},
    {"reach_chinatown", "Lantern Streets", "Reach Chinatown.", C_LEVELS, Lv(13), ANY},
    {"reach_logos", "Final Approach", "Reach the last chapter aboard the Logos.", C_LEVELS, Lv(15), ANY},
    {"finale_niobe", "Her Way Home", "Reach the last chapter as Niobe.", C_LEVELS_N, Lv(15), ANY},
    {"finale_ghost", "His Way Home", "Reach the last chapter as Ghost.", C_LEVELS_G, Lv(15), ANY},
    {"cheat_any", "Root Access", "Start a mission with a hacking-system cheat switched on.", C_CHEATS, 0x7FFFFFFF, ANY},
};
constexpr int kAchCount = sizeof(kAch) / sizeof(kAch[0]);

std::mutex g_mu;
int64_t g_cnt[C_COUNT];
bool g_have[kAchCount];
bool g_loaded = false;
uint32_t g_last_sig = 0;  // signature of the stats last counted, so re-opening the page does not count twice
int g_last_level = -1, g_last_lp = -1;  // last level start logged

struct Toast { std::string title, text; uint64_t t0; };
Toast g_toast[8];
int g_toast_n = 0;

bool Enabled() {
    static const bool env = [] {
        const char* v = std::getenv("ETM_ACHIEVEMENTS");
        return !v || std::strcmp(v, "0") != 0;
    }();
    return env && etm_achievements;
}

std::string SavePath() {
    const char* p = std::getenv("ETM_ACH_FILE");
    return p && *p ? p : "achievements.json";
}

void Save() {
    FILE* f = std::fopen(SavePath().c_str(), "wb");
    if (!f) return;
    std::fprintf(f, "{\n  \"counters\": {");
    for (int i = 0; i < C_COUNT; i++) std::fprintf(f, "%s\"%s\": %lld", i ? ", " : "", kCounterName[i], (long long)g_cnt[i]);
    std::fprintf(f, "},\n  \"unlocked\": [");
    bool first = true;
    for (int i = 0; i < kAchCount; i++)
        if (g_have[i]) { std::fprintf(f, "%s\"%s\"", first ? "" : ", ", kAch[i].id); first = false; }
    std::fprintf(f, "]\n}\n");
    std::fclose(f);
}

void Load() {
    g_loaded = true;
    FILE* f = std::fopen(SavePath().c_str(), "rb");
    if (!f) return;
    std::string s(1 << 16, '\0');
    s.resize(std::fread(&s[0], 1, s.size(), f));
    std::fclose(f);
    for (int i = 0; i < C_COUNT; i++) {
        std::string k = std::string("\"") + kCounterName[i] + "\":";
        size_t p = s.find(k);
        if (p != std::string::npos) g_cnt[i] = std::atoll(s.c_str() + p + k.size());
    }
    size_t u = s.find("\"unlocked\"");
    if (u != std::string::npos)
        for (int i = 0; i < kAchCount; i++)
            if (s.find(std::string("\"") + kAch[i].id + "\"", u) != std::string::npos) g_have[i] = true;
}

bool Met(const Ach& a) {
    int64_t v = g_cnt[a.c];
    switch (a.m) {
        case ALL: return (v & a.n) == a.n;
        case ANY: return (v & a.n) != 0;
        default: return v >= a.n;
    }
}

void Unlock(int i) {
    g_have[i] = true;
    LOGR("etm: ACHIEVEMENT %s (%s)", kAch[i].id, kAch[i].title);
    if (g_toast_n < 8) g_toast[g_toast_n++] = {kAch[i].title, kAch[i].text, 0};
#ifdef ETM_USE_RL_ACH
    rl_ach_event(kAch[i].id);
#endif
}

void Evaluate() {
    for (int i = 0; i < kAchCount; i++)
        if (!g_have[i] && Met(kAch[i])) Unlock(i);
}

// --- LOCAL (ETM) 2026-12-16: game state readers (addresses in research\achievements.md) ---
// 0x3775A4: written once per new game / load at 0x14C925 as ([front end]+0xC88 != 0); the Niobe branches (jackin_niobe
// movie, 0x14CB0A / 0x1579B0) store 0 there, the Ghost branches a non-zero value. So 0 = Niobe, 1 = Ghost.
int Character() { return kernel::R32(0x3775A4) ? 1 : 0; }

// [0x376EF0]+0x1E4: cheat bit mask, tested bit by bit by the CHEAT command handler 0x1656E0 (bit 0 = unlimited ammo,
// also used by fixes.cpp). 0 when the object does not exist yet.
uint32_t Cheats() {
    uint32_t o = kernel::R32(0x376EF0);
    return o ? (kernel::R32(o + 0x1E4) & ~EtmCheatOwnedBits()) : 0;  // our own toggles are not hacking-system cheats
}

// level title for the log: [0x37C828 + L*0x170] = pointer to the UTF-16 Stc text (filled by 0x14A3C0)
std::string LevelTitle(int level) {
    if (level < 0 || level > 20) return "?";
    uint32_t p = kernel::R32(0x37C828 + uint32_t(level) * 0x170);
    if (!p || p >= 0x08000000) return "-";
    std::string s;
    for (int i = 0; i < 48; i++) {
        uint16_t c = kernel::R16(p + 2 * i);
        if (!c) break;
        s += (c >= 0x20 && c < 0x7F) ? char(c) : '?';
    }
    return s;
}

void NoteState(const char* why) {
    int ch = Character();
    g_cnt[C_CHARS] |= int64_t(1) << ch;
    uint32_t cheats = Cheats();
    if (cheats) {
        g_cnt[C_CHEATS] |= cheats;
        LOGR("etm: achievements: cheats 0x%X at %s", cheats, why);
    }
}

// level start: (level, loadpoint) from the loader's arguments; the character global is set before it runs
void OnLevelStart(int level, int lp) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_loaded) Load();
    if (level < 0 || level > 40) return;
    int ch = Character();
    if (level != g_last_level || lp != g_last_lp)
        LOGR("etm: achievements: level start %d \"%s\" loadpoint %d as %s (0x376EF0+0x198 = %u)", level,
             LevelTitle(level).c_str(), lp, ch ? "Ghost" : "Niobe",
             kernel::R32(0x376EF0) ? kernel::R32(kernel::R32(0x376EF0) + 0x198) : 0xFFFFFFFFu);
    g_last_level = level;
    g_last_lp = lp;
    NoteState("level start");
    if (level >= 1 && level <= 16) {  // 0 = multiplayer, 17 = new-game start (no title): not counted
        g_cnt[C_LEVELS] |= Lv(level);
        g_cnt[ch ? C_LEVELS_G : C_LEVELS_N] |= Lv(level);
    }
    g_cnt[C_LEVEL_LOADS]++;
    Evaluate();
    Save();
}

// ETM_ACH_TEST=<id>: unlock that id once (toast + log + save), to test the toast without playing. Called with g_mu held.
void TestUnlock() {
    static bool done = false;
    if (done) return;
    done = true;
    const char* id = std::getenv("ETM_ACH_TEST");
    if (!id || !*id) return;
    if (!g_loaded) Load();
    for (int i = 0; i < kAchCount; i++)
        if (std::strcmp(kAch[i].id, id) == 0) {
            LOGR("etm: achievements: ETM_ACH_TEST forcing %s", id);
            Unlock(i);  // also when already unlocked, so the toast always shows
            Save();
            return;
        }
    LOGR("etm: achievements: ETM_ACH_TEST id '%s' not in the list", id);
}

// a results page was built: fold the mission's numbers into the counters
void OnResults() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_loaded) Load();
    int64_t s[S_COUNT];
    uint32_t sig = 17;
    for (int i = 0; i < S_COUNT; i++) {
        s[i] = int32_t(kernel::R32(kStatBase + 4 * i));
        sig = sig * 31 + uint32_t(s[i]);
    }
    // sanity: a page of garbage must not count (values are small)
    if (s[S_KILLS] < 0 || s[S_KILLS] > 5000 || s[S_TIME_H] < 0 || s[S_TIME_H] > 100) return;
    LOGR("etm: achievements: results level %d \"%s\" as %s", g_last_level, LevelTitle(g_last_level).c_str(),
         Character() ? "Ghost" : "Niobe");
    NoteState("results");
    std::fprintf(stderr, "[achievements] results: time %lldh%lldm focus %lldh%lldm shots %lld acc %lld%% strikes %lld "
                         "miles %lld coll %lld%% stealth %lld%% kills %lld civ %lld\n",
                 (long long)s[S_TIME_H], (long long)s[S_TIME_M], (long long)s[S_FOCUS_H], (long long)s[S_FOCUS_M],
                 (long long)s[S_SHOTS], (long long)s[S_ACC], (long long)s[S_STRIKES], (long long)s[S_MILES],
                 (long long)s[S_COLL], (long long)s[S_STEALTH], (long long)s[S_KILLS], (long long)s[S_CIVKILLS]);
    if (sig == g_last_sig) return;
    g_last_sig = sig;
    auto best = [&](Counter c, int64_t v) { if (v > g_cnt[c]) g_cnt[c] = v; };
    g_cnt[C_MISSIONS]++;
    g_cnt[C_KILLS] += s[S_KILLS];
    g_cnt[C_CIV] += s[S_CIVKILLS];
    g_cnt[C_SHOTS] += s[S_SHOTS];
    g_cnt[C_STRIKES] += s[S_STRIKES];
    g_cnt[C_MILES] += s[S_MILES];
    g_cnt[C_FOCUS_MIN] += s[S_FOCUS_H] * 60 + s[S_FOCUS_M];
    g_cnt[C_PLAY_MIN] += s[S_TIME_H] * 60 + s[S_TIME_M];
    best(C_BEST_KILLS, s[S_KILLS]);
    if (s[S_SHOTS] >= 10) best(C_BEST_ACC, s[S_ACC]);
    best(C_BEST_STEALTH, s[S_STEALTH]);
    best(C_MAX_STRIKES, s[S_STRIKES]);
    if (s[S_STEALTH] >= 100 && s[S_KILLS] == 0) g_cnt[C_STEALTH_FULL]++;
    if (s[S_CIVKILLS] == 0 && s[S_KILLS] > 0) g_cnt[C_CLEAN]++;
    if (s[S_FOCUS_H] * 60 + s[S_FOCUS_M] > 0) g_cnt[C_FOCUS_MISSIONS]++;
    if (s[S_MILES] > 0) {
        g_cnt[C_DRIVE_MISSIONS]++;
        if (s[S_COLL] == 0) g_cnt[C_ZERO_COLL]++;
    }
    Evaluate();
    Save();
}
}  // namespace

X86_FUNC(sub_00123B90) {
    __imp__sub_00123B90(ctx, base);
    if (Enabled()) OnResults();
}

// LOCAL (ETM) 2026-12-16: level loader, thiscall (levelState, level, loadpoint), al = 1 when loaded. Its only caller
// 0xA769D passes [levelState+0x20] / [+0x24] and calls again while al = 0, so only a successful call counts.
X86_FUNC(sub_000E5320) {
    int level = int32_t(kernel::R32(ctx.esp + 8)), lp = int32_t(kernel::R32(ctx.esp + 12));
    static const bool dbg = [] { const char* v = std::getenv("ETM_CRASH_LOG"); return !v || v[0] != '0';  /* LOCAL (ETM) QA: on by default, =0 off */ }();
    if (dbg)  // LOCAL (ETM): ETM_CRASH_LOG=1, see research\crash_2026-12-16.md
        LOGR("etm loader 0xE5320: this %08X level %d loadpoint %d, game %08X, level obj [0x376FD0] %08X", ctx.ecx, level, lp,
             kernel::R32(0x376EF0), kernel::R32(0x376FD0));
    __imp__sub_000E5320(ctx, base);
    if ((ctx.eax & 0xFF) && Enabled()) OnLevelStart(level, lp);
}

// Host side (game_info.cpp .ui): the toast to draw now and its age in seconds; false when none. Each shows 5 s.
bool etm_ach_toast(std::string& title, std::string& text, float& age) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (Enabled()) TestUnlock();
    if (!g_toast_n) return false;
    uint64_t now = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now().time_since_epoch()).count());
    if (!g_toast[0].t0) g_toast[0].t0 = now;
    if (now - g_toast[0].t0 > 5000) {
        for (int i = 1; i < g_toast_n; i++) g_toast[i - 1] = g_toast[i];
        g_toast_n--;
        return false;
    }
    title = g_toast[0].title;
    text = g_toast[0].text;
    age = float(now - g_toast[0].t0) / 1000.0f;
    return true;
}
