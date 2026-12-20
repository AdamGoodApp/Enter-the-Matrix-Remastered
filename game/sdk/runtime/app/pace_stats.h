// LOCAL (ETM): frame pacing counters (research\perf\pacing.md). Written by the title's thread, the render thread and the
// vertical blank thread only when diag::Perf() (XBE_PERF=1); read and cleared once a second by app\title_stats.cpp,
// which logs them as the `pace:` line. All times in microseconds; *_max is the worst single frame of the second.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

namespace app::pace {

using Clock = std::chrono::steady_clock;

inline uint64_t Us(Clock::time_point from, Clock::time_point to = Clock::now()) {
    return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(to - from).count());
}

inline void Max(std::atomic<uint64_t>& a, uint64_t v) {
    uint64_t o = a.load(std::memory_order_relaxed);
    while (v > o && !a.compare_exchange_weak(o, v, std::memory_order_relaxed)) {
    }
}

// title thread: one frame = from the vertical blank wait's return to the first wait after the next swap
inline std::atomic<uint64_t> title_busy_max{0};    // whole frame on the title's thread (game + recording + waits)
inline std::atomic<uint64_t> title_game_max{0};    // busy minus recording and waits: the recompiled game itself
inline std::atomic<uint64_t> title_record_max{0};  // recording commands for the render thread
inline std::atomic<uint64_t> title_wait_max{0};    // waiting on the render thread (read-backs, fences, last present)
inline std::atomic<uint64_t> gpu_wait_max{0};      // WaitGpuFrame: the title waiting for the GPU to finish the frame before
inline std::atomic<uint64_t> gpu_wait_sum{0};
inline std::atomic<uint64_t> late_frames{0};       // frames whose title work took 16 ms or more (a missed blank)
// the last frame's recording and waiting, set by the render thread front end at the swap, read at the blank wait
inline std::atomic<uint64_t> frame_record{0}, frame_wait{0}, frame_gpu_wait{0};

// render thread
inline std::atomic<uint64_t> render_max{0};   // executing one frame's commands, present included
inline std::atomic<uint64_t> present_max{0};  // the backend's Present (resolve, post effects, frame draw, swap)
inline std::atomic<uint64_t> swap_max{0};     // IDXGISwapChain::Present alone

// pipelines (D3D12)
inline std::atomic<uint64_t> pso_creates{0}, pso_us{0}, pso_max{0};
inline std::atomic<uint64_t> pso_prewarmed{0};  // made by the boot pre-warm thread (cumulative)
inline std::atomic<uint64_t> pso_prewarm_hits{0};  // draws that found their pipeline pre-warmed (this second)

// vertical blank thread
inline std::atomic<uint64_t> vblank_late_max{0};  // how far past its due time a blank was delivered
inline std::atomic<uint64_t> vblank_late_1ms{0};  // blanks delivered 1 ms or more late
inline std::atomic<uint64_t> vblank_cb_max{0};    // the title's vertical blank callback

}  // namespace app::pace
