#include "VulkanCommandContext.h"
#include "VulkanDevice.h"

#include <stdexcept>
#include <string>

namespace Moer::Render {

namespace {

bool InvokeCompletionCallbacksNoexcept(
    Array<std::function<void()>>& callbacks,
    std::string_view              owner
) noexcept {
    bool succeeded = true;
    for (auto& callback : callbacks) {
        try {
            if (callback) {
                callback();
            }
        } catch (const std::exception& error) {
            succeeded = false;
            try {
                LOG_ERROR("[RHIExecutor][Vulkan] {} completion callback threw: {}", owner, error.what());
            } catch (...) {
            }
        } catch (...) {
            succeeded = false;
            try {
                LOG_ERROR("[RHIExecutor][Vulkan] {} completion callback threw", owner);
            } catch (...) {
            }
        }
    }
    callbacks.clear();
    return succeeded;
}

} // namespace

VulkanCommandContext::VulkanCommandContext(VulkanDevice* _device, EQueueType _type) :
    device(_device),
    queue_type(_type),
    command_pool(_device, _type),
    cmd_list(command_pool),
    queries(*_device, _type) {}

bool VulkanCommandContext::ResetCommandPool() {
    if (device->IsDeviceLost()) {
        device->RecordSkippedCommandPoolReset();
        return false;
    }

    VkQueue queue = VK_NULL_HANDLE;
    switch (queue_type) {
        case EQueueType::Graphics:
            queue = device->GetGraphicsQueue();
            break;
        case EQueueType::Compute:
            queue = device->GetComputeQueue();
            break;
        case EQueueType::Copy:
            queue = device->GetTransferQueue();
            break;
        default:
            break;
    }

    const VkResult result = device->ResetCommandPool(
        command_pool.GetHandle(),
        VulkanOperationContext{
            .operation  = EVulkanFaultOperation::CommandPoolReset,
            .queue_type = queue_type,
            .queue      = queue,
        }
    );
    if (result == VK_SUCCESS) {
        cmd_list.SetDescriptorRecordingPlan({});
        return true;
    }
    return false;
}

bool VulkanCommandContext::ResetAbandoned() {
    on_complete.clear();
    return Reset();
}

void VulkanCommandContext::EnsureQueryCapacity(size_t timestamp_slot_count, size_t occlusion_pair_count) {
    queries.EnsureQueryCapacity(timestamp_slot_count, occlusion_pair_count);
}

void VulkanCommandContext::ConfigureTimestampCapabilityForRecording(
    uint32                         valid_bits,
    EVulkanTimestampQueryResetMode reset_mode
) {
    queries.ConfigureTimestampCapabilityForRecording(valid_bits, reset_mode);
}

void VulkanCommandContext::RecordQuery(VulkanCommandList& cmd_list, const QueryCmd& cmd) {
    queries.RecordQuery(cmd_list, cmd);
}

VkResult VulkanCommandContext::PrepareQueriesAfterGpuCompletion(const VulkanOperationContext& context
) noexcept {
    return queries.PrepareQueriesAfterGpuCompletion(context);
}

bool VulkanCommandContext::CompleteSuccessCallbacks() noexcept {
    image_acquisition_pending = false;
    return InvokeCompletionCallbacksNoexcept(on_complete, "command context");
}

void VulkanCommandContext::PublishQueriesAfterGpuCompletion(
    QueryPublishBatch batch,
    bool              gpu_success,
    std::string_view  failure_reason
) noexcept {
    queries.PublishQueriesAfterGpuCompletion(batch, gpu_success, failure_reason);
}

void VulkanCommandContext::NotifyQueriesAfterGpuCompletion(QueryPublishBatch batch) noexcept {
    queries.NotifyQueriesAfterGpuCompletion(batch);
}

bool VulkanCommandContext::Reset() {
    if (image_acquisition_pending || !ResetCommandPool()) {
        return false;
    }
    if (temporary_buffer_allocator) {
        temporary_buffer_allocator->Reset();
    }
    queries.ClearRecords();
    return true;
}

VkSemaphore VulkanCommandContext::GetImageReadySemaphore() {
    if (image_ready_semaphore != VK_NULL_HANDLE) {
        return image_ready_semaphore;
    }
    VkSemaphoreCreateInfo semaphore_info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    const VkResult        result =
        vkCreateSemaphore(device->GetDevice(), &semaphore_info, VK_NULL_HANDLE, &image_ready_semaphore);
    if (result != VK_SUCCESS) {
        image_ready_semaphore = VK_NULL_HANDLE;
        device->TryLatchFirstFault(
            VulkanOperationContext{
                .operation  = EVulkanFaultOperation::SwapchainSemaphoreCreate,
                .queue_type = queue_type,
            },
            result
        );
        throw std::runtime_error("failed to create Vulkan present context image-ready semaphore");
    }
    try {
        device->SetResourceName(
            uint64(image_ready_semaphore),
            VK_OBJECT_TYPE_SEMAPHORE,
            "CommandContextImageReadySemaphore_" + std::to_string(reinterpret_cast<uintptr_t>(this))
        );
    } catch (...) {
        vkDestroySemaphore(device->GetDevice(), image_ready_semaphore, VK_NULL_HANDLE);
        image_ready_semaphore = VK_NULL_HANDLE;
        throw;
    }
    return image_ready_semaphore;
}

VulkanCommandContext::~VulkanCommandContext() {
    if (image_ready_semaphore != VK_NULL_HANDLE) {
        vkDestroySemaphore(device->GetDevice(), image_ready_semaphore, VK_NULL_HANDLE);
        image_ready_semaphore = VK_NULL_HANDLE;
    }
}

} // namespace Moer::Render
