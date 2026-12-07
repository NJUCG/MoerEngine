#pragma once

#include "VulkanCommandList.h"
#include "VulkanCommandQueries.h"
#include "VulkanTemporaryBufferAllocator.h"

#include <functional>
#include <string_view>
#include <utility>

namespace Moer::Render {

// A recording and its resources travel together through Submission and Completion.
class VulkanCommandContext {
public:
    VulkanCommandContext(VulkanDevice* device, EQueueType queue_type);
    ~VulkanCommandContext();
    VulkanCommandContext(const VulkanCommandContext&)            = delete;
    VulkanCommandContext& operator=(const VulkanCommandContext&) = delete;
    VulkanCommandContext(VulkanCommandContext&&)                 = delete;
    VulkanCommandContext& operator=(VulkanCommandContext&&)      = delete;

    VulkanCommandList& GetCommandList() {
        return cmd_list;
    }
    void AddOnComplete(std::function<void()>&& func) {
        on_complete.push_back(std::move(func));
    }

    VulkanTemporaryBufferAllocator& GetTemporaryBufferAllocator() {
        if (!temporary_buffer_allocator) {
            temporary_buffer_allocator = MakeUnique<VulkanTemporaryBufferAllocator>(*device);
        }
        return *temporary_buffer_allocator;
    }

    // Query recording. Slots and tokens belong to this context's recording.
    void EnsureQueryCapacity(size_t timestamp_slot_count, size_t occlusion_pair_count);
    void
    ConfigureTimestampCapabilityForRecording(uint32 valid_bits, EVulkanTimestampQueryResetMode reset_mode);
    void RecordQuery(VulkanCommandList& cmd_list, const QueryCmd& cmd);

    [[nodiscard]] bool HasQueries() const noexcept {
        return queries.HasQueries();
    }

    // Completion separates native readback, result publication, and callbacks.
    [[nodiscard]] VkResult PrepareQueriesAfterGpuCompletion(const VulkanOperationContext& context) noexcept;

    bool CompleteSuccessCallbacks() noexcept;

    void PublishQueriesAfterGpuCompletion(
        QueryPublishBatch batch,
        bool              gpu_success,
        std::string_view  failure_reason
    ) noexcept;
    void NotifyQueriesAfterGpuCompletion(QueryPublishBatch batch) noexcept;

    bool                      Reset();
    bool                      ResetAbandoned();
    [[nodiscard]] VkSemaphore GetImageReadySemaphore();
    void                      MarkImageAcquired() noexcept {
        image_acquisition_pending = true;
    }

private:
    bool ResetCommandPool();

    VulkanDevice* device;

    // Release command buffers before the pool and callbacks.
    EQueueType                                queue_type{EQueueType::Ignore};
    Array<std::function<void()>>              on_complete;
    VulkanCommandPool                         command_pool;
    VulkanCommandList                         cmd_list;
    UniquePtr<VulkanTemporaryBufferAllocator> temporary_buffer_allocator;
    VulkanCommandQueries                      queries;
    VkSemaphore                               image_ready_semaphore{VK_NULL_HANDLE};
    bool                                      image_acquisition_pending{false};
};

} // namespace Moer::Render
