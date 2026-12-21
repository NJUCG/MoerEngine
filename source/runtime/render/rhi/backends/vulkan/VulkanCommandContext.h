#pragma once

#include "VulkanCommandList.h"
#include "VulkanTemporaryBufferAllocator.h"

namespace Moer::Render {

// One CPU owner at a time. Recordings in the same submission append command
// buffers and temporary slices. Only Completion rewinds the whole workspace.
class VulkanCommandContext {
public:
    VulkanCommandContext(VulkanDevice* device, EQueueType queue_type);
    ~VulkanCommandContext();
    VulkanCommandContext(const VulkanCommandContext&)            = delete;
    VulkanCommandContext& operator=(const VulkanCommandContext&) = delete;
    VulkanCommandContext(VulkanCommandContext&&)                 = delete;
    VulkanCommandContext& operator=(VulkanCommandContext&&)      = delete;

    VulkanCommandList& AcquireCommandList();
    [[nodiscard]] VkCommandBuffer AcquireSecondaryBuffer();

    VulkanTemporaryBufferAllocator& GetTemporaryBufferAllocator() {
        if (!temporary_buffer_allocator) {
            temporary_buffer_allocator = MakeUnique<VulkanTemporaryBufferAllocator>(*device);
        }
        return *temporary_buffer_allocator;
    }

    bool                      Reset();
    bool                      ResetAbandoned();
    [[nodiscard]] VkSemaphore GetImageReadySemaphore();
    void                      MarkImageAcquired() noexcept {
        image_acquisition_pending = true;
    }

private:
    bool ResetCommandPool();

    VulkanDevice* device;

    EQueueType                                queue_type{EQueueType::Ignore};
    VulkanCommandPool                         command_pool;
    UniquePtr<VulkanTemporaryBufferAllocator> temporary_buffer_allocator;
    // Stable addresses in submission order, destroyed before the owning pool.
    Array<UniquePtr<VulkanCommandList>>        command_lists;
    size_t                                    used_lists{0};
    // The pool owns these buffers and resets them together with their primaries.
    Array<VkCommandBuffer>                    secondary_buffers;
    size_t                                    used_secondaries{0};
    VkSemaphore                               image_ready_semaphore{VK_NULL_HANDLE};
    bool                                      image_acquisition_pending{false};
};

} // namespace Moer::Render
