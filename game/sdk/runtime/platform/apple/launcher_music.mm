// LOCAL (ETM): app/launcher_music.h on Apple: music.mp3 from the app's resources through AVAudioPlayer, from 1:08,
// fading in, looping while the launcher is open and fading out when it closes. XBE_MUTE keeps it silent.
#import <AVFoundation/AVFoundation.h>

#include <cstdlib>
#include <thread>

#include "app/app.h"
#include "app/launcher_music.h"
#include "core/log.h"

namespace app::launcher {

namespace {

constexpr double kFrom = 68.0;  // 1:08
constexpr float kLoud = 0.6f;
constexpr double kFadeIn = 3.0, kFadeOut = 0.4;

AVAudioPlayer* g_player = nil;
bool g_on = false;

std::filesystem::path File() { return ResourceDir() / "music.mp3"; }

}  // namespace

bool HaveMusic() {
    std::error_code ec;
    return std::filesystem::exists(File(), ec);
}

void StartMusic(bool on) {
    if (g_player || !HaveMusic()) return;
    @autoreleasepool {
        NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:File().c_str()]];
        NSError* error = nil;
        g_player = [[AVAudioPlayer alloc] initWithContentsOfURL:url error:&error];
        if (!g_player) {
            LOGW("launcher music: %s", error.localizedDescription.UTF8String);
            return;
        }
        g_player.numberOfLoops = -1;
        g_player.currentTime = std::min(kFrom, std::max(0.0, g_player.duration - 1));
        g_player.volume = 0;
        [g_player prepareToPlay];
    }
    g_on = false;
    MusicOn(on);
}

void MusicOn(bool on) {
    if (!g_player) return;
    if (std::getenv("XBE_MUTE")) on = false;
    if (on == g_on) return;
    g_on = on;
    if (on) {
        [g_player play];
        [g_player setVolume:kLoud fadeDuration:kFadeIn];
    } else {
        [g_player setVolume:0 fadeDuration:kFadeOut];
    }
}

void StopMusic() {
    if (!g_player) return;
    if (g_on) {
        [g_player setVolume:0 fadeDuration:kFadeOut];
        std::this_thread::sleep_for(std::chrono::milliseconds(int(kFadeOut * 1000)));
    }
    [g_player stop];
    g_player = nil;
    g_on = false;
}

}  // namespace app::launcher
