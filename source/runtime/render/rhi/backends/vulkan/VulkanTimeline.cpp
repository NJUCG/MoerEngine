#include "VulkanTimeline.h"
#include "VulkanDevice.h"
#include "VulkanMacroUtils.h"
#include "misc/Types.h"

#include <algorithm>
#include <chrono>

#if WITH_CUDA
#include "platform/windows/WindowsSecurityAttributes.h"
#endif

namespace Moer::Render {

VulkanTimeline::VulkanTimeline(VulkanDevice& owner_device) : device(&owner_device) {
    VkSemaphoreCreateInfo create_info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};

    VkSemaphoreTypeCreateInfo timeline_semaphore_info{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    timeline_semaphore_info.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    timeline_semaphore_info.initialValue  = 0;

#if WITH_CUDA
    WindowsSecurityAttributes security_attributes;

    VkExportSemaphoreWin32HandleInfoKHR win32_export_info{};
    win32_export_info.sType       = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR;
    win32_export_info.pNext       = nullptr;
    win32_export_info.pAttributes = &security_attributes;
    // Opaque synchronization handles need generic write access for CUDA signal.
    // DXGI_SHARED_RESOURCE_WRITE is a resource-specific bit, not GENERIC_WRITE.
    win32_export_info.dwAccess = GENERIC_READ | GENERIC_WRITE;
    win32_export_info.name     = nullptr;

    VkExportSemaphoreCreateInfoKHR export_semaphore_info{};
    export_semaphore_info.sType       = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO_KHR;
    export_semaphore_info.pNext       = &win32_export_info;
    export_semaphore_info.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;

    timeline_semaphore_info.pNext = &export_semaphore_info;
#endif

    create_info.pNext = &timeline_semaphore_info;
    VK_CHECK_RESULT(vkCreateSemaphore(device->GetDevice(), &create_info, nullptr, &timeline));
}

VulkanTimeline::~VulkanTimeline() {
    if (timeline != VK_NULL_HANDLE) {
        vkDestroySemaphore(device->GetDevice(), timeline, VK_NULL_HANDLE);
    }
}

uint64 VulkanTimeline::GetValue() const {
    std::lock_guard lock(state_mutex);
    return cached_gpu_completed_value;
}

VkResult VulkanTimeline::QueryGpuCompletion(uint64 value) {
    const VkResult cached_status = GetCachedGpuCompletionStatus(value);
    return cached_status != VK_NOT_READY ? cached_status : RefreshGpuCompletedValue(value);
}

bool VulkanTimeline::Wait(uint64 value) {
    VkSemaphoreWaitInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    info.semaphoreCount = 1;
    info.pValues        = &value;
    info.pSemaphores    = &timeline;
    constexpr uint64 k_wait_slice_ns = 50'000'000;
    while (true) {
        const VkResult cached_status = GetCachedGpuCompletionStatus(value);
        if (cached_status != VK_NOT_READY) {
            return cached_status == VK_SUCCESS;
        }

        // Native timed waits allow CPU rejection/failure to interrupt a value
        // that will never be signalled; no completion-thread notification needed.
        const VkResult result = vkWaitSemaphores(device->GetDevice(), &info, k_wait_slice_ns);
        switch (result) {
        case VK_SUCCESS:
            RecordGpuCompletion(value);
            return GetCachedGpuCompletionStatus(value) == VK_SUCCESS;
        case VK_TIMEOUT:
            continue;
        default:
            HandleGpuOperationFailure(result, value, EVulkanFaultOperation::TimelineHostWait);
            return false;
        }
    }
}

void VulkanTimeline::RecordGpuCompletion(uint64 value) {
    std::lock_guard lock(state_mutex);
    cached_gpu_completed_value = std::max(cached_gpu_completed_value, value);
}

void VulkanTimeline::MarkSubmitted(uint64 value) {
    {
        std::lock_guard lock(state_mutex);
        submitted_value = std::max(submitted_value, value);
    }
    submission_cv.notify_all();
}

bool VulkanTimeline::WaitSubmitted(
    uint64                  value,
    const std::atomic_bool* continue_waiting
) {
    std::unique_lock<std::mutex> lock(state_mutex);
    while (submitted_value < value && !rejected_values.contains(value) && !is_failed &&
           !device->IsFaulted() &&
           (continue_waiting == nullptr || continue_waiting->load(std::memory_order_acquire))) {
        submission_cv.wait_for(lock, std::chrono::milliseconds(50));
    }
    return submitted_value >= value && !rejected_values.contains(value) && !is_failed &&
           !device->IsFaulted();
}

void VulkanTimeline::Reject(uint64 value) noexcept {
    {
        std::lock_guard lock(state_mutex);
        try {
            rejected_values.emplace(value);
        } catch (...) {
            // A rejected value must always become terminal. If the exact
            // value set cannot grow, conservatively fail the whole fence
            // rather than leaving submission waiters blocked forever.
            is_failed      = true;
            failure_result = VK_ERROR_OUT_OF_HOST_MEMORY;
        }
    }
    submission_cv.notify_all();
}

bool VulkanTimeline::IsRejected(uint64 value) const {
    std::lock_guard lock(state_mutex);
    return rejected_values.contains(value);
}

void VulkanTimeline::Fail(VkResult result) {
    {
        std::lock_guard lock(state_mutex);
        is_failed      = true;
        failure_result = result;
    }
    submission_cv.notify_all();
}

bool VulkanTimeline::IsFailed() const {
    std::lock_guard lock(state_mutex);
    return is_failed;
}

VkResult VulkanTimeline::GetCachedGpuCompletionStatus(uint64 value) const {
    std::lock_guard lock(state_mutex);
    // A later successful signal may pass a rejected value. Check the outcome
    // before using the monotonic GPU watermark, even on the cached fast path.
    if (rejected_values.contains(value)) {
        return VK_ERROR_UNKNOWN;
    }
    if (is_failed) {
        return failure_result != VK_SUCCESS ? failure_result : VK_ERROR_UNKNOWN;
    }
    if (device->IsFaulted()) {
        return device->GetFirstFaultResult();
    }
    return cached_gpu_completed_value >= value ? VK_SUCCESS : VK_NOT_READY;
}

VkResult VulkanTimeline::RefreshGpuCompletedValue(uint64 target_value) {
    uint64         completed_value = 0;
    const VkResult result = vkGetSemaphoreCounterValue(device->GetDevice(), timeline, &completed_value);
    if (result != VK_SUCCESS) {
        return HandleGpuOperationFailure(result, target_value, EVulkanFaultOperation::TimelineQuery);
    }
    RecordGpuCompletion(completed_value);
    // Recheck rejection/failure: it may have been published during the query.
    return GetCachedGpuCompletionStatus(target_value);
}

VkResult VulkanTimeline::HandleGpuOperationFailure(
    VkResult              result,
    uint64                value,
    EVulkanFaultOperation operation
) {
    const VulkanOperationContext fault_context{.operation = operation, .timeline = value};
    device->TryLatchFirstFault(fault_context, result);
    if (result != VK_ERROR_DEVICE_LOST) {
        device->EmergencyExitWithoutVulkanCleanup(fault_context, result);
    }
    Fail(result);
    return result;
}

void VulkanTimeline::PrepareSubmissionClock(uint64 value) {
    std::lock_guard lock(state_mutex);
    auto            end = submission_clocks.upper_bound(cached_gpu_completed_value);
    for (auto it = submission_clocks.begin(); it != end; ++it) {
        for (size_t i = 0; i < completed_clock.size(); ++i) {
            completed_clock[i] = std::max(completed_clock[i], it->second[i]);
        }
    }
    submission_clocks.erase(submission_clocks.begin(), end);
    submission_clocks.try_emplace(value);
}

void VulkanTimeline::PublishSubmissionClock(uint64 value, const VulkanQueueClock& clock) noexcept {
    std::lock_guard lock(state_mutex);
    const auto      it = submission_clocks.find(value);
    if (it == submission_clocks.end()) {
        std::terminate();
    }
    it->second = clock;
}

VulkanQueueClock VulkanTimeline::GetSubmissionClock(uint64 value) const {
    std::lock_guard lock(state_mutex);
    if (rejected_values.contains(value) || value > submitted_value) {
        return {};
    }
    const auto it = submission_clocks.lower_bound(value);
    if (it != submission_clocks.end() && it->first <= submitted_value) {
        return it->second;
    }
    return value <= cached_gpu_completed_value ? completed_clock : VulkanQueueClock{};
}

void VulkanTimeline::DiscardSubmissionClock(uint64 value) noexcept {
    std::lock_guard lock(state_mutex);
    const auto      it = submission_clocks.find(value);
    if (it != submission_clocks.end() && it->second == VulkanQueueClock{}) {
        submission_clocks.erase(it);
    }
}

} // namespace Moer::Render
