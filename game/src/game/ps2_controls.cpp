// LOCAL (ETM) 2026-12-18: the PlayStation 2 layout on foot, as the user's picture of the PS2 "Fighting A" screen shows it:
// L1 Focus, L2 / R2 strafe left / right, R1 fire, hold Triangle = secondary weapon. The rest is the same on both consoles.
// Setting ps2_controls, launcher Game > "PlayStation 2 controls". Driving and the ship keep their own buttons.
// How: key table 0x397FE0 (physical input -> slot, written by 0x2093E0). Inputs: 10 LT, 11 white (L1), 12 left stick click,
// 13 black (R1), 14 RT. Slots (0x193190): 10 Focus, 11 / 14 strafe (Config C), 13 fire, 15 secondary weapon.
// Nothing is free for "hold Triangle", so the left stick click carries it; the real stick click does nothing on foot.
#include "ps2_controls.h"
#include "keyboard.h"

#include <chrono>
#include <cstdlib>
#include <iterator>

#include "app/launcher_api.h"
#include "core/input.h"
#include "core/log.h"
#include "kernel/kernel.h"

bool etm_ps2_controls = false;

namespace {
constexpr uint32_t kKeys = 0x397FE0, kConfig = 0x377008;
constexpr uint32_t kInput[] = {10, 11, 12, 13, 14};
constexpr uint32_t kPs2[] = {11, 10, 15, 13, 14};
// what 0x2093E0 writes for Config A, B and C on foot; any other table (vehicles, menus) is left alone
constexpr uint32_t kGame[][5] = {{10, 15, 12, 13, 14}, {14, 11, 10, 15, 13}, {11, 15, 10, 13, 14}};
constexpr int64_t kHoldMs = 350;

int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void SetKeys() {
    for (const auto& table : kGame) {
        bool same = true;
        for (size_t i = 0; i < std::size(kInput); i++) same &= kernel::R32(kKeys + kInput[i] * 4) == table[i];
        if (!same) continue;
        for (size_t i = 0; i < std::size(kInput); i++) kernel::W32(kKeys + kInput[i] * 4, kPs2[i]);
        static bool first = true;
        if (first) LOGI("etm: PS2 controls: key table set");
        first = false;
        return;
    }
}
}  // namespace

bool EtmPs2On() {
    if (!etm_ps2_controls || !etm_game_loaded) return false;  // the launcher reads pads before the game is in memory
    const uint32_t level = kernel::R32(0x376FD0);
    return level && kernel::R32(level + 0xF8) == 0;
}

EtmPs2Config::EtmPs2Config() : on(EtmPs2On()) {
    if (!on) return;
    before = kernel::R32(kConfig);
    kernel::W32(kConfig, 2);
}
EtmPs2Config::~EtmPs2Config() {
    if (on) kernel::W32(kConfig, before);
}

// every way in (pad, paddles, test script) ends here
void EtmPs2Pad(int port, input::Pad& p) {
    if (port < 0 || port > 3 || !EtmPs2On()) return;
    SetKeys();
    static int64_t since[4] = {};
    constexpr uint16_t kL3 = 1 << 6;
    p.buttons &= uint16_t(~kL3);
    const bool held = p.analog[3] > 0x80 && p.analog[1] <= 0x80;  // Triangle without Circle (both = throw)
    if (!held) {
        since[port] = 0;
        return;
    }
    const int64_t now = NowMs();
    if (!since[port]) since[port] = now;
    if (now - since[port] >= kHoldMs) p.buttons |= kL3;
}

void EtmPs2Log(uint32_t bits) {
    static const bool log = std::getenv("ETM_PAD_LOG") != nullptr;
    if (!log || !EtmPs2On()) return;
    static uint32_t last = 0;
    static int lines = 0;
    const uint32_t now = bits & (0x80000 | 0x40000 | 0x8000 | 0x20000 | 0x10000 | 0x4 | 0x8);
    if (now == last || lines++ > 400) return;
    last = now;
    LOGI("etm: PS2 controls:%s%s%s%s%s%s%s", now & 0x80000 ? " focus" : "", now & 0x40000 ? " fire" : "", now & 0x8000 ? " secondary" : "",
         now & 0x20000 ? " punch" : "", now & 0x10000 ? " kick" : "", now & 4 ? " strafe-left" : "", now & 8 ? " strafe-right" : "");
}

namespace {
using namespace app::launcher;
RegisterRow r_ps2("Game", Toggle("PlayStation 2 controls", &etm_ps2_controls,
                                 "On foot: L1 Focus, L2 and R2 strafe, R1 fire, hold Triangle for the secondary weapon, L2 + R2 "
                                 "hold the target. Off = the Xbox layout. Driving keeps its own buttons."));
}  // namespace
