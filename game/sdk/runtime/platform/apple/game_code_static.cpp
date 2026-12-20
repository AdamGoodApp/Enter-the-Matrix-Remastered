// app/app.h's game code functions on Apple: the recompiled code is linked into the app, nothing is built or loaded
#include "app/app.h"
#include "core/log.h"
#include "platform/os.h"

namespace dispatch {
bool LoadStatic();  // cpu/dispatch.cpp
}

namespace app {

bool PrepareGameCode(const GameFiles&) {
    if (dispatch::LoadStatic()) return true;
    LOGE("game code: the linked tables are missing");
    os::Alert("The game's code could not be loaded, see the log in the logs folder.");
    return false;
}

bool GameCodeCurrent(const GameFiles&) { return true; }

bool BuildGameCode(const GameFiles&, std::string& error) {
    error.clear();
    return true;
}

void CancelGameCode(bool) {}

bool GameCodeProgress(std::string&, float&) { return false; }

}  // namespace app
