#pragma once
// What the Apple platform files share with app_apple.mm (the app's window, its events and the picture's rectangle)
#include <SDL3/SDL.h>

#include "app/app.h"

namespace app::apple {

SDL_Window* MainWindow();
// the game's rectangle in the drawable, pixels: the whole drawable on macOS, the layout's on iOS (layout_ios.mm)
void SetPresentRect(const Rect& r);
// main thread: SDL's events drained and handled (controllers, keys, lifecycle, size); false once the app is to quit.
// game: the game runs, its keys and mouse go to it
bool PumpEvents(bool game, int wait_ms);

}  // namespace app::apple
