#ifndef VULKAN_SWAP_CHAIN_H
#define VULKAN_SWAP_CHAIN_H

#include "VulkanCommon.h"
#include "VulkanFault.h"
#include "misc/Types.h"
#include "rhi/RHIResource.h"
#include <span>

namespace Moer::Render {

class VulkanDevice;
class VulkanTexture;

class VulkanSwapchain : public Swapchain {
public:
    struct AcquireResult {
        VulkanOperationResult outcome{};
        VkSemaphore           ready_semaphore{VK_NULL_HANDLE};
        uint32                image_index{UINT32_MAX};

        [[nodiscard]] bool HasImage() const {
            return image_index != UINT32_MAX;
        }
    };
    struct PresentResult {
        VulkanOperationResult outcome{};
        bool                  accepted{false};
    };
    VulkanSwapchain(VulkanDevice& device, const SwapchainCreateInfo& info);
    ~VulkanSwapchain() override;
    [[nodiscard]] bool          Recreate(const SwapchainCreateInfo& info) override;
    [[nodiscard]] AcquireResult AcquireNextImage(VkSemaphore ready_semaphore, uint64 timeout = UINT64_MAX);
    [[nodiscard]] TextureView   GetSwapchainImage(uint32 index) const;
    [[nodiscard]] VkSemaphore   GetRenderFinishedSemaphore(uint32 image_index) const;
    [[nodiscard]] PresentResult
                       Present(VkQueue queue, uint32 image_index, uint64 timeline, uint64 work_serial);
    [[nodiscard]] bool IsPresentationReady() const noexcept override {
        return handle != VK_NULL_HANDLE && surface != VK_NULL_HANDLE && surface_info.IsValid() &&
               size.x != 0 && size.y != 0;
    }
    [[nodiscard]] WindowSurfaceIdentity GetCommittedSurfaceIdentity() const noexcept override {
        return surface_info.GetIdentity();
    }

private:
    struct SwapchainImage {
        VulkanTexture* texture{nullptr};
        TextureView    view{};
        VkSemaphore    render_finished_semaphore{VK_NULL_HANDLE};
    };

    [[nodiscard]] bool     CreateOrRecreate(const SwapchainCreateInfo& info, bool force_recreate = false);
    [[nodiscard]] VkResult EnumerateImages(VkSwapchainKHR swapchain, Array<VkImage>& images) const;
    [[nodiscard]] VkResult CreateImageResources(
        std::span<const VkImage> images,
        EPixelFormat             image_format,
        VkExtent2D               extent,
        Array<SwapchainImage>&   resources
    );
    void DestroyImages(Array<SwapchainImage>& images);

    Array<SwapchainImage> swapchain_images;

    VkSwapchainKHR       handle  = VK_NULL_HANDLE;
    VkSurfaceKHR         surface = VK_NULL_HANDLE;
    SwapchainSurfaceInfo surface_info{};
    VulkanDevice&        device;
    uint64               present_serial = 0;

    bool native_surface_recreate_pending_ = false;
};
inline VulkanSwapchain* ResourceCast(Swapchain* resource) {
    return static_cast<VulkanSwapchain*>(resource);
}
} // namespace Moer::Render

#endif // VULKAN_SWAP_CHAIN_H
