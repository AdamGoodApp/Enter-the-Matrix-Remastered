// LOCAL (ETM): frame generation (F3) on Vulkan, for the Apple build (MoltenVK). The game draws 60 (on foot) or 30
// (driving, films) pictures a second; this draws the ones in between from the motion found between two of them, so a fast
// screen gets a new picture on each refresh. The method and the shaders are gpu/framegen.cpp's (Direct3D 12), on a
// thread of its own: the game and the thread that draws it never wait for the screen. While it runs it alone acquires
// and presents the swap chain images; the renderer draws the game's picture into the generator's own images.
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>

#include "gpu/vulkan_api.h"

namespace gpu {

class FrameGenVk {
public:
    struct Setup {
        VkPhysicalDevice physical;
        VkDevice device;
        VkQueue queue;
        uint32_t family;
        std::mutex* queue_lock;                          // every vkQueueSubmit2 and vkQueuePresentKHR of both threads
        const VkSwapchainKHR* swapchain;                 // read while pictures are shown, never across a Drain
        VkFormat format;                                 // of the pictures and the swap chain images
        VkPipelineCache cache;                           // may be null
        std::function<void(VkCommandBuffer)> ui;         // draws the overlay into the open rendering instance
        std::function<void(VkResult)> swap_result;       // an acquire or present that was not a plain success
    };
    // An image the renderer draws into. layout: what it is in now; the renderer moves it to a colour attachment and,
    // before End or EndScene, to VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL.
    struct Surface {
        VkImage image;
        VkImageView view;
        VkImageLayout layout;
    };
    static std::unique_ptr<FrameGenVk> Create(const Setup& s);  // the shaders are made on its own thread
    virtual ~FrameGenVk() = default;

    virtual bool Ready() const = 0;  // the shaders are there and nothing failed
    // The render thread, for each picture of the game: Begin gives the image to draw into; End once it is drawn and in
    // read-only layout; Push once the commands are on the queue. Begin false: no picture free or no memory.
    // BeginScene and EndScene before that, at the point of the frame where the scene is done and the HUD is not yet on
    // it, when it has one: a second image for the picture so far.
    virtual bool BeginScene(uint32_t w, uint32_t h, Surface& s) = 0;
    virtual void EndScene() = 0;
    virtual bool Begin(uint32_t w, uint32_t h, Surface& s) = 0;
    virtual void End() = 0;
    virtual void Push() = 0;
    // Before anyone else touches the swap chain: nothing is being shown any more, the GPU is done with it all and the
    // generator holds no view of its images.
    virtual void Drain() = 0;
};

}  // namespace gpu
