// LOCAL (ETM): the shortcut menu (H or F1) and the live F-key toggles. Notes: research\shortcuts.md. Not built, not run.
// Keys come through kGame.message (window thread, before the host's own key handling); the menu and the toast are drawn
// by the host's ImGui frame (kGame.ui -> EtmShortcutsUi, called from game_info.cpp), so they sit over the picture (menu: the
// screen's top right corner, statistics: its top left), take no focus (NoInputs/NoNav) and never pause the game.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#if !defined(_WIN32)
#include "core/keys.h"
#endif

#include <imgui.h>

#include "app/app.h"
#include "app/launcher_api.h"
#include "core/input.h"
#include "core/log.h"

// src/game/camera.cpp, quicksave.cpp, core/input.cpp
extern bool etm_free_camera, etm_quick_save, etm_quick_save_pad;
extern uint32_t etm_pad_paddles;
extern bool etm_cheat_health, etm_cheat_focus, etm_cheat_ammo;  // cheats.cpp

bool etm_shortcut_menu = true;  // settings key shortcut_menu: H opens the menu (F1 is the launcher)

namespace {

using Clock = std::chrono::steady_clock;
std::atomic<bool> g_open{false};
std::mutex g_mu;
std::string g_toast;
Clock::time_point g_toast_at;

void Toast(const char* name, bool on) {
    char b[96];
    std::snprintf(b, sizeof(b), "%s: %s", name, on ? "ON" : "OFF");
    std::lock_guard l(g_mu);
    g_toast = b;
    g_toast_at = Clock::now();
}
void ToastText(const std::string& s) {
    std::lock_guard l(g_mu);
    g_toast = s;
    g_toast_at = Clock::now();
}

// effects presets as the launcher's Original / Remastered / Ultra (launcher.cpp SetEffect lines)
enum { kOriginal, kRemastered, kUltra, kCustom };
int CurrentPreset() {
    const auto& s = app::Get();
    auto is = [&](bool aa, app::ColourGrade g, uint32_t sh, uint32_t bl, uint32_t ao) {
        return s.fx_antialiasing == aa && s.fx_colour_grade == g && s.fx_sharpen == sh && s.fx_bloom == bl && s.fx_ssao == ao;
    };
    if (is(false, app::ColourGrade::Original, 0, 0, 0)) return kOriginal;
    if (is(true, app::ColourGrade::Matrix, 30, 0, 0)) return kRemastered;
    if (is(true, app::ColourGrade::Matrix, 50, 50, 50)) return kUltra;
    return kCustom;
}
const char* PresetName(int p) {
    static const char* n[] = {"Original", "Remastered", "Ultra", "Custom"};
    return n[p];
}
void ApplyPreset(int p) {
    auto& s = app::Get();
    s.fx_antialiasing = p != kOriginal;
    s.fx_colour_grade = p == kOriginal ? app::ColourGrade::Original : app::ColourGrade::Matrix;
    s.fx_sharpen = p == kOriginal ? 0 : p == kUltra ? 50 : 30;
    s.fx_bloom = p == kUltra ? 50 : 0;
    s.fx_ssao = p == kUltra ? 50 : 0;
}

// the D3D12 renderer reads app::Get() each frame (render_thread.cpp), so a changed setting shows on the next frame
void Handle(WPARAM vk) {
    auto& s = app::Get();
    switch (vk) {
        case VK_F2:
            s.motion_blur = !s.motion_blur;
            Toast("Motion blur", s.motion_blur);
            break;
        case VK_F3:
            if (!app::EffectsRenderer(s.renderer)) {
                ToastText("Frame generation needs the Direct3D 12 renderer");
                return;
            }
            s.frame_generation = !s.frame_generation;
            Toast("Frame generation", s.frame_generation);
            break;
        case VK_F4:
            s.stats_overlay = (s.stats_overlay + 1) % 3;
            ToastText(s.stats_overlay == 0 ? "Statistics: OFF" : s.stats_overlay == 1 ? "FPS counter: ON" : "Full statistics: ON");
            break;
        case VK_F6: {
            int p = CurrentPreset();
            p = p == kCustom ? kOriginal : (p + 1) % 3;
            ApplyPreset(p);
            ToastText(std::string("Effects: ") + PresetName(p));
            break;
        }
        case VK_F7:
            s.fx_ssao = s.fx_ssao ? 0 : 50;
            Toast("Ambient occlusion", s.fx_ssao != 0);
            break;
        case VK_F8:
            etm_free_camera = !etm_free_camera;
            Toast("Free camera", etm_free_camera);
            break;
        case VK_F11: {  // and Alt+Enter: back to the kind of full screen it came from
            static app::DisplayMode full = app::DisplayMode::Borderless;
            if (s.display_mode == app::DisplayMode::Windowed) {
                s.display_mode = full;
            } else {
                full = s.display_mode;
                s.display_mode = app::DisplayMode::Windowed;
            }
            ToastText(s.display_mode == app::DisplayMode::Windowed ? "Windowed" : "Borderless fullscreen");
            app::Save();
            app::ApplyDisplay();
            LOGR("Shortcut: display mode %u", uint32_t(s.display_mode));
            return;
        }
    }
    app::Save();
    LOGR("Shortcut: %s", g_toast.c_str());
}

// window thread, each message after ImGui's
bool OnMessage(void*, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result) {
    const bool is_h = wp == 'H' && etm_shortcut_menu;
    if (msg == WM_CHAR || msg == WM_KEYUP) {
        // H never reaches the game as a typed letter either (the menu may be open or just closed)
        if (is_h || (msg == WM_CHAR && (wp == 'h' || wp == 'H') && etm_shortcut_menu)) {
            *result = 0;
            return true;
        }
        return false;
    }
    // Alt+Enter comes as a system key, which nothing here ever listened to
    if (wp == VK_RETURN && (msg == WM_SYSKEYDOWN || msg == WM_SYSCHAR || msg == WM_SYSKEYUP)) {
        if (msg == WM_SYSKEYDOWN && !(lp & (1 << 30))) Handle(VK_F11);
        *result = 0;
        return true;
    }
    if (msg != WM_KEYDOWN) return false;
    const bool repeat = (lp & (1 << 30)) != 0;
    if (wp == VK_F1) {  // the launcher, over the running game: most settings change at once
        if (!repeat && !app::LauncherOverGame()) {
            LOGR("Shortcut: launcher");
            if (!app::OpenLauncherOverGame()) ToastText("Could not open the launcher");
        }
        *result = 0;
        return true;
    }
    if (is_h) {
        if (!repeat) g_open = !g_open;
        *result = 0;
        return true;
    }
    if (wp == VK_ESCAPE && g_open) {
        if (!repeat) g_open = false;
        *result = 0;
        return true;
    }
#if defined(_WIN32)
    const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
#else
    const bool ctrl = keys::Down(VK_CONTROL);
#endif
    if ((wp == VK_F2 || wp == VK_F4 || wp == VK_F6) && ctrl) {  // LOCAL (ETM) cheats
        if (!repeat) {
            bool& c = wp == VK_F2 ? etm_cheat_health : wp == VK_F4 ? etm_cheat_focus : etm_cheat_ammo;
            c = !c;
            Toast(wp == VK_F2 ? "Infinite health" : wp == VK_F4 ? "Infinite focus" : "Infinite ammo", c);
            app::Save();
            LOGR("etm: cheat %s %s (shortcut)", wp == VK_F2 ? "health" : wp == VK_F4 ? "focus" : "ammo", c ? "on" : "off");
        }
        *result = 0;
        return true;
    }
    switch (wp) {
        case VK_F3:
            if (ctrl) return false;  // the host's thread dump
            [[fallthrough]];
        case VK_F2: case VK_F4: case VK_F6: case VK_F7: case VK_F8: case VK_F11:
            if (!repeat) Handle(wp);
            *result = 0;
            return true;
    }
    return false;  // Ctrl+F3 (debug), F5, F9 stay with the host
}

struct Pad {
    const char *a, *b, *x, *y, *l3, *r3, *back, *lt;
};
// by input::Family() - 1: Xbox, PS4, PS5, Switch (as button_prompts.cpp's names, plus the Back button's own name)
constexpr Pad kPads[] = {
    {"A", "B", "X", "Y", "L3", "R3", "View", "LT"},
    {"Cross", "Circle", "Square", "Triangle", "L3", "R3", "Share", "L2"},
    {"Cross", "Circle", "Square", "Triangle", "L3", "R3", "Create", "L2"},
    {"B", "A", "Y", "X", "L-stick click", "R-stick click", "-", "ZL"},
};

int PadFamily() {
    if (const char* v = std::getenv("ETM_PAD_NAMES")) {  // same override as button_prompts.cpp
        if (!std::strcmp(v, "xbox")) return 1;
        if (!std::strcmp(v, "ps4")) return 2;
        if (!std::strcmp(v, "ps5")) return 3;
        if (!std::strcmp(v, "switch")) return 4;
    }
    return input::Family(0);
}

const ImVec4 kGreen(0.3f, 1.0f, 0.4f, 1), kRed(1.0f, 0.45f, 0.35f, 1), kGrey(0.65f, 0.65f, 0.65f, 1);

void Row(float col, const char* key, const char* what, const char* state = nullptr, bool on = true) {
    ImGui::TextColored(ImVec4(1, 0.9f, 0.4f, 1), "%s", key);
    ImGui::SameLine(col);
    ImGui::Text("%s", what);
    if (state) {
        ImGui::SameLine();
        ImGui::TextColored(on ? kGreen : kRed, "%s", state);
    }
}

}  // namespace

// kGame.ui: after the quick save and achievement lines
void EtmShortcutsUi() {
    ImGuiIO& io = ImGui::GetIO();
    const float h = io.DisplaySize.y, w16 = std::min(io.DisplaySize.x, h * 16.0f / 9.0f);
    const float scale = std::max(0.6f, h / 1080.0f * 1.15f);  // by the window's height: the same size on any width
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                                   ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_AlwaysAutoResize;
    // toast, bottom centre of the 16:9 part
    {
        std::string t;
        float age = 0;
        {
            std::lock_guard l(g_mu);
            if (!g_toast.empty()) {
                age = std::chrono::duration<float>(Clock::now() - g_toast_at).count();
                if (age > 2.5f) g_toast.clear();
                else t = g_toast;
            }
        }
        if (!t.empty()) {
            float a = age > 2.0f ? (2.5f - age) / 0.5f : 1.0f;
            ImGui::SetNextWindowBgAlpha(0.8f * a);
            ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, h * 0.9f), ImGuiCond_Always, ImVec2(0.5f, 1));
            ImGui::Begin("##etm_toast", nullptr, flags);
            ImGui::SetWindowFontScale(scale);
            ImGui::TextColored(ImVec4(0.3f, 1.0f, 0.4f, a), "%s", t.c_str());
            ImGui::End();
        }
    }
    // statistics: always the screen's own top left corner, whatever its shape or size
    if (const uint32_t mode = app::Get().stats_overlay) {
        const app::LiveStats v = app::ReadLiveStats();
        const bool made = app::Get().frame_generation && v.shown > v.fps * 1.2;
        ImGui::SetNextWindowBgAlpha(0.55f);
#if defined(XBE_APPLE)
        // top centre: a phone's rounded corners and the camera cutout cover the top left
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, h * 0.012f), ImGuiCond_Always, ImVec2(0.5f, 0));
#else
        ImGui::SetNextWindowPos(ImVec2(h * 0.012f, h * 0.012f), ImGuiCond_Always);
#endif
        ImGui::Begin("##etm_stats", nullptr, flags);
        ImGui::SetWindowFontScale(scale);
        if (made) {
            ImGui::TextColored(kGreen, "%.0f FPS", v.shown);
            ImGui::SameLine();
            ImGui::TextColored(kGrey, "(game %.0f)", v.fps);
        } else {
            ImGui::TextColored(kGreen, "%.0f FPS", v.fps);
        }
        if (mode == 2) {
            ImGui::Text("Frame time  %.1f ms  (worst %.0f)", v.ms, v.worst_ms);
            if (v.low > 0) ImGui::Text("1%% low  %.0f FPS", v.low);
            ImGui::Text("CPU  %.0f%%", v.cpu);
            if (v.gpu >= 0) ImGui::Text("GPU  %.0f%%  %s", v.gpu, v.gpu_name.c_str());
            else ImGui::Text("GPU  %s", v.gpu_name.c_str());
            ImGui::Text("RAM  %.1f GB   VRAM  %.1f GB", v.ram_gb, v.vram_gb);
            ImGui::Text("%ux%u  %s", v.width, v.height, app::RendererName(app::Get().renderer));
            const bool fg = app::Get().frame_generation;
            ImGui::Text("Frame generation");
            ImGui::SameLine();
            ImGui::TextColored(fg ? kGreen : kGrey, "%s", fg ? "ON" : "OFF");
        }
        ImGui::End();
    }
    if (!g_open) return;

    const auto& s = app::Get();
    const int fam = PadFamily();
    const Pad& pn = kPads[fam >= 1 && fam <= 4 ? fam - 1 : 1];  // no pad: PlayStation-style names are never shown, see below
    const char* pad_label = fam == 1 ? "Xbox controller" : fam == 2 ? "PlayStation 4 controller"
                          : fam == 3 ? "PlayStation 5 controller" : fam == 4 ? "Switch controller" : "No controller connected";
    auto onoff = [](bool v) { return v ? "ON" : "OFF"; };

    ImGui::SetNextWindowBgAlpha(0.88f);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - h * 0.012f, h * 0.012f), ImGuiCond_Always, ImVec2(1, 0));  // always the top right corner
    ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(w16 * 0.92f, h * 0.94f));
    ImGui::Begin("##etm_shortcuts", nullptr, flags);
    ImGui::SetWindowFontScale(scale);
    // LOCAL (ETM) QA 2026-12-17: the key column was a fixed 4.2 em, and "Ctrl+F2" / "Create + L3" ran into the text
    // (seen at 1280x720, build52). Measure the widest key instead.
    float col = 0;
    {
        char k1[48], k2[48];
        std::snprintf(k1, sizeof(k1), "%s + %s", pn.back, pn.l3);
        std::snprintf(k2, sizeof(k2), "%s + %s", pn.back, pn.r3);
        for (const char* k : {"F1", "F11 / Alt+Enter", "Ctrl+F2", "Ctrl+F4", "Ctrl+F6", "F11", (const char*)k1, (const char*)k2, pn.r3})
            col = std::max(col, ImGui::CalcTextSize(k).x);
        col += ImGui::GetStyle().WindowPadding.x + ImGui::GetFontSize() * 0.8f;
    }
    ImGui::TextColored(kGreen, "Shortcuts");
    ImGui::SameLine();
    ImGui::TextColored(kGrey, "   H or Esc closes this");
    ImGui::Separator();
    Row(col, "H", "This menu");
    Row(col, "F1", "Launcher (the game keeps running)");
    Row(col, "F2", "Motion blur: ", onoff(s.motion_blur), s.motion_blur);
    Row(col, "F3", "Frame generation: ", onoff(s.frame_generation), s.frame_generation);
    Row(col, "F4", "On-screen statistics: ", s.stats_overlay == 0 ? "OFF" : s.stats_overlay == 1 ? "FPS" : "FULL", s.stats_overlay != 0);
    Row(col, "F5", "Quick save", etm_quick_save ? nullptr : " (off in settings)", false);
    Row(col, "F6", (std::string("Effects preset: ") + PresetName(CurrentPreset())).c_str());
    Row(col, "F7", "Ambient occlusion: ", onoff(s.fx_ssao != 0), s.fx_ssao != 0);
    Row(col, "F8", "Free camera: ", onoff(etm_free_camera), etm_free_camera);
    Row(col, "F9", "Quick load", etm_quick_save ? nullptr : " (off in settings)", false);
    Row(col, "F11 / Alt+Enter", s.display_mode == app::DisplayMode::Windowed ? "Display: windowed (switch to fullscreen)"
                                                                 : "Display: fullscreen (switch to windowed)");
    Row(col, "Ctrl+F2", "Infinite health: ", onoff(etm_cheat_health), etm_cheat_health);
    Row(col, "Ctrl+F4", "Infinite focus: ", onoff(etm_cheat_focus), etm_cheat_focus);
    Row(col, "Ctrl+F6", "Infinite ammo: ", onoff(etm_cheat_ammo), etm_cheat_ammo);
    ImGui::Spacing();
    ImGui::TextColored(kGreen, "%s", pad_label);
    ImGui::Separator();
    if (fam == 0) {
        ImGui::TextColored(kGrey, "Connect a controller to see its button names.");
    } else {
        char k[48], b[160];
        std::snprintf(k, sizeof(k), "%s + %s", pn.back, pn.l3);
        Row(col, k, "Quick save: ", etm_quick_save && etm_quick_save_pad ? "ON" : "OFF", etm_quick_save && etm_quick_save_pad);
        std::snprintf(k, sizeof(k), "%s + %s", pn.back, pn.r3);
        Row(col, k, "Quick load: ", etm_quick_save && etm_quick_save_pad ? "ON" : "OFF", etm_quick_save && etm_quick_save_pad);
        Row(col, pn.r3, "First person view: ", onoff(etm_free_camera), etm_free_camera);
        if (etm_pad_paddles == 1) {
            std::snprintf(b, sizeof(b), "Back buttons (Edge): right = %s, left = %s; Fn: right = %s, left = %s", pn.a, pn.x, pn.y, pn.b);
            ImGui::TextColored(kGrey, "%s", b);
        } else if (etm_pad_paddles == 2) {
            std::snprintf(b, sizeof(b), "Combat layout (Edge): right back = jump (%s), left back = focus (%s); right Fn = first person (%s), left Fn = throw (%s+%s)",
                          pn.a, pn.lt, pn.r3, pn.y, pn.b);
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 34.0f);
            ImGui::TextColored(kGrey, "%s", b);
            ImGui::PopTextWrapPos();
        } else {
            ImGui::TextColored(kGrey, "Edge back buttons: off (launcher, Controls)");
        }
    }
    ImGui::End();
}

namespace {
using namespace app::launcher;
RegisterRow r_shortcuts("Game", Toggle("Shortcut menu (H)", &etm_shortcut_menu,
                                       "H opens a list of every shortcut with the live state of each toggle. F1 opens the "
                                       "launcher over the running game. F3 frame generation, F4 statistics, F6 effects preset, F7 ambient occlusion, F8 free camera."));
}  // namespace

// installs the key hook (called once from game_info.cpp via the kGame table: message = EtmShortcutsMessage)
bool EtmKeyboardMessage(uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result);  // keyboard.cpp
bool EtmShortcutsOpen() { return g_open; }
bool EtmShortcutsMessage(void* h, uint32_t m, uintptr_t w, intptr_t l, intptr_t* r) {
    return EtmKeyboardMessage(m, w, l, r) || OnMessage(h, m, w, l, r);
}
