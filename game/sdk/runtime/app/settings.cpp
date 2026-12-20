// the settings file beside the exe
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <fstream>
#include <mutex>
#include <sstream>

#include <toml++/toml.hpp>

#include "app/app.h"
#include "audio/audio.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "platform/os.h"

namespace app {

namespace {

const char* kModes[] = {"fullscreen", "borderless", "windowed"};
// by Renderer
const char* kRenderers[] = {"d3d11", "d3d12", "vulkan"};

// settings files before the renderer key had direct3d = 11 or 12
Renderer ParseRenderer(const toml::table& t, Renderer fallback) {
    std::string name = t["renderer"].value_or(std::string());
    for (uint32_t i = 0; i < std::size(kRenderers); i++) {
        if (name == kRenderers[i]) return Renderer(i);
    }
    if (auto old = t["direct3d"].value<int64_t>()) return *old == 11 ? Renderer::D3D11 : Renderer::D3D12;
    return fallback;
}

std::filesystem::path File() { return ExeDir() / kGame.settings; }

}  // namespace

// Wine and Proton run Vulkan natively and Direct3D through a translation layer
Renderer DefaultRenderer() {
#if defined(_WIN32)
    if (GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version")) return Renderer::Vulkan;
    return gpu::D3D12Supported() ? Renderer::D3D12 : Renderer::D3D11;
#else
    return Renderer::Vulkan;  // MoltenVK, over Metal
#endif
}

Settings& Get() {
    static Settings s;
    return s;
}

void Load() {
    Settings& s = Get();
    toml::table t;
    try {
        t = toml::parse_file(File().string());
    } catch (...) {
        return;
    }
    std::string mode = t["display_mode"].value_or(std::string(kModes[uint32_t(s.display_mode)]));
    for (uint32_t i = 0; i < 3; i++)
        if (mode == kModes[i]) s.display_mode = DisplayMode(i);
    s.width = t["width"].value_or(s.width);
    s.height = t["height"].value_or(s.height);
    s.render_percent = t["render_percent"].value_or(s.render_percent);
    s.fps_cap = t["fps_cap"].value_or(s.fps_cap);
    s.vsync = t["vsync"].value_or(s.vsync);
    s.aniso = t["anisotropic_filtering"].value_or(s.aniso);
    s.renderer = ParseRenderer(t, s.renderer);
    s.custom_textures = t["custom_textures"].value_or(s.custom_textures);
    s.dump_textures = t["dump_textures"].value_or(s.dump_textures);
    s.texture_dump_format = std::min(t["texture_dump_format"].value_or(s.texture_dump_format), 1u);
    s.join_ip = t["join_ip"].value_or(s.join_ip);
    s.title_stats = t["title_stats"].value_or(s.title_stats);  // LOCAL (ETM)
    s.launcher_music = t["launcher_music"].value_or(s.launcher_music);  // LOCAL (ETM)
    s.stats_overlay = std::min(t["stats_overlay"].value_or(s.stats_overlay), 2u);  // LOCAL (ETM)
    s.frame_generation = t["frame_generation"].value_or(s.frame_generation);  // LOCAL (ETM)
    s.motion_blur = t["motion_blur"].value_or(s.motion_blur);  // LOCAL (ETM)
    s.fx_antialiasing = t["fx_antialiasing"].value_or(s.fx_antialiasing);  // LOCAL (ETM): post effects
    s.fx_colour_grade = ColourGrade(std::min(t["fx_colour_grade"].value_or(uint32_t(s.fx_colour_grade)), 2u));
    s.fx_sharpen = std::min(t["fx_sharpen"].value_or(s.fx_sharpen), 100u);
    s.fx_bloom = std::min(t["fx_bloom"].value_or(s.fx_bloom), 100u);
    s.fx_ssao = std::min(t["fx_ssao"].value_or(s.fx_ssao), 100u);  // LOCAL (ETM)
    s.touch_controls = std::min(t["touch_controls"].value_or(s.touch_controls), 2u);
    s.audio_output = std::min(t["audio_output"].value_or(s.audio_output), audio::kOutputMono);
    for (const Option& o : kGame.options) {
        if (o.flag) *o.flag = t[o.key].value_or(*o.flag);
        else *o.value = t[o.key].value_or(*o.value);
    }
    if (kGame.load) kGame.load(&t);
    s.vol_master = std::min(t["volume_master"].value_or(s.vol_master), 100u);  // LOCAL (ETM)
    s.vol_effects = std::min(t["volume_effects"].value_or(s.vol_effects), 100u);
    s.vol_streams = std::min(t["volume_music_speech"].value_or(s.vol_streams), 100u);
    audio::SetVolumes(s.vol_master, s.vol_effects, s.vol_streams);
    audio::SetOutputMode(s.audio_output);
}

namespace {

toml::table Table() {
    const Settings& s = Get();
    toml::table t{{"display_mode", kModes[uint32_t(s.display_mode)]},
                  {"width", int64_t(s.width)},
                  {"height", int64_t(s.height)},
                  {"render_percent", int64_t(s.render_percent)},
                  {"fps_cap", int64_t(s.fps_cap)},
                  {"vsync", s.vsync},
                  {"anisotropic_filtering", int64_t(s.aniso)},
                  {"renderer", kRenderers[uint32_t(s.renderer)]},
                  {"custom_textures", s.custom_textures},
                  {"dump_textures", s.dump_textures},
                  {"texture_dump_format", int64_t(s.texture_dump_format)},
                  {"join_ip", s.join_ip},
                  {"title_stats", s.title_stats},  // LOCAL (ETM)
                  {"launcher_music", s.launcher_music},  // LOCAL (ETM)
                  {"stats_overlay", int64_t(s.stats_overlay)},  // LOCAL (ETM)
                  {"frame_generation", s.frame_generation},  // LOCAL (ETM)
                  {"motion_blur", s.motion_blur},  // LOCAL (ETM)
                  {"fx_antialiasing", s.fx_antialiasing},  // LOCAL (ETM)
                  {"fx_colour_grade", int64_t(s.fx_colour_grade)},
                  {"fx_sharpen", int64_t(s.fx_sharpen)},
                  {"fx_bloom", int64_t(s.fx_bloom)},
                  {"fx_ssao", int64_t(s.fx_ssao)},  // LOCAL (ETM)
                  {"touch_controls", int64_t(s.touch_controls)},
                  {"audio_output", int64_t(s.audio_output)},
                  {"volume_master", int64_t(s.vol_master)},  // LOCAL (ETM)
                  {"volume_effects", int64_t(s.vol_effects)},
                  {"volume_music_speech", int64_t(s.vol_streams)}};
    for (const Option& o : kGame.options) {
        if (o.flag) t.insert(o.key, *o.flag);
        else t.insert(o.key, int64_t(*o.value));
    }
    if (kGame.save) kGame.save(&t);
    return t;
}

}  // namespace

// written beside the real file and renamed over it, so a crash mid save keeps the old settings
static void Write(const toml::table& t) {
    std::filesystem::path tmp = File();
    tmp += ".tmp";
    std::ofstream f(tmp);
    f << t << "\n";
    f.close();
    if (f) os::Replace(tmp, File());
}

void Save() { Write(Table()); }

void SaveFlag(const char* key, bool value) {
    toml::table t;
    try {
        t = toml::parse_file(File().string());
    } catch (...) {  // none yet: everything as it is now
        t = Table();
    }
    t.insert_or_assign(key, value);
    Write(t);
}

void LogSettings() {
    std::ostringstream text;
    text << Table();
    std::istringstream lines(text.str());
    LOGR("Settings:");
    for (std::string line; std::getline(lines, line);)
        if (!line.empty()) LOGR("  %s", line.c_str());
}

#if !defined(_WIN32)
// Apple: the drawable is the screen (iOS) or the window's content (macOS); the picture's rectangle within it is the output
Mode Desktop() { return Drawable(); }

Mode Output() {
    Rect r = PresentRect();
    return {r.width, r.height};
}

Mode CachedOutput() { return Output(); }
#else
Mode Desktop() {
    HMONITOR mon = MonitorFromWindow(static_cast<HWND>(Window()), MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    // LOCAL (ETM): the current mode, not the registry one: on the test PC the registry said 1024x768 while the desktop
    // ran 3440x1440 (launcher drew blank, borderless output 1024x768). A mode the game set itself only happens with an
    // explicit width/height, and then Output() does not ask for the desktop.
    if (GetMonitorInfoW(mon, &mi) && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm))
        return {dm.dmPelsWidth, dm.dmPelsHeight};
    return {uint32_t(GetSystemMetrics(SM_CXSCREEN)), uint32_t(GetSystemMetrics(SM_CYSCREEN))};
}

Mode Output() {
    const Settings& s = Get();
    if (s.width && s.height) return {s.width, s.height};
    return Desktop();
}

// Output for every frame: the desktop mode lookup reads the registry, so it runs again only when the resolution
// setting or the window's monitor changes
Mode CachedOutput() {
    struct Key {
        uint32_t width;
        uint32_t height;
        HMONITOR monitor;
        bool operator==(const Key&) const = default;
    };
    static std::mutex lock;
    static Key key{};
    static Mode mode{};
    const Settings& s = Get();
    Key now{s.width, s.height, MonitorFromWindow(static_cast<HWND>(Window()), MONITOR_DEFAULTTOPRIMARY)};
    std::lock_guard<std::mutex> guard(lock);
    if (!(now == key) || !mode.height) {
        key = now;
        mode = Output();
    }
    return mode;
}
#endif

// asked per frame and per HUD quad: CachedOutput costs a monitor lookup, the registry only on a change
bool Widescreen() {
    Mode m = CachedOutput();
    return m.width * 2 >= m.height * 3;  // 3:2 or wider
}

float RenderScale(uint32_t guest_height) {
    float h = CachedOutput().height * (Get().render_percent / 100.0f);
    return guest_height ? std::max(h / guest_height, 0.1f) : 1.0f;
}

}  // namespace app
