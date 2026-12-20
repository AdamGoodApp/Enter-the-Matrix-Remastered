// The host on Apple (in place of app/main.cpp, splash.cpp and handover.cpp): the SDL window with its Metal view, the
// event loop, crash logging, the app folder; the game is described by app::kGame
#import <Foundation/Foundation.h>
#import <QuartzCore/CAMetalLayer.h>
#if defined(XBE_IOS)
#import <UIKit/UIKit.h>
#endif

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <imgui.h>
#include <signal.h>
#include <windows.h>  // platform/compat: the virtual keys and window messages kGame.message takes

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#include "app/app.h"
#include "audio/audio.h"
#include "core/input.h"
#include "core/keys.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "image_symbols.h"
#include "kernel/kernel.h"
#include "platform/apple/app_apple.h"
#include "platform/os.h"

#if defined(XBE_IOS)
void EtmInstallLayout(SDL_Window* window);  // layout_ios.mm: the touch controller and the Duo's split
#endif

// imconfig_xbe.h: the current ImGui context, one a thread
thread_local ImGuiContext* XbeImGuiTLS = nullptr;

namespace app {

namespace {

SDL_Window* g_window = nullptr;
SDL_MetalView g_view = nullptr;
void* g_layer = nullptr;
ImGuiContext* g_game_imgui = nullptr;
std::atomic<uint32_t> g_drawable_w{0}, g_drawable_h{0}, g_refresh{0};
std::mutex g_rect_lock;
Rect g_rect{};
bool g_rect_set = false;  // the layout has set one (iOS); else the whole drawable
std::atomic<bool> g_suspended{false};
std::mutex g_suspend_lock;
std::condition_variable g_resumed;
std::atomic<bool> g_quit{false};
Uint32 g_apply_event = 0;

void ReadDrawable() {
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(g_window, &w, &h);
    g_drawable_w = uint32_t(std::max(w, 0));
    g_drawable_h = uint32_t(std::max(h, 0));
    if (const SDL_DisplayMode* m = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(g_window)))
        g_refresh = m->refresh_rate > 1 ? uint32_t(std::lround(m->refresh_rate)) : 0;
}

// crash: the fault, its guest address and the guest stack into the log, then the default action
void Crash(int sig, siginfo_t* info, void*) {
    const uintptr_t at = reinterpret_cast<uintptr_t>(info ? info->si_addr : nullptr);
    const uintptr_t base = reinterpret_cast<uintptr_t>(kernel::g_base);
    LOGE("signal %d at %p%s", sig, reinterpret_cast<void*>(at), "");
    if (base && at >= base && at - base < (1ull << 32)) LOGE("  guest %08llX", (unsigned long long)(at - base));
    if (kernel::Thread* t = kernel::Current(); t && t->ctx) {
        LOGE("  on guest thread %X", t->id);
        kernel::LogGuestStack(*t->ctx, 256);
    }
    logx::Flush();
    signal(sig, SIG_DFL);
    raise(sig);
}

void InstallCrashLog() {
    struct sigaction sa {};
    sa.sa_sigaction = Crash;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    for (int sig : {SIGSEGV, SIGBUS, SIGILL, SIGABRT, SIGFPE}) sigaction(sig, &sa, nullptr);
}

void DumpThreads() {
    gpu::g_capture = true;
    for (auto& t : kernel::Threads())
        if (t->ctx) {
            LOGI("thread %X", t->id);
            kernel::LogGuestStack(*t->ctx, 32);
        }
}

// main thread: the window as the display mode asks (macOS); iOS is always the whole screen
void ApplyNow() {
#if !defined(XBE_IOS)
    const Settings& s = Get();
    if (s.display_mode == DisplayMode::Windowed) {
        SDL_SetWindowFullscreen(g_window, false);
        int w = int(s.width), h = int(s.height);
        if (!w || !h) {
            w = 1280;
            h = 720;
        }
        SDL_SetWindowSize(g_window, w, h);
        SDL_SetWindowPosition(g_window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    } else {
        SDL_SetWindowFullscreen(g_window, true);
    }
#endif
}

// lifecycle notices come synchronously on iOS: the GPU must be idle before the app is in the background
bool SDLCALL Lifecycle(void*, SDL_Event* e) {
    switch (e->type) {
        case SDL_EVENT_WILL_ENTER_BACKGROUND:
            if (!g_suspended.exchange(true)) {
                Save();
                audio::PauseOutput(true);
                logx::Flush();
            }
            break;
        case SDL_EVENT_DID_ENTER_FOREGROUND:
            if (g_suspended.exchange(false)) {
                audio::PauseOutput(false);
                std::lock_guard l(g_suspend_lock);
                g_resumed.notify_all();
            }
            break;
        default: break;
    }
    return true;
}

void HostKey(int vk, bool repeat) {
    if (vk == VK_F3 && keys::Down(VK_CONTROL)) DumpThreads();
    if (repeat) return;
    switch (vk) {
        case VK_F1:
            LOGR("Keys: F1 launcher, F2 motion blur, F3 frame generation (Ctrl+F3 thread dump), F4 statistics, F5 quick "
                 "save, F9 quick load, F11 fullscreen");
            break;
        case VK_F2:
            Get().motion_blur = !Get().motion_blur;
            Save();
            LOGR("Motion blur %s", Get().motion_blur ? "on" : "off");
            break;
        case VK_F5:
            if (input::g_quick_save) input::g_quick_save();
            else LOGR("Quick save: not available yet");
            break;
        case VK_F9:
            if (input::g_quick_load) input::g_quick_load();
            else LOGR("Quick load: not available yet");
            break;
#if !defined(XBE_IOS)
        case VK_F11:
            Get().display_mode =
                Get().display_mode == DisplayMode::Fullscreen ? DisplayMode::Windowed : DisplayMode::Fullscreen;
            Save();
            ApplyNow();
            break;
#endif
        default: break;
    }
}

void GameKey(const SDL_KeyboardEvent& k) {
    int vk = keys::FromScancode(int(k.scancode));
    if (!vk) return;
    const bool down = k.type == SDL_EVENT_KEY_DOWN;
    uint32_t msg = down ? WM_KEYDOWN : WM_KEYUP;
    // Alt+Return: the system key Windows sends
    if (vk == VK_RETURN && (k.mod & SDL_KMOD_ALT)) msg = down ? WM_SYSKEYDOWN : WM_SYSKEYUP;
    intptr_t result = 0;
    const intptr_t lp = k.repeat ? intptr_t(1) << 30 : 0;
    if (kGame.message && kGame.message(nullptr, msg, uintptr_t(vk), lp, &result)) return;
    if (down && msg == WM_KEYDOWN) HostKey(vk, k.repeat);
}

}  // namespace

namespace apple {

SDL_Window* MainWindow() { return g_window; }

void SetPresentRect(const Rect& r) {
    std::lock_guard l(g_rect_lock);
    g_rect = r;
    g_rect_set = true;
}

bool PumpEvents(bool game, int wait_ms) {
    SDL_Event e;
    bool have = wait_ms > 0 ? SDL_WaitEventTimeout(&e, wait_ms) : SDL_PollEvent(&e);
    while (have) {
        switch (e.type) {
            case SDL_EVENT_QUIT:
                g_quit = true;
                break;
            case SDL_EVENT_GAMEPAD_ADDED:
            case SDL_EVENT_GAMEPAD_REMOVED:
                input::OnDeviceEvent(e.type, e.gdevice.which);
                break;
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
            case SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED:
                ReadDrawable();
                break;
            case SDL_EVENT_KEY_DOWN:
            case SDL_EVENT_KEY_UP:
                if (game) GameKey(e.key);
                break;
            case SDL_EVENT_MOUSE_MOTION:
                if (game) keys::AddMouse(int(std::lround(e.motion.xrel)), int(std::lround(e.motion.yrel)), 0);
                break;
            case SDL_EVENT_MOUSE_WHEEL:
                if (game && e.wheel.y != 0) keys::AddMouse(0, 0, e.wheel.y > 0 ? 1 : -1);
                break;
            default:
                if (e.type == g_apply_event) ApplyNow();
                break;
        }
        have = SDL_PollEvent(&e);
    }
    return !g_quit;
}

}  // namespace apple

std::filesystem::path ExeDir() {
    static const std::filesystem::path dir = [] {
        @autoreleasepool {
#if defined(XBE_IOS)
            NSURL* docs = [NSFileManager.defaultManager URLsForDirectory:NSDocumentDirectory
                                                               inDomains:NSUserDomainMask].firstObject;
            return std::filesystem::path(docs.path.UTF8String);
#else
            NSURL* support = [NSFileManager.defaultManager URLsForDirectory:NSApplicationSupportDirectory
                                                                  inDomains:NSUserDomainMask].firstObject;
            return std::filesystem::path(support.path.UTF8String) / "Enter the Matrix Remastered";
#endif
        }
    }();
    return dir;
}

std::filesystem::path ResourceDir() {
    static const std::filesystem::path dir = [] {
        const char* base = SDL_GetBasePath();
        return base ? std::filesystem::path(base) : std::filesystem::path();
    }();
    return dir;
}

int Instance() { return 0; }

void* Window() { return g_window; }

void* NativeLayer() { return g_layer; }

Mode Drawable() { return {g_drawable_w.load(), g_drawable_h.load()}; }

Rect PresentRect() {
    std::lock_guard l(g_rect_lock);
    if (g_rect_set) return g_rect;
    return {0, 0, g_drawable_w.load(), g_drawable_h.load()};
}

bool Suspended() { return g_suspended; }

void WaitWhileSuspended() {
    if (!g_suspended) return;
    std::unique_lock l(g_suspend_lock);
    g_resumed.wait(l, [] { return !g_suspended.load(); });
}

ImGuiContext* GameImGui() { return g_game_imgui; }

void UiNewFrame() {
    using clock = std::chrono::steady_clock;
    static clock::time_point last = clock::now();
    const clock::time_point now = clock::now();
    ImGuiIO& io = ImGui::GetIO();
    const Rect r = PresentRect();
    io.DisplaySize = ImVec2(float(std::max(r.width, 1u)), float(std::max(r.height, 1u)));
    io.DisplayFramebufferScale = ImVec2(1, 1);
    io.DeltaTime = std::max(std::chrono::duration<float>(now - last).count(), 1e-4f);
    last = now;
}

std::recursive_mutex& UiLock() {
    static std::recursive_mutex m;
    return m;
}

void ApplyDisplay() {
    SDL_Event e{};
    e.type = g_apply_event;
    SDL_PushEvent(&e);
}

uint32_t ScreenRefreshRate() { return g_refresh; }

void Pace() {
    using clock = std::chrono::steady_clock;
    static clock::time_point next = clock::now();
    uint32_t cap = Get().fps_cap;
    if (cap == kFpsCapRefresh) cap = ScreenRefreshRate();
    auto now = clock::now();
    if (!cap) {
        next = now;
        return;
    }
    auto period = std::chrono::nanoseconds(1000000000ull / cap);
    next += period;
    if (next < now - period) next = now;
    while (clock::now() + std::chrono::milliseconds(2) < next) os::SleepMs(1);
    while (clock::now() < next) std::this_thread::yield();
}

// no splash and no handover on Apple: the game shows in the app's one window
bool OpenSplash() { return false; }
void SplashFirstFrame() {}
void CloseSplash() {}
void OpenGameWindow(bool) {}
bool StartHandover() { return false; }
bool HandingOver() { return false; }
void FinishHandover() {}

}  // namespace app

int main(int argc, char** argv) {
    os::SetArgs(argc, argv);
    app::InstallCrashLog();
    std::error_code ec;
    for (const char* sub : {"assets", "hdd", "logs", "textures/replacement"})
        std::filesystem::create_directories(app::ExeDir() / sub, ec);
    logx::Init((app::ExeDir() / "logs").string(), app::kGame.log, false);
    app::Load();

#if defined(XBE_IOS)
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight Portrait PortraitUpsideDown");
    SDL_SetHint(SDL_HINT_IOS_HIDE_HOME_INDICATOR, "2");  // dim; the first swipe shows it, the second goes home
#endif
    SDL_SetHint(SDL_HINT_AUDIO_CATEGORY, "playback");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD | SDL_INIT_AUDIO)) {
        LOGE("SDL failed to start: %s", SDL_GetError());
        logx::Flush();
        return 1;
    }
    app::g_apply_event = SDL_RegisterEvents(1);
    SDL_AddEventWatch(app::Lifecycle, nullptr);

    const app::Settings& s = app::Get();
    SDL_WindowFlags flags = SDL_WINDOW_METAL | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_RESIZABLE;
#if defined(XBE_IOS)
    flags |= SDL_WINDOW_FULLSCREEN | SDL_WINDOW_BORDERLESS;
    int w = 0, h = 0;
#else
    if (s.display_mode != app::DisplayMode::Windowed) flags |= SDL_WINDOW_FULLSCREEN;
    int w = int(s.width), h = int(s.height);
    if (!w || !h) {
        w = 1280;
        h = 720;
    }
#endif
    const std::string title = os::Narrow(app::kGame.title);
    app::g_window = SDL_CreateWindow(title.c_str(), w, h, flags);
    if (!app::g_window) {
        LOGE("window: %s", SDL_GetError());
        os::Alert("The game's window could not be opened.");
        return 1;
    }
    app::g_view = SDL_Metal_CreateView(app::g_window);
    app::g_layer = app::g_view ? SDL_Metal_GetLayer(app::g_view) : nullptr;
    if (!app::g_layer) {
        LOGE("window: no Metal layer: %s", SDL_GetError());
        os::Alert("The game's window could not be opened.");
        return 1;
    }
    app::ReadDrawable();
#if defined(XBE_IOS)
    EtmInstallLayout(app::g_window);
#endif

    if (app::kGame.init) app::kGame.init();
    app::LogSystem();

    app::GameFiles game;
    if (!app::RunLauncher()) {
        logx::Flush();
        return 0;
    }
    if (!app::FindGame(game)) return 1;
    if (!app::PrepareGameCode(game)) return 1;

    // the overlay's ImGui context, current on the threads that draw it (render_thread.cpp, vulkan.cpp)
    IMGUI_CHECKVERSION();
    app::g_game_imgui = ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendPlatformName = "xbe_apple";
    ImGui::SetCurrentContext(nullptr);

    input::Init();
    if (app::kGame.window) app::kGame.window(app::g_window);
    if (!kernel::Boot(std::move(game.xbe), IMAGE_XBE, game.dir.string(), (app::ExeDir() / "hdd").string())) {
        os::Alert("The game failed to start, see the log in the logs folder.");
        return 1;
    }
    app::StartTitleStats();

    while (app::apple::PumpEvents(true, 4)) app::RunPendingLauncher();
    app::Save();
    logx::Flush();
    kernel::Shutdown(0);
}
