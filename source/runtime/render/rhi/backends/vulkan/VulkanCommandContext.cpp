#include "VulkanCommandContext.h"
#include "VulkanDevice.h"

#include <stdexcept>
#include <string>

namespace Moer::Render {

VulkanCommandContext::VulkanCommandContext(VulkanDevice* _device, EQueueType _type) :
    device(_device),
    queue_type(_type),
    command_pool(_device, _type) {}

VulkanCommandList& VulkanCommandContext::AcquireCommandList() {
    if (used_lists == command_lists.size()) {
        command_lists.emplace_back(MakeUnique<VulkanCommandList>(command_pool));
    }
    return *command_lists[used_lists++];
}

VkCommandBuffer VulkanCommandContext::AcquireSecondaryBuffer() {
    if (used_secondaries == secondary_buffers.size()) {
        secondary_buffers.push_back(command_pool.AllocateBuffer(VK_COMMAND_BUFFER_LEVEL_SECONDARY));
    }
    return secondary_buffers[used_secondaries++];
}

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
    return result == VK_SUCCESS;
}

bool VulkanCommandContext::ResetAbandoned() {
    // An acquired image needs its binary semaphore wait to reach the GPU.
    return !image_acquisition_pending && Reset();
}

bool VulkanCommandContext::Reset() {
    if (!ResetCommandPool()) {
        return false;
    }
    if (temporary_buffer_allocator) {
        temporary_buffer_allocator->Reset();
    }
    image_acquisition_pending = false;
    for (size_t index = 0; index < used_lists; ++index) command_lists[index]->OnPoolReset();
    used_lists = 0;
    used_secondaries = 0;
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
