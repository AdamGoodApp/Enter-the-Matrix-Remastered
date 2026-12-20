// LOCAL (ETM): statistics in the window title, once a second, from a thread of their own (the GPU counters can take
// milliseconds), in the Shinobi port's format. Off with title_stats = false in settings.toml or ETM_TITLE_STATS=0.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi1_6.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <psapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <functional>
#include <mutex>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <string>
#include <thread>
#include <vector>

#include "app/app.h"
#include "app/pace_stats.h"  // LOCAL (ETM)
#include "core/diag.h"
#include "core/log.h"
#include "gpu/backend.h"

#pragma comment(lib, "pdh.lib")

namespace app {

namespace {

// LOCAL (ETM): the last frames' times (present to present, microseconds), written by the title's thread in RecordFrame,
// read once a second here for the frame time, the 1% low and the worst frame
constexpr uint32_t kRing = 1024;
std::atomic<uint32_t> g_ring[kRing];
std::atomic<uint64_t> g_ring_count{0};

std::mutex g_live_mu;
LiveStats g_live;

struct FrameStats {
    double avg_ms = 0, p99_ms = 0, max_ms = 0;
    uint32_t n = 0, stalls = 0;  // stalls: frames over 50 ms
};

// the frames since `since` (a ring count), at most the ring's size
FrameStats ReadFrames(uint64_t since) {
    FrameStats r;
    uint64_t end = g_ring_count.load(std::memory_order_acquire);
    if (end - since > kRing) since = end - kRing;
    std::vector<uint32_t> v;
    v.reserve(size_t(end - since));
    for (uint64_t i = since; i < end; i++) v.push_back(g_ring[i % kRing].load(std::memory_order_relaxed));
    if (v.empty()) return r;
    r.n = uint32_t(v.size());
    double sum = 0;
    for (uint32_t us : v) {
        sum += us;
        r.max_ms = std::max(r.max_ms, us / 1000.0);
        if (us > 50000) r.stalls++;
    }
    r.avg_ms = sum / v.size() / 1000.0;
    std::sort(v.begin(), v.end());
    r.p99_ms = v[std::min<size_t>(v.size() - 1, size_t(v.size() * 0.99))] / 1000.0;
    return r;
}

// LOCAL (ETM): the usual 1% low: the average frame rate of the slowest 1% of the last kRing frames (about 17 s at 60).
// The per second p99 above has only 60 samples, so it is the second's worst frame, not a 1% low.
double RollingOnePercentLow(uint32_t& frames) {
    uint64_t end = g_ring_count.load(std::memory_order_acquire);
    uint64_t begin = end > kRing ? end - kRing : 0;
    std::vector<uint32_t> v;
    v.reserve(size_t(end - begin));
    for (uint64_t i = begin; i < end; i++) v.push_back(g_ring[i % kRing].load(std::memory_order_relaxed));
    frames = uint32_t(v.size());
    if (v.size() < 100) return 0;
    size_t worst = v.size() / 100;
    std::partial_sort(v.begin(), v.begin() + worst, v.end(), std::greater<uint32_t>());
    double sum = 0;
    for (size_t i = 0; i < worst; i++) sum += v[i];
    return sum > 0 ? 1e6 * double(worst) / sum : 0;
}

// LOCAL (ETM): XBE_PERF=1, once a second: where the worst frame of the second went (app\pace_stats.h)
void LogPace() {
    namespace p = pace;
    auto ms = [](std::atomic<uint64_t>& a) { return a.exchange(0, std::memory_order_relaxed) / 1000.0; };
    double busy = ms(p::title_busy_max), game = ms(p::title_game_max), rec = ms(p::title_record_max),
           wait = ms(p::title_wait_max), gpu = ms(p::gpu_wait_max), gpu_sum = ms(p::gpu_wait_sum);
    double render = ms(p::render_max), present = ms(p::present_max), swap = ms(p::swap_max);
    double pso_sum = ms(p::pso_us), pso_max = ms(p::pso_max);
    double vb_late = ms(p::vblank_late_max), vb_cb = ms(p::vblank_cb_max);
    unsigned long long late = p::late_frames.exchange(0), psos = p::pso_creates.exchange(0),
                       hits = p::pso_prewarm_hits.exchange(0), vb_late1 = p::vblank_late_1ms.exchange(0),
                       warmed = p::pso_prewarmed.load();
    LOGI("pace: max ms title %.2f (game %.2f record %.2f wait %.2f gpu %.2f) render %.2f present %.2f swap %.2f | "
         "%llu frames >= 16 ms | gpu wait %.2f ms/s | pso %llu made %.2f ms (max %.2f), %llu pre-warmed hits, %llu "
         "pre-warmed total | vblank late max %.2f ms (%llu >= 1 ms) callback max %.2f",
         busy, game, rec, wait, gpu, render, present, swap, late, gpu_sum, psos, pso_sum, pso_max, hits, warmed, vb_late,
         vb_late1, vb_cb);
}

using Microsoft::WRL::ComPtr;

// the adapter the Direct3D renderers ask for first; null when there is none
ComPtr<IDXGIAdapter3> Adapter(std::wstring& name) {
    ComPtr<IDXGIFactory6> factory;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIAdapter3> result;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter))))
        return result;
    DXGI_ADAPTER_DESC1 desc{};
    if (SUCCEEDED(adapter->GetDesc1(&desc))) name = desc.Description;
    adapter.As(&result);
    return result;
}

// this process's share of the GPU's 3D engines, as Task Manager counts it; -1 when unavailable
class GpuUsage {
public:
    GpuUsage() {
        if (PdhOpenQueryW(nullptr, 0, &query_) != ERROR_SUCCESS) return;
        wchar_t path[96];
        swprintf(path, 96, L"\\GPU Engine(pid_%lu_*engtype_3D)\\Utilization Percentage", GetCurrentProcessId());
        ok_ = PdhAddEnglishCounterW(query_, path, 0, &counter_) == ERROR_SUCCESS;
    }
    double Read() {
        // a rate needs two samples: the first call has none
        if (!ok_ || PdhCollectQueryData(query_) != ERROR_SUCCESS) return -1.0;
        DWORD bytes = 0, count = 0;
        if (PdhGetFormattedCounterArrayW(counter_, PDH_FMT_DOUBLE, &bytes, &count, nullptr) != PDH_STATUS(PDH_MORE_DATA))
            return -1.0;
        buffer_.resize(bytes);
        auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer_.data());
        if (PdhGetFormattedCounterArrayW(counter_, PDH_FMT_DOUBLE, &bytes, &count, items) != ERROR_SUCCESS) return -1.0;
        double total = 0.0;
        for (DWORD i = 0; i < count; i++)
            if (items[i].FmtValue.CStatus == PDH_CSTATUS_VALID_DATA || items[i].FmtValue.CStatus == PDH_CSTATUS_NEW_DATA)
                total += items[i].FmtValue.doubleValue;
        return std::min(total, 100.0);
    }

private:
    PDH_HQUERY query_ = nullptr;
    PDH_HCOUNTER counter_ = nullptr;
    bool ok_ = false;
    std::vector<uint8_t> buffer_;
};

uint64_t ProcessTime100ns() {
    FILETIME creation{}, exit{}, kernel{}, user{};
    if (!GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user)) return 0;
    auto value = [](FILETIME t) { return uint64_t(t.dwHighDateTime) << 32 | t.dwLowDateTime; };
    return value(kernel) + value(user);
}

void Run(HWND hwnd) {
    std::wstring gpu_name;
    ComPtr<IDXGIAdapter3> adapter = Adapter(gpu_name);
    GpuUsage usage;
    DWORD cpus = std::max<DWORD>(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS), 1);

    std::wstring base = kGame.title;
    base += L" ";
    for (const char* p = kVersion; *p; p++) base += wchar_t(*p);
    if (Instance()) base += L" (instance " + std::to_wstring(Instance()) + L")";

    auto last = std::chrono::steady_clock::now();
    uint64_t last_frames = g_frames_presented.load(std::memory_order_relaxed);
    uint64_t last_cpu = ProcessTime100ns();
    uint64_t last_ring = g_ring_count.load(std::memory_order_relaxed);
    uint64_t last_shown = g_frames_shown.load(std::memory_order_relaxed);
    bool stats_shown = false;
    for (;;) {
        Sleep(1000);
        // LOCAL (ETM): shortcut F4 turns the statistics off and on live: off shows the plain title, no counters read
        const bool in_title = Get().title_stats;
        if (!in_title) {
            if (stats_shown) {
                std::wstring plain = base;
                while (!plain.empty() && plain.back() == L' ') plain.pop_back();
                SendMessageTimeoutW(hwnd, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(plain.c_str()), SMTO_ABORTIFHUNG, 500, nullptr);
                stats_shown = false;
            }
        }
        if (!in_title && !Get().stats_overlay) {
            last_shown = g_frames_shown.load(std::memory_order_relaxed);
            last = std::chrono::steady_clock::now();
            last_frames = g_frames_presented.load(std::memory_order_relaxed);
            last_cpu = ProcessTime100ns();
            last_ring = g_ring_count.load(std::memory_order_relaxed);
            continue;
        }
        stats_shown = in_title;
        LiveStats live;
        auto now = std::chrono::steady_clock::now();
        double seconds = std::chrono::duration<double>(now - last).count();
        uint64_t frames = g_frames_presented.load(std::memory_order_relaxed);
        uint64_t cpu = ProcessTime100ns();
        double fps = double(frames - last_frames) / seconds;
        double cpu_percent = double(cpu - last_cpu) / (seconds * 1e7 * cpus) * 100.0;
        uint64_t shown = g_frames_shown.load(std::memory_order_relaxed);
        live.fps = fps;
        live.shown = double(shown - last_shown) / seconds;
        live.cpu = cpu_percent;
        last_shown = shown;
        last = now;
        last_frames = frames;
        last_cpu = cpu;

        constexpr double kGb = 1024.0 * 1024.0 * 1024.0;
        PROCESS_MEMORY_COUNTERS_EX mem{};
        mem.cb = sizeof(mem);
        GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&mem), sizeof(mem));

        wchar_t text[64];
        std::wstring title = base + L" [";
        for (const char* p = RendererName(gpu::Renderer(Get().renderer)); *p; p++) title += wchar_t(*p);
        if (live.shown > fps * 1.2) swprintf(text, 64, L"] | FPS %.0f (shown %.0f) | CPU %.0f%%", fps, live.shown, cpu_percent);
        else swprintf(text, 64, L"] | FPS %.0f | CPU %.0f%%", fps, cpu_percent);
        title += text;
        // LOCAL (ETM): frame time, the 1% low (the slowest 1% of the last second's frames) and the worst frame
        FrameStats fs = ReadFrames(last_ring);
        last_ring = g_ring_count.load(std::memory_order_relaxed);
        if (fs.n) {
            // LOCAL (ETM): the title bar's 1% low is now over the last 1024 frames (it was the second's worst frame)
            uint32_t ring_n = 0;
            double ring_low = RollingOnePercentLow(ring_n);
            swprintf(text, 64, L" | %.1f ms (1%% low %.0f, max %.0f ms)", fs.avg_ms,
                     ring_low > 0 ? ring_low : (fs.p99_ms > 0 ? 1000.0 / fs.p99_ms : 0.0), fs.max_ms);
            title += text;
            live.ms = fs.avg_ms;
            live.low = ring_low;
            live.worst_ms = fs.max_ms;
            if (diag::Perf()) {
                LOGI("ftime: %u frames avg %.2f ms p99 %.2f ms (1%% low %.1f fps) max %.2f ms, %u frames over 50 ms, "
                     "ring 1%% low %.1f fps over %u frames",
                     fs.n, fs.avg_ms, fs.p99_ms, fs.p99_ms > 0 ? 1000.0 / fs.p99_ms : 0.0, fs.max_ms, fs.stalls,
                     ring_low, ring_n);
                LogPace();
            }
        }
        double gpu_percent = usage.Read();
        live.gpu = gpu_percent;
        live.ram_gb = double(mem.PrivateUsage) / kGb;
        for (wchar_t ch : gpu_name) live.gpu_name += char(ch < 128 ? ch : '?');
        if (gpu_percent >= 0.0) swprintf(text, 64, L" | GPU %.0f%%", gpu_percent);
        else swprintf(text, 64, L" | GPU --");
        title += text;
        if (!gpu_name.empty()) title += L" (" + gpu_name + L")";
        swprintf(text, 64, L" | RAM %.2f GB", double(mem.PrivateUsage) / kGb);
        title += text;
        DXGI_QUERY_VIDEO_MEMORY_INFO video{};
        if (adapter && SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &video))) {
            live.vram_gb = double(video.CurrentUsage) / kGb;
            swprintf(text, 64, L" | VRAM %.2f GB", live.vram_gb);
            title += text;
        }
        // the window's picture size; a minimized window has none, so the last one stays
        static RECT size{};
        if (RECT r{}; !IsIconic(hwnd) && GetClientRect(hwnd, &r) && r.right && r.bottom) size = r;
        if (size.right) {
            swprintf(text, 64, L" | %ldx%ld", size.right, size.bottom);
            title += text;
            if (uint32_t percent = Get().render_percent; percent != 100) {
                swprintf(text, 64, L" (render %u%%)", percent);
                title += text;
            }
        }
        live.width = uint32_t(size.right);
        live.height = uint32_t(size.bottom);
        {
            std::lock_guard l(g_live_mu);
            g_live = live;
        }
        if (!in_title) continue;
        // with a timeout: a busy window thread skips a second rather than holding this one
        SendMessageTimeoutW(hwnd, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(title.c_str()), SMTO_ABORTIFHUNG, 500, nullptr);
    }
}

}  // namespace

// LOCAL (ETM): called by the title's thread after each present
void RecordFrame() {
    using clock = std::chrono::steady_clock;
    static clock::time_point last = clock::now();
    auto now = clock::now();
    uint64_t us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(now - last).count());
    last = now;
    uint64_t i = g_ring_count.load(std::memory_order_relaxed);
    g_ring[i % kRing].store(uint32_t(std::min<uint64_t>(us, 0xFFFFFFFFu)), std::memory_order_relaxed);
    g_ring_count.store(i + 1, std::memory_order_release);
}

LiveStats ReadLiveStats() {
    std::lock_guard l(g_live_mu);
    return g_live;
}

void StartTitleStats() {
    // LOCAL (ETM): the thread always runs (unless ETM_TITLE_STATS=0) so F4 can turn the statistics on later
    if (const char* v = std::getenv("ETM_TITLE_STATS"); v && !std::strcmp(v, "0")) return;
    std::thread(Run, static_cast<HWND>(Window())).detach();
}

}  // namespace app
