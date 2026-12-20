// LOCAL (ETM): text/font language selection. Research: research\language.md.
// The game keeps its language in a global at 0x376FD8 (0 e, 1 f, 2 s, 3 g, 4 i, 5 j, 6 k, 7 m, 8 x, 9 b: the letter
// picks Text\TX<letter>*.bin and the <letter>IM/Sub fonts via 0x148350). Boot code 0x20D390 reads the console
// language (ExQueryNonVolatileSetting 7) and then discards it, writing 0. We replace 0x20D390 so it writes our index.
// Settings: language = 255 (auto from Windows, where the disc has that bank) or 0..9. Env ETM_LANGUAGE=<letter|auto|off>.
// ETM_LANGUAGE=off keeps the original behaviour (English). Not built, not run.
#ifndef NOMINMAX
#define NOMINMAX  // LOCAL (ETM): windows.h min/max break cpu/x86_ops.h
#endif
#include <windows.h>
#if !defined(_WIN32)
#include <CoreFoundation/CoreFoundation.h>
#endif

#include <cstdlib>
#include <cstring>
#include <filesystem>

#include "app/app.h"
#include "app/launcher_api.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"

uint32_t etm_language = 0;  // 0 auto, 1..10 = index+1 (e f s g i j k m x b)  // for game_info.cpp's option table

X86_EXTERN_FUNC(__imp__sub_0020D390);

namespace {
const char kLetters[] = "efsgijkmxb";

// Does the player's copy have this language's general text bank? Only checks an unpacked assets folder; a disc image
// cannot be listed here, so then we trust the user.
bool HaveBank(uint32_t idx) {
    std::error_code ec;
    auto dir = app::ExeDir() / "assets" / "Text";
    if (!std::filesystem::exists(dir, ec)) return true;
    return std::filesystem::exists(dir / (std::string("TX") + kLetters[idx] + "Gen.bin"), ec);
}

#if !defined(_WIN32)
// the system's first preferred language, by its ISO 639 code
uint32_t Windows() {
    char code[8] = {};
    if (CFArrayRef langs = CFLocaleCopyPreferredLanguages()) {
        if (CFArrayGetCount(langs) > 0)
            CFStringGetCString(static_cast<CFStringRef>(CFArrayGetValueAtIndex(langs, 0)), code, sizeof(code),
                               kCFStringEncodingUTF8);
        CFRelease(langs);
    }
    const struct { const char* iso; uint32_t index; } kMap[] = {{"fr", 1}, {"de", 3}, {"it", 4}, {"ja", 5}, {"ko", 6}, {"es", 2}};
    for (auto& m : kMap)
        if (!std::strncmp(code, m.iso, 2)) return m.index;
    return 0;
}
#else
uint32_t Windows() {
    switch (PRIMARYLANGID(GetUserDefaultUILanguage())) {
        case LANG_FRENCH: return 1;
        case LANG_GERMAN: return 3;
        case LANG_ITALIAN: return 4;
        case LANG_JAPANESE: return 5;
        case LANG_KOREAN: return 6;
        case LANG_SPANISH: return 2;
        default: return 0;
    }
}
#endif

int Choose() {  // -1: leave the game alone
    uint32_t want = etm_language == 0 ? 255 : etm_language - 1;
    if (const char* e = std::getenv("ETM_LANGUAGE")) {
        if (!std::strcmp(e, "off")) return -1;
        want = 255;
        for (uint32_t i = 0; i < 10; i++)
            if (e[0] == kLetters[i] && !e[1]) want = i;
    }
    if (want == 255) want = Windows();
    if (want > 9 || !HaveBank(want)) want = 0;
    return int(want);
}
}  // namespace

X86_FUNC(sub_0020D390) {
    __imp__sub_0020D390(ctx, base);
    static const int idx = Choose();
    if (idx < 0) return;
    // The Japanese boot list opens d:\movies\bandai.vid (a Japan-only logo not on this disc); the game then retries
    // the missing movie forever (research run t_j: stuck at FPS 0). Point it at wb.vid (present) unless ETM_BANDAI=0.
    // String at VA 0x329390, 24 bytes of room.
    if (idx == 5 && (!std::getenv("ETM_BANDAI") || std::strcmp(std::getenv("ETM_BANDAI"), "0") != 0)) {
        static const char kRepl[24] = "d:\\movies\\wb.vid";
        for (uint32_t i = 0; i < 24; i += 4) {
            uint32_t w;
            std::memcpy(&w, kRepl + i, 4);
            kernel::W32(0x329390 + i, w);
        }
    }
    kernel::W32(0x376FD8, uint32_t(idx));
    // 0x158A87 copies [0x339BE0] (default 0, no other reader) into 0x376FD8 each time the game (re)starts, which would
    // put English back after our write; keep it in step.
    kernel::W32(0x339BE0, uint32_t(idx));
}

// launcher row (Language page)
static app::launcher::RegisterRow etm_language_row(
    "Language", app::launcher::Choice("Text language", &etm_language,
        {"Auto (Windows)", "English", "French", "Spanish", "German", "Italian", "Japanese", "Korean",
         "Chinese (m, untested)", "x (untested)", "b (untested)"},
        "Language of menus and subtitles, from the banks on your disc. Japanese/Korean may show boxes (see notes). Restart to apply."));
