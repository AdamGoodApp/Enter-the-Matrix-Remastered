#pragma once
// Apple: the keyboard and mouse by Windows virtual-key code (the codes settings.toml stores on every platform), over SDL.
#include <string>

namespace keys {

bool Down(int vk);         // held now; the mouse buttons too (VK_LBUTTON, VK_RBUTTON, VK_MBUTTON)
std::string Name(int vk);  // for the launcher's key rows
bool Focused();            // the app's window has the keyboard
int FromScancode(int sdl_scancode);  // 0 for a key without a virtual-key code

// relative mouse motion and wheel notches since the last TakeMouse: the main thread adds, the game takes
void AddMouse(int dx, int dy, int wheel);
void TakeMouse(int& dx, int& dy, int& wheel);
// pointer hidden and held in the window while playing with the mouse; any thread
void Grab(bool on);

}  // namespace keys
