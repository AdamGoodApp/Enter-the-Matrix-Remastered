// LOCAL (ETM): the launcher's music: launcher\music.mp3 beside the exe, from 1:08, fading in, looping while the launcher
// is open and fading out when it closes. No file, or no sound card: silence. Decoded by Windows (Media Foundation).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <propvarutil.h>
#include <wrl/client.h>
#include <xaudio2.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <thread>
#include <vector>

#include "app/app.h"
#include "app/launcher_music.h"
#include "core/log.h"

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")

namespace app::launcher {

namespace {

using Microsoft::WRL::ComPtr;

constexpr double kFrom = 68.0;      // 1:08
constexpr float kLoud = 0.6f;
constexpr double kFadeIn = 3.0;

std::thread g_thread;
std::atomic<bool> g_on{true}, g_stop{false};

// 16 bit stereo 44.1 kHz from kFrom to the end; empty on failure or when stopped
std::vector<uint8_t> Decode(const std::filesystem::path& file) {
    std::vector<uint8_t> pcm;
    ComPtr<IMFSourceReader> reader;
    ComPtr<IMFMediaType> want;
    if (FAILED(MFCreateSourceReaderFromURL(file.c_str(), nullptr, &reader)) || FAILED(MFCreateMediaType(&want))) return pcm;
    want->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    want->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    want->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    want->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
    want->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 44100);
    want->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
    want->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 44100 * 4);
    const DWORD audio = DWORD(MF_SOURCE_READER_FIRST_AUDIO_STREAM);
    if (FAILED(reader->SetCurrentMediaType(audio, nullptr, want.Get()))) return pcm;
    PROPVARIANT at{};
    at.vt = VT_I8;
    at.hVal.QuadPart = LONGLONG(kFrom * 1e7);
    reader->SetCurrentPosition(GUID_NULL, at);  // a shorter file plays from its start
    bool first = true;
    while (!g_stop) {
        DWORD flags = 0;
        LONGLONG time = 0;
        ComPtr<IMFSample> sample;
        if (FAILED(reader->ReadSample(audio, 0, nullptr, &flags, &time, &sample)) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
        if (!sample) continue;
        ComPtr<IMFMediaBuffer> buffer;
        BYTE* data = nullptr;
        DWORD size = 0;
        if (FAILED(sample->ConvertToContiguousBuffer(&buffer)) || FAILED(buffer->Lock(&data, nullptr, &size))) break;
        if (first) LOGR("launcher music: from %.2f s", double(time) / 1e7);
        first = false;
        pcm.insert(pcm.end(), data, data + size);
        buffer->Unlock();
    }
    pcm.resize(pcm.size() & ~size_t(3));
    return pcm;
}

void Play(const std::vector<uint8_t>& pcm) {
    ComPtr<IXAudio2> engine;
    IXAudio2MasteringVoice* master = nullptr;
    IXAudio2SourceVoice* voice = nullptr;
    WAVEFORMATEX f{WAVE_FORMAT_PCM, 2, 44100, 44100 * 4, 4, 16, 0};
    if (FAILED(XAudio2Create(&engine)) || FAILED(engine->CreateMasteringVoice(&master)) ||
        FAILED(engine->CreateSourceVoice(&voice, &f))) {
        LOGW("launcher music: no sound output");
        if (master) master->DestroyVoice();
        return;
    }
    XAUDIO2_BUFFER b{};
    b.AudioBytes = UINT32(pcm.size());
    b.pAudioData = pcm.data();
    b.Flags = XAUDIO2_END_OF_STREAM;
    b.LoopCount = XAUDIO2_LOOP_INFINITE;
    const char* mute = std::getenv("XBE_MUTE");  // self tests
    const bool silent = mute && *mute && *mute != '0';
    float now = 0;
    voice->SetVolume(0);
    voice->SubmitSourceBuffer(&b);
    bool running = false;
    for (;;) {
        constexpr DWORD kStep = 15;
        const bool want = g_on && !g_stop;
        if (want && !running) {
            voice->Start();
            running = true;
        }
        // up in kFadeIn seconds, down in under half a second
        const float up = float(kStep / 1000.0 / kFadeIn), down = kStep / 400.0f;
        now = want ? std::min(1.0f, now + up) : std::max(0.0f, now - down);
        voice->SetVolume(silent ? 0.0f : kLoud * now * now);
        if (!want && now <= 0) {
            if (g_stop) break;
            if (running) voice->Stop();
            running = false;
        }
        Sleep(kStep);
    }
    voice->DestroyVoice();
    master->DestroyVoice();
}

void Run(std::filesystem::path file) {
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return;
    if (SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        const std::vector<uint8_t> pcm = Decode(file);
        LOGR("launcher music: %.1f s decoded", double(pcm.size()) / (44100 * 4));
        if (!pcm.empty() && !g_stop) Play(pcm);
        MFShutdown();
    }
    CoUninitialize();
}

std::filesystem::path File() { return ExeDir() / L"launcher" / L"music.mp3"; }

}  // namespace

bool HaveMusic() {
    std::error_code ec;
    return std::filesystem::exists(File(), ec);
}
void StartMusic(bool on) {
    if (g_thread.joinable() || !HaveMusic()) return;
    g_on = on;
    g_stop = false;
    g_thread = std::thread(Run, File());
}
void MusicOn(bool on) { g_on = on; }
void StopMusic() {
    g_stop = true;
    if (g_thread.joinable()) g_thread.join();
}

}  // namespace app::launcher
