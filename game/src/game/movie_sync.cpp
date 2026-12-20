// LOCAL (ETM): film (.vid) picture follows the audio clock (research\media_audio.md, "Movie sync (ETM_MOVIE_SYNC)").
// The game pumps one .vid frame (picture + its sound packets) per presented frame in the loop 0x2159E0..0x215A16,
// `ebp` times (1 on NTSC). A late frame is never made up, and 30.0 presents/s against a 29.97 film slowly runs ahead.
// Here ebp is chosen from the host audio clock instead: 0 = hold the picture, 1 = normal, 2 = catch up one frame.
// Hooks: [[hook]] at 0x2159DC (before `test ebp, ebp`) and the pump 0x22A710 (counts frames it really delivered).
// ETM_MOVIE_SYNC=0 switches it off (the game's own ebp). ETM_MOVIE_SYNC_DEBT = frames of lateness still made up (6).
#include <chrono>
#include <cstdlib>
#include <cstring>

#include "audio/audio.h"
#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"

X86_EXTERN_FUNC(__imp__sub_0022A710);

namespace {

using Clock = std::chrono::steady_clock;

bool SyncOn() {
    static const bool on = [] {
        const char* v = std::getenv("ETM_MOVIE_SYNC");
        return !v || std::strcmp(v, "0") != 0;
    }();
    return on;
}

int MaxDebt() {
    static const int n = [] {
        const char* v = std::getenv("ETM_MOVIE_SYNC_DEBT");
        int d = v && *v ? std::atoi(v) : 6;
        return d < 0 ? 0 : d > 60 ? 60 : d;
    }();
    return n;
}

constexpr uint32_t kPumpObject = 0x3873D0;  // ecx of the pump call at 0x215A08

struct Film {
    uint32_t file = 0, decoder = 0;     // [pump], [pump+4]: a new pair is a new film
    double fps = 29.97;
    bool started = false;               // the first frame was delivered, the clock is anchored
    uint64_t anchor = 0;                // audio frames at the anchor
    int64_t base = 0;                   // frames delivered at the anchor
    int64_t delivered = 0;              // pump calls that returned true
    uint64_t last_audio = 0;
    Clock::time_point audio_moved{}, last_seen{};
    uint32_t held = 0, doubled = 0, reanchored = 0, frozen = 0;
};
Film g_film;

float ReadFloat(uint32_t va) {
    uint32_t v = kernel::R32(va);
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}

void Summary(const Film& f) {
    if (!f.started) return;
    LOGR("etm movie sync: film done, %lld frames, held %u, doubled %u, re-anchored %u, audio frozen %u",
         (long long)f.delivered, f.held, f.doubled, f.reanchored, f.frozen);
}

void Anchor(Film& f, uint64_t audio) {
    f.anchor = audio;
    f.base = f.delivered;
}

}  // namespace

// 0x2159DC, title thread, once per presented film frame: ebp = how many frames to pump now
void etm_movie_sync(X86Context& ctx, uint8_t*) {
    if (!SyncOn()) return;
    const uint32_t pump = kernel::R32(kPumpObject);
    if (!pump) return;
    const uint32_t file = kernel::R32(pump);
    const uint32_t decoder = kernel::R32(pump + 4);
    if (!file) return;

    const auto now = Clock::now();
    const uint64_t audio = audio::FramesSubmitted();
    Film& f = g_film;
    // a different film, or the loop has not run for half a second (a film ended and the next reuses the memory)
    if (file != f.file || decoder != f.decoder || now - f.last_seen > std::chrono::milliseconds(500)) {
        Summary(f);
        f = Film{};
        f.file = file;
        f.decoder = decoder;
        const float fps = ReadFloat(file + 0x84);  // rate / scale from the VIDH chunk, computed at 0x2297A3
        f.fps = fps > 5.0f && fps < 121.0f ? fps : 29.97;
        f.last_audio = audio;
        f.audio_moved = now;
        LOGR("etm movie sync: film at %08X, %.3f fps", file, f.fps);
    }
    f.last_seen = now;
    const bool audio_moving = audio != f.last_audio || now - f.audio_moved <= std::chrono::milliseconds(250);
    if (audio != f.last_audio) {
        f.last_audio = audio;
        f.audio_moved = now;
    }

    // the game asked for none (PAL cadence skip): leave it
    if (ctx.ebp == 0) return;
    // nothing delivered yet: the read is still coming in, the game's own single step until the first frame
    if (!f.started) return;

    if (!audio_moving) {
        // no audio device or it stalled: the game's own pacing, and start again from here once audio moves
        f.frozen++;
        Anchor(f, audio);
        return;
    }

    const double seconds = double(audio - f.anchor) / double(audio::kRate);
    // frames that should have been delivered by now, counting the anchor frame itself
    const int64_t due = int64_t(seconds * f.fps) + 1;
    const int64_t done = f.delivered - f.base;
    const int64_t behind = due - done;
    if (behind <= 0) {
        ctx.ebp = 0;  // ahead of the sound: show this frame once more
        f.held++;
    } else if (behind == 1) {
        ctx.ebp = 1;
    } else if (behind - 1 <= MaxDebt()) {
        ctx.ebp = 2;  // one frame late or more: decode two, the first is never shown
        f.doubled++;
    } else {
        // a long hitch: the film's sound ran dry too (its packets come with the frames), so making the picture up
        // would leave the sound behind. Forgive it, as the game does.
        ctx.ebp = 1;
        f.reanchored++;
        Anchor(f, audio);  // the frame pumped now is the anchor frame (done = 1 after it)
    }
}

// the film pump: count the frames it delivered (false: the read is not in yet, or the film is over)
// LOCAL (ETM): build39 link error - ultrawide.cpp already hooks sub_0022A710; its hook calls this after the original.
extern "C" void EtmMovieFramePumped(bool delivered) {
    if (!delivered) return;
    Film& f = g_film;
    f.delivered++;
    if (!f.started && f.file) {
        f.started = true;
        Anchor(f, audio::FramesSubmitted());
        f.base = f.delivered - 1;  // this frame is due at the anchor
    }
}
