#include "VulkanDevice.h"
#include "VulkanQueue.h"
#include "misc/Types.h"
#if MOER_VULKAN_TEST_SUPPORT
#include "vulkan/VulkanSubmissionTestHooksInternal.h"
#include "vulkan/VulkanFaultInjection.h"
#endif
#include "log/LogSystem.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <thread>

namespace Moer::Render {

VulkanNativeQueue::VulkanNativeQueue(EQueueType _type, VulkanDevice& _device) :
    device(_device),
    queue([&]() {
        switch (_type) {
            case EQueueType::Graphics: return _device.GetGraphicsQueue();
            case EQueueType::Compute: return _device.GetComputeQueue();
            case EQueueType::Copy: return _device.GetTransferQueue();
            default: throw std::invalid_argument("Invalid Vulkan queue type");
        }
    }()),
    type(_type),
    submit_mutex(_device.GetQueueHostMutex(queue)) {}

VulkanOperationResult VulkanNativeQueue::SubmitEmpty(
    const VulkanOperationContext& _context,
    VkFence                       fence
) {
    if (device.IsFaulted()) {
        wait_infos.clear();
        signal_infos.clear();
        device.RecordRejectedSubmit();
        return {EVulkanOperationStatus::Rejected, device.GetFirstFaultResult()};
    }

    VkSubmitInfo2 submit_info{};
    submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;

    submit_info.pNext                    = nullptr;
    submit_info.waitSemaphoreInfoCount   = wait_infos.size();
    submit_info.pWaitSemaphoreInfos      = wait_infos.data();
    submit_info.signalSemaphoreInfoCount = signal_infos.size();
    submit_info.pSignalSemaphoreInfos    = signal_infos.data();
    submit_info.commandBufferInfoCount   = 0;
    submit_info.pCommandBufferInfos      = VK_NULL_HANDLE;
    VulkanOperationContext context = _context;
    context.operation  = EVulkanFaultOperation::QueueSubmitEmpty;
    context.queue_type = type;
    context.queue      = queue;
    const VulkanOperationResult outcome =
        device.SubmitOnQueue(queue, submit_info, fence, context);
#if MOER_VULKAN_TEST_SUPPORT
    NotifyVulkanNativeSubmission(type, queue, outcome, 0);
#endif
    wait_infos.clear();
    signal_infos.clear();
    return outcome;
}

VulkanOperationResult
VulkanNativeQueue::Submit(VulkanCommandList& cmdlist, const VulkanOperationContext& context, VkFence fence) {
    VulkanCommandList* command_lists[] = {&cmdlist};
    return Submit(std::span<VulkanCommandList* const>(command_lists), context, fence);
}

VulkanOperationResult VulkanNativeQueue::Submit(
    std::span<VulkanCommandList* const> cmdlists,
    const VulkanOperationContext&       _context,
    VkFence                             fence
) {
    assert(!cmdlists.empty() && "ordered command-buffer submit must not be empty");
    if (device.IsFaulted()) {
        wait_infos.clear();
        signal_infos.clear();
        device.RecordRejectedSubmit();
        return {EVulkanOperationStatus::Rejected, device.GetFirstFaultResult()};
    }

    VulkanOperationContext context = _context;
    context.queue_type = type;
    context.queue      = queue;
#if MOER_VULKAN_TEST_SUPPORT
    if (context.operation == EVulkanFaultOperation::PresentSubmit &&
        VulkanFaultInjection::ShouldInjectPresentSubmit()) {
        LOG_INFO(
            "[VulkanFault][Injection] point=present-submit trigger={} mode=synthetic-device-lost",
            VulkanFaultInjection::GetPresentTrigger()
        );
        wait_infos.clear();
        signal_infos.clear();
        return VulkanFaultInjection::InjectPresentSubmitFault(device, context);
    }
#endif

    VkSubmitInfo2 submit_info{};
    Array<VkCommandBufferSubmitInfo> cmd_infos;
    cmd_infos.reserve(cmdlists.size());
    for (VulkanCommandList* cmd_list : cmdlists) {
        assert(cmd_list != nullptr && "ordered command-buffer submit contains null entry");
        cmd_infos.push_back(
            VkCommandBufferSubmitInfo{
                .sType         = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                .pNext         = nullptr,
                .commandBuffer = cmd_list->GetHandle()
            }
        );
    }
    submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;

    submit_info.pNext                    = nullptr;
    submit_info.waitSemaphoreInfoCount   = wait_infos.size();
    submit_info.pWaitSemaphoreInfos      = wait_infos.data();
    submit_info.signalSemaphoreInfoCount = signal_infos.size();
    submit_info.pSignalSemaphoreInfos    = signal_infos.data();
    submit_info.commandBufferInfoCount   = static_cast<uint32>(cmd_infos.size());
    submit_info.pCommandBufferInfos      = cmd_infos.data();

    if (context.operation == EVulkanFaultOperation::None) {
        context.operation = EVulkanFaultOperation::QueueSubmit;
    }
    const VulkanOperationResult outcome =
        device.SubmitOnQueue(queue, submit_info, fence, context);
#if MOER_VULKAN_TEST_SUPPORT
    uint32 pool_count = 0;
    for (auto current = cmdlists.begin(); current != cmdlists.end(); ++current) {
        if (std::none_of(cmdlists.begin(), current, [&](auto* other) {
                return other->GetPoolHandle() == (*current)->GetPoolHandle();
            })) ++pool_count;
    }
    NotifyVulkanNativeSubmission(type, queue, outcome, submit_info.commandBufferInfoCount, pool_count);
#endif
    wait_infos.clear();
    signal_infos.clear();
    return outcome;
}

void VulkanNativeQueue::Wait(VulkanTimeline* fence, uint64 fence_val, VkPipelineStageFlags2 stage) {
    VkSemaphore sem = fence->GetSemaphore();
    wait_infos.push_back(
        VkSemaphoreSubmitInfo{
            .sType     = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .pNext     = nullptr,
            .semaphore = sem,
            .value     = fence_val,
            .stageMask = stage
        }
    );
}

void VulkanNativeQueue::Wait(VkSemaphore sem, VkPipelineStageFlags2 stage) {
    wait_infos.push_back(
        VkSemaphoreSubmitInfo{
            .sType     = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .pNext     = nullptr,
            .semaphore = sem,
            .value     = 0,
            .stageMask = stage
        }
    );
}
void VulkanNativeQueue::Signal(VulkanTimeline* fence, uint64 fence_val, VkPipelineStageFlags2 stage) {
    VkSemaphore sem = fence->GetSemaphore();
    signal_infos.push_back(
        VkSemaphoreSubmitInfo{
            .sType     = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .pNext     = nullptr,
            .semaphore = sem,
            .value     = fence_val,
            .stageMask = stage
        }
    );
}
void VulkanNativeQueue::Signal(VkSemaphore sem, VkPipelineStageFlags2 stage) {
    signal_infos.push_back(
        VkSemaphoreSubmitInfo{
            .sType     = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .pNext     = nullptr,
            .semaphore = sem,
            .value     = 0,
            .stageMask = stage
        }
    );
}


void VulkanNativeQueue::BeginLabel(std::string_view _label, float4 color) {
    std::unique_lock<std::mutex> guard(submit_mutex);
    VkDebugUtilsLabelEXT label{VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT};
    label.pLabelName = _label.data();
    label.color[0]   = color.x;
    label.color[1]   = color.y;
    label.color[2]   = color.z;
    label.color[3]   = color.w;
    vkQueueBeginDebugUtilsLabelEXT(queue, &label);
}

void VulkanNativeQueue::EndLabel() {
    std::unique_lock<std::mutex> guard(submit_mutex);
    vkQueueEndDebugUtilsLabelEXT(queue);
}

void VulkanNativeQueue::InsertLabel(std::string_view _label, float4 color) {
    std::unique_lock<std::mutex> guard(submit_mutex);
    VkDebugUtilsLabelEXT label{VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT};
    label.pLabelName = _label.data();
    label.color[0]   = color.x;
    label.color[1]   = color.y;
    label.color[2]   = color.z;
    label.color[3]   = color.w;
    vkQueueInsertDebugUtilsLabelEXT(queue, &label);
}

} // namespace Moer::Render
