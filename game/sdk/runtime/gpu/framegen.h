// LOCAL (ETM): frame generation (F3). The game draws 60 (on foot) or 30 (driving, films) pictures a second; this draws
// the ones in between from the motion found between two of them, so a fast screen gets a new picture on each refresh.
// The method is the Shinobi port's (ps2_framegen.cpp), in Direct3D 12 and on a thread of its own, so the game and the
// thread that draws it never wait for the screen. Notes: research\framegen.md.
#pragma once
#include <d3d12.h>
#include <dxgi1_4.h>

#include <cstdint>
#include <functional>
#include <memory>

namespace gpu {

class FrameGen {
public:
    struct Setup {
        ID3D12Device* device;
        ID3D12CommandQueue* queue;
        IDXGISwapChain3* swap;
        DXGI_FORMAT format;                                  // of the pictures and the back buffers
        bool tearing;                                        // the swap chain allows it
        std::function<void(ID3D12GraphicsCommandList*)> ui;  // draws the overlay into the bound target
    };
    static std::unique_ptr<FrameGen> Create(const Setup& s);  // the shaders are made on its own thread
    virtual ~FrameGen() = default;

    virtual bool Ready() const = 0;  // the shaders are there and nothing failed
    // The render thread, for each picture of the game: Begin gives the target to draw into and records its barrier into
    // cl; End records the one back; Push once the list is on the queue. Begin false: no picture free or no memory.
    // BeginScene and EndScene before that, at the point of the frame where the scene is done and the HUD is not yet on
    // it, when it has one: a second target for the picture so far.
    virtual bool BeginScene(ID3D12GraphicsCommandList* cl, uint32_t w, uint32_t h, D3D12_CPU_DESCRIPTOR_HANDLE& rtv) = 0;
    virtual void EndScene(ID3D12GraphicsCommandList* cl) = 0;
    virtual bool Begin(ID3D12GraphicsCommandList* cl, uint32_t w, uint32_t h, D3D12_CPU_DESCRIPTOR_HANDLE& rtv) = 0;
    virtual void End(ID3D12GraphicsCommandList* cl) = 0;
    virtual void Push() = 0;
    // Before anyone else touches the swap chain: nothing is being shown any more and the GPU is done with it all.
    virtual void Drain() = 0;
};

}  // namespace gpu
