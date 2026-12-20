// LOCAL (ETM): app/title_stats.cpp on Apple: the last second's figures for the on-screen statistics (F4, Mods ->
// On-screen stats) and, on macOS, the window title. Off with ETM_TITLE_STATS=0.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <sys/resource.h>

#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "app/app.h"
#include "app/pace_stats.h"  // LOCAL (ETM)
#include "core/diag.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "platform/os.h"

namespace app {

namespace {

// the last frames' times (present to present, microseconds), as title_stats.cpp keeps them
constexpr uint32_t kRing = 1024;
std::atomic<uint32_t> g_ring[kRing];
std::atomic<uint64_t> g_ring_count{0};

std::mutex g_live_mu;
LiveStats g_live;

struct FrameStats {
    double avg_ms = 0, p99_ms = 0, max_ms = 0;
    uint32_t n = 0, stalls = 0;  // stalls: frames over 50 ms
};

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

// XBE_PERF=1, once a second: where the worst frame of the second went (app/pace_stats.h)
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

// user and system time of the process, microseconds
uint64_t ProcessTimeUs() {
    rusage u{};
    if (getrusage(RUSAGE_SELF, &u) != 0) return 0;
    auto us = [](timeval t) { return uint64_t(t.tv_sec) * 1000000ull + uint64_t(t.tv_usec); };
    return us(u.ru_utime) + us(u.ru_stime);
}

// what the system counts against the app's memory limit
double Footprint() {
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) return 0;
    return double(info.phys_footprint);
}

void SetTitle(const std::string& title) {
#if !defined(XBE_IOS)
    auto* copy = new std::string(title);
    SDL_RunOnMainThread(
        [](void* p) {
            std::unique_ptr<std::string> t(static_cast<std::string*>(p));
            if (auto* w = static_cast<SDL_Window*>(Window())) SDL_SetWindowTitle(w, t->c_str());
        },
        copy, false);
#else
    (void)title;
#endif
}

void Run() {
    os::NameThread("title stats");
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    const std::string gpu_name = device ? device.name.UTF8String : "";
    const unsigned cpus = std::max(1u, std::thread::hardware_concurrency());

    std::string base = os::Narrow(kGame.title) + " " + kVersion;

    auto last = std::chrono::steady_clock::now();
    uint64_t last_frames = g_frames_presented.load(std::memory_order_relaxed);
    uint64_t last_cpu = ProcessTimeUs();
    uint64_t last_ring = g_ring_count.load(std::memory_order_relaxed);
    uint64_t last_shown = g_frames_shown.load(std::memory_order_relaxed);
    bool stats_shown = false;
    for (;;) {
        os::SleepMs(1000);
#if defined(XBE_IOS)
        const bool in_title = false;  // no title bar
#else
        const bool in_title = Get().title_stats;
#endif
        if (!in_title && stats_shown) {
            SetTitle(base);
            stats_shown = false;
        }
        if (!in_title && !Get().stats_overlay) {
            last_shown = g_frames_shown.load(std::memory_order_relaxed);
            last = std::chrono::steady_clock::now();
            last_frames = g_frames_presented.load(std::memory_order_relaxed);
            last_cpu = ProcessTimeUs();
            last_ring = g_ring_count.load(std::memory_order_relaxed);
            continue;
        }
        stats_shown = in_title;
        LiveStats live;
        auto now = std::chrono::steady_clock::now();
        double seconds = std::chrono::duration<double>(now - last).count();
        uint64_t frames = g_frames_presented.load(std::memory_order_relaxed);
        uint64_t cpu = ProcessTimeUs();
        double fps = double(frames - last_frames) / seconds;
        double cpu_percent = double(cpu - last_cpu) / (seconds * 1e6 * cpus) * 100.0;
        uint64_t shown = g_frames_shown.load(std::memory_order_relaxed);
        live.fps = fps;
        live.shown = double(shown - last_shown) / seconds;
        live.cpu = cpu_percent;
        last_shown = shown;
        last = now;
        last_frames = frames;
        last_cpu = cpu;

        constexpr double kGb = 1024.0 * 1024.0 * 1024.0;
        char text[96];
        std::string title = base + " [" + RendererName(gpu::Renderer(Get().renderer));
        if (live.shown > fps * 1.2) std::snprintf(text, sizeof text, "] | FPS %.0f (shown %.0f) | CPU %.0f%%", fps, live.shown, cpu_percent);
        else std::snprintf(text, sizeof text, "] | FPS %.0f | CPU %.0f%%", fps, cpu_percent);
        title += text;
        FrameStats fs = ReadFrames(last_ring);
        last_ring = g_ring_count.load(std::memory_order_relaxed);
        if (fs.n) {
            uint32_t ring_n = 0;
            double ring_low = RollingOnePercentLow(ring_n);
            std::snprintf(text, sizeof text, " | %.1f ms (1%% low %.0f, max %.0f ms)", fs.avg_ms,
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
        live.gpu = -1;  // no per-process GPU load on Apple: the overlay shows "GPU --"
        live.gpu_name = gpu_name;
        live.ram_gb = Footprint() / kGb;
        title += " | GPU --";
        if (!gpu_name.empty()) title += " (" + gpu_name + ")";
        std::snprintf(text, sizeof text, " | RAM %.2f GB", live.ram_gb);
        title += text;
        if (device) {
            live.vram_gb = double(device.currentAllocatedSize) / kGb;
            std::snprintf(text, sizeof text, " | VRAM %.2f GB", live.vram_gb);
            title += text;
        }
        const Rect r = PresentRect();
        if (r.width && r.height) {
            std::snprintf(text, sizeof text, " | %ux%u", r.width, r.height);
            title += text;
            if (uint32_t percent = Get().render_percent; percent != 100) {
                std::snprintf(text, sizeof text, " (render %u%%)", percent);
                title += text;
            }
        }
        live.width = r.width;
        live.height = r.height;
        {
            std::lock_guard l(g_live_mu);
            g_live = live;
        }
        if (in_title) SetTitle(title);
    }
}

}  // namespace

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
    if (const char* v = std::getenv("ETM_TITLE_STATS"); v && !std::strcmp(v, "0")) return;
    std::thread(Run).detach();
}

}  // namespace app
