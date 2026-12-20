// platform/os.h on Apple
#include "platform/os.h"

#import <Foundation/Foundation.h>
#include <SDL3/SDL.h>
#include <pthread.h>
#include <strings.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <thread>
#include <vector>

namespace os {

namespace {
std::vector<std::string> g_args;

// SDL's message boxes run on the main thread; another thread hands its box over and waits
int ShowBox(const std::string& text, bool question) {
    SDL_MessageBoxButtonData buttons[2] = {};
    int count = 1;
    if (question) {
        buttons[0] = {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "No"};
        buttons[1] = {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, "Yes"};
        count = 2;
    } else {
        buttons[0] = {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "OK"};
    }
    SDL_MessageBoxData box = {};
    box.flags = question ? SDL_MESSAGEBOX_WARNING : SDL_MESSAGEBOX_ERROR;
    box.title = "Enter the Matrix";
    box.message = text.c_str();
    box.numbuttons = count;
    box.buttons = buttons;
    int chosen = 0;
    auto show = [&] {
        if (!SDL_ShowMessageBox(&box, &chosen)) chosen = 0;
    };
    if ([NSThread isMainThread]) {
        show();
        return chosen;
    }
    dispatch_sync(dispatch_get_main_queue(), ^{
      show();
    });
    return chosen;
}
}  // namespace

void SetArgs(int argc, char** argv) {
    g_args.assign(argv, argv + argc);
}

void SleepMs(uint32_t ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

FILE* Open(const std::filesystem::path& path, const char* mode) { return std::fopen(path.c_str(), mode); }

int Seek64(FILE* f, int64_t offset, int whence) { return fseeko(f, off_t(offset), whence); }

bool Replace(const std::filesystem::path& tmp, const std::filesystem::path& dst) {
    if (FILE* f = std::fopen(tmp.c_str(), "rb")) {
        fsync(fileno(f));
        std::fclose(f);
    }
    return std::rename(tmp.c_str(), dst.c_str()) == 0;
}

void NameThread(const char* name) { pthread_setname_np(name); }

void SetEnv(const char* name, const char* value) { setenv(name, value, 1); }

std::filesystem::path EnvPath(const char* name) {
    const char* v = std::getenv(name);
    return v ? std::filesystem::path(v) : std::filesystem::path();
}

void KeepAwake(bool on) {
    // UIKit's idle timer and the display sleep assertion belong to the main thread
    SDL_RunOnMainThread(
        [](void* p) {
            if (p)
                SDL_DisableScreenSaver();
            else
                SDL_EnableScreenSaver();
        },
        on ? reinterpret_cast<void*>(1) : nullptr, false);
}

bool ExtIs(const std::filesystem::path& path, const char* ext) {
    return strcasecmp(path.extension().c_str(), ext) == 0;
}

bool HasArg(const char* arg) {
    for (size_t i = 1; i < g_args.size(); i++)
        if (g_args[i] == arg) return true;
    return false;
}

std::string ArgValue(const char* arg) {
    for (size_t i = 1; i + 1 < g_args.size(); i++)
        if (g_args[i] == arg) return g_args[i + 1];
    return {};
}

void DebugBreak() { __builtin_debugtrap(); }

std::string Narrow(const wchar_t* text) {
    std::string out;
    if (!text) return out;
    for (; *text; text++) {
        uint32_t c = uint32_t(*text);
        if (c < 0x80) {
            out += char(c);
        } else if (c < 0x800) {
            out += char(0xC0 | (c >> 6));
            out += char(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            out += char(0xE0 | (c >> 12));
            out += char(0x80 | ((c >> 6) & 0x3F));
            out += char(0x80 | (c & 0x3F));
        } else {
            out += char(0xF0 | (c >> 18));
            out += char(0x80 | ((c >> 12) & 0x3F));
            out += char(0x80 | ((c >> 6) & 0x3F));
            out += char(0x80 | (c & 0x3F));
        }
    }
    return out;
}

void Alert(const std::string& text) { ShowBox(text, false); }

bool Confirm(const std::string& text) { return ShowBox(text, true) == 1; }

}  // namespace os
