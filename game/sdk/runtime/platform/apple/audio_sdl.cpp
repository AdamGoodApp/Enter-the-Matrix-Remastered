// audio/audio.h on Apple: the mixer's 5.1 frames through one SDL playback stream (Core Audio)
#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <thread>
#include <vector>

#include "audio/audio.h"
#include "core/log.h"

namespace audio {

namespace {

// the console's stereo downmix in the DOLBY image: centre and back pair at -3 dB, no sub
constexpr float kCentreFold = 0.707f;
constexpr float kBackFold = 0.707f;
constexpr uint32_t kFrames = kRate / 100;  // 10 ms

std::atomic<bool> g_surround{false};
std::atomic<bool> g_mono{false};
std::atomic<uint32_t> g_mode{kOutputAuto};
std::atomic<uint32_t> g_vol_master{100}, g_vol_effects{100}, g_vol_streams{100};
std::atomic<uint32_t> g_starved{0}, g_stalls{0}, g_reopens{0}, g_limited{0};
std::atomic<float> g_peak{0};
std::atomic<uint64_t> g_frames{0};

uint32_t EnvPercent(const char* name, uint32_t v) {
    const char* e = std::getenv(name);
    return e ? std::min<uint32_t>(uint32_t(std::max(0, std::atoi(e))), 200) : v;
}

// LOCAL (ETM): soft limiter, as on Windows: samples over 0.9 fold smoothly towards 1, a loud mix never hard clips
void Limit(float* b, uint32_t n) {
    float peak = 0;
    bool over = false;
    for (uint32_t k = 0; k < n; k++) {
        float a = std::fabs(b[k]);
        if (!(a <= 1e6f)) {  // NaN or absurd
            b[k] = 0;
            continue;
        }
        peak = std::max(peak, a);
        if (a > 0.9f) {
            over = true;
            float y = 0.9f + 0.1f * std::tanh((a - 0.9f) / 0.1f);
            b[k] = b[k] < 0 ? -y : y;
        }
    }
    if (over) g_limited++;
    float old = g_peak.load();
    while (peak > old && !g_peak.compare_exchange_weak(old, peak)) {}
}

struct Output {
    std::function<void(float*, uint32_t)> render;
    SDL_AudioStream* stream = nullptr;
    int device_channels = 2;
    int channels = 0;  // what the stream is given now: 6 or 2
    std::vector<float> mix = std::vector<float>(kFrames * kChannels);
    std::vector<float> folded = std::vector<float>(kFrames * 2);
};
Output g_out;

const char* OutputName() {
    if (g_mono) return "mono";
    return g_surround ? "5.1" : "stereo";
}

// the stream's input: the six bins as they are on a device with 5.1 speakers, else the stereo (or mono) fold
void Fit(Output& o) {
    const uint32_t mode = g_mode;
    const bool has_surround = o.device_channels >= 6;
    g_surround = mode == kOutputAuto ? has_surround : mode == kOutputSurround;
    g_mono = mode == kOutputMono;
    const int want = g_surround && has_surround ? 6 : 2;
    if (want == o.channels) return;
    o.channels = want;
    SDL_AudioSpec spec{SDL_AUDIO_F32, want, int(kRate)};
    SDL_SetAudioStreamFormat(o.stream, &spec, nullptr);
    LOGR("audio: %s output, %d device channels", OutputName(), o.device_channels);
}

// SDL asks for more: whole 10 ms blocks until it has what it wants
void SDLCALL Feed(void* user, SDL_AudioStream* stream, int additional, int) {
    Output& o = *static_cast<Output*>(user);
    static uint32_t last_mode = ~0u;
    if (g_mode != last_mode) {
        last_mode = g_mode;
        o.channels = 0;
        Fit(o);
    }
    const bool mute = std::getenv("XBE_MUTE") != nullptr;
    const float master = mute ? 0.0f : float(g_vol_master.load()) / 100.0f;
    while (additional > 0) {
        o.render(o.mix.data(), kFrames);
        Limit(o.mix.data(), kFrames * kChannels);
        g_frames += kFrames;
        if (o.channels == 6) {
            for (float& s : o.mix) s *= master;
            SDL_PutAudioStreamData(stream, o.mix.data(), int(o.mix.size() * sizeof(float)));
            additional -= int(o.mix.size() * sizeof(float));
            continue;
        }
        for (uint32_t f = 0; f < kFrames; f++) {
            const float* m = &o.mix[f * kChannels];
            float l = m[0] + kCentreFold * m[2] + kBackFold * m[4];
            float r = m[1] + kCentreFold * m[2] + kBackFold * m[5];
            if (g_mono) l = r = (l + r) * 0.5f;
            o.folded[f * 2] = l * master;
            o.folded[f * 2 + 1] = r * master;
        }
        SDL_PutAudioStreamData(stream, o.folded.data(), int(o.folded.size() * sizeof(float)));
        additional -= int(o.folded.size() * sizeof(float));
    }
}

// with no device the mix still runs at its rate, so the title's sounds play out and end
[[noreturn]] void RenderUnheard(std::function<void(float*, uint32_t)> render) {
    std::vector<float> buf(kFrames * kChannels);
    const auto start = std::chrono::steady_clock::now();
    for (uint64_t done = 0;;) {
        const auto due = std::chrono::steady_clock::now() - start;
        for (; done * std::chrono::milliseconds(10) < due; done++) {
            render(buf.data(), kFrames);
            g_frames += kFrames;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

}  // namespace

bool IsSurround() { return g_surround; }
bool IsMono() { return g_mono; }

void SetVolumes(uint32_t master, uint32_t effects, uint32_t streams) {
    g_vol_master = EnvPercent("ETM_VOL_MASTER", std::min(master, 200u));
    g_vol_effects = EnvPercent("ETM_VOL_EFFECTS", std::min(effects, 200u));
    g_vol_streams = EnvPercent("ETM_VOL_STREAMS", std::min(streams, 200u));
}
float EffectsGain() { return float(g_vol_effects) / 100.0f; }
float StreamsGain() { return float(g_vol_streams) / 100.0f; }
Stats TakeStats() {
    Stats s;
    s.starved = g_starved.exchange(0);
    s.stalls = g_stalls.exchange(0);
    s.reopens = g_reopens.exchange(0);
    s.limited_blocks = g_limited.exchange(0);
    s.peak = g_peak.exchange(0);
    return s;
}
uint64_t FramesSubmitted() { return g_frames; }

void SetOutputMode(uint32_t mode) { g_mode = mode; }

void StartOutput(std::function<void(float*, uint32_t)> render) {
    SDL_SetHint(SDL_HINT_AUDIO_CATEGORY, "playback");  // heard with the silent switch on
    if (!SDL_WasInit(SDL_INIT_AUDIO) && !SDL_InitSubSystem(SDL_INIT_AUDIO))
        LOGE("audio: SDL audio failed to start: %s", SDL_GetError());
    SDL_AudioSpec device{};
    int frames = 0;
    if (SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &device, &frames)) g_out.device_channels = device.channels;
    g_out.render = std::move(render);
    SDL_AudioSpec spec{SDL_AUDIO_F32, 2, int(kRate)};
    g_out.stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, Feed, &g_out);
    if (!g_out.stream) {
        LOGE("audio: no output device (%s), no sound", SDL_GetError());
        std::thread(RenderUnheard, g_out.render).detach();
        return;
    }
    SDL_LockAudioStream(g_out.stream);
    g_out.channels = 2;
    Fit(g_out);
    SDL_UnlockAudioStream(g_out.stream);
    LOGI("audio: SDL output, device %d channels at %d Hz, %d frame buffer", device.channels, device.freq, frames);
    SDL_ResumeAudioStreamDevice(g_out.stream);
}

// iOS: the app goes to the background and the device is paused, then resumed (app_apple.mm)
void PauseOutput(bool paused) {
    if (!g_out.stream) return;
    if (paused)
        SDL_PauseAudioStreamDevice(g_out.stream);
    else
        SDL_ResumeAudioStreamDevice(g_out.stream);
}

}  // namespace audio
