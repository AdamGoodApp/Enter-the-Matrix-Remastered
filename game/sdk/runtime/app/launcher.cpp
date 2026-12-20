// LOCAL (ETM): the built-in launcher, shown before the game starts: Play, the presets and the settings in settings.toml.
// Controller first (PlayStation or Xbox button names), mouse and keyboard work too. Skipped by --no-launcher,
// ETM_NO_LAUNCHER=1 and on a relaunch. All drawing is its own (Dear ImGui draw lists, fonts from Windows): nothing
// comes from the game. Rows come from tables: see launcher_api.h and research\launcher.md.
// Switches: ETM_NO_LAUNCHER=1 (skip), ETM_LAUNCHER_WELCOME=0/1 (never / always show the first-run welcome),
// ETM_LAUNCHER_FOCUS=0 (do not push the game window to the front after Play).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#if defined(_WIN32)
#include <d3d11.h>
#include <shellapi.h>
#include <commdlg.h>
#pragma comment(lib, "comdlg32.lib")
#include <wrl/client.h>
#include <wincodec.h>  // LOCAL (ETM): ETM_LAUNCHER_SHOT PNGs
#endif

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include <imgui.h>
#if defined(_WIN32)
#include <backends/imgui_impl_dx11.h>
#include <backends/imgui_impl_win32.h>
#else
#include <atomic>

#include "app/launcher_host.h"
#include "core/keys.h"
#include "platform/os.h"
#endif

#include "app/app.h"
#include "app/game_setup.h"
#include "app/launcher_music.h"
#include "app/launcher_api.h"
#include "audio/audio.h"
#include "core/input.h"
#include "core/log.h"

#if defined(_WIN32)
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

using Microsoft::WRL::ComPtr;
#define XBE_ONLY_D3D12 " Direct3D 12 only."
#else
#define XBE_ONLY_D3D12 ""
#endif

extern uint32_t etm_pad_bind[16], etm_key_bind[16];  // LOCAL (ETM): core/input.cpp

namespace app {

// ---------------------------------------------------------------- the row tables (launcher_api.h)

namespace launcher {

namespace {
struct Registry {
    std::vector<std::pair<std::string, Row>> rows;
    std::vector<std::function<void(bool, std::vector<std::string>&)>> validators;
    std::vector<std::function<void()>> resetters;
};
// One registry per process: the game code can be a separate module with its own copy of this file, so the first copy
// to be asked publishes its address in the environment and the others use it (same source, same layout).
#if !defined(_WIN32)
// Apple: the game code is linked into the app, one copy of this file
Registry& Reg() {
    static Registry r;
    return r;
}
#else
Registry& Reg() {
    static Registry* r = [] {
        char text[40];
        if (GetEnvironmentVariableA("ETM_LAUNCHER_REG", text, sizeof(text)) && text[0])
            return reinterpret_cast<Registry*>(std::strtoull(text, nullptr, 16));
        Registry* fresh = new Registry;
        std::snprintf(text, sizeof(text), "%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(fresh)));
        SetEnvironmentVariableA("ETM_LAUNCHER_REG", text);
        return fresh;
    }();
    return *r;
}
#endif
bool* FlagKey(const char* key) {
    for (const Option& o : kGame.options)
        if (o.flag && !std::strcmp(o.key, key)) return o.flag;
    return nullptr;
}
uint32_t* ValueKey(const char* key) {
    for (const Option& o : kGame.options)
        if (o.value && !std::strcmp(o.key, key)) return o.value;
    return nullptr;
}
Row MakeRow(const char* label, const char* help, std::function<std::string()> show, std::function<void(int)> step) {
    Row r;
    r.label = label;
    r.help = help;
    r.show = std::move(show);
    r.step = std::move(step);
    return r;
}
}  // namespace

Row Toggle(const char* label, bool* v, const char* help) {
    if (!v) return Info(label, [] { return std::string("n/a"); }, help);
    return MakeRow(label, help, [v] { return std::string(*v ? "On" : "Off"); }, [v](int) { *v = !*v; });
}
Row ToggleKey(const char* label, const char* key, const char* help) { return Toggle(label, FlagKey(key), help); }

Row Steps(const char* label, uint32_t* v, std::vector<uint32_t> steps, std::function<std::string(uint32_t)> show,
          const char* help) {
    if (!v || steps.empty()) return Info(label, [] { return std::string("n/a"); }, help);
    std::sort(steps.begin(), steps.end());
    return MakeRow(label, help, [v, show] { return show(*v); }, [v, steps](int dir) {
        if (dir > 0) {
            auto it = std::upper_bound(steps.begin(), steps.end(), *v);
            *v = it == steps.end() ? steps.front() : *it;
        } else {
            auto it = std::lower_bound(steps.begin(), steps.end(), *v);
            *v = it == steps.begin() ? steps.back() : *(it - 1);
        }
    });
}
Row StepsKey(const char* label, const char* key, std::vector<uint32_t> steps, std::function<std::string(uint32_t)> show,
             const char* help) {
    return Steps(label, ValueKey(key), std::move(steps), std::move(show), help);
}
Row Choice(const char* label, uint32_t* v, std::vector<const char*> names, const char* help) {
    if (!v || names.empty()) return Info(label, [] { return std::string("n/a"); }, help);
    uint32_t n = uint32_t(names.size());
    return MakeRow(label, help, [v, names, n] { return std::string(names[*v % n]); },
                   [v, n](int dir) { *v = (*v % n + (dir > 0 ? 1 : n - 1)) % n; });
}
Row Info(const char* label, std::function<std::string()> show, const char* help) {
    Row r = MakeRow(label, help, std::move(show), [](int) {});
    r.info = true;
    return r;
}
Row Action(const char* label, const char* caption, std::function<void()> run, const char* help) {
    Row r = MakeRow(label, help, [caption] { return std::string(caption); }, [run](int) { run(); });
    r.action = true;
    return r;
}
std::vector<uint32_t> Range(uint32_t from, uint32_t to, uint32_t by) {
    std::vector<uint32_t> r;
    for (uint32_t v = from; v <= to && by; v += by) r.push_back(v);
    return r;
}
std::string Percent(uint32_t v) { return std::to_string(v) + "%"; }

void AddRow(const char* page, Row row) { Reg().rows.emplace_back(page, std::move(row)); }
void AddValidator(std::function<void(bool, std::vector<std::string>&)> check) { Reg().validators.push_back(std::move(check)); }
void AddResetter(std::function<void()> reset) { Reg().resetters.push_back(std::move(reset)); }

}  // namespace launcher

namespace {

using launcher::Row;

// settings that may be missing (a game repo without them): always give a place to read and write
bool g_dummy_flag = false;
uint32_t g_dummy_value = 0;
bool& F(const char* key) {
    for (const Option& o : kGame.options)
        if (o.flag && !std::strcmp(o.key, key)) return *o.flag;
    return g_dummy_flag;
}
uint32_t& V(const char* key) {
    for (const Option& o : kGame.options)
        if (o.value && !std::strcmp(o.key, key)) return *o.value;
    return g_dummy_value;
}

// The effect settings (fx_*) are the renderer's: each is used only if Settings has it, as an on/off switch or a strength
// in percent. S is Settings, a template so that a missing one compiles away.
template <class T>
Row Effect(const char* label, T& v, const char* help) {
    if constexpr (std::is_same_v<T, bool>) {
        return launcher::Toggle(label, &v, help);
    } else if constexpr (std::is_enum_v<T>) {  // the colour grade, a choice and not a strength
        static_assert(sizeof(T) == sizeof(uint32_t));
        return launcher::Choice(label, reinterpret_cast<uint32_t*>(&v), {"Original", "Matrix", "Contrast"}, help);
    } else {
        T* p = &v;
        Row r;
        r.label = label;
        r.help = help;
        r.show = [p] { return *p > T(0) ? std::to_string(int(std::lround(double(*p)))) + "%" : std::string("Off"); };
        r.step = [p](int dir) {
            int n = int(std::lround(double(*p))) + dir * 10;
            *p = T(n < 0 ? 100 : n > 100 ? 0 : n);
        };
        return r;
    }
}

template <class T>
void SetEffect(T& v, bool on, int strength) {
    if constexpr (std::is_same_v<T, bool>) v = on;
    else if constexpr (std::is_enum_v<T>) v = T(on ? 1 : 0);
    else v = T(on ? strength : 0);
}

template <class S>
void AddEffects(std::vector<Row>& rows, S& s) {
    if constexpr (requires { s.fx_colour_grade; })
        rows.push_back(Effect("Colour grade", s.fx_colour_grade, "Film-like contrast and colour." XBE_ONLY_D3D12));
    if constexpr (requires { s.fx_antialiasing; })
        rows.push_back(Effect("Anti-aliasing", s.fx_antialiasing, "Smooths jagged edges (FXAA)." XBE_ONLY_D3D12));
    if constexpr (requires { s.fx_sharpen; })
        rows.push_back(Effect("Sharpening", s.fx_sharpen, "Brings out texture detail." XBE_ONLY_D3D12));
    if constexpr (requires { s.fx_bloom; })
        rows.push_back(Effect("Bloom", s.fx_bloom, "Glow around bright lights." XBE_ONLY_D3D12));
    if constexpr (requires { s.fx_ssao; })  // LOCAL (ETM)
        rows.push_back(Effect("Ambient occlusion", s.fx_ssao, "Soft shading in corners and where things meet the floor."));
}

// LOCAL (ETM): volumes, in steps of 10
template <class S>
void AddVolumes(std::vector<Row>& rows, S& s) {
    if constexpr (requires { s.vol_master; }) {
        rows.push_back(launcher::Steps("Master volume", &s.vol_master, launcher::Range(0, 100, 10), launcher::Percent, "Overall loudness."));
        rows.push_back(launcher::Steps("Effects volume", &s.vol_effects, launcher::Range(0, 100, 10), launcher::Percent,
                                       "Gunfire, footsteps and other sound effects."));
        rows.push_back(launcher::Steps("Music and speech", &s.vol_streams, launcher::Range(0, 100, 10), launcher::Percent,
                                       "Music, voices and movie sound."));
    }
}

template <class S>
void PresetEffects(S& s, bool on, bool ultra) {
    if constexpr (requires { s.fx_colour_grade; }) SetEffect(s.fx_colour_grade, on, 100);
    if constexpr (requires { s.fx_antialiasing; }) SetEffect(s.fx_antialiasing, on, 100);
    if constexpr (requires { s.fx_sharpen; }) SetEffect(s.fx_sharpen, on, ultra ? 50 : 30);
    if constexpr (requires { s.fx_bloom; }) SetEffect(s.fx_bloom, ultra, 50);
    if constexpr (requires { s.fx_ssao; }) SetEffect(s.fx_ssao, ultra, 50);  // LOCAL (ETM): Ultra only until seen in play
}

template <class S>
bool SameEffects(const S& a, const S& b) {
    bool same = true;
    if constexpr (requires { a.fx_colour_grade; }) same &= a.fx_colour_grade == b.fx_colour_grade;
    if constexpr (requires { a.fx_antialiasing; }) same &= a.fx_antialiasing == b.fx_antialiasing;
    if constexpr (requires { a.fx_sharpen; }) same &= a.fx_sharpen == b.fx_sharpen;
    if constexpr (requires { a.fx_bloom; }) same &= a.fx_bloom == b.fx_bloom;
    if constexpr (requires { a.fx_ssao; }) same &= a.fx_ssao == b.fx_ssao;
    return same;
}

template <class S>
bool AnyEffect(const S& s) {
    bool any = false;
    if constexpr (requires { s.fx_colour_grade; }) any |= uint32_t(s.fx_colour_grade) != 0;
    if constexpr (requires { s.fx_antialiasing; }) any |= bool(s.fx_antialiasing);
    if constexpr (requires { s.fx_sharpen; }) any |= s.fx_sharpen != 0;
    if constexpr (requires { s.fx_bloom; }) any |= s.fx_bloom != 0;
    if constexpr (requires { s.fx_ssao; }) any |= s.fx_ssao != 0;
    return any;
}

// ---------------------------------------------------------------- the monitor

struct Monitor {
    uint32_t width = 1920, height = 1080, hz = 0;
    double ratio = 16.0 / 9;
    std::string kind = "16:9";  // "21:9 ultrawide" ...
    bool ultrawide = false, super = false;
};

Monitor ReadMonitor(HWND hwnd) {
    Monitor m;
#if defined(_WIN32)
    Mode d = Desktop();
    m.width = std::max(d.width, 1u);
    m.height = std::max(d.height, 1u);
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (GetMonitorInfoW(mon, &mi) && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) m.hz = dm.dmDisplayFrequency;
#else
    (void)hwnd;
    const launcher_host::Screen screen = launcher_host::ReadScreen();
    m.width = std::max(screen.width, 1u);
    m.height = std::max(screen.height, 1u);
    m.hz = screen.hz;
#endif
    m.ratio = double(m.width) / m.height;
    m.super = m.ratio >= 3.2;
    m.ultrawide = m.ratio >= 2.2;
    m.kind = m.super ? "32:9 super ultrawide" : m.ultrawide ? "21:9 ultrawide" : m.ratio >= 1.7 ? "16:9"
             : m.ratio >= 1.55 ? "16:10" : m.ratio >= 1.45 ? "3:2" : "4:3";
    return m;
}

Monitor g_monitor;

// ---------------------------------------------------------------- presets

enum Preset { Original, Remastered, Ultra, kPresets };
const char* kPresetNames[] = {"ORIGINAL", "REMASTERED", "ULTRA"};
const char* kPresetHelp[] = {
    "As on the Xbox: 480 lines, 16:9, the game's own camera and controls, no added effects.",
    "Sharp at your screen's resolution, ultrawide, free camera and movement, light picture polish.",
    "Everything up: 150% render resolution, all effects and motion blur. Needs a strong graphics card."};

// everything a preset sets; display mode, camera feel, intro, statistics and bug fixes stay the player's
struct Look {
    Settings s;
    bool ultrawide, cutscenes, camera, movement;
    uint32_t span;
};

Look Now() { return {Get(), F("ultrawide"), F("ultrawide_cutscenes"), F("free_camera"), F("free_movement"), V("hud_span")}; }

void Put(const Look& l) {
    Get() = l.s;
    F("ultrawide") = l.ultrawide;
    F("ultrawide_cutscenes") = l.cutscenes;
    F("free_camera") = l.camera;
    F("free_movement") = l.movement;
    V("hud_span") = l.span;
}

Look Make(Preset p) {
    Look l = Now();
    bool original = p == Original, ultra = p == Ultra;
    uint32_t height = std::max(Desktop().height, 480u);
    l.s.render_percent = original ? (480 * 100 + height / 2) / height : ultra ? 150 : 100;
    l.s.aniso = original ? 0 : 16;
    l.s.motion_blur = ultra;
    PresetEffects(l.s, !original, ultra);
    l.ultrawide = !original;
    l.cutscenes = false;
    l.camera = l.movement = !original;
    l.span = original ? 0 : g_monitor.super ? 290 : 100;
    return l;
}

bool Matches(Preset p) {
    Look a = Make(p), b = Now();
    return a.s.render_percent == b.s.render_percent && a.s.aniso == b.s.aniso && a.s.motion_blur == b.s.motion_blur &&
           SameEffects(a.s, b.s) && a.ultrawide == b.ultrawide && a.cutscenes == b.cutscenes && a.camera == b.camera &&
           a.movement == b.movement && a.span == b.span;
}

// ---------------------------------------------------------------- validation

// notes for the player; with fix, also corrects what the game cannot use
void Validate(bool fix, std::vector<std::string>& notes) {
    Settings& s = Get();
    auto note = [&](const char* t) { notes.push_back(t); };
    if (s.render_percent < 25 || s.render_percent > 200) {
        note("Render resolution is outside 25% to 200%: it will be limited.");
        if (fix) s.render_percent = std::clamp(s.render_percent, 25u, 200u);
    }
    if (s.fps_cap > kFpsCapRefresh && (s.fps_cap < 20 || s.fps_cap > 1000)) {
        note("Frame cap is not usable: it will be set to 60.");
        if (fix) s.fps_cap = 60;
    }
    if ((s.width == 0) != (s.height == 0)) {
        note("Output resolution has only one side set: the desktop mode will be used.");
        if (fix) s.width = s.height = 0;
    }
    if (s.width && s.height && (s.width < 640 || s.height < 480)) {
        note("Output resolution is under 640 x 480: the desktop mode will be used.");
        if (fix) s.width = s.height = 0;
    }
    if (s.aniso != 0 && s.aniso != 2 && s.aniso != 4 && s.aniso != 8 && s.aniso != 16) {
        note("Anisotropic filtering must be 0, 2, 4, 8 or 16.");
        if (fix) s.aniso = 16;
    }
    if (s.audio_output > audio::kOutputMono) {
        note("Audio output is unknown: Auto will be used.");
        if (fix) s.audio_output = audio::kOutputAuto;
    }
    if (V("camera_sensitivity") < 10 || V("camera_sensitivity") > 400) {
        note("Camera sensitivity is outside 10% to 400%: it will be limited.");
        if (fix) V("camera_sensitivity") = std::clamp(V("camera_sensitivity"), 10u, 400u);
    }
    if (V("hud_span") > 300) {
        note("HUD span is above 300%: it will be limited.");
        if (fix) V("hud_span") = 300;
    }
    if (F("free_movement") && !F("free_camera")) {
        note("Free movement needs the free camera: it will be turned on.");
        if (fix) F("free_camera") = true;
    }
    if (F("ultrawide_cutscenes") && !F("ultrawide")) {
        note("Ultrawide cutscenes need Ultrawide: they will be turned off.");
        if (fix) F("ultrawide_cutscenes") = false;
    }
    if (!F("ultrawide") && V("hud_span") != 0 && g_monitor.ultrawide) note("HUD span has no effect while Ultrawide is off.");
    if (!EffectsRenderer(s.renderer) && (s.motion_blur || AnyEffect(s)))
        note("Motion blur and the picture effects need Direct3D 12; this renderer ignores them.");
    double scale = s.render_percent / 100.0;
    if (double(g_monitor.width) * g_monitor.height * scale * scale > 30e6)
        note("This render resolution is very heavy: expect a slow frame rate on most graphics cards.");
    if (!F("bug_fixes")) note("Bug fixes are off: the original game's own bugs come back.");
    for (auto& v : launcher::Reg().validators) v(fix, notes);
}

// ---------------------------------------------------------------- pages

struct Page {
    std::string name;
    std::vector<Row> rows;
};

std::string Sized(uint32_t w, uint32_t h) { return std::to_string(w) + " x " + std::to_string(h); }

// the desktop's resolutions
std::vector<std::pair<uint32_t, uint32_t>> Modes() {
#if !defined(_WIN32)
    return launcher_host::Modes();
#else
    std::vector<std::pair<uint32_t, uint32_t>> m;
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    for (DWORD i = 0; EnumDisplaySettingsW(nullptr, i, &dm); i++)
        if (dm.dmPelsWidth >= 800 && dm.dmPelsHeight >= 600) m.emplace_back(dm.dmPelsWidth, dm.dmPelsHeight);
    std::sort(m.begin(), m.end(), [](auto& a, auto& b) { return a.first * a.second < b.first * b.second; });
    m.erase(std::unique(m.begin(), m.end()), m.end());
    return m;
#endif
}

bool g_credits = false;

// ---------------------------------------------------------------- the player's own controls (Gamepad, Keyboard & mouse)
// A row is one game button or action; its value is the button or key that does it. Accept on the row, then press the new
// one (Esc, or 8 seconds, cancels). The one that had it takes this one's old place, so nothing is left without a button.
struct Listen {
    int kind = 0;  // 1 gamepad, 2 keyboard and mouse
    int index = 0;
    bool armed = false;  // everything has been let go since the row was chosen
    double since = 0;
} g_listen;
bool g_ps_names = false;

const char* PadName(int i) {
    static const char* xbox[16] = {"D-pad up", "D-pad down", "D-pad left", "D-pad right", "Menu", "View", "L3", "R3",
                                   "A", "B", "X", "Y", "RB", "LB", "LT", "RT"};
    static const char* ps[16] = {"D-pad up", "D-pad down", "D-pad left", "D-pad right", "Options", "Create", "L3", "R3",
                                 "Cross", "Circle", "Square", "Triangle", "R1", "L1", "L2", "R2"};
    return (g_ps_names ? ps : xbox)[i & 15];
}
int PadTarget(int f) {
    const uint32_t b = etm_pad_bind[f];
    return b == 0 ? f : b == 17 ? -1 : int(b) - 1;
}
std::string PadRowValue(int t) {
    if (g_listen.kind == 1 && g_listen.index == t) return "Press a button...";
    for (int f = 0; f < 16; f++)
        if (PadTarget(f) == t) return PadName(f);
    return "None";
}
void PadSet(int t, int f) {  // the physical button f now does what the game's button t is
    const int tf = PadTarget(f);
    for (int g = 0; g < 16; g++)
        if (g != f && PadTarget(g) == t) etm_pad_bind[g] = tf < 0 ? 17u : uint32_t(tf) + 1;
    etm_pad_bind[f] = uint32_t(t) + 1;
    for (int i = 0; i < 16; i++)
        if (etm_pad_bind[i] == uint32_t(i) + 1) etm_pad_bind[i] = 0;
}

constexpr int kKeyDefault[16] = {'W', 'A', 'S', 'D', VK_LSHIFT, VK_LCONTROL, VK_SPACE, 'Q', 'E', 'F', 'G', 'V',
                                 VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_TAB};
int KeyVk(int i) { return etm_key_bind[i] ? int(etm_key_bind[i]) : kKeyDefault[i]; }
std::string VkName(int vk) {
    switch (vk) {
        case VK_LBUTTON: return "Left click";
        case VK_RBUTTON: return "Right click";
        case VK_MBUTTON: return "Middle click";
        case VK_XBUTTON1: return "Mouse button 4";
        case VK_XBUTTON2: return "Mouse button 5";
        case VK_LSHIFT: return "Left Shift";
        case VK_RSHIFT: return "Right Shift";
        case VK_LCONTROL: return "Left Ctrl";
        case VK_RCONTROL: return "Right Ctrl";
        case VK_SPACE: return "Space";
        case VK_TAB: return "Tab";
        case VK_RETURN: return "Enter";
        case VK_BACK: return "Backspace";
    }
#if !defined(_WIN32)
    return keys::Name(vk);
#else
    LONG scan = LONG(MapVirtualKeyW(UINT(vk), MAPVK_VK_TO_VSC)) << 16;
    if ((vk >= VK_PRIOR && vk <= VK_DOWN) || vk == VK_INSERT || vk == VK_DELETE) scan |= 1 << 24;  // the extended keys
    wchar_t w[64] = {};
    if (GetKeyNameTextW(scan, w, 64) > 0) {
        char u[128] = {};
        WideCharToMultiByte(CP_UTF8, 0, w, -1, u, sizeof(u), nullptr, nullptr);
        return u;
    }
    return "Key " + std::to_string(vk);
#endif
}
std::string KeyRowValue(int i) {
    if (g_listen.kind == 2 && g_listen.index == i) return "Press a key...";
    return VkName(KeyVk(i));
}
void KeySet(int i, int vk) {
    const int old = KeyVk(i);
    for (int j = 0; j < 16; j++)
        if (j != i && KeyVk(j) == vk) etm_key_bind[j] = uint32_t(old);
    etm_key_bind[i] = uint32_t(vk);
    for (int j = 0; j < 16; j++)
        if (int(etm_key_bind[j]) == kKeyDefault[j]) etm_key_bind[j] = 0;
}
bool KeyCanBind(int vk) {
    if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU || vk == VK_LWIN ||
        vk == VK_RWIN || vk == VK_ESCAPE || vk == VK_CAPITAL || vk == VK_NUMLOCK || vk == VK_SCROLL)
        return false;
    return !(vk >= VK_F1 && vk <= VK_F12);  // the host's own shortcuts
}

// held now on the keyboard (or a mouse button)
bool KeyHeld(int vk) {
#if defined(_WIN32)
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
#else
    return keys::Down(vk);
#endif
}

// one frame of listening: ends it when a button or key goes down
void PollListen(double now) {
    if (!g_listen.kind) return;
    if (g_listen.since == 0) g_listen.since = now;
    int found = -1;
    if (g_listen.kind == 1) {
        for (int port = 0; port < 4 && found < 0; port++) {
            input::Pad p = input::Poll(port);
            if (!p.connected) continue;
            for (int i = 0; i < 8 && found < 0; i++)
                if ((p.buttons >> i) & 1) found = i;
            for (int i = 0; i < 8 && found < 0; i++)
                if (p.analog[i] > 100) found = 8 + i;
        }
    } else {
        for (int vk = 1; vk < 255 && found < 0; vk++)
            if (KeyHeld(vk) && vk != VK_ESCAPE && KeyCanBind(vk)) found = vk;
    }
    if (found < 0) {
        g_listen.armed = true;
    } else if (g_listen.armed) {
        if (g_listen.kind == 1) PadSet(g_listen.index, found);
        else KeySet(g_listen.index, found);
        g_listen = Listen{};
        return;
    }
    if (KeyHeld(VK_ESCAPE) || now - g_listen.since > 8.0) g_listen = Listen{};
}

launcher::Row MakeBindRow(const char* label, const char* help, std::function<std::string()> show, std::function<void(int)> step) {
    launcher::Row r;
    r.label = label;
    r.help = help;
    r.show = std::move(show);
    r.step = [step](int dir) { if (dir > 0) step(dir); };
    return r;
}

std::vector<Page> Pages() {
    Settings& s = Get();
    using namespace launcher;
    std::vector<Page> pages{{"Display", {}}, {"Graphics", {}}, {"Controls", {}}, {"Gamepad", {}}, {"Keyboard", {}}, {"Audio", {}},
                            {"Game", {}},    {"Mods", {}},     {"Language", {}}, {"Saves", {}}, {"About", {}}};
    auto at = [&](const char* name) -> std::vector<Row>& {
        for (Page& p : pages)
            if (p.name == name) return p.rows;
        pages.insert(pages.end() - 1, Page{name, {}});
        return (pages.end() - 2)->rows;
    };

    {  // Display
        auto& d = at("Display");
        Row mode = Choice("Display mode", reinterpret_cast<uint32_t*>(&s.display_mode), {"Fullscreen", "Borderless", "Windowed"},
                          "Borderless fills the screen and switches away cleanly. Fullscreen takes the display over.");
#if defined(XBE_IOS)
        mode.visible = [] { return false; };  // the whole screen, always
#endif
        d.push_back(mode);
        static auto modes = Modes();
        Row res;
        res.label = "Output resolution";
        res.help = "Desktop uses your screen's own resolution. In Windowed mode this is the window's size.";
        res.show = [] { return Get().width && Get().height ? Sized(Get().width, Get().height) : std::string("Desktop"); };
        res.step = [](int dir) {
            Settings& s = Get();
            int n = int(modes.size()) + 1, cur = 0;  // 0 is the desktop
            for (int i = 0; i < int(modes.size()); i++)
                if (modes[i].first == s.width && modes[i].second == s.height) cur = i + 1;
            cur = (cur + n + dir) % n;
            s.width = cur ? modes[cur - 1].first : 0;
            s.height = cur ? modes[cur - 1].second : 0;
        };
#if defined(XBE_IOS)
        res.visible = [] { return false; };
#endif
        d.push_back(res);
        d.push_back(Steps("Render resolution", &s.render_percent, {25, 33, 44, 50, 67, 75, 100, 125, 150, 175, 200}, Percent,
                          "Percent of your screen's height. Above 100 is supersampling: smoother, and heavier."));
        d.push_back(Steps("Frame rate cap", &s.fps_cap, {0, kFpsCapRefresh, 30, 60, 90, 120, 144, 165, 240},
                          [](uint32_t v) {
                              return v == 0 ? std::string("Unlimited") : v == kFpsCapRefresh ? std::string("Monitor refresh")
                                                                                              : std::to_string(v) + " fps";
                          },
                          "The game's logic runs at 60. Monitor refresh matches your screen."));
        d.push_back(Toggle("VSync", &s.vsync, "Stops tearing."));
        d.push_back(ToggleKey("Ultrawide", "ultrawide", "Fills 21:9 and 32:9 screens with a wider view, not a stretch."));
        Row cut = ToggleKey("Ultrawide cutscenes", "ultrawide_cutscenes",
                            "In-engine cutscenes fill the screen too. You may see actors waiting off stage.");
        cut.visible = [] { return F("ultrawide"); };
        d.push_back(cut);
        Row fill = ToggleKey("Movie side fill", "movie_fill",
                             "Films keep their shape; the screen sides get a dimmed copy of the picture instead of black bars.");
        fill.visible = [] { return F("ultrawide"); };
        d.push_back(fill);
        Row span = StepsKey("HUD span", "hud_span", Range(0, 300, 10), Percent,
                            "0 keeps the HUD in the 16:9 centre, 100 reaches the 21:9 edges, 290 the 32:9 edges.");
        span.visible = [] { return F("ultrawide"); };
        d.push_back(span);
    }
    {  // Graphics
        auto& g = at("Graphics");
#if defined(_WIN32)
        g.push_back(Choice("Renderer", reinterpret_cast<uint32_t*>(&s.renderer), {"Direct3D 11", "Direct3D 12", "Vulkan"},
                           "Direct3D 12 has every effect. One that fails to start gives way to the others."));
#else
        g.push_back(Info("Renderer", [] { return std::string("Metal (MoltenVK)"); },
                         "Vulkan on Apple's Metal, with every effect."));
#endif
        g.push_back(Steps("Anisotropic filtering", &s.aniso, {0, 2, 4, 8, 16},
                          [](uint32_t v) { return v ? std::to_string(v) + "x" : std::string("Game"); },
                          "Keeps floors and walls sharp at an angle."));
        g.push_back(Toggle("Motion blur", &s.motion_blur, "Camera motion blur." XBE_ONLY_D3D12 " F2 switches it in game."));
        AddEffects(g, s);
    }
    {  // Gamepad and Keyboard & mouse: the player's own buttons (core/input.cpp, keyboard.cpp)
        auto& g = at("Gamepad");
        static const char* kLabel[16] = {"D-pad up (Up)", "D-pad down (Down)", "D-pad left (Left)", "D-pad right (Right)",
                                         "Menu / Options (Start)", "View / Create (Back)", "Left stick click (L3)",
                                         "Right stick click (R3)", "A / Cross", "B / Circle", "X / Square", "Y / Triangle",
                                         "RB / R1", "LB / L1", "LT / L2", "RT / R2"};
        static const int kOrder[16] = {8, 9, 10, 11, 12, 13, 14, 15, 0, 1, 2, 3, 4, 5, 6, 7};
        for (int k = 0; k < 16; k++) {
            const int t = kOrder[k];
            g.push_back(MakeBindRow(kLabel[t],
                                      "Press Accept, then the button on your controller that should act as this game button. "
                                      "Esc cancels. Sticks stay as they are.",
                                      [t] { return PadRowValue(t); }, [t](int) { g_listen = Listen{1, t, false, 0}; }));
        }
        g.push_back(Action("Reset gamepad buttons", "Reset",
                           [] { for (uint32_t& b : etm_pad_bind) b = 0; },
                           "Puts every button back where the game has it."));
        auto& kb = at("Keyboard");
        static const char* kAct[16] = {"Move forward", "Move left", "Move back", "Move right", "Focus (bullet time)", "Walk",
                                       "Jump", "Punch", "Kick", "Action", "Secondary weapon", "First person", "Fire",
                                       "Target (hold)", "Throw", "Weapons menu"};
        for (int i = 0; i < 16; i++)
            kb.push_back(MakeBindRow(kAct[i],
                                       "Press Accept, then the key or mouse button for this. Esc cancels. "
                                       "The mouse moves the camera; the wheel changes weapon.",
                                       [i] { return KeyRowValue(i); }, [i](int) { g_listen = Listen{2, i, false, 0}; }));
        kb.push_back(Action("Reset keys", "Reset", [] { for (uint32_t& b : etm_key_bind) b = 0; },
                            "Puts every key back where it was."));
    }
    {  // Mods: what goes past the original game; the cheats add themselves below these (src/game/cheats.cpp)
        auto& m = at("Mods");
        Row fg = Toggle("Frame generation", &s.frame_generation,
                        "Draws extra pictures between the game's own, up to your screen's refresh rate. Adds a little input delay. "
                        "F3 switches it in game.");
        fg.visible = [] { return EffectsRenderer(Get().renderer); };
        m.push_back(fg);
        m.push_back(Choice("On-screen stats", &s.stats_overlay, {"Off", "FPS", "Full"},
                           "A frame rate counter, or the full statistics, in the corner of the picture. F4 switches it in game."));
        m.push_back(Toggle("HD textures", &s.custom_textures,
                           "Uses images from textures\\replacement beside the game in place of the game's own."));
        m.push_back(Action("Texture mods folder", "Open",
                           [] {
                               std::filesystem::path dir = ExeDir() / "textures" / "replacement";
                               std::error_code ec;
                               std::filesystem::create_directories(dir, ec);
#if defined(_WIN32)
                               ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#else
                               launcher_host::OpenFolder(dir);
#endif
                           },
                           "Put texture packs for the game in this folder: images named like the ones in textures\\dumps."));
    }
    {  // Controls
        auto& c = at("Controls");
        c.push_back(ToggleKey("Free camera", "free_camera", "Third-person camera on the right stick."));
        c.push_back(ToggleKey("Free movement", "free_movement", "Left stick moves relative to the camera. Needs free camera."));
        c.push_back(StepsKey("Camera sensitivity", "camera_sensitivity", Range(10, 400, 10), Percent, "How fast the camera turns."));
        c.push_back(ToggleKey("Invert look X", "invert_look_x", "Left and right swapped."));
        c.push_back(ToggleKey("Invert look Y", "invert_look_y", "Up and down swapped."));
        c.push_back(ToggleKey("Adaptive triggers", "pad_adaptive_triggers",
                              "DualSense: the right trigger clicks like a weapon. Read when the pad is plugged in."));
        // LOCAL (ETM): 2 = combat layout (core/input.cpp LoadRemap); ETM_PAD_REMAP overrides both
        c.push_back(StepsKey("Back paddles", "pad_paddles", {0, 1, 2},
                             [](uint32_t v) { return std::string(v == 2 ? "Combat" : v ? "A X Y B" : "Off"); },
                             "Edge/Elite back buttons. A X Y B: right back A, left back X, right Fn Y, left Fn B. "
                             "Combat: jump, focus, first person, throw."));
    }
    {  // Audio
        auto& a = at("Audio");
        AddVolumes(a, s);
        Row music = Toggle("Launcher music", &s.launcher_music, "The music on this screen. M or Square (X on Xbox) mutes it too.");
        music.visible = [] { return launcher::HaveMusic(); };
        a.push_back(music);
        a.push_back(Choice("Speakers", &s.audio_output, {"Auto", "Stereo", "Surround", "Mono"},
                           "Auto follows your Windows speaker setup. Surround needs a 5.1 or 7.1 output."));
    }
    {  // Game
        auto& g = at("Game");
        g.push_back(ToggleKey("Skip intro", "skip_intro", "Goes past the start-up logos."));
        g.push_back(ToggleKey("Bug fixes", "bug_fixes", "Fixes for the original game's own bugs. Leave on to play."));
        g.push_back(ToggleKey("Achievements", "achievements", "Tracks your progress and shows a pop-up when you earn one."));
        Row title = Toggle("Title bar statistics", &s.title_stats, "FPS and frame times in the window title.");
#if defined(XBE_IOS)
        title.visible = [] { return false; };  // no title bar
#endif
        g.push_back(title);
    }
    {  // Saves and extras
        auto& e = at("Saves");
#if defined(_WIN32)
        e.push_back(Action("Game folder", "Open", [] { ShellExecuteW(nullptr, L"open", ExeDir().c_str(), nullptr, nullptr, SW_SHOWNORMAL); },
                           "Opens the folder with the game, settings.toml and the logs."));
#else
        e.push_back(Action("Game folder", "Open", [] { launcher_host::OpenFolder(ExeDir()); },
                           "Opens the folder with the game, settings.toml, the saves and the logs."));
#endif
        e.push_back(Toggle("Dump textures", &s.dump_textures, "Saves each texture once to textures\\dumps, for making replacements."));
        e.push_back(Choice("Dump format", &s.texture_dump_format, {"PNG", "DDS"}, "File type for dumped textures."));
        e.push_back(Info("Co-op host", [] { return Get().join_ip.empty() ? std::string("Search the network") : Get().join_ip; },
                         "System link also asks this address. Set join_ip in settings.toml to change it."));
    }
    {  // About
        auto& a = at("About");
        a.push_back(Info("Version", [] { return std::string(kVersion); }, "Enter the Matrix Remastered."));
        a.push_back(Info("Monitor",
                         [] {
                             std::string t = Sized(g_monitor.width, g_monitor.height);
                             if (g_monitor.hz) t += "  " + std::to_string(g_monitor.hz) + " Hz";
                             return t;
                         },
                         "The screen the game opens on."));
        a.push_back(Info("Shape", [] { return g_monitor.kind; }, "Ultrawide is detected from the screen's shape."));
        a.push_back(Action("Credits", "Show", [] { g_credits = true; }, "Who made what this is built on."));
    }
    // rows from the rest of the port
    for (auto& [page, row] : launcher::Reg().rows) at(page.c_str()).push_back(row);
    pages.erase(std::remove_if(pages.begin(), pages.end(), [](const Page& p) { return p.rows.empty(); }), pages.end());
    return pages;
}

void ResetAll() {
    Settings& s = Get();
    Put(Make(Remastered));
    s.display_mode = DisplayMode::Borderless;
    s.width = s.height = 0;
    s.vsync = s.title_stats = true;
    s.frame_generation = false;
    s.stats_overlay = 0;
    s.launcher_music = true;
    s.fps_cap = 60;
    s.renderer = DefaultRenderer();
    s.custom_textures = true;
    s.dump_textures = false;
    s.texture_dump_format = 0;
    s.audio_output = audio::kOutputAuto;
    if constexpr (requires { s.vol_master; }) s.vol_master = s.vol_effects = s.vol_streams = 100;
    V("camera_sensitivity") = 100;
    F("invert_look_x") = F("invert_look_y") = false;
    F("skip_intro") = F("bug_fixes") = true;
    for (auto& r : launcher::Reg().resetters) r();
}

// what a preset would change: every row's value before and after, then back
std::string PresetDiff(std::vector<Page>& pages, Preset p) {
    Look now = Now();
    std::vector<std::pair<Row*, std::string>> before;
    for (Page& pg : pages)
        for (Row& r : pg.rows)
            if (!r.info && !r.action) before.emplace_back(&r, r.show());
    Put(Make(p));
    std::string out;
    int count = 0;
    for (auto& [r, was] : before) {
        std::string is = r->show();
        if (is == was) continue;
        if (count++ < 5) out += std::string(out.empty() ? "" : ";  ") + r->label + " " + was + " > " + is;
    }
    Put(now);
    if (!count) return "Nothing changes: these are your settings already.";
    if (count > 5) out += ";  and " + std::to_string(count - 5) + " more";
    return "Changes: " + out;
}

// ---------------------------------------------------------------- window

#if defined(_WIN32)
struct Gfx {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGISwapChain> chain;
    ComPtr<ID3D11RenderTargetView> target;

    void MakeTarget() {
        ComPtr<ID3D11Texture2D> back;
        if (SUCCEEDED(chain->GetBuffer(0, IID_PPV_ARGS(&back)))) device->CreateRenderTargetView(back.Get(), nullptr, &target);
    }
    bool Create(HWND hwnd) {
        DXGI_SWAP_CHAIN_DESC d{};
        d.BufferCount = 2;
        d.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.OutputWindow = hwnd;
        d.SampleDesc.Count = 1;
        d.Windowed = TRUE;
        for (D3D_DRIVER_TYPE type : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP})
            if (SUCCEEDED(D3D11CreateDeviceAndSwapChain(nullptr, type, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d,
                                                        &chain, &device, nullptr, &context))) {
                MakeTarget();
                return true;
            }
        return false;
    }
};

// LOCAL (ETM): ETM_LAUNCHER_SHOT=<dir> self-capture (PrintWindow gives white on a D3D11 window). Reads the back buffer
// after drawing and before Present (the swap chain discards it on Present) and writes a PNG through WIC.
bool SaveBackBuffer(Gfx& gfx, const std::filesystem::path& file) {
    ComPtr<ID3D11Texture2D> back, staging;
    if (FAILED(gfx.chain->GetBuffer(0, IID_PPV_ARGS(&back)))) return false;
    D3D11_TEXTURE2D_DESC d{};
    back->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    if (FAILED(gfx.device->CreateTexture2D(&d, nullptr, &staging))) return false;
    gfx.context->CopyResource(staging.Get(), back.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(gfx.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
    std::vector<uint8_t> bgra(size_t(d.Width) * d.Height * 4);
    for (UINT y = 0; y < d.Height; y++) {
        const uint8_t* src = static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch;
        uint8_t* dst = bgra.data() + size_t(y) * d.Width * 4;
        for (UINT x = 0; x < d.Width; x++) {  // R8G8B8A8 -> BGRA, opaque
            dst[x * 4 + 0] = src[x * 4 + 2];
            dst[x * 4 + 1] = src[x * 4 + 1];
            dst[x * 4 + 2] = src[x * 4 + 0];
            dst[x * 4 + 3] = 255;
        }
    }
    gfx.context->Unmap(staging.Get(), 0);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> frame;
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    bool ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
              SUCCEEDED(wic->CreateStream(&stream)) &&
              SUCCEEDED(stream->InitializeFromFilename(file.c_str(), GENERIC_WRITE)) &&
              SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
              SUCCEEDED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
              SUCCEEDED(enc->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr)) &&
              SUCCEEDED(frame->SetSize(d.Width, d.Height)) && SUCCEEDED(frame->SetPixelFormat(&fmt)) &&
              fmt == GUID_WICPixelFormat32bppBGRA &&
              SUCCEEDED(frame->WritePixels(d.Height, d.Width * 4, UINT(bgra.size()), bgra.data())) &&
              SUCCEEDED(frame->Commit()) && SUCCEEDED(enc->Commit());
    return ok;
}

Gfx* g_gfx = nullptr;
bool g_close = false;

std::wstring g_dropped;       // LOCAL (ETM): a file dropped on the launcher, taken by the main loop
#else
bool g_close = false;
std::filesystem::path g_dropped;  // Apple: a file picked or dropped, taken by the main loop
#endif
GameProbe g_game;             // what the game search finds now

// the Load the game file window (its work: game_setup.cpp)
struct SetupWindow {
    bool open = false;
    bool was_busy = false;
    bool play_after = false;  // opened by Play: start the game once ready
    int focus = 0;
    std::string note;         // before anything was chosen
} g_setup;

void ChooseGameFile(const std::filesystem::path& path) {
    g_setup.open = g_setup.was_busy = true;
    g_setup.note.clear();
    setup::Choose(path);
}

#if !defined(_WIN32)
// the system's picker; the choice comes back through the main loop
void PickGameFile() {
    launcher_host::PickGameFile([](std::filesystem::path p) { g_dropped = std::move(p); });
}
#else
void PickGameFile(HWND owner) {
    wchar_t file[MAX_PATH * 2] = {};
    OPENFILENAMEW ofn{sizeof(ofn)};
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"Xbox disc image (*.iso)\0*.iso\0Extracted game (default.xbe)\0default.xbe\0All files\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH * 2;
    ofn.lpstrTitle = L"Choose Enter the Matrix (Xbox, USA, Rev 1)";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER;
    if (GetOpenFileNameW(&ofn)) ChooseGameFile(file);
}

LRESULT CALLBACK LauncherProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (ImGui::GetCurrentContext() && ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp)) return 1;
    if (msg == WM_CLOSE) {
        g_close = true;
        return 0;
    }
    if (msg == WM_DROPFILES) {  // LOCAL (ETM): a disc image dropped on the launcher
        wchar_t path[MAX_PATH * 2] = {};
        if (DragQueryFileW(reinterpret_cast<HDROP>(wp), 0, path, MAX_PATH * 2)) g_dropped = path;
        DragFinish(reinterpret_cast<HDROP>(wp));
        return 0;
    }
    if (msg == WM_SYSKEYDOWN && wp == VK_RETURN) {  // LOCAL (ETM): Alt+Enter
        if (!(lp & (1 << 30))) ShowWindow(hwnd, IsZoomed(hwnd) ? SW_RESTORE : SW_SHOWMAXIMIZED);
        return 0;
    }
    if (msg == WM_SYSCHAR && wp == VK_RETURN) return 0;  // no beep
    if (msg == WM_SIZE && g_gfx && g_gfx->chain && wp != SIZE_MINIMIZED) {
        g_gfx->target.Reset();
        g_gfx->chain->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, 0);
        g_gfx->MakeTarget();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ShowWindow's first call is overridden by the process's start-up information (the shortcut or the parent asked for a
// normal window): the likely cause of the launcher coming up at half the screen. Place it as maximised explicitly instead.
void Maximise(HWND hwnd) {
    WINDOWPLACEMENT wp{sizeof(wp)};
    GetWindowPlacement(hwnd, &wp);
    wp.showCmd = SW_SHOWMAXIMIZED;
    SetWindowPlacement(hwnd, &wp);
    ShowWindow(hwnd, SW_SHOWMAXIMIZED);
    if (!IsZoomed(hwnd)) {  // still not: fill the monitor's work area by hand
        MONITORINFO mi{sizeof(mi)};
        if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi))
            SetWindowPos(hwnd, nullptr, mi.rcWork.left, mi.rcWork.top, mi.rcWork.right - mi.rcWork.left,
                         mi.rcWork.bottom - mi.rcWork.top, SWP_NOZORDER | SWP_SHOWWINDOW);
    }
}

// after Play: once the game's window is up, bring it to the front with the keyboard focus
void FocusGameLater() {
    const char* off = std::getenv("ETM_LAUNCHER_FOCUS");
    if (off && !std::strcmp(off, "0")) return;
    std::thread([] {
        for (int i = 0; i < 1200; i++) {  // up to 2 minutes (the splash, a game build)
            Sleep(100);
            HWND w = static_cast<HWND>(Window());
            if (!w || !IsWindow(w) || !IsWindowVisible(w)) continue;
            Sleep(400);
            for (int tries = 0; tries < 2; tries++) {
                AllowSetForegroundWindow(GetCurrentProcessId());
                keybd_event(VK_MENU, 0, 0, 0);  // the Alt press lets SetForegroundWindow through
                keybd_event(VK_MENU, 0, KEYEVENTF_KEYUP, 0);
                SetForegroundWindow(w);
                BringWindowToTop(w);
                Sleep(1200);
            }
            return;
        }
    }).detach();
}
#endif

// ---------------------------------------------------------------- input

enum : uint32_t {
    kUp = 1, kDown = 2, kLeft = 4, kRight = 8, kAccept = 16, kBack = 32, kPrev = 64, kNext = 128, kStart = 256, kMusic = 512, kPreset = 1024
};

// held on any controller (the left stick counting as the d-pad), and on the keyboard while the window has focus
bool pad_family_ok(int family) { return family != 0; }

uint32_t Held(int& family, bool keyboard) {
    uint32_t held = 0;
    for (int port = 0; port < 4; port++) {
        input::Pad p = input::Poll(port);
        if (!p.connected) continue;
        if (!family) family = input::Family(port);
        if ((p.buttons & 1) || p.ly > 18000) held |= kUp;
        if ((p.buttons & 2) || p.ly < -18000) held |= kDown;
        if ((p.buttons & 4) || p.lx < -18000) held |= kLeft;
        if ((p.buttons & 8) || p.lx > 18000) held |= kRight;
        if (p.buttons & 16) held |= kStart;
        if (p.analog[0] > 100) held |= kAccept;
        if (p.analog[1] > 100) held |= kBack;
        if (p.analog[2] > 100) held |= kMusic;  // X, Square
        if (p.analog[3] > 100) held |= kPreset;  // Y, Triangle: the next look, from anywhere
        if (p.analog[5] > 100 || p.analog[6] > 100) held |= kPrev;
        if (p.analog[4] > 100 || p.analog[7] > 100) held |= kNext;
    }
    if (keyboard) {
        auto key = [](int vk) { return KeyHeld(vk); };
        if (key(VK_UP)) held |= kUp;
        if (key(VK_DOWN)) held |= kDown;
        if (key(VK_LEFT)) held |= kLeft;
        if (key(VK_RIGHT)) held |= kRight;
        if ((key(VK_RETURN) && !key(VK_MENU)) || key(VK_SPACE)) held |= kAccept;
        if (key(VK_ESCAPE) || key(VK_BACK)) held |= kBack;
        if (key(VK_PRIOR) || key('Q')) held |= kPrev;
        if (key(VK_NEXT) || key('E')) held |= kNext;
        if (key('M')) held |= kMusic;
        if (key('R')) held |= kPreset;
        if (key('P') || key(VK_F5)) held |= kStart;
    }
    return held;
}

// new presses, directions repeating while held
uint32_t Pressed(uint32_t held, uint32_t& before, double now, double& repeat) {
    uint32_t pressed = held & ~before;
    uint32_t dirs = held & (kUp | kDown | kLeft | kRight);
    if (pressed & dirs) repeat = now + 0.35;
    else if (dirs && now >= repeat) {
        pressed |= dirs;
        repeat = now + 0.11;
    }
    before = held;
    return pressed;
}

// ---------------------------------------------------------------- drawing

constexpr ImU32 kWhite = IM_COL32(236, 240, 236, 255), kGrey = IM_COL32(150, 160, 152, 255),
                kGreen = IM_COL32(70, 240, 120, 255), kDeep = IM_COL32(28, 70, 42, 255),
                kPanel = IM_COL32(10, 15, 12, 232), kButton = IM_COL32(24, 31, 27, 255),
                kLine = IM_COL32(52, 64, 56, 255), kAmber = IM_COL32(255, 196, 80, 255),
                kInk = IM_COL32(5, 12, 7, 255);

// the page is laid out on 1920 x 1080 and scaled into the window
struct Canvas {
    ImDrawList* dl;
    ImFont *bold, *mono;
    float s;
    ImVec2 o;

    ImVec2 P(float x, float y) const { return {o.x + x * s, o.y + y * s}; }
    void Box(float x, float y, float w, float h, ImU32 fill, ImU32 edge = 0, float round = 8) const {
        dl->AddRectFilled(P(x, y), P(x + w, y + h), fill, round * s);
        if (edge) dl->AddRect(P(x, y), P(x + w, y + h), edge, round * s, 0, std::max(1.0f, 2 * s));
    }
    float Width(const char* t, float size) const { return bold->CalcTextSizeA(size, 1e6f, 0, t).x; }
    void Text(float x, float y, float size, ImU32 c, const char* t, float wrap = 0) const {
        dl->AddText(bold, size * s, P(x, y), c, t, nullptr, wrap * s);
    }
    void Glow(float x, float y, float size, ImU32 c, const char* t) const {  // a soft green halo, then the text
        for (int dx = -2; dx <= 2; dx += 2)
            for (int dy = -2; dy <= 2; dy += 2)
                if (dx || dy) Text(x + dx, y + dy, size, IM_COL32(40, 220, 90, 38), t);
        Text(x, y, size, c, t);
    }
    void Centre(float x, float y, float size, ImU32 c, const char* t) const { Text(x - Width(t, size) / 2, y, size, c, t); }
    void Right(float x, float y, float size, ImU32 c, const char* t) const { Text(x - Width(t, size), y, size, c, t); }
    bool Over(float x, float y, float w, float h) const { return ImGui::IsMouseHoveringRect(P(x, y), P(x + w, y + h), false); }
    void Button(float x, float y, float w, float h, const char* label, bool focus, bool lit = false, float size = 30) const {
        Box(x, y, w, h, focus ? kGreen : lit ? IM_COL32(18, 72, 40, 255) : kButton, lit ? kGreen : kLine);
        dl->AddRectFilled(P(x, y + 4), P(x + 6, y + h - 4), focus ? kInk : kGreen, 3 * s);
        dl->AddRectFilled(P(x + w - 6, y + 4), P(x + w, y + h - 4), focus ? kInk : kGreen, 3 * s);
        Centre(x + w / 2, y + (h - size) / 2, size, focus ? kInk : lit ? kGreen : kWhite, label);
    }
    // a pad button chip and what it does; returns the width used
    float Prompt(float x, float y, const char* chip, const char* what, float sz = 19) const {
        float cw = Width(chip, sz) + 16;
        Box(x, y, cw, sz + 11, kButton, kGreen, (sz + 11) / 2);
        Centre(x + cw / 2, y + 4, sz, kWhite, chip);
        Text(x + cw + 6, y + 4, sz, kGrey, what);
        return PromptWidth(chip, what, sz);
    }
    float PromptWidth(const char* chip, const char* what, float sz = 19) const { return Width(chip, sz) + 16 + 6 + Width(what, sz) + 16; }
    // falling code, the centre art: made here from plain characters
    void Rain(float x, float y, float w, float h, double t, float strength = 1) const {
        static const char glyphs[] = "0123456789ABCDEFGHJKLMNPRSTUVXYZ<>[]{}+-=*/\\|:;#$%&";
        constexpr int kCount = int(sizeof(glyphs) - 1);
        dl->PushClipRect(P(x, y), P(x + w, y + h), true);
        dl->AddRectFilled(P(x, y), P(x + w, y + h), IM_COL32(2, 8, 4, 255));
        for (int col = 0; col < int(w / 22); col++) {
            uint32_t seed = uint32_t(col) * 2654435761u;
            float speed = 5.0f + float(seed >> 8 & 15);
            int length = 8 + int(seed >> 16 & 15), rows = int(h / 24) + 1;
            int head = int(std::fmod(t * speed + double(seed % 97), double(rows + length)));
            for (int i = 0; i < length; i++) {
                int row = head - i;
                if (row < 0 || row >= rows) continue;
                uint32_t pick = (seed + uint32_t(row) * 40503u + uint32_t(t * 3 + row % 5)) % kCount;
                char g[2] = {glyphs[pick], 0};
                int a = int((220 - 200 * i / length) * strength);
                dl->AddText(mono, 22 * s, P(x + 6 + col * 22.0f, y + row * 24.0f),
                            i ? IM_COL32(40, 220, 90, a) : IM_COL32(210, 255, 220, int(255 * strength)), g);
            }
        }
        dl->PopClipRect();
    }
};

// LOCAL (ETM): the loading screen before the launcher, as the Shinobi port's: thin bars rising like a rev counter's, the
// last few hot, filling in steps, over the falling code. k: 0 to 1
void DrawBoot(const Canvas& c_in, ImVec2 size, double now, float k) {
    Canvas c = c_in;
    c.o.x = 0;  // the bar sits at the real left edge of the screen, not of the 16:9 area
    c.dl->AddRectFilled({0, 0}, size, IM_COL32(1, 4, 2, 255));
    Canvas full = c;  // the code fills the window, whatever its shape
    full.o = {0, 0};
    full.Rain(0, 0, size.x / c.s, size.y / c.s, now, 0.34f);
    const float x = 100, w = 520, base = 930, tall = 82;  // small, bottom left
    c.dl->AddRectFilled(c.P(x - 40, 790), c.P(x + w + 40, 1030), IM_COL32(1, 5, 3, 205), 12 * c.s);
    c.dl->AddRect(c.P(x - 40, 790), c.P(x + w + 40, 1030), IM_COL32(40, 120, 66, 150), 12 * c.s, 0, std::max(1.0f, 1.5f * c.s));
    const float eased = 1 - std::pow(1 - std::clamp(k, 0.0f, 1.0f), 1.6f);
    constexpr int kBars = 28, kHot = 4;
    const int lit = k >= 1 ? kBars : int(eased * kBars + 0.0001f);
    std::string word = "LOADING" + std::string(1 + int(now * 3) % 3, '.');
    c.Glow(x, 806, 26, kWhite, word.c_str());
    char pct[16];
    std::snprintf(pct, sizeof pct, "%d%%", int(eased * 100 + 0.5f));
    c.Glow(x + w - c.Width(pct, 26), 806, 26, kGreen, pct);
    const float step = w / kBars;
    for (int i = 0; i < kBars; i++) {
        const float h = tall * (0.28f + 0.72f * std::pow(float(i) / (kBars - 1), 1.3f));
        const bool hot = i >= kBars - kHot;
        const ImU32 on = hot ? IM_COL32(214, 255, 120, 255) : IM_COL32(60, 230, 110, 255);
        if (i < lit) c.dl->AddRectFilled(c.P(x + i * step - 2, base - h - 2), c.P(x + (i + 0.62f) * step + 2, base + 2), (on & 0x00FFFFFF) | 0x30000000, 3 * c.s);
        c.dl->AddRectFilled(c.P(x + i * step, base - h), c.P(x + (i + 0.62f) * step, base), i < lit ? on : IM_COL32(22, 46, 30, 255), 2 * c.s);
    }
    // a bright sweep running over the lit bars, and a thin progress line with a glowing head
    {
        const float sweep = std::fmod(float(now) * 0.9f, 1.4f) - 0.2f;
        for (int i = 0; i < lit; i++) {
            const float d = std::fabs(float(i) / kBars - sweep * float(lit) / kBars);
            const float a = std::clamp(1 - d * 9, 0.0f, 1.0f);
            if (a <= 0) continue;
            const float h = tall * (0.28f + 0.72f * std::pow(float(i) / (kBars - 1), 1.3f));
            c.dl->AddRectFilled(c.P(x + i * step, base - h), c.P(x + (i + 0.62f) * step, base),
                                IM_COL32(235, 255, 235, int(150 * a)), 2 * c.s);
        }
        const float lx = x + w * std::min(eased, 1.0f);
        c.dl->AddRectFilled(c.P(x, 954), c.P(x + w, 956), IM_COL32(22, 46, 30, 255), 1.5f * c.s);
        c.dl->AddRectFilled(c.P(x, 954), c.P(lx, 956), kGreen, 1.5f * c.s);
        for (int g = 1; g <= 4; g++)
            c.dl->AddCircleFilled(c.P(lx, 955), (2.0f + 3.0f * g) * c.s, IM_COL32(60, 255, 120, 22), 24);
        c.dl->AddCircleFilled(c.P(lx, 955), 3.5f * c.s, IM_COL32(230, 255, 230, 255), 16);
    }
    // corner brackets round the panel
    {
        const ImU32 col = IM_COL32(60, 230, 110, 220);
        const float l = 22, t = std::max(2.0f, 2.5f * c.s);
        const float x0 = x - 40, x1 = x + w + 40, y0 = 790, y1 = 1030;
        for (int sx = 0; sx < 2; sx++)
            for (int sy = 0; sy < 2; sy++) {
                const float px = sx ? x1 : x0, py = sy ? y1 : y0, dx = sx ? -l : l, dy = sy ? -l : l;
                c.dl->AddLine(c.P(px, py), c.P(px + dx, py), col, t);
                c.dl->AddLine(c.P(px, py), c.P(px, py + dy), col, t);
            }
    }
    const char* scale[] = {"0", "25", "50", "75", "100"};
    for (int i = 0; i < 5; i++) c.Text(x + (w - c.Width(scale[i], 14)) * i / 4, 934, 14, kGrey, scale[i]);
    {
        const char* title = "ENTER THE MATRIX  \xC2\xB7  REMASTERED";
        const int total = int(std::strlen(title));
        const int shown = std::min(total, int(std::max(0.0f, k) * 3.2f * total));
        std::string part(title, size_t(std::min(shown, total)));
        // never cut a two-byte character in half
        while (!part.empty() && (static_cast<unsigned char>(part.back()) & 0xC0) == 0x80) part.pop_back();
        const float full = c.Width(title, 20);
        c.Glow(x + w / 2 - full / 2, 966, 20, kWhite, part.c_str());
        if (shown < total) c.dl->AddRectFilled(c.P(x + w / 2 - full / 2 + c.Width(part.c_str(), 20) + 3, 968), c.P(x + w / 2 - full / 2 + c.Width(part.c_str(), 20) + 11, 988), kGreen);
    }
    c.Text(x, 998, 14, kGrey, "DEVELOPED BY TWILIGHT ORCHARD");
    c.Right(x + w, 998, 14, kGrey, "THEREALAFSAN");
}

// LOCAL (ETM): the Load the game file window: which disc, then the three steps with their bars, then the buttons.
// Returns the button pressed: 0 choose, 1 check, 2 close or play, 3 cancel, -1 none
int DrawSetup(const Canvas& c, ImVec2 size, double now, const setup::Snapshot& st, uint32_t press, bool click, bool moved, bool pad, bool ps) {
    c.dl->AddRectFilled({0, 0}, size, IM_COL32(0, 0, 0, 215));
    const float x = 410, y = 110, w = 1100, h = 860;
    c.Box(x, y, w, h, IM_COL32(10, 15, 12, 252), kGreen);
    c.Glow(x + 50, y + 34, 44, kWhite, "LOAD THE GAME FILE");

    // the one disc that works
    c.Box(x + 50, y + 104, w - 100, 148, IM_COL32(6, 10, 8, 255), kLine);
    c.Text(x + 74, y + 118, 20, kGreen, "THE FILE YOU NEED");
    c.Text(x + 74, y + 144, 30, kWhite, "Enter the Matrix, original Xbox, USA version (Rev 1)");
    c.Text(x + 74, y + 184, 21, kGrey,
           "A disc image (.iso) of your own disc, about 5.2 GB. The PlayStation 2, GameCube and PC versions do not work, and "
           "neither do other Xbox regions.", w - 150);

    auto step = [&](float sy, const char* number, const char* name, const setup::Line& line, const char* idle, bool bar) {
        using setup::Mark;
        const ImU32 col = line.mark == Mark::Done ? kGreen : line.mark == Mark::Failed ? kAmber : line.mark == Mark::Running ? kWhite : kGrey;
        c.dl->AddCircleFilled(c.P(x + 74, sy + 22), 22 * c.s, line.mark == Mark::Done ? kGreen : kButton, 32);
        c.dl->AddCircle(c.P(x + 74, sy + 22), 22 * c.s, col, 32, std::max(1.0f, 2 * c.s));
        if (line.mark == Mark::Done) {  // a tick
            const ImVec2 t[3] = {c.P(x + 64, sy + 23), c.P(x + 71, sy + 30), c.P(x + 85, sy + 14)};
            c.dl->AddPolyline(t, 3, kInk, 0, std::max(2.0f, 4 * c.s));
        } else {
            c.Centre(x + 74, sy + 9, 26, col, line.mark == Mark::Failed ? "!" : number);
        }
        c.Text(x + 116, sy, 26, kWhite, name);
        if (bar && line.mark == Mark::Running) {
            char pct[8];
            std::snprintf(pct, sizeof pct, "%d%%", int(line.fraction * 100));
            c.Right(x + w - 50, sy, 26, kGreen, pct);
        }
        float ty = sy + 32;
        if (bar) {
            const float bx = x + 116, bw = w - 166;
            c.Box(bx, sy + 36, bw, 16, kButton, kLine, 8);
            const float f = line.mark == Mark::Done ? 1 : std::clamp(line.fraction, 0.0f, 1.0f);
            if (f > 0.015f) c.Box(bx, sy + 36, bw * f, 16, line.mark == Mark::Failed ? kAmber : kGreen, 0, 8);
            if (line.mark == Mark::Running) {  // a light running along: it is alive even when the number stands still
                const float at = float(std::fmod(now * 0.5, 1.0));
                c.dl->AddCircleFilled(c.P(bx + 8 + (bw - 16) * at, sy + 44), 4 * c.s, IM_COL32(230, 255, 230, 200), 12);
            }
            ty = sy + 58;
        }
        c.Text(x + 116, ty, 21, line.mark == Mark::Waiting ? kGrey : col, line.text.empty() ? idle : line.text.c_str(), w - 170);
    };
    step(y + 280, "1", "GAME FILE", st.file, "Choose your disc image, or drop it on this window.", false);
    step(y + 374, "2", "FILE INTEGRITY", st.integrity, "Every file on the disc is compared with the original.", true);
#if defined(XBE_APPLE)
    step(y + 506, "3", "PREPARE THE GAME", st.prepare, "The game's code is built into this app: nothing to wait for.", true);
#else
    step(y + 506, "3", "PREPARE THE GAME", st.prepare, "Builds the game for this PC. Once now, and again after an update. It can take a few minutes.", true);
#endif
    c.dl->AddLine(c.P(x + 50, y + 650), c.P(x + w - 50, y + 650), kLine, std::max(1.0f, c.s));
    if (!g_setup.note.empty()) c.Text(x + 50, y + 664, 22, kAmber, g_setup.note.c_str(), w - 100);
    else if (st.ready) c.Text(x + 50, y + 664, 24, kGreen, "Ready to play.");
    else if (st.busy) c.Text(x + 50, y + 664, 22, kGrey, "Please leave this open. The game starts from here when it is done.");

    // the buttons: while it works only Cancel
    const bool have = g_game.state == 1;
    int count = 0, ids[3];
    const char* names[3];
    auto add = [&](int id, const char* name) { ids[count] = id; names[count++] = name; };
    if (st.busy) {
        add(3, "CANCEL");
    } else {
        if (st.ready) add(4, "PLAY");
        add(0, have ? "CHANGE ISO" : "CHOOSE ISO");
        if (have && !st.ready) add(1, "CHECK FILES");
        add(2, "CLOSE");
    }
    g_setup.focus = std::clamp(g_setup.focus, 0, count - 1);
    if (press & kLeft) g_setup.focus = (g_setup.focus + count - 1) % count;
    if (press & kRight) g_setup.focus = (g_setup.focus + 1) % count;
    int hit = (press & (kAccept | kStart)) ? ids[g_setup.focus] : -1;
    const float bw = 320, gap = 20, left = x + (w - (count * bw + (count - 1) * gap)) / 2;
    for (int i = 0; i < count; i++) {
        const float bx = left + i * (bw + gap);
        if (c.Over(bx, y + 730, bw, 62)) {
            if (moved || click) g_setup.focus = i;
            if (click) hit = ids[i];
        }
    }
    for (int i = 0; i < count; i++) c.Button(left + i * (bw + gap), y + 730, bw, 62, names[i], g_setup.focus == i, false, 28);
    const char* back = st.busy ? "Cancel" : "Close";
    const char* ok = pad ? (ps ? "Cross" : "A") : "Enter";
    const char* no = pad ? (ps ? "Circle" : "B") : "Esc";
    const float total = c.PromptWidth(ok, "Select") + c.PromptWidth(no, back) - 16;
    const float px = x + (w - total) / 2;
    c.Prompt(px + c.Prompt(px, y + 810, ok, "Select"), y + 810, no, back);
    if (press & kBack) hit = st.busy ? 3 : 2;
    return hit;
}

#if defined(_WIN32)
ImFont* LoadFont(const wchar_t* file, float size) {
    wchar_t windows[MAX_PATH];
    GetWindowsDirectoryW(windows, MAX_PATH);
    std::filesystem::path path = std::filesystem::path(windows) / L"Fonts" / file;
    std::error_code ec;
    ImFontAtlas* atlas = ImGui::GetIO().Fonts;
    if (std::filesystem::exists(path, ec))
        if (ImFont* f = atlas->AddFontFromFileTTF(reinterpret_cast<const char*>(path.u8string().c_str()), size)) return f;
    return atlas->AddFontDefault();
}
#endif

std::string Upper(std::string t) {
    for (char& ch : t) ch = char(std::toupper(static_cast<unsigned char>(ch)));
    return t;
}

}  // namespace

#if !defined(_WIN32)
// Apple: one process, no second program. F1 (or the touch controller's MENU) asks for the launcher; the main thread runs
// it over the game, which keeps running underneath, then the settings are read again.
namespace {
std::atomic<bool> g_request{false}, g_open{false};
}

bool LauncherOverGame() { return g_open; }

bool OpenLauncherOverGame() {
    g_request = true;
    return true;
}

void RunPendingLauncher() {
    if (!g_request.exchange(false)) return;
    g_open = true;
    RunLauncher();
    g_open = false;
    Load();  // what the launcher saved
    ApplyDisplay();
    LOGR("launcher over the game: closed, settings read again");
}
#else
namespace {
HANDLE g_over_game = nullptr;  // the launcher started by F1 while the game runs
}

bool LauncherOverGame() { return g_over_game && WaitForSingleObject(g_over_game, 0) == WAIT_TIMEOUT; }

// LOCAL (ETM): F1 in game. The launcher runs as a second program (--in-game-launcher) on top of the running game, which
// is not closed. When it ends, the game reads the settings again and applies what can change on the fly.
bool OpenLauncherOverGame() {
    if (LauncherOverGame()) return true;
    if (g_over_game) {
        CloseHandle(g_over_game);
        g_over_game = nullptr;
    }
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring line = L"\"" + std::wstring(exe) + L"\" --in-game-launcher";
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    const std::wstring dir = ExeDir().wstring();
    if (!CreateProcessW(exe, line.data(), nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi)) return false;
    CloseHandle(pi.hThread);
    g_over_game = pi.hProcess;
    HANDLE h = pi.hProcess;
    std::thread([h] {
        WaitForSingleObject(h, INFINITE);
        Load();  // what the launcher saved
        ApplyDisplay();
        LOGR("launcher over the game: closed, settings read again");
        HWND w = static_cast<HWND>(Window());
        if (w) {
            AllowSetForegroundWindow(GetCurrentProcessId());
            keybd_event(VK_MENU, 0, 0, 0);
            keybd_event(VK_MENU, 0, KEYEVENTF_KEYUP, 0);
            SetForegroundWindow(w);
        }
    }).detach();
    return true;
}
#endif

bool RunLauncher() {
    const char* skip = std::getenv("ETM_NO_LAUNCHER");
#if defined(_WIN32)
    const wchar_t* line = GetCommandLineW();
    const bool in_game = std::wcsstr(line, L"--in-game-launcher") != nullptr;  // LOCAL (ETM): F1 in game
    if (!in_game && ((skip && !std::strcmp(skip, "1")) || std::wcsstr(line, L"--no-launcher") || std::wcsstr(line, L"--relaunched")))
        return true;
#else
    const bool in_game = g_open;
    if (!in_game && ((skip && !std::strcmp(skip, "1")) || os::HasArg("--no-launcher"))) return true;
#endif

    // the first run: no settings file yet (before anything saves one)
    std::error_code ec;
    bool welcome = !std::filesystem::exists(ExeDir() / kGame.settings, ec);
    if (const char* w = std::getenv("ETM_LAUNCHER_WELCOME")) welcome = !std::strcmp(w, "1");
    if (in_game) welcome = false;

#if !defined(_WIN32)
    if (!launcher_host::Open(in_game)) {
        LOGW("launcher: no Metal view, starting the game");
        return true;
    }
    HWND hwnd = nullptr;
    g_close = false;
    if (!in_game) g_game = ProbeGame();
    double probe_at = 0;  // the app's folder is looked at again now and then: a disc image copied in is found
#else
    HINSTANCE inst = GetModuleHandleW(nullptr);
    std::wstring cls = std::wstring(kGame.name) + L"Launcher";
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = LauncherProc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW
    wc.lpszClassName = cls.c_str();
    RegisterClassExW(&wc);
    HWND hwnd = CreateWindowExW(0, cls.c_str(), kGame.title, WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1280, 760,
                                nullptr, nullptr, inst, nullptr);
    Gfx gfx;
    if (!hwnd || !gfx.Create(hwnd)) {
        LOGW("launcher: no window or no Direct3D 11, starting the game");
        if (hwnd) DestroyWindow(hwnd);
        return true;
    }
    g_gfx = &gfx;
    g_close = false;
    DragAcceptFiles(hwnd, TRUE);
    if (!in_game) g_game = ProbeGame();
    if (const char* d = std::getenv("ETM_LAUNCHER_DROP")) g_dropped = std::filesystem::u8path(d).wstring();  // LOCAL (ETM): test: a file as if dropped
    if (Background()) {  // LOCAL (ETM): XBE_BACKGROUND
        Mode full = Desktop();
        SetWindowPos(hwnd, HWND_BOTTOM, 0, 0, int(full.width), int(full.height), SWP_NOACTIVATE | SWP_SHOWWINDOW);
    } else {
        Maximise(hwnd);
        SetForegroundWindow(hwnd);
    }
#endif

    g_monitor = ReadMonitor(hwnd);
    LOGR("launcher: monitor %ux%u %u Hz, %s%s", g_monitor.width, g_monitor.height, g_monitor.hz, g_monitor.kind.c_str(),
         welcome ? ", first run" : "");
    if (welcome && g_monitor.ultrawide) {  // an ultrawide screen: start with the wide view and a HUD that reaches its edges
        F("ultrawide") = true;
        V("hud_span") = g_monitor.super ? 290 : 100;
    }

    float tall = std::max(Desktop().height, 720u) / 1080.0f;
    Canvas c{};
#if defined(_WIN32)
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    c.bold = LoadFont(L"bahnschrift.ttf", std::round(56 * tall));
    c.mono = LoadFont(L"consola.ttf", std::round(40 * tall));
    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(gfx.device.Get(), gfx.context.Get());
#else
    c.bold = launcher_host::LoadFont(false, std::round(56 * tall));
    c.mono = launcher_host::LoadFont(true, std::round(40 * tall));
#endif
    input::Init();
    input::SetRaw(true);  // the pad as it is, not with the player's own buttons
    g_listen = Listen{};

    std::vector<Page> pages = Pages();
    int family = 0, column = 1, left = 0, right = 0, page = 0, top = 0, preset_pick = Remastered;
    for (int i = 0; i < kPresets; i++)
        if (Matches(Preset(i))) preset_pick = i;
    uint32_t before = ~0u;  // a button held from before is not a press
    double repeat = 0, saved_at = -10;
    bool play = false, done = false, had_focus = true;
    g_credits = false;
    ImVec2 mouse_before{};
    constexpr int kVisible = 9, kLeft = 6;
    // LOCAL (ETM): ETM_LAUNCHER_SHOT=<dir>: each page drawn for 20 frames, saved as <dir>\launcher_NN_<page>a.png (top
    // row focused) and, when the page scrolls, ...b.png (last row focused); then the launcher closes without saving and
    // the process ends (no game). Input is ignored meanwhile.
#if defined(_WIN32)
    const char* shot_env = std::getenv("ETM_LAUNCHER_SHOT");
#else
    const char* shot_env = nullptr;  // the back buffer capture is Direct3D 11's
#endif
    const bool shot = shot_env && *shot_env;
    int shot_page = 0, shot_frame = 0;
    // LOCAL (ETM): the loading screen first, any button skips it; the music fades in under it
    constexpr double kBootTime = 4.4, kPopTime = 0.6;
    double boot_at = -1, menu_at = -1;
    bool shot_boot = shot;
    if (!in_game) launcher::StartMusic(Get().launcher_music);
    bool shot_last = false;
    if (shot) {
        std::filesystem::create_directories(shot_env, ec);
        welcome = false;
        LOGR("launcher: capturing %zu pages to %s", pages.size(), shot_env);
    }

    double tick_off = 0, tick_on = 0, last_press = -10;
    bool open_setup = false, setup_ready = false;
#if defined(_WIN32)
    const char* setup_shots = std::getenv("ETM_LAUNCHER_SETUP");
#else
    const char* setup_shots = nullptr;
#endif
    double setup_next = 0;
    int setup_count = 0;
    if (setup_shots) std::filesystem::create_directories(setup_shots, ec);
    while (!done) {
#if defined(_WIN32)
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (g_close) break;
        bool focused = GetForegroundWindow() == hwnd;
#else
        if (!launcher_host::Pump()) {  // the app is quitting
            g_close = true;
            break;
        }
        bool focused = launcher_host::Focused();
#endif
        uint32_t held = Held(family, focused);
        // Play waits for the buttons to be let go, so the game does not get the press
        if (play && !(held & (kAccept | kStart))) break;
#if defined(_WIN32)
        if (IsIconic(hwnd) || !gfx.target) {
            before = ~0u;
            Sleep(30);
            continue;
        }

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
#else
        if (launcher_host::Hidden()) {
            before = ~0u;
            os::SleepMs(30);
            continue;
        }
        launcher_host::NewFrame();
#endif
        ImGui::NewFrame();
        double now = ImGui::GetTime();
        uint32_t press = Pressed(held, before, now, repeat);
        if (!focused || play) press = 0;
        if (focused) had_focus = true;
        g_ps_names = family == 2 || family == 3;
        if (g_listen.kind) {  // waiting for the new button: nothing else reacts
            press = 0;
            if (focused) PollListen(now);
        }
        // a short tick in the pad for every move or page change. Spamming: the motors stop for a moment first, so each press
        // is felt as its own tick
        if (focused && !play && pad_family_ok(family) && (press & (kUp | kDown | kLeft | kRight | kPrev | kNext))) {
            if (tick_off > 0) {
                input::Rumble(0, 0, 0);
                tick_on = now + 0.025;
            } else {
                tick_on = now;
            }
            tick_off = 0;
        }
        if (tick_on > 0 && now >= tick_on) {
            input::Rumble(0, 0x5000, 0xB000);  // the light motor answers fastest
            tick_off = now + 0.075;
            tick_on = 0;
        }
        if (tick_off > 0 && now >= tick_off) {
            input::Rumble(0, 0, 0);
            tick_off = 0;
        }

        ImGuiIO& io = ImGui::GetIO();
        // a mouse resting over the settings must not pull the cursor there: only a real move counts, and not just after a
        // pad or key press
        if (press) last_press = now;
        const float jump = std::fabs(io.MousePos.x - mouse_before.x) + std::fabs(io.MousePos.y - mouse_before.y);
        bool moved = jump > 6 && now - last_press > 0.6;
        mouse_before = io.MousePos;
        bool click = ImGui::IsMouseClicked(0) && !play;
        float wheel = io.MouseWheel;
        c.dl = ImGui::GetBackgroundDrawList();
        c.s = std::min(io.DisplaySize.x / 1920, io.DisplaySize.y / 1080);
        c.o = {(io.DisplaySize.x - 1920 * c.s) / 2, (io.DisplaySize.y - 1080 * c.s) / 2};
        bool ps = family == 2 || family == 3, pad = family != 0;
        if (shot) {  // LOCAL (ETM): ETM_LAUNCHER_SHOT
            page = shot_page;
            g_credits = welcome = play = false;
            press = 0;
            click = moved = false;
            wheel = 0;
        }

        launcher::MusicOn(Get().launcher_music && !in_game);
        if (press & kMusic && launcher::HaveMusic()) {
            Get().launcher_music = !Get().launcher_music;
            SaveFlag("launcher_music", Get().launcher_music);  // kept even when the launcher is closed without Play
        }
        if (boot_at < 0) boot_at = now;
        if (in_game && menu_at < 0) menu_at = now;
        if (menu_at < 0 && (!shot || shot_boot)) {
            const float k = shot_boot ? 0.72f : float((now - boot_at) / kBootTime);
            if (k < 1.04f && (shot_boot || !(press & (kAccept | kBack | kStart) || click))) {
                DrawBoot(c, io.DisplaySize, now, k);
                ImGui::Render();
#if defined(_WIN32)
                ID3D11RenderTargetView* target = gfx.target.Get();
                gfx.context->OMSetRenderTargets(1, &target, nullptr);
                ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
                if (shot_boot && ++shot_frame >= 20) {
                    SaveBackBuffer(gfx, std::filesystem::path(shot_env) / "launcher_00_Loading.png");
                    shot_boot = false;
                    shot_frame = 0;
                }
                if (FAILED(gfx.chain->Present(1, 0))) play = done = true;
#else
                if (!launcher_host::Render(!in_game)) play = done = true;
#endif
                continue;
            }
            menu_at = now;
            press = 0;
            click = false;
        }
        // the menu pops up: from a little smaller and out of the black
        const float pop = shot ? 1.0f : std::clamp(float((now - menu_at) / kPopTime), 0.0f, 1.0f);
        const float eased_pop = 1 - (1 - pop) * (1 - pop) * (1 - pop);
        c.s *= 0.93f + 0.07f * eased_pop;
        c.o = {(io.DisplaySize.x - 1920 * c.s) / 2, (io.DisplaySize.y - 1080 * c.s) / 2};

        // this page's rows that apply now
        std::vector<Row*> shown;
        for (Row& r : pages[page].rows)
            if (!r.visible || r.visible()) shown.push_back(&r);
        const int n = int(shown.size()), save_item = n + 1, reset_item = n + 2;  // 0 is the presets
        right = std::min(right, reset_item);
        int activate_left = -1, activate_right = -1, change = 0;
        const bool modal = g_credits || welcome;

        if (modal) {
            if (press & (kBack | kAccept | kStart) || click) g_credits = welcome = false;
            press = 0;
            click = false;
            wheel = 0;
        }
        const uint32_t setup_press = press;
        const bool setup_click = click;
        const bool setup_open = g_setup.open;
        if (setup_open) {
            press = 0;
            click = false;
            wheel = 0;
        }
        if (press & kStart) play = true;
        if ((press & kPreset) && !modal) {  // Original, Remastered, Ultra: the next one, wherever the cursor is
            preset_pick = (preset_pick + 1) % kPresets;
            Put(Make(Preset(preset_pick)));
        }
        if (press & (kPrev | kNext)) {
            page = (page + int(pages.size()) + ((press & kNext) ? 1 : -1)) % int(pages.size());
            column = 1;
            right = 1;
            top = 0;
        } else if (column == 0) {
            if (press & kUp) left = (left + kLeft - 1) % kLeft;
            if (press & kDown) left = (left + 1) % kLeft;
            if (press & kRight) column = 1, right = 0, top = 0;  // across: always to the top, the looks
            if (press & kAccept) activate_left = left;
        } else {
            if (press & kUp) right = (right + reset_item) % (reset_item + 1);
            if (press & kDown) right = (right + 1) % (reset_item + 1);
            if (press & kBack) column = 0, left = 0;
            if (press & kLeft) change = -1;
            if (press & kRight) change = 1;
            if (press & kAccept) activate_right = right;
            if (wheel != 0 && !modal) right = std::clamp(right + (wheel < 0 ? 1 : -1), 0, reset_item);
            if (right == 0 && change) {  // the look is picked as soon as it is chosen
                preset_pick = (preset_pick + kPresets + change) % kPresets;
                Put(Make(Preset(preset_pick)));
                change = 0;
            }
            if ((right == save_item || right == reset_item) && change) right = change < 0 ? save_item : reset_item, change = 0;
        }
        if (shot) column = 1, right = shot_last ? std::max(n, 1) : 1, top = 0;  // LOCAL (ETM)
        if (right >= 1 && right <= n) top = std::clamp(top, right - kVisible, right - 1);
        top = std::clamp(top, 0, std::max(0, n - kVisible));

        // the mouse: moving over an item focuses it, a click presses it
        auto hit = [&](float x, float y, float w, float h, int col, int item) {
            if (modal || setup_open || !c.Over(x, y, w, h)) return false;
            if (moved || click) (col ? right : left) = item, column = col;
            return click;
        };

        // the pieces fly in one after another: slide from the side, fade up (vertices drawn since v0 are moved)
        auto Anim = [&](int v0, float delay, float dx, float dy) {
            if (shot || in_game) return;
            const float t = std::clamp(float((now - menu_at - delay) / 0.55), 0.0f, 1.0f);
            if (t >= 1) return;
            const float e = 1 - std::pow(1 - t, 3.0f);
            const float over = 1 + 0.06f * std::sin(e * 3.14159f);  // a little overshoot
            ImDrawList* dl = c.dl;
            for (int i = v0; i < dl->VtxBuffer.Size; i++) {
                ImDrawVert& v = dl->VtxBuffer[i];
                v.pos.x += dx * (1 - e * over) * c.s;
                v.pos.y += dy * (1 - e * over) * c.s;
                v.col = (v.col & 0x00FFFFFF) | (uint32_t(float((v.col >> 24) & 255) * e) << 24);
            }
        };
        // the backdrop: black, faint scanlines
        c.dl->AddRectFilled({0, 0}, io.DisplaySize, IM_COL32(3, 5, 4, 255));
        for (float y = 0; y < io.DisplaySize.y; y += 4)
            c.dl->AddLine({0, y}, {io.DisplaySize.x, y}, IM_COL32(40, 220, 90, 7));

        // left: what this is, Play and the rest
        int vmark = c.dl->VtxBuffer.Size;
        c.Box(40, 40, 500, 352, kPanel, kLine);
        c.Glow(70, 66, 46, kWhite, "ENTER THE MATRIX");
        c.Glow(70, 120, 34, kGreen, "REMASTERED");
        c.dl->AddRectFilled(c.P(70, 168), c.P(210, 171), kGreen);
        c.Text(70, 188, 25, kGrey,
               "A native PC port of your own copy of the Xbox game: higher resolution, ultrawide, a free camera and "
               "fixes for the old bugs.",
               440);
        if (!in_game) {  // LOCAL (ETM): the game file
            const std::string head = g_game.state == 1 ? "GAME FILE: LOADED" : g_game.state == 2 ? "GAME FILE: WRONG RELEASE" : "GAME FILE: NOT LOADED";
            c.Text(70, 304, 21, g_game.state == 1 ? kGreen : kAmber, head.c_str(), 440);
            c.Text(70, 332, 17, g_game.state == 1 ? kGrey : kAmber, g_game.detail.c_str(), 440);
        }
        Anim(vmark, 0.0f, -180, 0);
        const char* items[] = {in_game ? "BACK TO GAME" : "PLAY GAME", "LOAD GAME FILE", "MODS", "CONTROLS", "CREDITS",
                               in_game ? "CLOSE" : "QUIT"};
        for (int i = 0; i < kLeft; i++) {
            float y = 404 + i * 58.0f;
            if (hit(40, y, 500, 52, 0, i)) activate_left = i;
            // the page that is open keeps its button lit
            const std::string& open = pages[page].name;
            const bool lit = (i == 2 && open == "Mods") || (i == 3 && (open == "Gamepad" || open == "Keyboard"));
            const int vb = c.dl->VtxBuffer.Size;
            c.Button(40, y, 500, 52, items[i], column == 0 && left == i, lit, i ? 27 : 36);
            Anim(vb, 0.12f + 0.08f * i, -240, 0);
        }
        // the detected monitor
        vmark = c.dl->VtxBuffer.Size;
        c.Box(40, 758, 500, 100, kPanel, kLine);
        c.Text(60, 768, 20, kGreen, "YOUR SCREEN");
        std::string m1 = Sized(g_monitor.width, g_monitor.height) + (g_monitor.hz ? "   " + std::to_string(g_monitor.hz) + " Hz" : "");
        c.Text(60, 794, 28, kWhite, m1.c_str());
        c.Text(60, 828, 22, g_monitor.ultrawide ? kGreen : kGrey,
               (g_monitor.kind + (g_monitor.ultrawide ? ": the wide view is on" : "")).c_str());
        c.Text(40, 872, 20, kGrey,
               "Requires your own copy of Enter the Matrix (Xbox).\nFan project, not affiliated with the game's owners.", 500);
        // who made it, as in the Shinobi port's launcher
        auto made = [&](float y, const char* what, const char* who) {
            c.Text(40, y, 22, kGrey, what);
            c.Text(40 + c.Width(what, 22), y, 22, kWhite, who);
        };
#if defined(_WIN32)
        made(934, "Developed by ", "Twilight Orchard");
#else
        made(934, "iOS port by ", "AdamGoodApp");
#endif
        made(962, "Created by ", "TheRealAfsan");
        char version[32];
        std::snprintf(version, sizeof(version), "Version %s", kVersion);
        c.Text(40, 1002, 20, kGrey, version);
#if defined(_WIN32)
        c.Right(540, 936, 18, kGrey, "TheRealAfsan");
        const float tra = c.Width("TR", 52), a_w = c.Width("A", 52);
        c.Glow(540 - tra - a_w, 954, 52, kWhite, "TR");
        c.Glow(540 - a_w, 954, 52, kGreen, "A");
#endif

        Anim(vmark, 0.55f, 0, 90);
        // centre art
        vmark = c.dl->VtxBuffer.Size;
        c.Rain(570, 40, 560, 1000, now);
        c.dl->AddRect(c.P(570, 40), c.P(1130, 1040), kLine, 8 * c.s);
        if (launcher::HaveMusic()) {
            const bool on = Get().launcher_music, over = !modal && c.Over(590, 976, 190, 46);
            c.Box(590, 976, 190, 46, over ? kDeep : IM_COL32(8, 18, 12, 240), on ? kGreen : kLine, 23);
            c.Centre(685, 987, 24, on ? kGreen : kGrey, on ? "MUSIC ON" : "MUSIC MUTED");
            if (over && click) {
                Get().launcher_music = !on;
                SaveFlag("launcher_music", !on);
                click = false;
            }
        }

        Anim(vmark, 0.15f, 0, 0);
        // right: presets, the pages of settings
        vmark = c.dl->VtxBuffer.Size;
        c.Box(1160, 40, 720, 1000, kPanel, kLine);
        c.Centre(1520, 52, 38, kWhite, "SETTINGS");
        for (int i = 0; i < kPresets; i++) {
            float x = 1184 + i * 226.0f;
            if (hit(x, 104, 220, 60, 1, 0)) preset_pick = i, activate_right = 0;
            const bool active = Matches(Preset(i));
            const bool focus = column == 1 && right == 0 && preset_pick == i;
            c.Button(x, 104, 220, 60, kPresetNames[i], focus, active, 26);
            if (active) {  // the look that is on now: a dot, and a bar under the name
                c.dl->AddCircleFilled(c.P(x + 16, 120), 4.5f * c.s, focus ? kInk : kGreen, 16);  // in the corner, clear of the name
                c.dl->AddRectFilled(c.P(x + 70, 159), c.P(x + 150, 161), focus ? kInk : kGreen, 1.0f * c.s);
            }
        }
        // page switcher: the previous and next page's names on the chips, this one in the middle
        const int pc = int(pages.size());
        for (int side = 0; side < 2; side++) {
            float x = side ? 1700.0f : 1184.0f;
            int other = (page + pc + (side ? 1 : -1)) % pc;
            std::string name = Upper(pages[other].name);
            bool over = c.Over(x, 178, 156, 46);
            c.Box(x, 178, 156, 46, over ? kDeep : kButton, kLine);
            // the pad button that does this sits on the chip: L1 left, R1 right (LB RB on an Xbox pad, Q E on the keyboard)
            const char* pill = ps ? (side ? "R1" : "L1") : pad ? (side ? "RB" : "LB") : (side ? "E" : "Q");
            const float pw = c.Width(pill, 16) + 14;
            const float px = side ? x + 156 - 8 - pw : x + 8;
            c.Box(px, 187, pw, 28, kButton, kGreen, 14);
            c.Centre(px + pw / 2, 191, 16, kWhite, pill);
            const float mid = side ? x + 8 + (156 - 16 - pw - 4) / 2 : x + 8 + pw + 4 + (156 - 16 - pw - 4) / 2;
            c.Centre(mid, 189, 20, kGrey, name.c_str());
            if (!modal && click && over) {
                page = other;
                right = 1, column = 1, top = 0;
                click = false;
            }
        }
        std::string title = Upper(pages[page].name);
        c.Glow(1520 - c.Width(title.c_str(), 32) / 2, 182, 32, kWhite, title.c_str());
        for (int i = 0; i < pc; i++)
            c.dl->AddCircleFilled(c.P(1520 + (i - (pc - 1) / 2.0f) * 20, 236), 4.5f * c.s, i == page ? kGreen : kLine);
        Anim(vmark, 0.05f, 260, 0);
        // the rows, scrolling when a page has more than fit
        vmark = c.dl->VtxBuffer.Size;
        for (int k = 0; k < std::min(kVisible, n - top); k++) {
            int i = top + k;
            Row& row = *shown[i];
            float y = 252 + k * 56.0f;
            bool focus = column == 1 && right == i + 1;
            if (hit(1184, y, 672, 52, 1, i + 1)) {
                // the value's left arrow steps back, anywhere else on the row forward
                change = (!row.info && !row.action && c.Over(1540, y, 90, 52)) ? -1 : 1;
                if (row.info) change = 0;
                focus = column == 1 && right == i + 1;
            }
            c.Box(1184, y, 672, 52, focus ? kDeep : kButton, focus ? kGreen : 0);
            if (focus) c.dl->AddRectFilled(c.P(1184, y + 6), c.P(1189, y + 46), kGreen, 2 * c.s);
            c.Text(1204, y + 12, 26, row.info ? kGrey : kWhite, row.label);
            std::string value = row.show();
            if (row.info) {
                c.Right(1840, y + 12, 26, kWhite, value.c_str());
            } else if (row.action) {
                c.Box(1620, y + 7, 224, 38, focus ? kGreen : kLine, focus ? kGreen : 0, 19);
                c.Centre(1732, y + 12, 24, focus ? kInk : kWhite, value.c_str());
            } else {
                c.Text(1562, y + 12, 26, focus ? kGreen : kGrey, "<");
                c.Centre(1710, y + 12, 26, focus ? kGreen : kWhite, value.c_str());
                c.Text(1832, y + 12, 26, focus ? kGreen : kGrey, ">");
            }
        }
        if (n > kVisible) {
            float track = kVisible * 56.0f - 4, h = track * kVisible / n;
            float y0 = 252 + (track - h) * top / std::max(1, n - kVisible);
            c.dl->AddRectFilled(c.P(1862, 252), c.P(1866, 252 + track), kLine, 2 * c.s);
            c.dl->AddRectFilled(c.P(1862, y0), c.P(1866, y0 + h), kGreen, 2 * c.s);
        }

        // the tooltip, and for a preset what it would change
        const char* help = "";
        std::string changes;
        if (column == 1 && right == 0) {
            help = kPresetHelp[preset_pick];
            changes = PresetDiff(pages, Preset(preset_pick));
        } else if (column == 1 && right >= 1 && right <= n) {
            help = shown[right - 1]->help;
        } else if (column == 1 && right == save_item) {
            help = "Writes settings.toml beside the game. Play saves them too.";
        } else if (column == 1 && right == reset_item) {
            help = "Puts every setting back to the Remastered defaults.";
        }
        c.Box(1184, 772, 672, 160, IM_COL32(6, 10, 8, 255), kLine);
        c.Text(1200, 780, 23, kWhite, help, 640);
        if (!changes.empty()) c.Text(1200, 836, 19, kGreen, changes.c_str(), 640);
        std::vector<std::string> notes;
        Validate(false, notes);
        if (!notes.empty()) {
            std::string n0 = "! " + notes[0] + (notes.size() > 1 ? "  (+" + std::to_string(notes.size() - 1) + " more)" : "");
            c.Text(1200, changes.empty() ? 872 : 904, 18, kAmber, n0.c_str(), 640);  // below the help text; two lines fit
        }
        if (hit(1184, 944, 330, 50, 1, save_item)) activate_right = save_item;
        if (hit(1526, 944, 330, 50, 1, reset_item)) activate_right = reset_item;
        c.Button(1184, 944, 330, 50, now - saved_at < 2 ? "SAVED" : "SAVE SETTINGS", column == 1 && right == save_item, false, 26);
        c.Button(1526, 944, 330, 50, "RESET TO DEFAULTS", column == 1 && right == reset_item, false, 26);

        Anim(vmark, 0.30f, 200, 0);
        // button prompts for the connected pad, else the keyboard
        vmark = c.dl->VtxBuffer.Size;
        {
            struct Hint { const char* chip; const char* what; };
            std::vector<Hint> hints = ps ? std::vector<Hint>{{"Options", "Play"}}
                                      : pad ? std::vector<Hint>{{"Start", "Play"}}
                                            : std::vector<Hint>{{"P", "Play"}};
            float total = 0;
            for (auto& h : hints) total += c.PromptWidth(h.chip, h.what, 16);
            float x = 1520 - (total - 16) / 2;
            for (auto& h : hints) x += c.Prompt(x, 1004, h.chip, h.what, 16);
        }

        if (change && column == 1 && right >= 1 && right <= n && !shown[right - 1]->info && !shown[right - 1]->action)
            shown[right - 1]->step(change);
        Anim(vmark, 0.60f, 0, 70);
        if (activate_right == 0) {
            Put(Make(Preset(preset_pick)));
        } else if (activate_right >= 1 && activate_right <= n) {
            if (!change) shown[activate_right - 1]->step(1);
        } else if (activate_right == save_item) {
            std::vector<std::string> ignore;
            Validate(true, ignore);
            Save();
            saved_at = now;
        } else if (activate_right == reset_item) {
            ResetAll();
            preset_pick = Remastered;
        }
        if (!g_dropped.empty() && !in_game && !setup::Get().busy) {
            g_setup.play_after = false;
            ChooseGameFile(g_dropped);
        }
        g_dropped.clear();
#if !defined(_WIN32)
        // Apple: a disc image copied into the app's folder while the launcher is open is found and chosen
        if (!in_game && g_game.state != 1 && !setup::Get().busy && now - probe_at > 2.0) {
            probe_at = now;
            g_game = ProbeGame();
        }
#endif
        if (activate_left == 0) play = true;
        else if (activate_left == 1) {  // LOCAL (ETM): the game file
            if (!in_game) open_setup = true;
        } else if (activate_left == 2) {  // LOCAL (ETM): the mods page
            for (int i = 0; i < int(pages.size()); i++)
                if (pages[i].name == std::string("Mods")) page = i;
            column = 1;
            right = 1;
            top = 0;
        } else if (activate_left == 3) {  // LOCAL (ETM): the player's own buttons
            for (int i = 0; i < int(pages.size()); i++)
                if (pages[i].name == std::string("Gamepad")) page = i;
            column = 1;
            right = 1;
            top = 0;
        } else if (activate_left == 4) g_credits = true;
        else if (activate_left == 5) done = true;

        // Play: with no usable game file, or the game code not built yet, the window comes first
        if (play && !in_game && !shot && !setup_ready) {
            GameFiles game;
            if (g_game.state != 1) {
                play = false;
                open_setup = true;
            } else if (ReadGame(g_game.path, game) && !GameCodeCurrent(game)) {
                play = false;
                g_setup = SetupWindow{};
                g_setup.open = g_setup.was_busy = g_setup.play_after = true;
                setup::Prepare(g_game.path);
            }
        }
        if (open_setup) {
            open_setup = false;
            if (!setup::Get().busy) setup::Reset();
            g_setup = SetupWindow{};
            g_setup.open = true;
            if (g_game.state == 2) g_setup.note = g_game.detail;
        }
        if (g_setup.open) {
            setup::Snapshot st = setup::Get();
            if (!st.busy && st.file.text.empty() && g_game.state == 1) st.file = {setup::Mark::Done, 1, g_game.name};  // already in use
            if (g_setup.was_busy && !st.busy) {  // it just finished
                g_setup.was_busy = false;
                g_setup.focus = 0;
                g_game = ProbeGame();
                setup_ready = st.ready;
                if (st.ready && g_setup.play_after) {
                    g_setup.open = false;
                    play = true;
                }
            }
            const int hit_button = DrawSetup(c, io.DisplaySize, now, st, setup_open ? setup_press : 0, setup_open && setup_click, moved, pad, ps);
            if (hit_button == 0 && focused) {
                g_setup.play_after = false;
#if defined(_WIN32)
                PickGameFile(hwnd);
#else
                PickGameFile();
#endif
                before = ~0u;
            } else if (hit_button == 1) {
                g_setup.was_busy = true;
                setup::Check(g_game.path);
            } else if (hit_button == 2) {
                g_setup.open = false;
            } else if (hit_button == 3) {
                g_setup.play_after = false;
                setup::Cancel();
            } else if (hit_button == 4) {
                g_setup.open = false;
                play = true;
            }
        }
        if (g_credits) {
            c.dl->AddRectFilled({0, 0}, io.DisplaySize, IM_COL32(0, 0, 0, 200));
            c.Box(560, 300, 800, 460, kPanel, kGreen);
            c.Centre(960, 330, 40, kWhite, "CREDITS");
            c.Text(600, 400, 26, kGrey,
                   "Enter the Matrix Remastered, a fan-made port.\nDeveloped by Twilight Orchard. Created by TheRealAfsan.\n\nBuilt on XboxXBE-Recomp by TGP482 (MIT).\n"
                   "SDL (zlib), Dear ImGui (MIT), toml++ (MIT), Zydis (MIT), DirectX Shader Compiler.\n\n"
                   "Full licences: THIRD_PARTY.txt.\n\nThe game and its names belong to their owners.",
                   720);
        }
        if (welcome) {
            c.dl->AddRectFilled({0, 0}, io.DisplaySize, IM_COL32(0, 0, 0, 215));
            c.Box(480, 250, 960, 580, kPanel, kGreen);
            c.Glow(960 - c.Width("WELCOME", 56) / 2, 280, 56, kWhite, "WELCOME");
            c.Centre(960, 350, 28, kGreen, "Enter the Matrix Remastered");
            std::string mon = "Your screen: " + Sized(g_monitor.width, g_monitor.height) +
                              (g_monitor.hz ? ", " + std::to_string(g_monitor.hz) + " Hz" : "") + ", " + g_monitor.kind;
            c.Centre(960, 400, 26, kWhite, mon.c_str());
            c.Text(540, 460, 26, kGrey,
                   g_monitor.ultrawide ? "That is a wide screen: the game will use all of it, with the HUD reaching the edges."
                                       : "The game will fill your screen at its own resolution.",
                   840);
            c.Text(540, 560, 26, kGrey,
                   "Settings start at good values. REMASTERED is the usual pick; ORIGINAL plays as on the Xbox; ULTRA is for strong "
                   "graphics cards. Everything can be changed later from this screen.",
                   840);
            c.Centre(960, 760, 26, kGreen,
                     pad ? (ps ? "Press Cross to continue" : "Press A to continue") : "Press Enter or click to continue");
        }

        if (pop < 1) c.dl->AddRectFilled({0, 0}, io.DisplaySize, IM_COL32(1, 4, 2, int(255 * (1 - eased_pop))));
        ImGui::Render();
#if !defined(_WIN32)
        if (!launcher_host::Render(!in_game)) play = done = true;
        os::SleepMs(1);
#else
        ID3D11RenderTargetView* target = gfx.target.Get();
        gfx.context->OMSetRenderTargets(1, &target, nullptr);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        // LOCAL (ETM): ETM_LAUNCHER_SETUP=<dir> with ETM_LAUNCHER_DROP=<file>: pictures of the window as the steps go by,
        // then the launcher closes
        if (setup_shots && g_setup.open && now > setup_next) {
            char name[48];
            std::snprintf(name, sizeof name, "setup_%03d.png", setup_count++);
            SaveBackBuffer(gfx, std::filesystem::path(setup_shots) / name);
            setup_next = now + 1.5;
            if (!g_setup.was_busy && setup_count > 1) done = true;
        }
        if (shot && ++shot_frame >= 20) {  // LOCAL (ETM): ETM_LAUNCHER_SHOT, before Present discards the buffer
            char name[96];
            std::snprintf(name, sizeof name, "launcher_%02d_%s%s.png", shot_page + 1, pages[shot_page].name.c_str(),
                          shot_last ? "b" : "a");
            const std::filesystem::path file = std::filesystem::path(shot_env) / name;
            LOGR("launcher: shot %s %s", file.string().c_str(), SaveBackBuffer(gfx, file) ? "saved" : "FAILED");
            shot_frame = 0;
            if (!shot_last && n > kVisible) {
                shot_last = true;
            } else {
                shot_last = false;
                if (++shot_page >= int(pages.size())) done = true;
            }
        }
        if (FAILED(gfx.chain->Present(1, 0))) play = done = true;  // the display driver went: just start the game
        else Sleep(1);
#endif
    }

    setup::Stop();
    launcher::StopMusic();
    if (shot) play = false;  // LOCAL (ETM): ETM_LAUNCHER_SHOT never saves nor starts the game
    input::SetRaw(false);
    if (tick_off > 0) input::Rumble(0, 0, 0);
#if !defined(_WIN32)
    launcher_host::Close();
    (void)had_focus;
    if (play) {
        std::vector<std::string> ignore;
        Validate(true, ignore);
        Save();
    }
#else
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    g_gfx = nullptr;
    gfx.context->ClearState();
    DestroyWindow(hwnd);
    UnregisterClassW(cls.c_str(), inst);
    if (play) {
        std::vector<std::string> ignore;
        Validate(true, ignore);
        Save();
        if (had_focus && !in_game) FocusGameLater();
    }
#endif
    LOGR("launcher: %s", play ? "play" : "closed");
    return play;
}

}  // namespace app
