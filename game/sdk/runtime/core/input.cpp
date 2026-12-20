// controllers through SDL: Xbox, PlayStation and Switch pads read into the console controller's report
#include "core/input.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <SDL3/SDL.h>

#include "app/app.h"
#include "core/diag.h"
#include "core/log.h"

// LOCAL (ETM): settings.toml keys (game_info.cpp option table; launcher rows in launcher.cpp and
// src/game/pad_feedback.cpp). research/input_pad.md has the whole list.
bool etm_pad_adaptive = false;      // pad_adaptive_triggers
uint32_t etm_pad_bind[16] = {};   // LOCAL (ETM): pad_bind_<button>: 0 = the button itself, else the button it acts as + 1
uint32_t etm_key_bind[16] = {};   // LOCAL (ETM): key_bind_<action>: 0 = the default key, else a Windows virtual key (keyboard.cpp)
uint32_t etm_pad_paddles = 0;       // pad_paddles: 0 off, 1 A X Y B, 2 combat (jump, focus, first person, throw)
uint32_t etm_pad_rumble = 100;      // pad_rumble: percent of the game's vibration, 0 off
extern bool etm_ps2_controls;       // ps2_controls (src/game/ps2_controls.cpp): Focus is on L1
bool etm_pad_health_light = true;   // pad_health_light: PlayStation light bar follows health
bool etm_pad_follow = true;         // pad_follow: the controller last used plays on port 1
uint32_t etm_pad_deadzone_left = 10;   // pad_deadzone_left: percent of stick range, radial, rescaled (LOCAL (ETM) input_drift.md)
uint32_t etm_pad_deadzone_right = 10;  // pad_deadzone_right

#if defined(XBE_IOS)
namespace platform {
void DualSenseWeaponTrigger();  // platform/apple/pad_feedback_ios.mm
}
#endif

namespace input {

namespace {

// a controller takes the lowest free port when it is plugged in and keeps it until it is unplugged
// LOCAL (ETM): ... unless pad_follow moves the controller last used onto port 1 (FollowActive)
std::mutex g_lock;
bool g_sdl = false;
SDL_Gamepad* g_pads[4] = {};
// LOCAL (ETM): ETM_PAD_FAKE=ps5[,xbox...]: simulated pads, their family (1 Xbox, 2 PS4, 3 PS5, 4 Switch) per port,
// 0 none. They take the port like a real pad, report connected with neutral input (XBE_PAD_SCRIPT drives port 1),
// and go through the same family, light bar, rumble, remap and switch code; only the SDL calls are left out.
int g_fake[4] = {};
uint16_t g_rumble[4][2] = {};  // LOCAL (ETM): what the game last asked of each port's motors, before the strength
uint32_t g_sent[4] = {~0u, ~0u, ~0u, ~0u};  // LOCAL (ETM): motor values last sent (left << 16 | right), for the log
uint32_t g_led[4] = {~0u, ~0u, ~0u, ~0u};   // LOCAL (ETM): light bar colour last sent, ~0 none yet
// LOCAL (ETM): from the script (ScriptedPad, outside g_lock): extra buttons held (bit = SDL_GamepadButton) and "pad2"
std::atomic<uint32_t> g_script_extra{0};
std::atomic<bool> g_script_pad2{false};

void AdaptiveTriggers(SDL_Gamepad* pad);

// LOCAL (ETM): feedback log, XBE_PERF set or ETM_PAD_LOG=1. Lines start "pad:".
bool PadLog() {
    static const bool on = diag::Perf() || (std::getenv("ETM_PAD_LOG") && std::strcmp(std::getenv("ETM_PAD_LOG"), "0"));
    return on;
}

void InitFake() {
    static bool done = false;
    if (done) return;
    done = true;
    const char* env = std::getenv("ETM_PAD_FAKE");
    if (!env) return;
    std::string list = env;
    int port = 0;
    for (char* tok = std::strtok(list.data(), ", "); tok && port < 4; tok = std::strtok(nullptr, ", ")) {
        int f = !std::strcmp(tok, "xbox") ? 1 : !std::strcmp(tok, "ps4") ? 2 : !std::strcmp(tok, "ps5") ? 3
              : !std::strcmp(tok, "switch") ? 4 : 0;
        if (!f) continue;
        g_fake[port] = f;
        LOGR("input: simulated %s pad on port %d (ETM_PAD_FAKE)", tok, port + 1);
        port++;
    }
}

int SlotFamily(int i) {
    if (g_fake[i]) return g_fake[i];
    if (!g_pads[i]) return 0;
    switch (SDL_GetGamepadType(g_pads[i])) {
        case SDL_GAMEPAD_TYPE_PS3:
        case SDL_GAMEPAD_TYPE_PS4: return 2;
        case SDL_GAMEPAD_TYPE_PS5: return 3;
        case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
        case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR: return 4;
        default: return 1;
    }
}

const char* SlotName(int i) {
    static const char* kFake[] = {"", "simulated Xbox", "simulated PS4", "simulated PS5", "simulated Switch"};
    if (g_fake[i]) return kFake[g_fake[i]];
    const char* n = g_pads[i] ? SDL_GetGamepadName(g_pads[i]) : nullptr;
    return n ? n : "controller";
}

// a light bar: DualSense, DualSense Edge, DualShock 4 (not PS3)
bool HasLightBar(int i) {
    if (g_fake[i]) return g_fake[i] == 2 || g_fake[i] == 3;
    if (!g_pads[i]) return false;
    SDL_GamepadType t = SDL_GetGamepadType(g_pads[i]);
    return t == SDL_GAMEPAD_TYPE_PS5 || t == SDL_GAMEPAD_TYPE_PS4;
}

bool Scripted() {
    static const bool on = std::getenv("XBE_PAD_SCRIPT") != nullptr;
    return on;
}

// LOCAL (ETM): rumble strength, settings pad_rumble or ETM_PAD_RUMBLE=0..200 (percent)
uint32_t RumbleStrength() {
    static const char* env = std::getenv("ETM_PAD_RUMBLE");
    if (env) return uint32_t(std::clamp(std::atoi(env), 0, 200));
    return std::min<uint32_t>(etm_pad_rumble, 200);
}

void ApplyRumble(int port) {
    if (!g_pads[port] && !g_fake[port]) return;
    const uint32_t k = RumbleStrength();
    const uint16_t l = uint16_t(std::min<uint32_t>(g_rumble[port][0] * k / 100, 0xFFFF));
    const uint16_t r = uint16_t(std::min<uint32_t>(g_rumble[port][1] * k / 100, 0xFFFF));
    const uint32_t both = uint32_t(l) << 16 | r;
    if (PadLog() && both != g_sent[port])
        LOGR("pad: rumble port %d left %u right %u (game %u %u, strength %u%%) on %s", port + 1, unsigned(l), unsigned(r),
             unsigned(g_rumble[port][0]), unsigned(g_rumble[port][1]), k, SlotName(port));
    g_sent[port] = both;
    // 0 ms: runs until set again, as the console's motors do. DualSense: SDL drives the haptic actuators in their
    // rumble-emulation mode (SDL_hidapi_ps5.c); trigger rumble is Xbox One only in SDL, the game has none anyway.
    if (g_pads[port]) SDL_RumbleGamepad(g_pads[port], l, r, 0);
}

// LOCAL (ETM): radial dead zone with rescale (no jump at the edge), on the raw SDL range -32768..32767. ETM_PAD_DEADZONE=l,r
// (percent) wins over the settings. Applied to the real pad's sticks before anything else reads them.
void Radial(int16_t& x, int16_t& y, float dead) {
    if (dead <= 0.0f) return;
    const float fx = std::clamp(x / 32767.0f, -1.0f, 1.0f), fy = std::clamp(y / 32767.0f, -1.0f, 1.0f);
    const float len = std::sqrt(fx * fx + fy * fy);
    if (len <= dead) { x = y = 0; return; }
    const float k = std::min((len - dead) / (1.0f - dead), 1.0f) / len;
    x = int16_t(std::clamp(fx * k, -1.0f, 1.0f) * 32767.0f);
    y = int16_t(std::clamp(fy * k, -1.0f, 1.0f) * 32767.0f);
}
float DeadZone(bool right) {
    static const char* env = std::getenv("ETM_PAD_DEADZONE");
    uint32_t l = etm_pad_deadzone_left, r = etm_pad_deadzone_right;
    if (env) { unsigned a = l, b = r; int n = std::sscanf(env, "%u,%u", &a, &b); if (n == 1) b = a; l = a; r = b; }
    return std::min<uint32_t>(right ? r : l, 50) / 100.0f;
}
// LOCAL (ETM): ETM_PAD_DRIFT=lx,ly,rx,ry (percent of range) adds a fake stick offset, for the drift test (ETM_PAD_FAKE pads too)
void Drift(Pad& p) {
    static int v[4]; static bool on = false, done = false;
    if (!done) {
        done = true;
        if (const char* e = std::getenv("ETM_PAD_DRIFT")) on = std::sscanf(e, "%d,%d,%d,%d", &v[0], &v[1], &v[2], &v[3]) >= 1;
        if (on) LOGR("pad: ETM_PAD_DRIFT %d,%d,%d,%d percent added to the sticks", v[0], v[1], v[2], v[3]);
    }
    if (!on) return;
    auto add = [](int16_t& a, int pct) { a = int16_t(std::clamp(int(a) + pct * 327, -32768, 32767)); };
    add(p.lx, v[0]); add(p.ly, v[1]); add(p.rx, v[2]); add(p.ry, v[3]);
}
// LOCAL (ETM): ETM_PAD_LOG=1: once a second while both sticks have been near rest for over a second, the raw axes
// (before our dead zone): non-zero values here mean the controller itself reports drift.
void RestLog(int port, int lx, int ly, int rx, int ry, int lt, int rt) {
    if (!PadLog() || port < 0 || port > 3) return;
    static uint64_t rest_since[4] = {}, logged[4] = {};
    const uint64_t now = SDL_GetTicks();
    const bool rest = std::abs(lx) < 12000 && std::abs(ly) < 12000 && std::abs(rx) < 12000 && std::abs(ry) < 12000;
    if (!rest) { rest_since[port] = 0; return; }
    if (!rest_since[port]) rest_since[port] = now;
    if (now - rest_since[port] < 1000 || now - logged[port] < 1000) return;
    logged[port] = now;
    LOGR("pad: rest port %d raw L %d,%d (%.1f%%) R %d,%d (%.1f%%) triggers %d,%d (dead zones %.0f%% / %.0f%%)", port + 1, lx, ly,
         std::sqrt(double(lx) * lx + double(ly) * ly) / 327.67, rx, ry, std::sqrt(double(rx) * rx + double(ry) * ry) / 327.67,
         lt, rt, DeadZone(false) * 100.0, DeadZone(true) * 100.0);
}

void AddPad(SDL_JoystickID id) {
    for (SDL_Gamepad* pad : g_pads)
        if (pad && SDL_GetGamepadID(pad) == id) return;
    int port = 0;
    while (port < 4 && (g_pads[port] || g_fake[port])) port++;  // LOCAL (ETM): a simulated pad holds its port
    if (port == 4) return;
    SDL_Gamepad*& slot = g_pads[port];
    slot = SDL_OpenGamepad(id);
    const char* name = slot ? SDL_GetGamepadName(slot) : SDL_GetError();
    LOGR("input: controller %d %s: %s", port + 1, slot ? "plugged in" : "failed to open", name ? name : "");
    if (slot) {  // LOCAL (ETM): connection, battery, for drift / Bluetooth reports
        const SDL_JoystickConnectionState cs = SDL_GetGamepadConnectionState(slot);
        int pct = -1;
        const SDL_PowerState ps = SDL_GetGamepadPowerInfo(slot, &pct);
        static const char* kPower[] = {"error", "unknown", "on battery", "no battery", "charging", "charged"};
        LOGR("input: controller %d connection %s, power %s%s, vendor %04X product %04X, id %u", port + 1,
             cs == SDL_JOYSTICK_CONNECTION_WIRED ? "USB (wired)" : cs == SDL_JOYSTICK_CONNECTION_WIRELESS ? "Bluetooth / wireless" : "unknown",
             unsigned(ps + 1) < 6 ? kPower[ps + 1] : "?", pct >= 0 ? (" " + std::to_string(pct) + "%").c_str() : "",
             unsigned(SDL_GetGamepadVendor(slot)), unsigned(SDL_GetGamepadProduct(slot)), unsigned(id));
    }
    // LOCAL (ETM): Matrix green on a PlayStation pad's light bar (DualSense, DualSense Edge, DualShock 4); the health
    // colour takes over in UpdateLights
    if (slot) {
        g_led[port] = ~0u;
        g_sent[port] = ~0u;
        if (HasLightBar(port)) SDL_SetGamepadLED(slot, 0, 255, 64);
        AdaptiveTriggers(slot);
        ApplyRumble(port);
    }
}

// LOCAL (ETM): two ports trade controllers; the motors stop on the one leaving and the port's rumble goes on the new
void SwapPorts(int a, int b) {
    for (int p : {a, b})
        if (g_pads[p]) SDL_RumbleGamepad(g_pads[p], 0, 0, 0);
    std::swap(g_pads[a], g_pads[b]);
    std::swap(g_fake[a], g_fake[b]);
    g_led[a] = g_led[b] = ~0u;
    g_sent[a] = g_sent[b] = ~0u;
    ApplyRumble(a);
    ApplyRumble(b);
    LOGR("input: %s now plays on port %d, %s on port %d", SlotName(a), a + 1, SlotName(b), b + 1);
}

bool Follow() {
    static const char* env = std::getenv("ETM_PAD_FOLLOW");
    if (env) return std::strcmp(env, "0") != 0;
    return etm_pad_follow;
}

void RemovePad(SDL_JoystickID id) {
    for (int i = 0; i < 4; i++) {
        if (!g_pads[i] || SDL_GetGamepadID(g_pads[i]) != id) continue;
        SDL_CloseGamepad(g_pads[i]);
        g_pads[i] = nullptr;
        g_led[i] = ~0u;
        g_sent[i] = ~0u;
        LOGI("input: controller %d unplugged", i + 1);
        // LOCAL (ETM): port 1 lost its pad: another one plugged in takes over, so the game never sees port 1 empty.
        // With no other pad the game shows its own "controller removed" pause (TXeStc.bin text, XPP changed bits).
        if (i == 0 && Follow())
            for (int j = 1; j < 4; j++)
                if (g_pads[j] || g_fake[j]) {
                    SwapPorts(0, j);
                    break;
                }
    }
}

// LOCAL (ETM): a button down, a stick pushed well past its rest, or a trigger pulled
bool Active(SDL_Gamepad* pad) {
    for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; b++)
        if (SDL_GetGamepadButton(pad, SDL_GamepadButton(b))) return true;
    for (int a = 0; a < SDL_GAMEPAD_AXIS_COUNT; a++)
        if (std::abs(int(SDL_GetGamepadAxis(pad, SDL_GamepadAxis(a)))) > 20000) return true;
    return false;
}

// LOCAL (ETM): the controller used last plays on port 1 (one-player game). Port 1's own pad keeps it while in use.
// Under XBE_PAD_SCRIPT the real pads are ignored; the script's "pad2" stands for "the other pad was used": each new
// press swaps ports 1 and 2 (give two pads, e.g. ETM_PAD_FAKE=ps5,xbox).
void FollowActive() {
    if (!Follow()) return;
    if (Scripted()) {
        static bool before = false;
        const bool now = g_script_pad2.load();
        if (now && !before && (g_pads[1] || g_fake[1])) SwapPorts(0, 1);
        before = now;
        return;
    }
    if (g_pads[0] && Active(g_pads[0])) return;
    for (int i = 1; i < 4; i++)
        if (g_pads[i] && Active(g_pads[i])) {
            SwapPorts(0, i);
            return;
        }
}

// LOCAL (ETM): light bar. Matrix green; with pad_health_light, port 1's pad goes green -> amber -> red with the
// player's health (pad_feedback.cpp) and pulses under 25 % (where the HUD flashes). Health that stopped coming
// (menus, movies, driving) gives green again. 20 updates a second at most, only on a change.
uint32_t HealthColour(uint64_t now, float& shown) {
    static uint32_t seen_seq = 0;
    static uint64_t seen_at = 0;
    const uint32_t seq = g_health_seq.load(std::memory_order_acquire);
    if (seq != seen_seq) {
        seen_seq = seq;
        seen_at = now;
    }
    const float f = g_health.load(std::memory_order_relaxed);
    shown = -1.0f;
    if (!seen_at || now - seen_at > 700 || f < 0.0f) return 0x00FF40;
    shown = f;
    float r = f >= 0.5f ? (1.0f - f) * 2.0f : 1.0f;
    float g = f >= 0.5f ? 1.0f : f * 2.0f;
    float b = 0.25f * f;
    if (f > 0.0f && f < 0.25f) {
        const float k = 0.35f + 0.65f * (0.5f + 0.5f * std::cos(float(now % 700) / 700.0f * 6.2831853f));
        r *= k; g *= k; b *= k;
    }
    auto byte = [](float v) { return uint32_t(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
    return byte(r) << 16 | byte(g) << 8 | byte(b);
}

void UpdateLights(uint64_t now) {
    static uint64_t last = 0;
    if (now - last < 50) return;
    last = now;
    static const bool env_off = std::getenv("ETM_PAD_HEALTH_LIGHT") && !std::strcmp(std::getenv("ETM_PAD_HEALTH_LIGHT"), "0");
    float f = -1.0f;
    const uint32_t health = etm_pad_health_light && !env_off ? HealthColour(now, f) : 0x00FF40;
    for (int i = 0; i < 4; i++) {
        if (!HasLightBar(i)) continue;
        const uint32_t c = i == 0 ? health : 0x00FF40;
        if (c == g_led[i]) continue;
        g_led[i] = c;
        // the pulse changes the colour every 50 ms: in the log only the first of each second while pulsing
        static uint64_t logged_at = 0;
        const bool pulsing = i == 0 && f > 0.0f && f < 0.25f;
        if (PadLog() && (!pulsing || now - logged_at >= 1000)) {
            logged_at = now;
            if (i == 0 && f >= 0.0f)
                LOGR("pad: light bar port 1 #%06X health %.3f%s on %s", c, f, pulsing ? " (pulsing)" : "", SlotName(i));
            else
                LOGR("pad: light bar port %d #%06X (%s) on %s", i + 1, c,
                     i ? "not port 1" : !etm_pad_health_light || env_off ? "health light off" : "no health", SlotName(i));
        }
        if (g_pads[i]) SDL_SetGamepadLED(g_pads[i], uint8_t(c >> 16), uint8_t(c >> 8), uint8_t(c));
    }
}

// once a millisecond at most, however many ports and threads read
void UpdatePads() {
    static uint64_t last = 0;
    uint64_t now = SDL_GetTicks();
    if (!g_sdl || now == last) return;
    last = now;
#if defined(_WIN32)
    SDL_PumpEvents();
    SDL_Event e;
    while (SDL_PeepEvents(&e, 1, SDL_GETEVENT, SDL_EVENT_FIRST, SDL_EVENT_LAST) == 1) {
        if (e.type == SDL_EVENT_GAMEPAD_ADDED) AddPad(e.gdevice.which);
        else if (e.type == SDL_EVENT_GAMEPAD_REMOVED) RemovePad(e.gdevice.which);
    }
#endif
    // Apple: the main thread owns SDL's event queue and hands controllers over through OnDeviceEvent
    FollowActive();
    UpdateLights(now);
}

// LOCAL (ETM): remap table. ETM_PAD_REMAP="paddle1=y,paddle2=x,misc1=back,touchpad=start" (wins over the setting): an
// extra pad button (DualSense Edge paddles and so on) presses one of the console buttons; a source may be listed twice
// (paddle4=y,paddle4=b is throw). Targets: a b x y white black lt rt start back l3 r3 up down left right.
// Settings pad_paddles: 1 face buttons, 2 combat. DualSense Edge in SDL 3.4: paddle1 = right back button, paddle2 = left
// back button, paddle3 = right Fn, paddle4 = left Fn (SDL_gamepad.c "paddle1:b16,paddle2:b15,paddle3:b14,paddle4:b13").
// Runs under g_lock, so the table can be rebuilt here.
struct ExtraName { const char* n; SDL_GamepadButton b; };
constexpr ExtraName kExtra[] = {{"paddle1", SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1}, {"paddle2", SDL_GAMEPAD_BUTTON_LEFT_PADDLE1},
    {"paddle3", SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2}, {"paddle4", SDL_GAMEPAD_BUTTON_LEFT_PADDLE2},
    {"misc1", SDL_GAMEPAD_BUTTON_MISC1}, {"touchpad", SDL_GAMEPAD_BUTTON_TOUCHPAD}, {"guide", SDL_GAMEPAD_BUTTON_GUIDE}};
struct Remap { SDL_GamepadButton from; std::string from_name, to; bool down[4]; };
std::vector<Remap> g_remap;
void LoadRemap() {
    static const char* env = std::getenv("ETM_PAD_REMAP");
    static uint32_t loaded_for = ~0u;  // the setting can change in the launcher after the first read
    const uint32_t key = env ? 1000u : etm_pad_paddles + (etm_ps2_controls ? 100u : 0u);
    if (key == loaded_for) return;
    loaded_for = key;
    g_remap.clear();
    const char* text = env;
    if (!text && etm_pad_paddles == 1) text = "paddle1=a,paddle2=x,paddle3=y,paddle4=b";
    if (!text && etm_pad_paddles == 2) text = etm_ps2_controls ? "paddle1=a,paddle2=white,paddle3=r3,paddle4=y,paddle4=b" : "paddle1=a,paddle2=lt,paddle3=r3,paddle4=y,paddle4=b";
    if (text) {
        std::string keep = text;
        for (char* tok = std::strtok(keep.data(), ", "); tok; tok = std::strtok(nullptr, ", ")) {
            char* eq = std::strchr(tok, '=');
            if (!eq) continue;
            *eq = 0;
            for (const ExtraName& n : kExtra)
                if (!std::strcmp(n.n, tok)) g_remap.push_back({n.b, n.n, eq + 1, {}});
        }
    }
    LOGR("input: %zu extra buttons mapped (%s)", g_remap.size(), env ? "ETM_PAD_REMAP" : text ? text : "off");
}
// LOCAL (ETM): the player's own button assignments. Index 0..7 the digital buttons (up down left right start back l3
// r3), 8..15 the analog ones (a b x y rb lb lt rt). The launcher reads the raw pad, so it switches this off.
std::atomic<bool> g_raw{false};
void ApplyBinds(Pad& p) {
    bool any = false;
    for (uint32_t b : etm_pad_bind) any |= b != 0;
    if (!any) return;
    bool down[16];
    uint8_t trig[2] = {p.analog[6], p.analog[7]};
    for (int i = 0; i < 8; i++) down[i] = (p.buttons >> i) & 1;
    for (int i = 0; i < 8; i++) down[8 + i] = p.analog[i] > 40;
    p.buttons = 0;
    for (int i = 0; i < 8; i++) p.analog[i] = 0;
    for (int i = 0; i < 16; i++) {
        if (!down[i]) continue;
        const int t = etm_pad_bind[i] && etm_pad_bind[i] <= 16 ? int(etm_pad_bind[i]) - 1 : i;
        if (t < 8) p.buttons |= uint16_t(1 << t);
        else p.analog[t - 8] = (i >= 14 && t >= 14) ? trig[i - 14] : 0xFF;  // a trigger on a trigger keeps its travel
    }
}

// pressed(button) says whether the pad holds that extra button
template <class Pressed>
void ApplyRemap(int port, Pressed pressed, Pad& p) {
    LoadRemap();
    static const char* digital[] = {"up", "down", "left", "right", "start", "back", "l3", "r3"};
    static const char* analog[] = {"a", "b", "x", "y", "black", "white", "lt", "rt"};
    for (Remap& r : g_remap) {
        const bool down = pressed(r.from);
        if (PadLog() && port >= 0 && port < 4 && down != r.down[port])
            LOGR("pad: port %d %s %s -> %s", port + 1, r.from_name.c_str(), down ? "pressed" : "let go", r.to.c_str());
        if (port >= 0 && port < 4) r.down[port] = down;
        if (!down) continue;
        for (int i = 0; i < 8; i++) {
            if (r.to == digital[i]) p.buttons |= uint16_t(1 << i);
            if (r.to == analog[i]) p.analog[i] = 0xFF;
        }
    }
}

// LOCAL (ETM): self-test input on port 1, real controllers ignored while it is set.
//   XBE_PAD_SCRIPT="31:start,35:a,40:r3,41:walk:3,50:y+b"  = at:name[+name...][:seconds held, default 0.12]
// times are seconds after the first read. Names (full list in research/input_pad.md):
//   buttons  a b x y black(rb r1) white(lb l1) lt(l2) rt(r2) start back l3 r3 up down left right
//   sticks   walk walkb walkl walkr (left stick full), look lookl looku lookd (right stick 3/4; look = right)
//   extra    paddle1..paddle4 misc1 touchpad guide (go through the remap table, as a real pad's would)
//   pad2     "the other controller was used": swaps ports 1 and 2 (pad_follow; needs a 2nd pad, ETM_PAD_FAKE=ps5,xbox)
void ScriptedPad(Pad& p) {
    static const char* script = std::getenv("XBE_PAD_SCRIPT");
    if (!script) return;
    static const uint64_t start = SDL_GetTicks();
    double now = double(SDL_GetTicks() - start) / 1000.0;
    p = Pad{};  // a held real controller does not disturb the run
    p.connected = true;
    uint32_t extra = 0;
    bool pad2 = false;
    for (const char* s = script; s && *s; s = std::strchr(s, ',') ? std::strchr(s, ',') + 1 : nullptr) {
        double at = 0;
        char names[64] = {};
        double held = 0.12;
        if (std::sscanf(s, "%lf:%63[a-z0-9+]:%lf", &at, names, &held) < 2 || now < at || now >= at + held) continue;
        // not strtok: other threads poll too
        for (char* name = names; name && *name;) {
            char* plus = std::strchr(name, '+');
            if (plus) *plus = 0;
            struct Stick { const char* n; int16_t Pad::*axis; int16_t v; };
            static const Stick kSticks[] = {{"walk", &Pad::ly, 32767}, {"walkb", &Pad::ly, -32768},
                                            {"walkl", &Pad::lx, -32768}, {"walkr", &Pad::lx, 32767},
                                            {"look", &Pad::rx, 24000}, {"lookl", &Pad::rx, -24000},
                                            {"looku", &Pad::ry, 24000}, {"lookd", &Pad::ry, -24000}};
            for (const Stick& k : kSticks)
                if (!std::strcmp(name, k.n)) p.*k.axis = k.v;
            static const char* kDigital[] = {"up", "down", "left", "right", "start", "back", "l3", "r3"};
            for (int i = 0; i < 8; i++)
                if (!std::strcmp(name, kDigital[i])) p.buttons |= uint16_t(1 << i);
            static const char* kAnalog[][3] = {{"a", "", ""},          {"b", "", ""},
                                               {"x", "", ""},          {"y", "", ""},
                                               {"black", "rb", "r1"}, {"white", "lb", "l1"},
                                               {"lt", "l2", ""},      {"rt", "r2", ""}};
            for (int i = 0; i < 8; i++)
                for (const char* alias : kAnalog[i])
                    if (*alias && !std::strcmp(name, alias)) p.analog[i] = 0xFF;
            for (const ExtraName& n : kExtra)
                if (!std::strcmp(name, n.n)) extra |= 1u << n.b;
            if (!std::strcmp(name, "pad2")) pad2 = true;
            name = plus ? plus + 1 : nullptr;
        }
    }
    g_script_extra.store(extra);
    g_script_pad2.store(pad2);
    std::lock_guard lock(g_lock);
    ApplyRemap(0, [&](SDL_GamepadButton b) { return (extra >> b) & 1; }, p);
    // LOCAL (ETM) QA 2026-12-17: the drift test needs the script to reach a level, but the script replaces the pad
    // (and so the drift): with ETM_PAD_DRIFT set, add it to the scripted sticks and apply the dead zone after.
    static const bool drift = std::getenv("ETM_PAD_DRIFT") != nullptr;
    if (drift) {
        Drift(p);
        Radial(p.lx, p.ly, DeadZone(false));
        Radial(p.rx, p.ry, DeadZone(true));
    }
}

// LOCAL (ETM): DualSense adaptive trigger, opt in with ETM_PAD_ADAPTIVE=1. Right trigger gets a "weapon" click
// (trigger effect mode 0x25). Raw DualSense output state (SDL_SendGamepadEffect); UNTESTED on hardware.
void AdaptiveTriggers(SDL_Gamepad* pad) {
    const bool on = etm_pad_adaptive || std::getenv("ETM_PAD_ADAPTIVE");
    if (!on || SDL_GetGamepadType(pad) != SDL_GAMEPAD_TYPE_PS5) return;
#if defined(XBE_IOS)
    // iOS gives no raw HID output: Game Controller's own DualSense trigger modes
    platform::DualSenseWeaponTrigger();
    return;
#endif
    uint8_t s[47] = {};
    s[0] = 0x04;  // enable right trigger effect
    s[10] = 0x25; s[11] = 0x50; s[12] = 0x00; s[13] = 0x04;
    if (!SDL_SendGamepadEffect(pad, s, sizeof s)) LOGW("input: adaptive trigger refused: %s", SDL_GetError());
}

#if !defined(_WIN32)
thread_local bool t_launcher_reads = false;  // this thread is the launcher's (SetRaw), its reads stay unmasked
#endif

#if defined(XBE_IOS)
// the on-screen controller's last report
std::mutex g_touch_lock;
Pad g_touch;
bool g_touch_present = false;

// the touch pad over port 0's: buttons added, the stronger of each trigger and face button, the longer stick
void MergeTouch(Pad& p) {
    std::lock_guard lock(g_touch_lock);
    if (!g_touch_present) return;
    p.connected = true;
    p.buttons |= g_touch.buttons;
    for (int i = 0; i < 8; i++) p.analog[i] = std::max(p.analog[i], g_touch.analog[i]);
    auto len = [](int x, int y) { return x * x + y * y; };
    if (len(g_touch.lx, g_touch.ly) > len(p.lx, p.ly)) {
        p.lx = g_touch.lx;
        p.ly = g_touch.ly;
    }
    if (len(g_touch.rx, g_touch.ry) > len(p.rx, p.ry)) {
        p.rx = g_touch.rx;
        p.ry = g_touch.ry;
    }
}
#endif

}  // namespace

#if defined(XBE_IOS)
void SetTouchPad(const Pad& pad, bool present) {
    std::lock_guard lock(g_touch_lock);
    g_touch = pad;
    g_touch_present = present;
}
#endif

void Init() {
    if (g_sdl) return;  // started already for the game code window
    // WGI reads the triggers apart and HIDAPI takes PlayStation and Switch pads. Reads come from the guest's threads,
    // so SDL's own thread takes the device notices.
    SDL_SetHint(SDL_HINT_JOYSTICK_THREAD, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_WGI, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_RAWINPUT, "0");
    SDL_SetHint(SDL_HINT_XINPUT_ENABLED, "0");
    SDL_SetHint(SDL_HINT_JOYSTICK_DIRECTINPUT, "0");
    if (!SDL_Init(SDL_INIT_GAMEPAD)) {
        LOGE("input: SDL failed to start, no controllers: %s", SDL_GetError());
        return;
    }
    int v = SDL_GetVersion();
    LOGI("input: SDL %d.%d.%d", SDL_VERSIONNUM_MAJOR(v), SDL_VERSIONNUM_MINOR(v), SDL_VERSIONNUM_MICRO(v));
    std::lock_guard lock(g_lock);
    InitFake();  // LOCAL (ETM): simulated pads take their ports before the real ones
    g_sdl = true;
    if (PadLog()) LOGR("pad: feedback log on (XBE_PERF / ETM_PAD_LOG)");
    int count = 0;
    if (SDL_JoystickID* ids = SDL_GetGamepads(&count)) {
        for (int i = 0; i < count; i++) AddPad(ids[i]);
        SDL_free(ids);
    }
}

Pad Poll(int port) {
    Pad p;
    {
        std::lock_guard lock(g_lock);
        UpdatePads();
        if (port >= 0 && port < 4 && g_fake[port]) {
            p.connected = true;  // LOCAL (ETM): simulated, neutral (ETM_PAD_DRIFT offsets it, the dead zone then applies)
            Drift(p);
            Radial(p.lx, p.ly, DeadZone(false));
            Radial(p.rx, p.ry, DeadZone(true));
        }
        if (SDL_Gamepad* pad = port >= 0 && port < 4 ? g_pads[port] : nullptr) {
            p.connected = true;
            constexpr SDL_GamepadButton kButtons[] = {
                SDL_GAMEPAD_BUTTON_DPAD_UP,   SDL_GAMEPAD_BUTTON_DPAD_DOWN,  SDL_GAMEPAD_BUTTON_DPAD_LEFT,
                SDL_GAMEPAD_BUTTON_DPAD_RIGHT, SDL_GAMEPAD_BUTTON_START,     SDL_GAMEPAD_BUTTON_BACK,
                SDL_GAMEPAD_BUTTON_LEFT_STICK, SDL_GAMEPAD_BUTTON_RIGHT_STICK};
            for (int i = 0; i < 8; i++) p.buttons |= uint16_t(SDL_GetGamepadButton(pad, kButtons[i]) << i);
            // A B X Y black white
            constexpr SDL_GamepadButton kAnalog[] = {SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST,
                                                     SDL_GAMEPAD_BUTTON_WEST,  SDL_GAMEPAD_BUTTON_NORTH,
                                                     SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER};
            for (int i = 0; i < 6; i++) p.analog[i] = SDL_GetGamepadButton(pad, kAnalog[i]) ? 0xFF : 0;
            auto axis = [&](SDL_GamepadAxis a) { return int(SDL_GetGamepadAxis(pad, a)); };
            // 0 to 32767 into 0 to 255
            p.analog[6] = uint8_t(std::max(axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER), 0) >> 7);
            p.analog[7] = uint8_t(std::max(axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER), 0) >> 7);
            // SDL's sticks have y down
            // not plain negation: -32768 has no positive
            p.lx = int16_t(axis(SDL_GAMEPAD_AXIS_LEFTX));
            p.ly = int16_t(-1 - axis(SDL_GAMEPAD_AXIS_LEFTY));
            p.rx = int16_t(axis(SDL_GAMEPAD_AXIS_RIGHTX));
            p.ry = int16_t(-1 - axis(SDL_GAMEPAD_AXIS_RIGHTY));
            RestLog(port, p.lx, p.ly, p.rx, p.ry, axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER), axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER));
            Drift(p);
            Radial(p.lx, p.ly, DeadZone(false));  // LOCAL (ETM): the game gets no raw drift
            Radial(p.rx, p.ry, DeadZone(true));
            if (!g_raw) ApplyBinds(p);
            ApplyRemap(port, [&](SDL_GamepadButton b) { return SDL_GetGamepadButton(pad, b); }, p);
        }
    }
#if defined(XBE_IOS)
    if (port == 0) MergeTouch(p);  // labelled by the Xbox's functions: no player assignments
#endif
    if (port == 0) ScriptedPad(p);
    if (app::kGame.pad) app::kGame.pad(port, p);
#if defined(_WIN32)
    if (app::LauncherOverGame()) {  // LOCAL (ETM): F1 launcher open: the game gets nothing
#else
    // Apple: the launcher runs in this process and reads the pad on its own thread; only the game's reads go blank
    if (app::LauncherOverGame() && !t_launcher_reads) {
#endif
        const bool on = p.connected;
        p = Pad{};
        p.connected = on;
    }
    return p;
}

#if defined(_WIN32)
void SetRaw(bool on) { g_raw = on; }
#else
void SetRaw(bool on) {
    g_raw = on;
    t_launcher_reads = on;  // the launcher's thread
}
#endif

#if !defined(_WIN32)
void OnDeviceEvent(uint32_t sdl_type, uint32_t joystick_id) {
    std::lock_guard lock(g_lock);
    if (!g_sdl) return;
    if (sdl_type == SDL_EVENT_GAMEPAD_ADDED) AddPad(SDL_JoystickID(joystick_id));
    else if (sdl_type == SDL_EVENT_GAMEPAD_REMOVED) RemovePad(SDL_JoystickID(joystick_id));
}

int PhysicalPads() {
    std::lock_guard lock(g_lock);
    int n = 0;
    for (SDL_Gamepad* pad : g_pads) n += pad != nullptr;
    return n;
}
#endif

int Family(int port) {
    std::lock_guard lock(g_lock);
    UpdatePads();
#if defined(XBE_IOS)
    if (port == 0 && !g_pads[0]) {
        std::lock_guard touch(g_touch_lock);
        if (g_touch_present) return 1;  // the on-screen controller has the Xbox's labels
    }
#endif
    return port >= 0 && port < 4 ? SlotFamily(port) : 0;
}

uint16_t HeldOnAnyController() {
    constexpr std::pair<SDL_GamepadButton, uint16_t> kFaceButtons[] = {
        {SDL_GAMEPAD_BUTTON_SOUTH, 0x1000}, {SDL_GAMEPAD_BUTTON_EAST, 0x2000},
        {SDL_GAMEPAD_BUTTON_WEST, 0x4000},  {SDL_GAMEPAD_BUTTON_NORTH, 0x8000}};
    std::lock_guard lock(g_lock);
    UpdatePads();
    uint16_t held = 0;
    for (SDL_Gamepad* pad : g_pads)
        for (auto [button, mask] : kFaceButtons)
            if (pad && SDL_GetGamepadButton(pad, button)) held |= mask;
    return held;
}

// the motors run until set again
// LOCAL (ETM): the game's values are kept per port (a controller plugged in or switched to picks them up) and scaled
// by the rumble strength. Caller: XInputSetState HLE (xdk/xapi.cpp), from the game's pad loop at 0x209EE5.
void Rumble(int port, uint16_t left, uint16_t right) {
    if (app::kGame.rumble) app::kGame.rumble(port, left, right);
    std::lock_guard lock(g_lock);
    if (port < 0 || port >= 4) return;
    if (PadLog() && !g_pads[port] && !g_fake[port] && (left != g_rumble[port][0] || right != g_rumble[port][1]))
        LOGR("pad: rumble port %d left %u right %u asked, no controller there", port + 1, unsigned(left), unsigned(right));
    g_rumble[port][0] = left;
    g_rumble[port][1] = right;
    ApplyRumble(port);
}

}  // namespace input
