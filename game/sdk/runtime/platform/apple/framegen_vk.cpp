// LOCAL (ETM): frame generation on Vulkan (MoltenVK), see gpu/framegen_vk.h. gpu/framegen.cpp translated one to one:
// the same shaders, passes and pacing; a timeline semaphore for the fence, condition variables for the events.
#include "gpu/framegen_vk.h"

#include <pthread/qos.h>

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
#include "gpu/spirv.h"
#include "platform/os.h"

namespace gpu {

namespace {

using Clock = std::chrono::steady_clock;

constexpr int kLevels = 5;        // colour pyramid: 1/2, 1/4, 1/8, 1/16, 1/32
constexpr int kFinest = 2;        // motion is first found down to 1/4 size
constexpr int kPictures = 5;      // two shown from, two waiting, one being drawn
constexpr int kRing = 3;          // command buffers in flight, as the overlay's buffers (the renderer's kFrames)
constexpr uint32_t kInputs = 6;   // textures per pass
constexpr VkFormat kFlow = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr VkImageLayout kAttachment = VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
constexpr VkImageLayout kReadOnly = VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL;
constexpr uint32_t kSamplerRegister = 2;  // s2: past the six t registers, whose bindings follow kSpirvTextureBinding
constexpr uint64_t kAcquireWaitNs = 100'000'000;

// The shaders of gpu/framegen.cpp, character for character. Vulkan needs two changes, made in VulkanHlsl.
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


// the constants at b0 become push constants, and the sampler moves to a register whose binding no texture has
std::string VulkanHlsl() {
    std::string s(kHlsl);
    auto change = [&](const char* from, const std::string& to) {
        const size_t at = s.find(from);
        if (at == std::string::npos) {
            LOGW("framegen: shader source has no '%s'", from);
            return;
        }
        s.replace(at, std::strlen(from), to);
    };
    change("cbuffer C : register(b0) {", "[[vk::push_constant]] cbuffer C {");
    change("register(s0)", "register(s" + std::to_string(kSamplerRegister) + ")");
    return s;
}

struct Constants {
    float out_w = 0, out_h = 0, full_w = 0, full_h = 0, level_scale = 1;
    int32_t has_coarse = 0, radius = 0;
    float t = 0;
};
static_assert(sizeof(Constants) == 32, "the cbuffer's layout");

struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    uint32_t w = 0, h = 0;
};

struct Picture {
    Image colour;                          // as the game drew it; its layout changes only in the render thread's commands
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

// the stages and accesses a layout stands for, on either side of a barrier
struct Use {
    VkPipelineStageFlags2 stage;
    VkAccessFlags2 access;
};
Use UseOf(VkImageLayout l) {
    switch (l) {
        case kAttachment:
            return {VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT};
        case kReadOnly: return {VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT};
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: return {VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT};
        case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR: return {VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE};
        // undefined: a swap chain image's acquire semaphore is waited at colour output
        default: return {VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_NONE};
    }
}

void Barrier(VkCommandBuffer cb, VkImage image, VkImageLayout from, VkImageLayout to) {
    if (from == to) return;
    const Use src = UseOf(from), dst = UseOf(to);
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = src.stage;
    b.srcAccessMask = src.access;
    b.dstStageMask = dst.stage;
    b.dstAccessMask = dst.access;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cb, &di);
}

class FrameGenImpl final : public FrameGenVk {
public:
    explicit FrameGenImpl(const Setup& s) : s_(s), dev_(s.device), queue_(s.queue) {
        vkGetPhysicalDeviceMemoryProperties(s.physical, &memory_);
        if (const char* d = std::getenv("ETM_FRAMEGEN_DUMP"); d && *d) dump_dir_ = d;
        thread_ = std::thread([this] { Run(); });
    }
    ~FrameGenImpl() override {
        {
            std::lock_guard l(mu_);
            stop_ = true;
            wake_ = true;
        }
        wake_cv_.notify_all();
        thread_.join();
        if (dev_) {
            {
                std::lock_guard q(*s_.queue_lock);
                vkDeviceWaitIdle(dev_);
            }
            FreeImages();
            DestroySwapViews();
            FreeDump();
            for (Ring& r : ring_) {
                if (r.pool) vkDestroyCommandPool(dev_, r.pool, nullptr);
                if (r.acquire) vkDestroySemaphore(dev_, r.acquire, nullptr);
            }
            if (timeline_) vkDestroySemaphore(dev_, timeline_, nullptr);
            for (VkPipeline p : pso_)
                if (p) vkDestroyPipeline(dev_, p, nullptr);
            if (layout_) vkDestroyPipelineLayout(dev_, layout_, nullptr);
            if (set_layout_) vkDestroyDescriptorSetLayout(dev_, set_layout_, nullptr);
            if (sampler_) vkDestroySampler(dev_, sampler_, nullptr);
        }
    }

    bool Ready() const override { return ready_.load(std::memory_order_acquire); }

    bool BeginScene(uint32_t w, uint32_t h, Surface& s) override {
        if (w != w_ || h != h_ || drawing_ >= 0 || !Take()) return false;
        Picture& p = pictures_[drawing_];
        p.has_scene = true;
        s = {p.scene.image, p.scene.view, p.scene.layout};
        return true;
    }
    void EndScene() override { pictures_[drawing_].scene.layout = kReadOnly; }
    bool Begin(uint32_t w, uint32_t h, Surface& s) override {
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
        Picture& p = pictures_[drawing_];
        s = {p.colour.image, p.colour.view, p.colour.layout};
        return true;
    }
    void End() override { pictures_[drawing_].colour.layout = kReadOnly; }
    void Push() override {
        {
            std::lock_guard l(mu_);
            pictures_[drawing_].at = Clock::now();
            waiting_.push_back(drawing_);
            drawing_ = -1;
            wake_ = true;
        }
        wake_cv_.notify_all();
    }
    void Drain() override {
        std::unique_lock l(mu_);
        if (stopped_) return;
        drain_ = true;
        wake_ = true;
        wake_cv_.notify_all();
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

    VkShaderModule Module(const std::string& hlsl, const char* entry, const char* profile) {
        std::string errors;
        auto code = CompileSpirv(hlsl, entry, profile, errors);
        if (!code) {
            LOGW("framegen: %s: %s", entry, errors.c_str());
            return VK_NULL_HANDLE;
        }
        VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        ci.codeSize = code->GetBufferSize();
        ci.pCode = static_cast<const uint32_t*>(code->GetBufferPointer());
        VkShaderModule m = VK_NULL_HANDLE;
        if (vkCreateShaderModule(dev_, &ci, nullptr, &m) != VK_SUCCESS) {
            LOGW("framegen: %s: the driver refused the shader", entry);
            return VK_NULL_HANDLE;
        }
        return m;
    }

    bool MakePipelines() {
        // one binding for each texture, as the renderer's: a push of six descriptors fills the six in a row
        VkDescriptorSetLayoutBinding b[kInputs + 1] = {};
        for (uint32_t i = 0; i < kInputs; i++)
            b[i] = {kSpirvTextureBinding + i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        b[kInputs] = {kSpirvSamplerBinding + kSamplerRegister, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
                      nullptr};
        VkDescriptorSetLayoutCreateInfo sl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        sl.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        sl.bindingCount = kInputs + 1;
        sl.pBindings = b;
        if (vkCreateDescriptorSetLayout(dev_, &sl, nullptr, &set_layout_) != VK_SUCCESS) return false;
        VkPushConstantRange pc{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Constants)};
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &set_layout_;
        pl.pushConstantRangeCount = 1;
        pl.pPushConstantRanges = &pc;
        if (vkCreatePipelineLayout(dev_, &pl, nullptr, &layout_) != VK_SUCCESS) return false;
        // bilinear, clamped
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = si.minFilter = VK_FILTER_LINEAR;
        si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.maxLod = VK_LOD_CLAMP_NONE;
        if (vkCreateSampler(dev_, &si, nullptr, &sampler_) != VK_SUCCESS) return false;

        const std::string hlsl = VulkanHlsl();
        VkShaderModule vs = Module(hlsl, "vs", "vs_6_0");
        if (!vs) return false;
        struct Desc {
            const char* entry;
            VkFormat fmt;
        } descs[kPasses] = {{"half_size", s_.format}, {"search", kFlow}, {"median", kFlow},     {"pack_both", kFlow},
                            {"midway", kFlow},        {"change", kFlow}, {"between", s_.format}};
        bool ok = true;
        for (int i = 0; i < kPasses && ok; i++) {
            ok = !stop_;
            VkShaderModule ps = ok ? Module(hlsl, descs[i].entry, "ps_6_0") : VK_NULL_HANDLE;
            ok = ok && ps;
            if (ok) ok = MakePipeline(vs, ps, descs[i].fmt, pso_[i]);
            if (ps) vkDestroyShaderModule(dev_, ps, nullptr);
        }
        vkDestroyShaderModule(dev_, vs, nullptr);
        if (!ok) return false;

        for (Ring& r : ring_) {
            VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            pi.queueFamilyIndex = s_.family;
            VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            ai.commandBufferCount = 1;
            VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            if (vkCreateCommandPool(dev_, &pi, nullptr, &r.pool) != VK_SUCCESS) return false;
            ai.commandPool = r.pool;
            if (vkAllocateCommandBuffers(dev_, &ai, &r.cb) != VK_SUCCESS) return false;
            if (vkCreateSemaphore(dev_, &sci, nullptr, &r.acquire) != VK_SUCCESS) return false;
        }
        VkSemaphoreTypeCreateInfo ti{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
        ti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &ti};
        return vkCreateSemaphore(dev_, &sci, nullptr, &timeline_) == VK_SUCCESS;
    }

    bool MakePipeline(VkShaderModule vs, VkShaderModule ps, VkFormat fmt, VkPipeline& out) {
        VkPipelineShaderStageCreateInfo stages[2] = {};
        stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main"};
        stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, ps, "main"};
        VkPipelineVertexInputStateCreateInfo input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.lineWidth = 1;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState blend{};
        blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
                               VK_COLOR_COMPONENT_A_BIT;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = 1;
        cb.pAttachments = &blend;
        const VkDynamicState dynamic[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dy.dynamicStateCount = 2;
        dy.pDynamicStates = dynamic;
        VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        ri.colorAttachmentCount = 1;
        ri.pColorAttachmentFormats = &fmt;
        VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri};
        gi.stageCount = 2;
        gi.pStages = stages;
        gi.pVertexInputState = &input;
        gi.pInputAssemblyState = &ia;
        gi.pViewportState = &vp;
        gi.pRasterizationState = &rs;
        gi.pMultisampleState = &ms;
        gi.pColorBlendState = &cb;
        gi.pDynamicState = &dy;
        gi.layout = layout_;
        if (vkCreateGraphicsPipelines(dev_, s_.cache, 1, &gi, nullptr, &out) != VK_SUCCESS) {
            out = VK_NULL_HANDLE;
            LOGW("framegen: a pass's pipeline failed");
            return false;
        }
        return true;
    }

    uint32_t MemoryType(uint32_t bits, VkMemoryPropertyFlags want) const {
        for (uint32_t i = 0; i < memory_.memoryTypeCount; i++) {
            const VkMemoryPropertyFlags f = memory_.memoryTypes[i].propertyFlags;
            if ((bits & (1u << i)) && (f & want) == want && !(f & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT)) return i;
        }
        return UINT32_MAX;
    }

    void Free(Image& m) {
        if (m.view) vkDestroyImageView(dev_, m.view, nullptr);
        if (m.image) vkDestroyImage(dev_, m.image, nullptr);
        if (m.memory) vkFreeMemory(dev_, m.memory, nullptr);
        m = {};
    }
    bool Make(Image& m, uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags extra = 0) {
        m = {};
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = fmt;
        ci.extent = {w, h, 1};
        ci.mipLevels = 1;
        ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | extra;
        ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(dev_, &ci, nullptr, &m.image) != VK_SUCCESS) {
            m.image = VK_NULL_HANDLE;
            return false;
        }
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(dev_, m.image, &req);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(dev_, &ai, nullptr, &m.memory) != VK_SUCCESS) {
            m.memory = VK_NULL_HANDLE;
            Free(m);
            return false;
        }
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = m.image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = fmt;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkBindImageMemory(dev_, m.image, m.memory, 0) != VK_SUCCESS ||
            vkCreateImageView(dev_, &vi, nullptr, &m.view) != VK_SUCCESS) {
            Free(m);
            return false;
        }
        m.fmt = fmt;
        m.w = w;
        m.h = h;
        return true;
    }
    void FreeImages() {
        for (Picture& p : pictures_) {
            Free(p.colour);
            Free(p.scene);
            for (Image& l : p.level) Free(l);
        }
        for (Image& m : flow_) Free(m);
        for (Image* m : {&refine_, &ba_, &ab_, &both_, &mid_, &change_}) Free(*m);
        w_ = h_ = 0;
    }
    // the render thread, drained (Begin): nothing else uses these then
    bool Allocate(uint32_t w, uint32_t h) {
        if (w_) {
            // the renderer's own commands may still be drawing into the old pictures
            std::lock_guard q(*s_.queue_lock);
            vkDeviceWaitIdle(dev_);
        }
        FreeImages();
        FreeDump();
        bool ok = true;
        for (Picture& p : pictures_) {
            p.busy = false;
            ok = ok && Make(p.colour, w, h, s_.format) && Make(p.scene, w, h, s_.format);
            for (int l = 1; l <= kLevels; l++) ok = ok && Make(p.level[l], LevelSize(w, l), LevelSize(h, l), s_.format);
        }
        for (int l = kFinest; l <= kLevels; l++) ok = ok && Make(flow_[l], LevelSize(w, l), LevelSize(h, l), kFlow);
        ok = ok && Make(refine_, LevelSize(w, kFinest), LevelSize(h, kFinest), kFlow);
        for (Image* m : {&ba_, &ab_, &both_, &mid_}) ok = ok && Make(*m, LevelSize(w, 1), LevelSize(h, 1), kFlow);
        ok = ok && Make(change_, 1, 1, kFlow);
        if (!ok) {
            FreeImages();
            return false;
        }
        w_ = w;
        h_ = h;
        LOGR("framegen: pictures of %ux%u ready", w, h);
        return true;
    }

    // ------------------------------------------------------------------------------------------------ drawing

    void WaitGpu(uint64_t value) {
        uint64_t done = 0;
        vkGetSemaphoreCounterValue(dev_, timeline_, &done);
        if (done >= value) return;
        VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        wi.semaphoreCount = 1;
        wi.pSemaphores = &timeline_;
        wi.pValues = &value;
        vkWaitSemaphores(dev_, &wi, UINT64_MAX);
    }
    void StartList() {
        Ring& r = ring_[n_ % kRing];
        WaitGpu(r.value);
        vkResetCommandPool(dev_, r.pool, 0);
        cb_ = r.cb;
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cb_, &bi);
    }
    // the open list is sent; image: the swap chain image it draws, to be shown
    void SendList(const uint32_t* image) {
        vkEndCommandBuffer(cb_);
        Ring& r = ring_[n_ % kRing];
        VkCommandBufferSubmitInfo cbs{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, cb_, 0};
        VkSemaphoreSubmitInfo signals[2] = {};
        signals[0] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, timeline_, ++value_,
                      VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
        VkSemaphoreSubmitInfo acquired{};
        VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        si.commandBufferInfoCount = 1;
        si.pCommandBufferInfos = &cbs;
        si.signalSemaphoreInfoCount = 1;
        si.pSignalSemaphoreInfos = signals;
        if (image) {
            acquired = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, r.acquire, 0,
                        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0};
            signals[1] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, present_[*image], 0,
                          VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
            si.waitSemaphoreInfoCount = 1;
            si.pWaitSemaphoreInfos = &acquired;
            si.signalSemaphoreInfoCount = 2;
        }
        VkResult res;
        {
            std::lock_guard q(*s_.queue_lock);
            res = vkQueueSubmit2(queue_, 1, &si, VK_NULL_HANDLE);
        }
        r.value = value_;
        n_++;
        if (res != VK_SUCCESS) {
            LOG_FIRST(4, "framegen: submit failed (%d)", int(res));
            s_.swap_result(res);
            return;
        }
        if (!image) return;
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &present_[*image];
        pi.swapchainCount = 1;
        pi.pSwapchains = s_.swapchain;
        pi.pImageIndices = image;
        {
            std::lock_guard q(*s_.queue_lock);
            res = vkQueuePresentKHR(queue_, &pi);
        }
        if (res != VK_SUCCESS) s_.swap_result(res);
        if (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR) app::g_frames_shown.fetch_add(1, std::memory_order_relaxed);
    }

    void BeginRender(VkImageView view, uint32_t w, uint32_t h) {
        VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        ca.imageView = view;
        ca.imageLayout = kAttachment;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;  // every pass covers all of its target
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {w, h}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &ca;
        vkCmdBeginRendering(cb_, &ri);
    }
    // the full screen triangle into the open rendering instance: src t0 up, a missing one reads the first
    void Draw(PassId pass, uint32_t w, uint32_t h, std::initializer_list<const Image*> src, Constants c) {
        VkDescriptorImageInfo views[kInputs];
        const VkImageView fallback = (*src.begin())->view;
        for (uint32_t i = 0; i < kInputs; i++) {
            const Image* m = i < src.size() ? src.begin()[i] : nullptr;
            views[i] = {VK_NULL_HANDLE, m ? m->view : fallback, kReadOnly};
        }
        const VkDescriptorImageInfo sampler{sampler_, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
        VkWriteDescriptorSet wr[2] = {};
        wr[0].sType = wr[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr[0].dstBinding = kSpirvTextureBinding;
        wr[0].descriptorCount = kInputs;
        wr[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        wr[0].pImageInfo = views;
        wr[1].dstBinding = kSpirvSamplerBinding + kSamplerRegister;
        wr[1].descriptorCount = 1;
        wr[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        wr[1].pImageInfo = &sampler;
        c.out_w = float(w);
        c.out_h = float(h);
        c.full_w = float(w_);
        c.full_h = float(h_);
        const VkViewport vp{0, 0, float(w), float(h), 0, 1};
        const VkRect2D sc{{0, 0}, {w, h}};
        vkCmdBindPipeline(cb_, VK_PIPELINE_BIND_POINT_GRAPHICS, pso_[pass]);
        vkCmdPushDescriptorSetKHR(cb_, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 2, wr);
        vkCmdPushConstants(cb_, layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(c), &c);
        vkCmdSetViewport(cb_, 0, 1, &vp);
        vkCmdSetScissor(cb_, 0, 1, &sc);
        vkCmdDraw(cb_, 3, 1, 0, 0);
    }
    void Into(PassId pass, Image& to, std::initializer_list<const Image*> src, const Constants& c = {}) {
        Barrier(cb_, to.image, to.layout, kAttachment);
        BeginRender(to.view, to.w, to.h);
        Draw(pass, to.w, to.h, src, c);
        vkCmdEndRendering(cb_);
        Barrier(cb_, to.image, kAttachment, kReadOnly);
        to.layout = kReadOnly;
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

    // the swap chain's images, seen from this thread: made at the first picture after a Drain
    bool EnsureSwapViews() {
        if (!swap_.empty()) return true;
        const VkSwapchainKHR sc = *s_.swapchain;
        if (!sc) return false;
        uint32_t n = 0;
        vkGetSwapchainImagesKHR(dev_, sc, &n, nullptr);
        std::vector<VkImage> images(n);
        vkGetSwapchainImagesKHR(dev_, sc, &n, images.data());
        for (VkImage image : images) {
            Image m;
            m.image = image;
            m.fmt = s_.format;
            VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vi.image = image;
            vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vi.format = s_.format;
            vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            VkSemaphore sem = VK_NULL_HANDLE;
            if (vkCreateImageView(dev_, &vi, nullptr, &m.view) != VK_SUCCESS ||
                vkCreateSemaphore(dev_, &sci, nullptr, &sem) != VK_SUCCESS) {
                if (m.view) vkDestroyImageView(dev_, m.view, nullptr);
                DestroySwapViews();
                return false;
            }
            swap_.push_back(m);
            present_.push_back(sem);
        }
        return true;
    }
    void DestroySwapViews() {
        for (Image& m : swap_) vkDestroyImageView(dev_, m.view, nullptr);
        for (VkSemaphore s : present_) vkDestroySemaphore(dev_, s, nullptr);
        swap_.clear();
        present_.clear();
    }

    // one picture on the screen: the moment t between a and b, b itself at 1; the open list is sent
    void Show(const Picture& a, const Picture& b, float t) {
        uint32_t index = 0;
        bool present = !app::Suspended() && EnsureSwapViews();  // no drawable may be asked for in the background
        if (present) {
            const VkResult r = vkAcquireNextImageKHR(dev_, *s_.swapchain, kAcquireWaitNs,
                                                     ring_[n_ % kRing].acquire, VK_NULL_HANDLE, &index);
            present = r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR;
            if (r != VK_SUCCESS && r != VK_TIMEOUT && r != VK_NOT_READY) s_.swap_result(r);
        }
        if (!present) {
            SendList(nullptr);
            return;
        }
        Constants c;
        c.t = t;
        const bool dump = dumping_ && DumpDraw(a, b, c);
        const Image& to = swap_[index];
        Barrier(cb_, to.image, VK_IMAGE_LAYOUT_UNDEFINED, kAttachment);  // what the image held is not kept
        BeginRender(to.view, w_, h_);
        Draw(Between, w_, h_, {&a.Source(), &b.Source(), &mid_, &both_, &change_, &b.colour}, c);
        s_.ui(cb_);
        vkCmdEndRendering(cb_);
        Barrier(cb_, to.image, kAttachment, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        SendList(&index);
        if (dump) DumpWrite(t);
    }

    // ------------------------------------------------------------------------------------------------ the thread

    void Run() {
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        os::NameThread("frame generation");
        const auto t0 = Clock::now();
        if (MakePipelines()) {
            LOGR("framegen: shaders ready in %.0f ms", Seconds(Clock::now() - t0) * 1000);
            ready_ = true;
        } else if (!stop_) {
            LOGW("framegen: not available on this graphics card or driver");
        }
        int a = -1, b = -1;        // the pictures shown from
        int step = 0, steps = 0;   // of `steps` pictures from a to b, `step` are shown
        Clock::time_point start;   // when the first of them was due
        double period = 1.0 / 60;  // between the game's pictures, smoothed
        std::unique_lock l(mu_);
        for (;;) {
            if (stop_ || drain_) {
                l.unlock();
                if (timeline_) WaitGpu(value_);
                DestroySwapViews();  // the swap chain may be made again before the next picture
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
                wake_cv_.wait(l, [&] { return wake_; });
                wake_ = false;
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
                SleepTo(l, due);  // a new picture, a drain or a stop ends the sleep too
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
    // asleep until due, the last 0.4 ms spent yielding; mu_ is held on return and not while yielding
    void SleepTo(std::unique_lock<std::mutex>& l, Clock::time_point due) {
        const Clock::time_point coarse = due - std::chrono::microseconds(400);
        if (Clock::now() < coarse && wake_cv_.wait_until(l, coarse, [&] { return wake_; })) {
            wake_ = false;
            return;
        }
        l.unlock();
        while (Clock::now() < due) std::this_thread::yield();
        l.lock();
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
    void FreeDump() {
        if (dump_buffer_) vkDestroyBuffer(dev_, dump_buffer_, nullptr);
        if (dump_memory_) vkFreeMemory(dev_, dump_memory_, nullptr);
        Free(dump_image_);
        dump_buffer_ = VK_NULL_HANDLE;
        dump_memory_ = VK_NULL_HANDLE;
        dump_map_ = nullptr;
    }
    // the picture as it will be shown, without the overlay, drawn into an image of its own and copied out
    bool DumpDraw(const Picture& a, const Picture& b, const Constants& c) {
        if (!dump_image_.image) {
            const VkDeviceSize bytes = VkDeviceSize(w_) * h_ * 4;
            VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bi.size = bytes;
            bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            VkMemoryRequirements req;
            VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            bool ok = Make(dump_image_, w_, h_, s_.format, VK_IMAGE_USAGE_TRANSFER_SRC_BIT) &&
                      vkCreateBuffer(dev_, &bi, nullptr, &dump_buffer_) == VK_SUCCESS;
            if (ok) {
                vkGetBufferMemoryRequirements(dev_, dump_buffer_, &req);
                ai.allocationSize = req.size;
                ai.memoryTypeIndex = MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
                ok = ai.memoryTypeIndex != UINT32_MAX && vkAllocateMemory(dev_, &ai, nullptr, &dump_memory_) == VK_SUCCESS &&
                     vkBindBufferMemory(dev_, dump_buffer_, dump_memory_, 0) == VK_SUCCESS &&
                     vkMapMemory(dev_, dump_memory_, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&dump_map_)) == VK_SUCCESS;
            }
            if (!ok) {
                FreeDump();
                dump_dir_.clear();
                LOGW("framegen: no memory for the picture dump, off");
                return false;
            }
        }
        Barrier(cb_, dump_image_.image, dump_image_.layout, kAttachment);
        BeginRender(dump_image_.view, w_, h_);
        Draw(Between, w_, h_, {&a.Source(), &b.Source(), &mid_, &both_, &change_, &b.colour}, c);
        vkCmdEndRendering(cb_);
        Barrier(cb_, dump_image_.image, kAttachment, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        dump_image_.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        const VkBufferImageCopy copy{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {w_, h_, 1}};
        vkCmdCopyImageToBuffer(cb_, dump_image_.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dump_buffer_, 1, &copy);
        VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
        mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.memoryBarrierCount = 1;
        di.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cb_, &di);
        return true;
    }
    void DumpWrite(float t) {
        WaitGpu(value_);
        char name[1024];
        std::snprintf(name, sizeof(name), "%s/fg_%06llu_%03d.bmp", dump_dir_.c_str(), (unsigned long long)dump_pair_,
                      int(t * 100 + 0.5f));
        FILE* f = os::Open(name, "wb");
        if (!f) return;
        // BITMAPFILEHEADER and BITMAPINFOHEADER, a top-down 32 bit image
        uint8_t head[54] = {'B', 'M'};
        auto put = [&](size_t at, uint32_t v) { std::memcpy(head + at, &v, 4); };
        put(2, uint32_t(sizeof(head) + size_t(w_) * h_ * 4));
        put(10, sizeof(head));
        put(14, 40);
        put(18, w_);
        put(22, uint32_t(-int32_t(h_)));
        head[26] = 1;
        head[28] = 32;
        std::fwrite(head, sizeof(head), 1, f);
        std::fwrite(dump_map_, 4, size_t(w_) * h_, f);
        std::fclose(f);
    }

    struct Ring {
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cb = VK_NULL_HANDLE;
        VkSemaphore acquire = VK_NULL_HANDLE;  // signalled by the swap chain, waited by the list drawing the image
        uint64_t value = 0;                    // the timeline value its list signals
    };

    Setup s_;
    VkDevice dev_;
    VkQueue queue_;
    VkPhysicalDeviceMemoryProperties memory_{};
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkSampler sampler_ = VK_NULL_HANDLE;
    VkPipeline pso_[kPasses] = {};
    Ring ring_[kRing];
    VkCommandBuffer cb_ = VK_NULL_HANDLE;  // the open list
    VkSemaphore timeline_ = VK_NULL_HANDLE;
    uint64_t value_ = 0, n_ = 0;  // the generator thread's
    std::vector<Image> swap_;     // this thread's views of the swap chain's images
    std::vector<VkSemaphore> present_;
    uint32_t w_ = 0, h_ = 0;  // changed only while drained

    Picture pictures_[kPictures];
    std::array<Image, kLevels + 1> flow_;  // kFinest .. kLevels
    Image refine_, ba_, ab_, both_, mid_, change_;

    std::mutex mu_;
    std::condition_variable freed_, drained_, wake_cv_;
    std::deque<int> waiting_;
    int drawing_ = -1;
    std::atomic<bool> stop_{false};
    bool drain_ = false, stopped_ = false, wake_ = false;
    std::atomic<bool> ready_{false};

    Clock::time_point report_at_ = Clock::now();
    uint64_t report_shown_ = 0, pairs_ = 0, scenes_ = 0;

    std::string dump_dir_;
    Image dump_image_;
    VkBuffer dump_buffer_ = VK_NULL_HANDLE;
    VkDeviceMemory dump_memory_ = VK_NULL_HANDLE;
    uint8_t* dump_map_ = nullptr;
    bool dumping_ = false, dump_second_ = false;
    uint64_t dump_pair_ = 0;
    Clock::time_point dump_at_ = Clock::now();

    std::thread thread_;  // last: the rest is there before it starts (it is started in the constructor's body)
};

}  // namespace

std::unique_ptr<FrameGenVk> FrameGenVk::Create(const Setup& s) { return std::make_unique<FrameGenImpl>(s); }

}  // namespace gpu
