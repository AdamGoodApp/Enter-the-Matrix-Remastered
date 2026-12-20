#pragma once
#include <cstdint>
#include <functional>

namespace audio {

constexpr uint32_t kRate = 48000;
// the console's speaker bins: front left, front right, centre, sub, back left, back right
constexpr uint32_t kChannels = 6;

// starts the platform output, which pulls interleaved float frames of kChannels from render.
// Returns once the device is open and IsSurround is known.
void StartOutput(std::function<void(float* out, uint32_t frames)> render);

// the mix is 5.1: by the audio output setting, or on automatic when the default device has 5.1 speakers
bool IsSurround();
// the audio output setting is mono: the stereo mix plays as one channel on the front pair
bool IsMono();

// audio output setting, any thread; a change applies at once
constexpr uint32_t kOutputAuto = 0;
constexpr uint32_t kOutputStereo = 1;
constexpr uint32_t kOutputSurround = 2;
constexpr uint32_t kOutputMono = 3;
void SetOutputMode(uint32_t mode);

// LOCAL (ETM): volumes in percent 0..100 (master on the device voice, effects = buffer voices, streams = streamed
// music, speech and movie sound); any thread, a change applies at once. ETM_VOL_MASTER/EFFECTS/STREAMS override.
void SetVolumes(uint32_t master, uint32_t effects, uint32_t streams);
float EffectsGain();
float StreamsGain();

// LOCAL (ETM): output health for ETM_AUDIO_AUDIT and the soft limiter
struct Stats {
    uint32_t starved = 0, stalls = 0, reopens = 0, limited_blocks = 0;
    float peak = 0;  // largest sample sent to the device since the last TakeStats, before the limiter
};
Stats TakeStats();
// frames the device has been given since start: the audio clock a movie or cutscene can be locked to
uint64_t FramesSubmitted();
#if !defined(_WIN32)
// Apple: the output is paused while the app is in the background
void PauseOutput(bool paused);
#endif

}  // namespace audio
