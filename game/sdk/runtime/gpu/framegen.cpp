// LOCAL (ETM): frame generation, see framegen.h and research\framegen.md
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "gpu/framegen.h"

#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <initializer_list>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "app/app.h"
#include "core/log.h"

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace gpu {

namespace {

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

constexpr int kLevels = 5;        // colour pyramid: 1/2, 1/4, 1/8, 1/16, 1/32
constexpr int kFinest = 2;        // motion is first found down to 1/4 size
constexpr int kPictures = 5;      // two shown from, two waiting, one being drawn
constexpr int kRing = 3;          // command lists in flight, and back buffers
constexpr uint32_t kInputs = 6;   // textures per pass
constexpr uint32_t kViews = 256;  // per command list
constexpr DXGI_FORMAT kFlow = DXGI_FORMAT_R16G16B16A16_FLOAT;

const char kHlsl[] = R"(
cbuffer C : register(b0) {
    float2 outSize;     // this pass
    float2 fullSize;    // the picture
    float levelScale;   // full-size pixels per texel of this level
    int hasCoarse;
    int radius;
    float t;            // 0 = A, 1 = B
};
Texture2D t0 : register(t0);
Texture2D t1 : register(t1);
Texture2D t2 : register(t2);
Texture2D t3 : register(t3);
Texture2D t4 : register(t4);
Texture2D t5 : register(t5);
SamplerState s0 : register(s0);   // bilinear, clamped

float4 vs(uint id : SV_VertexID) : SV_Position {
    return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1);
}
float4 T0(float2 p) { return t0.SampleLevel(s0, p, 0); }
float4 T1(float2 p) { return t1.SampleLevel(s0, p, 0); }
float4 T2(float2 p) { return t2.SampleLevel(s0, p, 0); }
float4 T3(float2 p) { return t3.SampleLevel(s0, p, 0); }

// half size: one bilinear sample between four texels is their average
float4 half_size(float4 pos : SV_Position) : SV_Target { return float4(T0(pos.xy / outSize).rgb, 1); }

// t0 = from (A), t1 = to (B), t2 = the motion of the level above: where each spot of B was in A, in full-size pixels
float cost(float2 uv, float2 v) {
    float2 px = 1.0 / outSize, off = v / fullSize;
    float s = 0;
    [unroll] for (int j = -1; j <= 1; ++j)
        [unroll] for (int i = -1; i <= 1; ++i) {
            float2 p = uv + float2(i, j) * px;
            float3 d = abs(T1(p).rgb - T0(p + off).rgb);
            s += (d.r + d.g + d.b) * (1.0 / 3.0);
        }
    return s;
}
float4 search(float4 pos : SV_Position) : SV_Target {
    float2 uv = pos.xy / outSize, start = 0;
    float2 cand[5] = {float2(0, 0), float2(0, 0), float2(0, 0), float2(0, 0), float2(0, 0)};
    int n = 1;
    if (hasCoarse) {
        float2 c2 = 2.0 / outSize;
        start = T2(uv).xy;
        cand[1] = T2(uv + float2(c2.x, 0)).xy;
        cand[2] = T2(uv - float2(c2.x, 0)).xy;
        cand[3] = T2(uv + float2(0, c2.y)).xy;
        cand[4] = T2(uv - float2(0, c2.y)).xy;
        n = 5;
    }
    float2 best = start;
    float bestCost = cost(uv, start);
    [loop] for (int k = 0; k < n; ++k) {
        float c = cost(uv, cand[k]) + 0.002 * length(cand[k] - start) / levelScale;
        if (c < bestCost) { bestCost = c; best = cand[k]; }
    }
    float2 centre = best;
    [loop] for (int j = -radius; j <= radius; ++j)
        [loop] for (int i = -radius; i <= radius; ++i) {
            float2 v = centre + float2(i, j) * levelScale;
            float c = cost(uv, v) + 0.002 * length(v - start) / levelScale;
            if (c < bestCost) { bestCost = c; best = v; }
        }
    return float4(best, bestCost, 1);
}

// the median of 25 spots takes out stray motion
float4 median(float4 pos : SV_Position) : SV_Target {
    float2 px = 1.0 / outSize, uv = pos.xy / outSize;
    float2 v[25];
    [unroll] for (int j = 0; j < 5; ++j)
        [unroll] for (int i = 0; i < 5; ++i) v[j * 5 + i] = T0(uv + float2(i - 2, j - 2) * px).xy;
    [unroll] for (int a = 0; a < 13; ++a)
        [unroll] for (int b = a + 1; b < 25; ++b) {
            float2 lo = min(v[a], v[b]), hi = max(v[a], v[b]);
            v[a] = lo;
            v[b] = hi;
        }
    return float4(v[12], 0, 1);
}

float4 pack_both(float4 pos : SV_Position) : SV_Target {
    float2 q = pos.xy / outSize;
    return float4(T0(q).xy, T1(q).xy);
}

// The motion of whatever is at each spot half way between A and B: nearby estimates of both directions are tried, each
// moves A and B to that moment, and the one that makes them show the same thing wins. t0 = A, t1 = B, t2 = both motions
float score(float2 q, float2 v) {
    float2 px = 1.0 / fullSize, h = 0.5 * v * px;
    float3 d = abs(T0(q + h).rgb - T1(q - h).rgb);
    float2 p = q + float2(2, 0) * px;
    d += abs(T0(p + h).rgb - T1(p - h).rgb);
    p = q + float2(0, 2) * px;
    d += abs(T0(p + h).rgb - T1(p - h).rgb);
    return d.r + d.g + d.b;
}
static const float R = 12;
static const float2 kDirs[8] = {float2(R, 0), float2(-R, 0), float2(0, R), float2(0, -R),
                                float2(R, R), float2(-R, R), float2(R, -R), float2(-R, -R)};
float4 midway(float4 pos : SV_Position) : SV_Target {
    float2 q = pos.xy / outSize, px = 1.0 / fullSize;
    float4 own = T2(q);
    float2 best = own.xy;
    float bestScore = score(q, best), sc = score(q, -own.zw);
    if (sc < bestScore) { bestScore = sc; best = -own.zw; }
    [loop] for (int k = 0; k < 8; ++k) {
        float4 f = T2(q + kDirs[k] * px);
        sc = score(q, f.xy) + 0.02;  // a neighbour's motion must do clearly better than this spot's own
        if (sc < bestScore) { bestScore = sc; best = f.xy; }
        sc = score(q, -f.zw) + 0.02;
        if (sc < bestScore) { bestScore = sc; best = -f.zw; }
    }
    return float4(best, bestScore, 1);
}

// one texel, over a 48 x 27 grid: r = the average change of brightness (a large one is a cut), t0 = A, t1 = B (1/32
// size); g = 1 when what is drawn over the scene covers most of it and strongly (a fade), t2 = B, t3 = B with its HUD
float4 change(float4 pos : SV_Position) : SV_Target {
    float d = 0, over = 0, n = 0;
    [loop] for (int y = 0; y < 27; ++y)
        [loop] for (int x = 0; x < 48; ++x) {
            float2 p = float2((x + 0.5) / 48, (y + 0.5) / 27);
            d += abs(dot(T0(p).rgb - T1(p).rgb, float3(0.299, 0.587, 0.114)));
            float3 o = abs(T3(p).rgb - T2(p).rgb);
            float m = max(o.r, max(o.g, o.b));
            over += m;
            n += m > 0.03 ? 1 : 0;
        }
    return float4(d / (48 * 27), n > 648 && over > 130 ? 1 : 0, 0, 1);
}

// The picture at moment t. t0 = A, t1 = B, both without the HUD where the game's scene and HUD could be told apart,
// t2 = motion half way, t3 = both motions, t4 = change, t5 = B as the game drew it. The HUD is see-through in places, and
// moving it with the scene behind it bent its letters: what B has over its scene is added back where it stands.
float4 between(float4 pos : SV_Position) : SV_Target {
    float2 q = pos.xy / outSize, px = 1.0 / outSize;
    float3 b0 = T1(q).rgb, whole = t5.SampleLevel(s0, q, 0).rgb, hud = whole - b0;
    float2 ch = t4.Load(int3(0, 0, 0)).rg;
    if (t >= 1 || ch.r > 28.0 / 255.0 || ch.g > 0.5) return float4(whole, 1);
    // what stands still over a moving scene, the HUD, is shown as it is
    float still = length(T0(q).rgb - b0);
    still += length(T0(q + float2(px.x, 0)).rgb - T1(q + float2(px.x, 0)).rgb);
    still += length(T0(q - float2(px.x, 0)).rgb - T1(q - float2(px.x, 0)).rgb);
    still += length(T0(q + float2(0, px.y)).rgb - T1(q + float2(0, px.y)).rgb);
    still += length(T0(q - float2(0, px.y)).rgb - T1(q - float2(0, px.y)).rgb);
    if (still < 0.05) return float4(whole, 1);
    float2 v = T2(q).xy;
    float2 pA = q + t * v * px, pB = q - (1 - t) * v * px;
    float3 a = T0(pA).rgb, b = T1(pB).rgb, blend = lerp(a, b, t);
    float diff = length(a - b);
    if (diff < 0.08) return float4(saturate(blend + hud), 1);
    // A and B disagree: the spot is visible in only one of them. Each side is kept only if the pixel it takes really
    // moves with this motion; with both or neither it is the nearer real picture, never a double image.
    float2 eB = T3(pB).xy - v, eA = -T3(pA).zw - v;
    float okB = exp(-dot(eB, eB) / 8), okA = exp(-dot(eA, eA) / 8);
    float3 c;
    if (okA > 0.5 && okB < 0.5) c = a;
    else if (okB > 0.5 && okA < 0.5) c = b;
    else if (t < 0.5) c = a;
    else c = b;
    return float4(saturate(lerp(c, blend, saturate(1 - (diff - 0.08) * 6)) + hud), 1);
}
)";

struct Constants {
    float out_w = 0, out_h = 0, full_w = 0, full_h = 0, level_scale = 1;
    int32_t has_coarse = 0, radius = 0;
    float t = 0;
};

struct Image {
    ComPtr<ID3D12Resource> res;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    uint32_t w = 0, h = 0, rtv = 0;
};

struct Picture {
    Image colour;                          // as the game drew it; its state changes only in the render thread's list
    Image scene;                           // the same before the HUD, when the game's frame had such a point
    bool has_scene = false;
    const Image& Source() const { return has_scene ? scene : colour; }
    std::array<Image, kLevels + 1> level;  // 1 .. kLevels
    Clock::time_point at;
    bool busy = false;  // under mu_: drawn into, waiting or shown from
};

enum PassId : int { HalfSize, Search, Median, PackBoth, Midway, Change, Between, kPasses };

uint32_t LevelSize(uint32_t full, int level) { return std::max(1u, (full + (1u << level) - 1) >> level); }
double Seconds(Clock::duration d) { return std::chrono::duration<double>(d).count(); }
Clock::duration Ticks(double s) { return std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(s)); }

class FrameGenImpl final : public FrameGen {
public:
    explicit FrameGenImpl(const Setup& s) : s_(s), dev_(s.device), queue_(s.queue), swap_(s.swap) {
        wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        gpu_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!timer_) timer_ = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
        if (const char* d = std::getenv("ETM_FRAMEGEN_DUMP"); d && *d) dump_dir_ = d;
        thread_ = std::thread([this] { Run(); });
    }
    ~FrameGenImpl() override {
        {
            std::lock_guard l(mu_);
            stop_ = true;
        }
        SetEvent(wake_);
        thread_.join();
        CloseHandle(wake_);
        CloseHandle(gpu_event_);
        if (timer_) CloseHandle(timer_);
    }

    bool Ready() const override { return ready_.load(std::memory_order_acquire); }

    bool BeginScene(ID3D12GraphicsCommandList* cl, uint32_t w, uint32_t h, D3D12_CPU_DESCRIPTOR_HANDLE& rtv) override {
        if (w != w_ || h != h_ || drawing_ >= 0 || !Take()) return false;
        Picture& p = pictures_[drawing_];
        p.has_scene = true;
        Barrier(cl, p.scene, D3D12_RESOURCE_STATE_RENDER_TARGET);
        rtv = Rtv(p.scene);
        return true;
    }
    void EndScene(ID3D12GraphicsCommandList* cl) override {
        Barrier(cl, pictures_[drawing_].scene, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
    bool Begin(ID3D12GraphicsCommandList* cl, uint32_t w, uint32_t h, D3D12_CPU_DESCRIPTOR_HANDLE& rtv) override {
        if (w < 64 || h < 64) return false;
        if (w != w_ || h != h_) {
            Drain();
            if (!Allocate(w, h)) {
                LOGW("framegen: no memory for %ux%u pictures, off", w, h);
                ready_ = false;
                return false;
            }
        }
        if (drawing_ < 0 && !Take()) return false;
        Barrier(cl, pictures_[drawing_].colour, D3D12_RESOURCE_STATE_RENDER_TARGET);
        rtv = Rtv(pictures_[drawing_].colour);
        return true;
    }
    void End(ID3D12GraphicsCommandList* cl) override {
        Barrier(cl, pictures_[drawing_].colour, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
    void Push() override {
        {
            std::lock_guard l(mu_);
            pictures_[drawing_].at = Clock::now();
            waiting_.push_back(drawing_);
            drawing_ = -1;
        }
        SetEvent(wake_);
    }
    void Drain() override {
        std::unique_lock l(mu_);
        if (stopped_) return;
        drain_ = true;
        SetEvent(wake_);
        drained_.wait(l, [&] { return !drain_ || stopped_; });
        if (drawing_ >= 0) pictures_[drawing_].busy = false;  // a scene without its picture yet
        drawing_ = -1;
    }

private:
    // a free picture to draw into; the render thread
    bool Take() {
        std::unique_lock l(mu_);
        auto free_one = [&] {
            for (int i = 0; i < kPictures; i++)
                if (!pictures_[i].busy) return i;
            return -1;
        };
        // the screen is behind (a busy GPU): the game waits for it here, as it does for the vertical sync without this
        freed_.wait_for(l, std::chrono::milliseconds(250), [&] { return free_one() >= 0; });
        const int i = free_one();
        if (i < 0) return false;
        pictures_[i].busy = true;
        pictures_[i].has_scene = false;
        drawing_ = i;
        return true;
    }

    // ------------------------------------------------------------------------------------------------ set up

    bool MakePipelines() {
        D3D12_DESCRIPTOR_RANGE range{};
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors = kInputs;
        D3D12_ROOT_PARAMETER p[2] = {};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[0].Constants.Num32BitValues = sizeof(Constants) / 4;
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[1].DescriptorTable.NumDescriptorRanges = 1;
        p[1].DescriptorTable.pDescriptorRanges = &range;
        p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_STATIC_SAMPLER_DESC sm{};
        sm.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sm.AddressU = sm.AddressV = sm.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sm.MaxLOD = D3D12_FLOAT32_MAX;
        sm.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC rd{};
        rd.NumParameters = 2;
        rd.pParameters = p;
        rd.NumStaticSamplers = 1;
        rd.pStaticSamplers = &sm;
        ComPtr<ID3DBlob> blob, err;
        if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)) ||
            FAILED(dev_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_))))
            return false;
        auto compile = [&](const char* entry, const char* profile) {
            ComPtr<ID3DBlob> code, e;
            if (FAILED(D3DCompile(kHlsl, sizeof(kHlsl) - 1, "framegen", nullptr, nullptr, entry, profile,
                                  D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &e))) {
                LOGW("framegen: %s: %s", entry, e ? static_cast<const char*>(e->GetBufferPointer()) : "?");
                code.Reset();
            }
            return code;
        };
        ComPtr<ID3DBlob> vs = compile("vs", "vs_5_0");
        if (!vs) return false;
        struct Desc {
            const char* entry;
            DXGI_FORMAT fmt;
        } descs[kPasses] = {{"half_size", s_.format}, {"search", kFlow}, {"median", kFlow},     {"pack_both", kFlow},
                            {"midway", kFlow},        {"change", kFlow}, {"between", s_.format}};
        for (int i = 0; i < kPasses; i++) {
            if (stop_) return false;
            ComPtr<ID3DBlob> ps = compile(descs[i].entry, "ps_5_0");
            if (!ps) return false;
            D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
            d.pRootSignature = root_.Get();
            d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
            d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
            d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            d.SampleMask = UINT_MAX;
            d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            d.NumRenderTargets = 1;
            d.RTVFormats[0] = descs[i].fmt;
            d.SampleDesc.Count = 1;
            if (FAILED(dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso_[i])))) return false;
        }
        for (auto& r : ring_)
            if (FAILED(dev_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&r.alloc)))) return false;
        if (FAILED(dev_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ring_[0].alloc.Get(), nullptr, IID_PPV_ARGS(&cl_))) ||
            FAILED(dev_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_))))
            return false;
        cl_->Close();
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kViews * kRing,
                                      D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        if (FAILED(dev_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&views_)))) return false;
        hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 128, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        if (FAILED(dev_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvs_)))) return false;
        view_inc_ = dev_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        rtv_inc_ = dev_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        return true;
    }

    bool Make(Image& m, uint32_t w, uint32_t h, DXGI_FORMAT fmt, uint32_t& rtv) {
        m = {};
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w;
        d.Height = h;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = fmt;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, m.state, nullptr, IID_PPV_ARGS(&m.res))))
            return false;
        m.fmt = fmt;
        m.w = w;
        m.h = h;
        m.rtv = rtv++;
        dev_->CreateRenderTargetView(m.res.Get(), nullptr, Rtv(m));
        return true;
    }
    // the render thread, drained and its own lists done (ResizeSwap): nothing else uses these then
    bool Allocate(uint32_t w, uint32_t h) {
        w_ = h_ = 0;
        uint32_t rtv = kRing;  // the first ones are the back buffers'
        bool ok = true;
        for (Picture& p : pictures_) {
            p.busy = false;
            ok = ok && Make(p.colour, w, h, s_.format, rtv) && Make(p.scene, w, h, s_.format, rtv);
            for (int l = 1; l <= kLevels; l++) ok = ok && Make(p.level[l], LevelSize(w, l), LevelSize(h, l), s_.format, rtv);
        }
        for (int l = kFinest; l <= kLevels; l++) ok = ok && Make(flow_[l], LevelSize(w, l), LevelSize(h, l), kFlow, rtv);
        ok = ok && Make(refine_, LevelSize(w, kFinest), LevelSize(h, kFinest), kFlow, rtv);
        for (Image* m : {&ba_, &ab_, &both_, &mid_}) ok = ok && Make(*m, LevelSize(w, 1), LevelSize(h, 1), kFlow, rtv);
        ok = ok && Make(change_, 1, 1, kFlow, rtv);
        if (!ok) return false;
        w_ = w;
        h_ = h;
        LOGR("framegen: pictures of %ux%u ready", w, h);
        return true;
    }

    // ------------------------------------------------------------------------------------------------ drawing

    D3D12_CPU_DESCRIPTOR_HANDLE Rtv(const Image& m) const { return RtvAt(m.rtv); }
    D3D12_CPU_DESCRIPTOR_HANDLE RtvAt(uint32_t i) const {
        auto c = rtvs_->GetCPUDescriptorHandleForHeapStart();
        c.ptr += size_t(i) * rtv_inc_;
        return c;
    }
    static void Barrier(ID3D12GraphicsCommandList* cl, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        if (from == to) return;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = r;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = from;
        b.Transition.StateAfter = to;
        cl->ResourceBarrier(1, &b);
    }
    static void Barrier(ID3D12GraphicsCommandList* cl, Image& m, D3D12_RESOURCE_STATES to) {
        Barrier(cl, m.res.Get(), m.state, to);
        m.state = to;
    }
    void WaitGpu(uint64_t value) {
        if (fence_->GetCompletedValue() >= value) return;
        fence_->SetEventOnCompletion(value, gpu_event_);
        WaitForSingleObject(gpu_event_, INFINITE);
    }
    void StartList() {
        Ring& r = ring_[n_ % kRing];
        WaitGpu(r.fence);
        r.alloc->Reset();
        cl_->Reset(r.alloc.Get(), nullptr);
        view_ = 0;
        ID3D12DescriptorHeap* heaps[] = {views_.Get()};
        cl_->SetDescriptorHeaps(1, heaps);
        cl_->SetGraphicsRootSignature(root_.Get());
        cl_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    }
    void SendList() {
        if (FAILED(cl_->Close())) LOG_FIRST(4, "framegen: command list failed to close");
        ID3D12CommandList* lists[] = {cl_.Get()};
        queue_->ExecuteCommandLists(1, lists);
        queue_->Signal(fence_.Get(), ++fence_value_);
        ring_[n_ % kRing].fence = fence_value_;
        n_++;
    }
    void Draw(PassId pass, D3D12_CPU_DESCRIPTOR_HANDLE rtv, uint32_t w, uint32_t h, std::initializer_list<const Image*> src,
              Constants c) {
        const uint32_t base = uint32_t(n_ % kRing) * kViews + view_;
        view_ += kInputs;
        const auto cpu = views_->GetCPUDescriptorHandleForHeapStart();
        const auto gpu = views_->GetGPUDescriptorHandleForHeapStart();
        for (uint32_t i = 0; i < kInputs; i++) {
            const Image* m = i < src.size() ? src.begin()[i] : nullptr;
            D3D12_SHADER_RESOURCE_VIEW_DESC d{};
            d.Format = m ? m->fmt : s_.format;
            d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            d.Texture2D.MipLevels = 1;
            D3D12_CPU_DESCRIPTOR_HANDLE at{cpu.ptr + size_t(base + i) * view_inc_};
            dev_->CreateShaderResourceView(m ? m->res.Get() : nullptr, &d, at);
        }
        c.out_w = float(w);
        c.out_h = float(h);
        c.full_w = float(w_);
        c.full_h = float(h_);
        D3D12_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
        D3D12_RECT sc{0, 0, LONG(w), LONG(h)};
        cl_->SetPipelineState(pso_[pass].Get());
        cl_->SetGraphicsRoot32BitConstants(0, sizeof(c) / 4, &c, 0);
        D3D12_GPU_DESCRIPTOR_HANDLE table{gpu.ptr + uint64_t(base) * view_inc_};
        cl_->SetGraphicsRootDescriptorTable(1, table);
        cl_->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        cl_->RSSetViewports(1, &vp);
        cl_->RSSetScissorRects(1, &sc);
        cl_->DrawInstanced(3, 1, 0, 0);
    }
    void Into(PassId pass, Image& to, std::initializer_list<const Image*> src, const Constants& c = {}) {
        Barrier(cl_.Get(), to, D3D12_RESOURCE_STATE_RENDER_TARGET);
        Draw(pass, Rtv(to), to.w, to.h, src, c);
        Barrier(cl_.Get(), to, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
    void FindIn(Image& result, const Image& from, const Image& to, const Image* coarse, int radius, float scale) {
        Constants c;
        c.level_scale = scale;
        c.has_coarse = coarse != nullptr;
        c.radius = radius;
        Into(Search, result, {&from, &to, coarse}, c);
    }
    // where every spot of `to` was in `from`
    void Motion(const Picture& from, const Picture& to, Image& result) {
        for (int l = kLevels; l >= kFinest; l--)
            FindIn(flow_[l], from.level[l], to.level[l], l < kLevels ? &flow_[l + 1] : nullptr,
                   l == kLevels ? 3 : l == kFinest ? 1 : 2, float(w_) / float(LevelSize(w_, l)));
        // the finest level again in steps of one pixel, the median, then once more at half size, so the edges of the
        // motion follow the outlines of things
        FindIn(refine_, from.level[kFinest], to.level[kFinest], &flow_[kFinest], 2, 1);
        Into(Median, flow_[kFinest], {&refine_});
        FindIn(result, from.level[1], to.level[1], &flow_[kFinest], 1, 1);
    }
    void FindMotion(const Picture& a, const Picture& b) {
        Motion(a, b, ba_);
        Motion(b, a, ab_);
        Into(PackBoth, both_, {&ba_, &ab_});
        Into(Midway, mid_, {&a.Source(), &b.Source(), &both_});
        Into(Change, change_, {&a.level[kLevels], &b.level[kLevels], &b.Source(), &b.colour});
    }

    // one picture on the screen: the moment t between a and b, b itself at 1; the open list is sent
    void Show(const Picture& a, const Picture& b, float t) {
        const UINT bi = swap_->GetCurrentBackBufferIndex();
        ComPtr<ID3D12Resource> bb;
        if (FAILED(swap_->GetBuffer(bi, IID_PPV_ARGS(&bb)))) {
            SendList();
            return;
        }
        const auto rtv = RtvAt(bi);
        dev_->CreateRenderTargetView(bb.Get(), nullptr, rtv);
        Barrier(cl_.Get(), bb.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        Constants c;
        c.t = t;
        Draw(Between, rtv, w_, h_, {&a.Source(), &b.Source(), &mid_, &both_, &change_, &b.colour}, c);
        const bool dump = dumping_ && DumpCopy(bb.Get());
        s_.ui(cl_.Get());
        Barrier(cl_.Get(), bb.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        SendList();
        bb.Reset();
        const bool vsync = app::Get().vsync;
        swap_->Present(vsync ? 1 : 0, !vsync && s_.tearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
        app::g_frames_shown.fetch_add(1, std::memory_order_relaxed);
        if (dump) DumpWrite(t);
    }

    // ------------------------------------------------------------------------------------------------ the thread

    void Run() {
        SetThreadDescription(GetCurrentThread(), L"frame generation");
        const auto t0 = Clock::now();
        if (MakePipelines()) {
            LOGR("framegen: shaders ready in %.0f ms", Seconds(Clock::now() - t0) * 1000);
            ready_ = true;
        } else if (!stop_) {
            LOGW("framegen: not available on this graphics card or driver");
        }
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        int a = -1, b = -1;        // the pictures shown from
        int step = 0, steps = 0;   // of `steps` pictures from a to b, `step` are shown
        Clock::time_point start;   // when the first of them was due
        double period = 1.0 / 60;  // between the game's pictures, smoothed
        std::unique_lock l(mu_);
        for (;;) {
            if (stop_ || drain_) {
                l.unlock();
                if (fence_) WaitGpu(fence_value_);
                l.lock();
                for (int i : {a, b})
                    if (i >= 0) pictures_[i].busy = false;
                for (int i : waiting_) pictures_[i].busy = false;
                waiting_.clear();
                a = b = -1;
                step = steps = 0;
                drain_ = false;
                if (stop_) stopped_ = true;
                drained_.notify_all();
                freed_.notify_all();
                if (stopped_) return;
                continue;
            }
            // what is due next: another picture of this pair, or the first of the next pair
            const bool have_show = step < steps, have_pair = !waiting_.empty();
            if (!have_show && !have_pair) {
                l.unlock();
                WaitForSingleObject(wake_, INFINITE);
                l.lock();
                continue;
            }
            const Clock::time_point next_show = start + Ticks(period * step / std::max(steps, 1));
            Clock::time_point next_pair{};
            if (have_pair) {
                const Clock::time_point arrived = pictures_[waiting_.front()].at;
                next_pair = start + Ticks(period);
                // later than planned: as it came. Ahead of the plan: catch up, a little each time unless far off
                if (b < 0 || next_pair < arrived || waiting_.size() > 1 || next_pair - arrived > Ticks(period * 0.5)) next_pair = arrived;
                else next_pair -= (next_pair - arrived) / 8;
            }
            const bool pair = have_pair && (!have_show || next_pair <= next_show);
            const Clock::time_point due = pair ? next_pair : next_show;
            if (Clock::now() < due) {
                l.unlock();
                SleepTo(due);  // a new picture, a drain or a stop ends the sleep too
                l.lock();
                continue;
            }
            if (!pair) {
                l.unlock();
                step++;
                StartList();
                Show(pictures_[a], pictures_[b], float(step) / float(steps));
                l.lock();
                continue;
            }
            const int n = waiting_.front();
            waiting_.pop_front();
            if (a >= 0) pictures_[a].busy = false;
            a = b;
            b = n;
            freed_.notify_all();
            l.unlock();
            const double gap = a >= 0 ? Seconds(pictures_[b].at - pictures_[a].at) : 0;
            // a gap of more than 1/20 s (a load, a pause) is not motion to smooth
            const bool follows = a >= 0 && gap > 0.004 && gap <= 0.055;
            if (follows) period = std::fabs(gap - period) > 0.25 * period ? gap : period + 0.1 * (gap - period);
            start = due;
            steps = follows ? std::clamp(int(double(Refresh()) * 1.02 * period), 1, 12) : 1;
            StartList();
            Pyramid(pictures_[b]);
            if (steps > 1) FindMotion(pictures_[a], pictures_[b]);
            step = 1;
            PlanDump();
            Show(pictures_[a >= 0 ? a : b], pictures_[b], 1.0f / float(steps));
            Report(steps, period, pictures_[b].has_scene);
            l.lock();
        }
    }
    void Pyramid(Picture& p) {
        for (int l = 1; l <= kLevels; l++) Into(HalfSize, p.level[l], {l == 1 ? &p.Source() : &p.level[l - 1]});
    }
    static uint32_t Refresh() {
        static const uint32_t forced = [] {  // testing: as if the screen had this rate
            const char* e = std::getenv("ETM_FRAMEGEN_HZ");
            return e ? uint32_t(std::atoi(e)) : 0u;
        }();
        if (forced) return forced;
        const uint32_t hz = app::ScreenRefreshRate();
        return hz ? hz : 60;
    }
    void SleepTo(Clock::time_point due) {
        for (;;) {
            const double left = Seconds(due - Clock::now());
            if (left <= 0) return;
            if (left > 0.0006 && timer_) {
                LARGE_INTEGER d;
                d.QuadPart = -LONGLONG((left - 0.0004) * 1e7);
                SetWaitableTimer(timer_, &d, 0, nullptr, nullptr, FALSE);
                HANDLE h[2] = {wake_, timer_};
                if (WaitForMultipleObjects(2, h, FALSE, 100) == WAIT_OBJECT_0) return;
            } else {
                YieldProcessor();
            }
        }
    }
    // how it goes, every 10 seconds
    void Report(int steps, double period, bool scene) {
        pairs_++;
        if (scene) scenes_++;
        const auto now = Clock::now();
        const double s = Seconds(now - report_at_);
        if (s < 10) return;
        const uint64_t shown = app::g_frames_shown.load(std::memory_order_relaxed);
        if (s < 20)
            LOGR("framegen: %.1f game pictures/s, %.1f shown/s (x%d now, %.1f ms apart, screen %u Hz), HUD apart in %.0f%%", double(pairs_) / s,
                 double(shown - report_shown_) / s, steps, period * 1000, Refresh(),
                 100.0 * double(scenes_) / double(pairs_));
        report_at_ = now;
        report_shown_ = shown;
        pairs_ = scenes_ = 0;
    }

    // ------------------------------------------------------------------------------------------------ testing
    // ETM_FRAMEGEN_DUMP=<dir>: every 5 s all pictures of two pairs in a row, as fg_<pair>_<percent>.bmp, no overlay

    void PlanDump() {
        dumping_ = false;
        if (dump_dir_.empty()) return;
        dump_pair_++;
        const auto now = Clock::now();
        const bool second = std::exchange(dump_second_, false);
        if (!second && Seconds(now - dump_at_) < 5) return;
        if (!second) {
            dump_at_ = now;
            dump_second_ = true;
        }
        dumping_ = true;
    }
    bool DumpCopy(ID3D12Resource* bb) {
        dump_pitch_ = (w_ * 4 + 255) & ~255u;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = uint64_t(dump_pitch_) * h_;
        d.Height = 1;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                 IID_PPV_ARGS(dump_.ReleaseAndGetAddressOf()))))
            return false;
        Barrier(cl_.Get(), bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION from{}, to{};
        from.pResource = bb;
        from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        to.pResource = dump_.Get();
        to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        to.PlacedFootprint.Footprint = {s_.format, w_, h_, 1, dump_pitch_};
        cl_->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        Barrier(cl_.Get(), bb, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        return true;
    }
    void DumpWrite(float t) {
        WaitGpu(fence_value_);
        uint8_t* p = nullptr;
        if (FAILED(dump_->Map(0, nullptr, reinterpret_cast<void**>(&p)))) return;
        char name[512];
        std::snprintf(name, sizeof(name), "%s\\fg_%06llu_%03d.bmp", dump_dir_.c_str(), (unsigned long long)dump_pair_,
                      int(t * 100 + 0.5f));
        if (FILE* f = std::fopen(name, "wb")) {
            BITMAPFILEHEADER fh{};
            BITMAPINFOHEADER ih{};
            ih.biSize = sizeof(ih);
            ih.biWidth = LONG(w_);
            ih.biHeight = -LONG(h_);
            ih.biPlanes = 1;
            ih.biBitCount = 32;
            fh.bfType = 0x4D42;
            fh.bfOffBits = sizeof(fh) + sizeof(ih);
            fh.bfSize = fh.bfOffBits + w_ * h_ * 4;
            std::fwrite(&fh, sizeof(fh), 1, f);
            std::fwrite(&ih, sizeof(ih), 1, f);
            for (uint32_t y = 0; y < h_; y++) std::fwrite(p + size_t(y) * dump_pitch_, 4, w_, f);
            std::fclose(f);
        }
        dump_->Unmap(0, nullptr);
    }

    Setup s_;
    ComPtr<ID3D12Device> dev_;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<IDXGISwapChain3> swap_;
    ComPtr<ID3D12RootSignature> root_;
    ComPtr<ID3D12PipelineState> pso_[kPasses];
    struct Ring {
        ComPtr<ID3D12CommandAllocator> alloc;
        uint64_t fence = 0;
    } ring_[kRing];
    ComPtr<ID3D12GraphicsCommandList> cl_;
    ComPtr<ID3D12Fence> fence_;
    uint64_t fence_value_ = 0, n_ = 0;
    ComPtr<ID3D12DescriptorHeap> views_, rtvs_;
    uint32_t view_inc_ = 0, rtv_inc_ = 0, view_ = 0;
    uint32_t w_ = 0, h_ = 0;  // changed only while drained

    Picture pictures_[kPictures];
    std::array<Image, kLevels + 1> flow_;  // kFinest .. kLevels
    Image refine_, ba_, ab_, both_, mid_, change_;

    std::mutex mu_;
    std::condition_variable freed_, drained_;
    std::deque<int> waiting_;
    int drawing_ = -1;
    std::atomic<bool> stop_{false};
    bool drain_ = false, stopped_ = false;
    std::atomic<bool> ready_{false};
    HANDLE wake_ = nullptr, gpu_event_ = nullptr, timer_ = nullptr;

    Clock::time_point report_at_ = Clock::now();
    uint64_t report_shown_ = 0, pairs_ = 0, scenes_ = 0;

    std::string dump_dir_;
    ComPtr<ID3D12Resource> dump_;
    uint32_t dump_pitch_ = 0;
    bool dumping_ = false, dump_second_ = false;
    uint64_t dump_pair_ = 0;
    Clock::time_point dump_at_ = Clock::now();

    std::thread thread_;  // last: the rest is there before it starts (it is started in the constructor's body)
};

}  // namespace

std::unique_ptr<FrameGen> FrameGen::Create(const Setup& s) { return std::make_unique<FrameGenImpl>(s); }

}  // namespace gpu
