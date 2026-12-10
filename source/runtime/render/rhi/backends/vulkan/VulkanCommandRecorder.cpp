#include "VulkanCommandRecorder.h"
#include "VulkanCommandProfiler.h"
#include "VulkanDevice.h"
#include "VulkanQueueInternal.h"

#include <exception>

namespace Moer::Render {

VulkanCommandRecorder::VulkanCommandRecorder(VulkanDevice& _device, EQueueType _queue_type) :
    device(_device),
    queue_type(_queue_type) {
    if (queue_type != EQueueType::Copy) {
        profiler = MakeUnique<VulkanCommandProfiler>(device, queue_type);
    }
}

VulkanCommandRecorder::~VulkanCommandRecorder() {
    // Device destroys recorders only after every queue has drained Completion.
    Array<VulkanCommandContext*> recycled_contexts;
    available_contexts.PopAll(recycled_contexts);
    for (auto* context : recycled_contexts) {
        MoerDelete(context);
    }
    quarantined_contexts.clear();
}

void VulkanCommandRecorder::Record(VulkanPendingSubmission& pending) noexcept {
    assert(GetCurrentRHIThreadRole() == ERHIThreadRole::Translate);
    assert(queue_type == pending.context.queue_type);
    if (queue_type == EQueueType::Copy) {
        RecordCopy(pending);
        return;
    }
    assert(pending.execution_lease.OwnsGate());
    if (pending.submission_outcome.has_value()) {
        ResetProfiling();
        return;
    }
    try {
        RecordCommands(pending);
    } catch (const std::exception& error) {
        RejectRecording(pending, {EVulkanOperationStatus::Faulted, VK_ERROR_UNKNOWN}, error.what());
    } catch (...) {
        RejectRecording(
            pending, {EVulkanOperationStatus::Faulted, VK_ERROR_UNKNOWN}, "unexpected command recording failure"
        );
    }
}

void VulkanCommandRecorder::ResetProfiling() noexcept {
    if (profiler) {
        profiler->ResetSplitFrame();
    }
}

ProfileData VulkanCommandRecorder::GetProfilerEntry() {
    return profiler ? profiler->GetProfilerEntry() : ProfileData{};
}

void VulkanCommandRecorder::RejectRecording(
    VulkanPendingSubmission&     pending,
    const VulkanOperationResult& outcome,
    std::string_view             reason
) noexcept {
    LogQueueErrorNoexcept(
        "[VulkanCommandRecorder] recording rejected: timeline={} reason={} VkResult={}",
        pending.timeline,
        reason,
        static_cast<int32>(outcome.result)
    );
    ResetProfiling();
    pending.submission_outcome    = outcome;
    pending.recoverable_rejection = outcome.status == EVulkanOperationStatus::Rejected && !device.IsFaulted() &&
                                     outcome.result != VK_ERROR_DEVICE_LOST;
    device.RecordRejectedSubmit();
}

UniquePtr<VulkanCommandContext> VulkanCommandRecorder::AcquireContext() {
    // Completion publishes only successfully completed and reset command contexts
    // into this pool. Pool membership is therefore the reuse gate; if
    // Completion is delayed by unrelated CPU callbacks, allocate overflow
    // storage instead of stalling the Translate owner.
    UniquePtr<VulkanCommandContext> command_context(available_contexts.Pop());
    if (command_context) {
        return command_context;
    }
    return MakeUnique<VulkanCommandContext>(&device, queue_type);
}

Array<RHIResource*> VulkanCommandRecorder::TakeDeferredReleases() {
    if (queue_type != EQueueType::Graphics) {
        return {};
    }

    Array<RHIResource*> deleted_resources;
    // Recorded and submitted commands retain their resources through
    // RHICommandLifetime until Completion finishes all callback tiers.
    device.deferred_release_queue.PopAll(deleted_resources);

    return deleted_resources;
}

void VulkanCommandRecorder::RecycleContext(
    UniquePtr<VulkanCommandContext> context,
    bool                            gpu_submitted,
    bool                            can_recycle_submitted
) {
    if (!context) {
        return;
    }
    const bool reset = gpu_submitted ? (can_recycle_submitted && context->Reset()) :
                                        (!device.IsFaulted() && context->ResetAbandoned());
    if (reset && !device.IsFaulted()) {
        available_contexts.Push(context.release());
    } else {
        device.RecordAllocatorQuarantine();
        device.RecordSkippedCommandPoolReset();
        quarantined_contexts.emplace_back(std::move(context));
    }
}

} // namespace Moer::Render
