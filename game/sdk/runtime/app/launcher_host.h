#pragma once
// Apple: what the launcher (launcher.cpp) asks of the platform in place of its Win32 window and Direct3D 11. It draws
// with Metal into a view of its own over the game's (platform/apple/launcher_host.mm), with its own ImGui context.
#include <cstdint>
#include <filesystem>
#include <functional>
#include <utility>
#include <vector>

struct ImFont;

namespace app::launcher_host {

bool Open(bool in_game);  // the view, Metal and the ImGui context, current on this thread; false: no launcher
void Close();
bool Pump();     // the app's events; false: the app is quitting
bool Focused();  // the launcher has the keyboard
bool Hidden();   // minimised or in the background: nothing is drawn
void NewFrame();  // the platform and renderer frame; ImGui::NewFrame is the caller's
bool Render(bool opaque);  // ImGui::GetDrawData() on the screen; false: drawing failed for good
ImFont* LoadFont(bool mono, float size);  // the launcher's fonts, bundled with the app
// the system's file picker; chosen runs on this thread with the file or folder once one is picked
void PickGameFile(std::function<void(std::filesystem::path)> chosen);
void OpenFolder(const std::filesystem::path& dir);
struct Screen {
    uint32_t width, height, hz;
};
Screen ReadScreen();
std::vector<std::pair<uint32_t, uint32_t>> Modes();  // the display's sizes

}  // namespace app::launcher_host
