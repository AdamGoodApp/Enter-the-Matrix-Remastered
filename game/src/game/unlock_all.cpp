// LOCAL (ETM) "finished save" mod (research\savefile.md, section "Unlocks"). Not built, not run.
//
// Two optional parts, both off unless the player asks:
//
// 1. Create finished saves (launcher Saves page button, or ETM_FINISHED_SAVES=1 for one session).
//    The retail XBE still holds the developers' "Create Debug Save" code (0x156FC0, unreferenced: no menu reaches it).
//    It builds a profile with 0x145890: every story load point of one character (0x142CA0 Niobe, 0x143E80 Ghost, 48
//    and 52 load points), the multiplayer fight level's load points (level 0, lp 0xB..0x17) and the bonus level
//    (level 16 lp 0x1E/0x1F), health 100 on each, and writes it with the game's own save code (0x1450C0 serialise,
//    0x132CA0 queue). We run the same sequence once per character from the front end's frame (hook 0xFE update
//    0x158450), under our own save names. So the file is made by the game itself: signature, checksum and record
//    layout are the game's; no game data is shipped and no existing save is touched (a name that already exists on
//    the HDD is skipped, never overwritten).
//
// 2. Unlock hacking files (launcher toggle "Unlock all hacking files", settings.toml unlock_hacking; ETM_UNLOCK_ALL=1
//    forces on, =0 off). The hacking terminal decides which FMV/IMG files are "*LOCKED" in 0x159440 from three fields
//    the front end copies out of the loaded save: +0x10 level reached, +0x12 character, +0x18 movies-seen mask (22
//    bits). Around that one call we put in "last level, Ghost, all 22 movies" and put the real values back afterwards,
//    so the lock lists come out open but nothing that is saved changes (0x220C53 copies +0x18 back into the save).
//
// Cheats are not "unlocked" anywhere: CHEAT <code> toggles a bit in [[0x376EF0]+0x1E4]; nothing here sets them.
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>

#include "app/app.h"
#include "app/launcher_api.h"
#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"

bool etm_unlock_hacking = false;  // settings.toml unlock_hacking (game_info.cpp option table)

X86_EXTERN_FUNC(__imp__sub_00158450);
X86_EXTERN_FUNC(__imp__sub_00159440);

namespace {
// Xbox addresses, all READ from the disassembly (research\savefile.md)
constexpr uint32_t kGameMode = 0x376550;     // 1 = front end (0x140B39 runs the FE update only then)
constexpr uint32_t kGame = 0x376EF0;         // game object: +0x194 level count, +0x1A0 load point tables (0x1D6CC0)
constexpr uint32_t kProfile = 0x3764C8;      // save profile in memory
constexpr uint32_t kRawSave = 0x3764CC;      // serialised save buffer; 0x1450C0 reuses it when not 0
constexpr uint32_t kDemoFlag = 0x37C780;     // 1 = cut-down profile (one load point) in 0x145890; retail writes 0
constexpr uint32_t kDebugNiobe = 0x3396FC;   // byte: 1 = 0x145890 builds Niobe's list, 0 = Ghost's
constexpr uint32_t kStoragePending = 0x3750B8, kStorageActive = 0x375028;  // storage request / running op
constexpr uint32_t kTitleName = 0x329214;    // "EnterMatrix", what every save call passes
constexpr uint32_t kHddDevice = 8;           // first argument of the debug code's save call

constexpr uint32_t fnNewProfile = 0x145890;  // makes [kProfile]: the debug save when called like 0x156FC0 does
constexpr uint32_t fnSerialise = 0x1450C0;   // (profile, &size, 0) -> buffer
constexpr uint32_t fnFreeProfile = 0x142AF0; // (profile) -> 0
constexpr uint32_t fnQueueSave = 0x132CA0;   // (device, "EnterMatrix", name, buffer, size) -> al
constexpr uint32_t fnPump = 0x132FA0;        // storage state machine step
constexpr uint32_t fnBusy = 0x132AD0;        // 1 busy, 0 idle, -1 failed
constexpr uint32_t fnClearError = 0x132B00;

const char* const kNames[2] = {"FinishedNiobe", "FinishedGhost"};

std::atomic<bool> g_armed{false};
int g_next = 0;     // 0 Niobe, 1 Ghost, 2 done
int g_settle = 0;   // front end frames in a row that were safe
int g_made = 0, g_skipped = 0, g_failed = 0;

std::mutex g_mu;
std::string g_toast;
std::chrono::steady_clock::time_point g_toast_at;

void Toast(const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    LOGR("unlock: %s", buf);
    std::lock_guard lock(g_mu);
    g_toast = buf;
    g_toast_at = std::chrono::steady_clock::now();
}

int EnvSwitch(const char* name) {  // -1 unset, 0 off, 1 on
    const char* v = std::getenv(name);
    if (!v || !*v) return -1;
    return std::strcmp(v, "0") != 0;
}

bool HackingOn() {
    static const int env = EnvSwitch("ETM_UNLOCK_ALL");
    return env >= 0 ? env == 1 : etm_unlock_hacking;
}

std::filesystem::path SaveDir() {
    const int n = app::Instance();
    const std::string hdd = n > 1 ? "hdd" + std::to_string(n) : "hdd";
    return app::ExeDir() / hdd / "E" / "UDATA" / "49470022";
}

// a save of this name already on the host HDD (the game keeps <id>\<name> per save)
bool SaveExists(const char* name) {
    std::error_code ec;
    for (const auto& d : std::filesystem::directory_iterator(SaveDir(), ec))
        if (d.is_directory(ec) && std::filesystem::exists(d.path() / name, ec)) return true;
    return false;
}

bool StorageIdle(X86Context& ctx) {
    return kernel::R32(kStoragePending) == 0 && kernel::R32(kStorageActive) == 0 &&
           kernel::CallGuest(ctx, fnBusy, {}) == 0;
}

const char* NotNow(X86Context& ctx, uint32_t fe) {
    if (kernel::R32(kGameMode) != 1) return "not in the front end";
    const uint32_t screen = kernel::R32(fe + 0x20);
    if (screen < 2) return "intro screens";
    const uint32_t game = kernel::R32(kGame);
    if (!game || kernel::R32(game + 0x194) < 17 || !kernel::R32(game + 0x1A0)) return "level list not loaded";
    if (kernel::R32(kDemoFlag) != 0) return "demo profile flag set";
    if (!StorageIdle(ctx)) return "storage busy";
    return nullptr;
}

// One character, the way 0x156FC0 does it, except: our name, our own buffer, and the player's profile pointer and
// raw buffer are put back afterwards. Runs on the game thread inside the front end update.
bool MakeSave(X86Context& ctx, int who) {
    const char* name = kNames[who];
    const uint32_t old_profile = kernel::R32(kProfile), old_raw = kernel::R32(kRawSave);
    const uint8_t old_flag = kernel::G<uint8_t>(kDebugNiobe);

    kernel::G<uint8_t>(kDebugNiobe) = who == 0 ? 1 : 0;
    kernel::CallGuest(ctx, fnNewProfile, {});
    const uint32_t profile = kernel::R32(kProfile);
    kernel::G<uint8_t>(kDebugNiobe) = old_flag;
    if (!profile) {
        kernel::W32(kProfile, old_profile);
        LOGR("unlock: %s: 0x145890 made no profile", name);
        return false;
    }
    const uint32_t slot = kernel::R32(profile + 0x4C);
    const uint32_t points = slot ? kernel::R16(slot + 6) : 0;
    const uint32_t current = slot ? kernel::R16(slot + 0xA) : 0;

    // scratch on the guest stack for the size out-value and the name (0x132CA0 copies the name at once)
    const uint32_t esp = ctx.esp;
    ctx.esp = (ctx.esp - 0x80) & ~0xFu;
    const uint32_t size_at = ctx.esp, name_at = ctx.esp + 0x10;
    kernel::W32(size_at, 0);
    std::memcpy(kernel::HostPtr(name_at), name, std::strlen(name) + 1);

    kernel::W32(kRawSave, 0);  // a fresh buffer: the writer keeps reading it after we return
    const uint32_t buffer = kernel::CallGuest(ctx, fnSerialise, {profile, size_at, 0u});
    const uint32_t size = kernel::R32(size_at);
    kernel::CallGuest(ctx, fnFreeProfile, {profile});
    kernel::W32(kProfile, old_profile);
    kernel::W32(kRawSave, old_raw);

    bool queued = false;
    if (buffer && size) {
        kernel::CallGuest(ctx, fnClearError, {});  // what the game's own save does first (0x220FE3)
        queued = (kernel::CallGuest(ctx, fnQueueSave, {kHddDevice, kTitleName, name_at, buffer, size}) & 0xFF) != 0;
    }
    ctx.esp = esp;
    if (!queued) {
        LOGR("unlock: %s: not queued (buffer %08X size %X)", name, buffer, size);
        return false;
    }
    // run the write to the end now, as the game's own blocking loop does (0x133940); the buffer is never freed (64 KB)
    const auto t0 = std::chrono::steady_clock::now();
    uint32_t busy = 1;
    while (busy == 1 && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(10)) {
        kernel::CallGuest(ctx, fnPump, {});
        busy = kernel::CallGuest(ctx, fnBusy, {});
        if (busy == 1) std::this_thread::yield();
    }
    if (busy != 0) {
        if (busy == 0xFFFFFFFFu) kernel::CallGuest(ctx, fnClearError, {});
        LOGR("unlock: %s: write %s", name, busy == 1 ? "still running after 10 s" : "failed");
        return busy == 1 && SaveExists(name);
    }
    const bool on_disk = SaveExists(name);
    LOGR("unlock: %s: %u load points, current %04X (level %u lp %u), %u bytes, %s", name, points, current, current >> 10,
         (current >> 4) & 0x3F, size, on_disk ? "written" : "NOT found on the HDD afterwards");
    return on_disk;
}

void Arm() {
    g_next = 0;
    g_settle = 0;
    g_made = g_skipped = g_failed = 0;
    g_armed = true;
    LOGR("unlock: finished saves requested");
}

struct Reg {
    Reg() {
        if (EnvSwitch("ETM_FINISHED_SAVES") == 1) Arm();
    }
} g_reg;

using namespace app::launcher;
RegisterRow r_make("Saves", Action("Finished saves", "Create",
                                   [] {
                                       Arm();
                                   },
                                   "Adds two new saves, FinishedNiobe and FinishedGhost, with every chapter reached, "
                                   "made by the game's own code on the title screen. Your saves are not changed."));
RegisterRow r_hack("Saves", Toggle("Unlock all hacking files", &etm_unlock_hacking,
                                   "Every movie and picture in the hacking terminal opens, whatever your save has "
                                   "reached. Nothing is written to your save."));
}  // namespace

// for game_info.cpp's overlay: a short line while it is fresh
bool etm_unlock_toast(std::string& text, float& age) {
    std::lock_guard lock(g_mu);
    if (g_toast.empty()) return false;
    age = std::chrono::duration<float>(std::chrono::steady_clock::now() - g_toast_at).count();
    if (age > 5.0f) {
        g_toast.clear();
        return false;
    }
    text = g_toast;
    return true;
}

// 0x158450: the front end's update, once a frame while [0x376550] == 1 (thiscall, ecx = front end [0x37C820])
X86_FUNC(sub_00158450) {
    if (g_armed.load(std::memory_order_acquire)) {
        const char* why = NotNow(ctx, ctx.ecx);
        if (why) {
            if (g_settle) LOGR("unlock: waiting (%s)", why);
            g_settle = 0;
        } else if (++g_settle >= 90) {  // 1.5 s of a quiet front end first
            g_settle = 0;
            const char* name = kNames[g_next];
            if (SaveExists(name)) {
                LOGR("unlock: %s already on the HDD, left as it is", name);
                g_skipped++;
            } else if (MakeSave(ctx, g_next)) {
                g_made++;
            } else {
                g_failed++;
            }
            if (++g_next >= 2) {
                g_armed = false;
                if (g_failed) Toast("Finished saves: %d made, %d failed (see the log)", g_made, g_failed);
                else if (g_made) Toast("Finished saves made: open Load to pick FinishedNiobe or FinishedGhost");
                else Toast("Finished saves are already there");
            }
        }
    }
    __imp__sub_00158450(ctx, base);
}

// 0x159440 (thiscall, ecx = hacking terminal = front end + 0xC94): works out the "*LOCKED" flags of the terminal's
// files from +0x10 (word, level reached), +0x12 (byte, character: 0 Niobe), +0x18 (movies seen, bit n = n.FMV).
X86_FUNC(sub_00159440) {
    if (!HackingOn()) {
        __imp__sub_00159440(ctx, base);
        return;
    }
    const uint32_t hack = ctx.ecx;
    const uint16_t level = kernel::R16(hack + 0x10);
    const uint8_t who = kernel::G<uint8_t>(hack + 0x12);
    const uint32_t movies = kernel::R32(hack + 0x18);
    kernel::W16(hack + 0x10, level > 15 ? level : 15);  // the highest threshold in 0x159440 is 13
    kernel::G<uint8_t>(hack + 0x12) = 1;                   // one file (0x159743) also needs Ghost
    kernel::W32(hack + 0x18, 0x3FFFFF);                    // what the game's unused 0x159420 sets: all 22 movies
    __imp__sub_00159440(ctx, base);
    kernel::W16(hack + 0x10, level);
    kernel::G<uint8_t>(hack + 0x12) = who;
    kernel::W32(hack + 0x18, movies);
    LOG_FIRST(1, "unlock: hacking files opened (save had level %u, character %u, movies %06X)", level, who, movies);
}
