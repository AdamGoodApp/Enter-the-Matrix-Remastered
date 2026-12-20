// core/keys.h on Apple: Windows virtual keys over SDL's keyboard state
#include "core/keys.h"

#include <windows.h>

#include <SDL3/SDL.h>

#include <atomic>
#include <mutex>

#include "app/app.h"

namespace keys {

namespace {

SDL_Scancode ToScancode(int vk) {
    if (vk >= 'A' && vk <= 'Z') return SDL_Scancode(SDL_SCANCODE_A + (vk - 'A'));
    if (vk >= '1' && vk <= '9') return SDL_Scancode(SDL_SCANCODE_1 + (vk - '1'));
    if (vk == '0') return SDL_SCANCODE_0;
    if (vk >= VK_F1 && vk <= VK_F12) return SDL_Scancode(SDL_SCANCODE_F1 + (vk - VK_F1));
    if (vk >= VK_NUMPAD1 && vk <= VK_NUMPAD9) return SDL_Scancode(SDL_SCANCODE_KP_1 + (vk - VK_NUMPAD1));
    switch (vk) {
        case VK_NUMPAD0: return SDL_SCANCODE_KP_0;
        case VK_BACK: return SDL_SCANCODE_BACKSPACE;
        case VK_TAB: return SDL_SCANCODE_TAB;
        case VK_RETURN: return SDL_SCANCODE_RETURN;
        case VK_PAUSE: return SDL_SCANCODE_PAUSE;
        case VK_CAPITAL: return SDL_SCANCODE_CAPSLOCK;
        case VK_ESCAPE: return SDL_SCANCODE_ESCAPE;
        case VK_SPACE: return SDL_SCANCODE_SPACE;
        case VK_PRIOR: return SDL_SCANCODE_PAGEUP;
        case VK_NEXT: return SDL_SCANCODE_PAGEDOWN;
        case VK_END: return SDL_SCANCODE_END;
        case VK_HOME: return SDL_SCANCODE_HOME;
        case VK_LEFT: return SDL_SCANCODE_LEFT;
        case VK_UP: return SDL_SCANCODE_UP;
        case VK_RIGHT: return SDL_SCANCODE_RIGHT;
        case VK_DOWN: return SDL_SCANCODE_DOWN;
        case VK_INSERT: return SDL_SCANCODE_INSERT;
        case VK_DELETE: return SDL_SCANCODE_DELETE;
        case VK_LWIN: return SDL_SCANCODE_LGUI;
        case VK_RWIN: return SDL_SCANCODE_RGUI;
        case VK_APPS: return SDL_SCANCODE_APPLICATION;
        case VK_MULTIPLY: return SDL_SCANCODE_KP_MULTIPLY;
        case VK_ADD: return SDL_SCANCODE_KP_PLUS;
        case VK_SUBTRACT: return SDL_SCANCODE_KP_MINUS;
        case VK_DECIMAL: return SDL_SCANCODE_KP_PERIOD;
        case VK_DIVIDE: return SDL_SCANCODE_KP_DIVIDE;
        case VK_NUMLOCK: return SDL_SCANCODE_NUMLOCKCLEAR;
        case VK_SCROLL: return SDL_SCANCODE_SCROLLLOCK;
        case VK_LSHIFT: return SDL_SCANCODE_LSHIFT;
        case VK_RSHIFT: return SDL_SCANCODE_RSHIFT;
        case VK_LCONTROL: return SDL_SCANCODE_LCTRL;
        case VK_RCONTROL: return SDL_SCANCODE_RCTRL;
        case VK_LMENU: return SDL_SCANCODE_LALT;
        case VK_RMENU: return SDL_SCANCODE_RALT;
        case VK_OEM_1: return SDL_SCANCODE_SEMICOLON;
        case VK_OEM_PLUS: return SDL_SCANCODE_EQUALS;
        case VK_OEM_COMMA: return SDL_SCANCODE_COMMA;
        case VK_OEM_MINUS: return SDL_SCANCODE_MINUS;
        case VK_OEM_PERIOD: return SDL_SCANCODE_PERIOD;
        case VK_OEM_2: return SDL_SCANCODE_SLASH;
        case VK_OEM_3: return SDL_SCANCODE_GRAVE;
        case VK_OEM_4: return SDL_SCANCODE_LEFTBRACKET;
        case VK_OEM_5: return SDL_SCANCODE_BACKSLASH;
        case VK_OEM_6: return SDL_SCANCODE_RIGHTBRACKET;
        case VK_OEM_7: return SDL_SCANCODE_APOSTROPHE;
        case VK_OEM_102: return SDL_SCANCODE_NONUSBACKSLASH;
    }
    return SDL_SCANCODE_UNKNOWN;
}

std::mutex g_mouse_lock;
int g_dx = 0, g_dy = 0, g_wheel = 0;
std::atomic<int> g_grab{-1};  // -1 not set yet

}  // namespace

bool Down(int vk) {
    // the either-side codes
    if (vk == VK_SHIFT) return Down(VK_LSHIFT) || Down(VK_RSHIFT);
    if (vk == VK_CONTROL) return Down(VK_LCONTROL) || Down(VK_RCONTROL);
    if (vk == VK_MENU) return Down(VK_LMENU) || Down(VK_RMENU);
    if (vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_MBUTTON || vk == VK_XBUTTON1 || vk == VK_XBUTTON2) {
        SDL_MouseButtonFlags b = SDL_GetMouseState(nullptr, nullptr);
        switch (vk) {
            case VK_LBUTTON: return (b & SDL_BUTTON_LMASK) != 0;
            case VK_RBUTTON: return (b & SDL_BUTTON_RMASK) != 0;
            case VK_MBUTTON: return (b & SDL_BUTTON_MMASK) != 0;
            case VK_XBUTTON1: return (b & SDL_BUTTON_X1MASK) != 0;
            default: return (b & SDL_BUTTON_X2MASK) != 0;
        }
    }
    SDL_Scancode sc = ToScancode(vk);
    if (sc == SDL_SCANCODE_UNKNOWN) return false;
    int count = 0;
    const bool* state = SDL_GetKeyboardState(&count);
    return state && int(sc) < count && state[sc];
}

std::string Name(int vk) {
    switch (vk) {
        case VK_LBUTTON: return "Mouse left";
        case VK_RBUTTON: return "Mouse right";
        case VK_MBUTTON: return "Mouse middle";
        case VK_XBUTTON1: return "Mouse 4";
        case VK_XBUTTON2: return "Mouse 5";
        case VK_SHIFT: return "Shift";
        case VK_CONTROL: return "Ctrl";
        case VK_MENU: return "Alt";
    }
    SDL_Scancode sc = ToScancode(vk);
    const char* n = sc == SDL_SCANCODE_UNKNOWN ? "" : SDL_GetScancodeName(sc);
    if (n && *n) return n;
    char buf[16];
    std::snprintf(buf, sizeof buf, "Key %d", vk);
    return buf;
}

bool Focused() { return SDL_GetKeyboardFocus() != nullptr; }

int FromScancode(int sdl_scancode) {
    static int table[SDL_SCANCODE_COUNT] = {};
    static std::once_flag once;
    std::call_once(once, [] {
        for (int vk = 1; vk < 256; vk++) {
            SDL_Scancode sc = ToScancode(vk);
            if (sc != SDL_SCANCODE_UNKNOWN && !table[sc]) table[sc] = vk;
        }
    });
    return sdl_scancode > 0 && sdl_scancode < SDL_SCANCODE_COUNT ? table[sdl_scancode] : 0;
}

void AddMouse(int dx, int dy, int wheel) {
    std::lock_guard<std::mutex> lock(g_mouse_lock);
    g_dx += dx;
    g_dy += dy;
    g_wheel += wheel;
}

void TakeMouse(int& dx, int& dy, int& wheel) {
    std::lock_guard<std::mutex> lock(g_mouse_lock);
    dx = g_dx;
    dy = g_dy;
    wheel = g_wheel;
    g_dx = g_dy = g_wheel = 0;
}

void Grab(bool on) {
    if (g_grab.exchange(on ? 1 : 0) == (on ? 1 : 0)) return;
    // SDL's window calls belong to the main thread
    SDL_RunOnMainThread(
        [](void* p) {
            if (auto* w = static_cast<SDL_Window*>(app::Window())) SDL_SetWindowRelativeMouseMode(w, p != nullptr);
        },
        on ? reinterpret_cast<void*>(1) : nullptr, false);
}

}  // namespace keys
