// Skips the boot logo movies and the notice screen after them: straight to the title (research\polish.md).
// Copy to game\src\game\. Settings file: skip_intro (needs the line in game_info.cpp). ETM_SKIP_INTRO=0 switches it off.
// Hook: 0x1550D0, update of front end screen 1 (thiscall, ecx = front end, +0x24 = step). Not built, not run.
#include <cstdlib>
#include <cstring>

#include "cpu/x86_ops.h"
#include "kernel/kernel.h"

// for game_info.cpp's option table
bool etm_skip_intro = true;

X86_EXTERN_FUNC(__imp__sub_001550D0);
X86_EXTERN_FUNC(sub_00153380);  // ends the current step (thiscall, no arguments): what a button press calls

X86_FUNC(sub_001550D0) {
    static const bool env_on = [] {
        const char* v = std::getenv("ETM_SKIP_INTRO");
        return !v || std::strcmp(v, "0") != 0;
    }();
    const uint32_t step = kernel::R32(ctx.ecx + 0x24);
    // step 0 sets the screen up (and the notice timer): always the game's. 1..4 movies, 5 notice screen.
    if (!env_on || !etm_skip_intro || step < 1 || step > 5) {
        __imp__sub_001550D0(ctx, base);
        return;
    }
    // one step per frame, so each movie is closed by the game's own code; a close that is not ready is retried
    const uint32_t esp = ctx.esp;
    ctx.esp -= 4;
    kernel::W32(ctx.esp, 0x155155);  // the return address of the original's button-press call
    sub_00153380(ctx, base);
    ctx.esp = esp + 4;  // our own ret
}
