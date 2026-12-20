// LOCAL (ETM): third batch. Proof counters for every game-bug fix, so the logs show which fixes fired in play.
// ETM_FIX_LOG=1: verbose (every 60th hit and a summary every 30 s). Notes: research\bugs_fixes3.md
#include "fixes_log.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>

#include "core/log.h"

namespace {

const char* const kNames[kFixCount] = {
    "corner test (B1/C3)", "per-part aim (C12)", "partner speed (C10)", "flashlight with unlimited ammo (B11)",
    "cutscene load give-up (C1)", "car deep contact seen (C6)", "car rescue (B2/C7)", "fight camera slowed (C11)",
    "AI jump spam skipped (C4)", "notice decay (C5, opt-in)", "section kept awake (A8)", "bad spawn section id (E1)",
    "bad trigger callback (E4)", "portal list full (E7)", "draw list full (E7)", "developer error screen (E)",
    "level load stuck 30 s (C2)",
    // LOCAL (ETM): fixes4.cpp
    "Low Gravity cheat toggled (B10/B12)", "trigger crossing after skipped tests (B4)",
    "developer error shown as overlay (E, opt-in)",
    "reticle smoothing (aim.cpp)",
    "AI wall collision (ai_collision.cpp, A5/knockback)"};

std::atomic<uint32_t> g_count[kFixCount];
std::atomic<int64_t> g_last_summary{0};

bool Verbose() {
    static const bool v = [] {
        const char* e = std::getenv("ETM_FIX_LOG");
        return e && std::strcmp(e, "1") == 0;
    }();
    return v;
}

}  // namespace

uint32_t EtmFixCount(EtmFix id) { return id >= 0 && id < kFixCount ? g_count[id].load() : 0; }

void EtmFixHit(EtmFix id) {
    if (id < 0 || id >= kFixCount) return;
    const uint32_t n = g_count[id].fetch_add(1, std::memory_order_relaxed) + 1;
    bool pow10 = n >= 10;
    for (uint32_t m = n; m > 1 && pow10; m /= 10) pow10 = m % 10 == 0;
    if (n == 1 || (n >= 10 && pow10) || (Verbose() && n % 60 == 0))
        LOGI("etm: FIX FIRED %s, count %u", kNames[id], n);
    if (Verbose()) {
        const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::steady_clock::now().time_since_epoch()).count();
        int64_t last = g_last_summary.load();
        if (now - last >= 30 && g_last_summary.compare_exchange_strong(last, now)) {
            for (int i = 0; i < kFixCount; i++)
                if (g_count[i].load()) LOGI("etm: fix summary: %s = %u", kNames[i], g_count[i].load());
        }
    }
}
