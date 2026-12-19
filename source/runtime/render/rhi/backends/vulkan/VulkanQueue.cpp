#include "VulkanQueue.h"
#include "VulkanCommandRecorder.h"
#include "VulkanDescriptor.h"
#include "VulkanDevice.h"
#include "VulkanQueueInternal.h"
#include "VulkanRHIResource.h"
#include "log/LogSystem.h"

#include <algorithm>
#include <exception>
#include <mutex>
#include <thread>

namespace Moer::Render {

void VulkanCommandQueue::Wait(WaitEvent) {
    LogQueueErrorNoexcept(
        "[RHIExecutor][Vulkan] direct Wait is unsupported; "
        "publish dependencies with the submission through RHIExecutor"
    );
}

VulkanCommandQueue::VulkanCommandQueue(VulkanDevice& _device, EQueueType _type) :
    CommandQueue(),
    vk_device(_device),
    queue(_type, _device) {
    timeline = MoerNew(VulkanTimeline(vk_device));

    try {
        completion_worker_running = true;
        completion_thread         = std::jthread(&VulkanCommandQueue::CompletionThreadMain, this);
    } catch (...) {
        {
            std::lock_guard lock(event_mutex);
            completion_worker_running = false;
        }
        queue_cv.notify_all();
        if (completion_thread.joinable()) {
            completion_thread.join();
        }

        throw;
    }
}

VulkanCommandQueue::~VulkanCommandQueue() {
    Sync();

    // Presentation can still own swapchain images after Copy completion.
    if (queue.GetType() == EQueueType::Graphics) {
        vk_device.WaitIdle();
    }

    {
        std::unique_lock<std::mutex> lock(event_mutex);
        completion_worker_running = false;
    }
    queue_cv.notify_all();
    completion_thread.join();

    timeline = nullptr;
    vk_device.RecordQueueSyncComplete();
}

bool VulkanCommandQueue::ClaimRuntimeOwnership() {
    bool expected = false;
    if (executor_claimed.compare_exchange_strong(
            expected, true, std::memory_order_acq_rel, std::memory_order_acquire
        )) {
        try {
            LOG_INFO("[RHIExecutor][Vulkan] queue={} ownership=Runtime", static_cast<uint32>(queue.GetType()));
        } catch (...) {
        }
        runtime_dependency_waits_enabled.store(true, std::memory_order_release);
        return true;
    }
    LogQueueErrorNoexcept(
        "[RHIExecutor][Vulkan] queue={} is already claimed by an executor", static_cast<uint32>(queue.GetType())
    );
    return false;
}

void VulkanCommandQueue::ReleaseRuntimeOwnership() noexcept {
    CancelRuntimeDependencyWaits();
    bool       expected = true;
    const bool released =
        executor_claimed.compare_exchange_strong(expected, false, std::memory_order_acq_rel, std::memory_order_acquire);
    assert(released && "only the owning Vulkan runtime may release a queue claim");
}

void VulkanCommandQueue::CancelRuntimeDependencyWaits() noexcept {
    runtime_dependency_waits_enabled.store(false, std::memory_order_release);
}

WaitEvent VulkanCommandQueue::Execute(CmdSubmit&& submit) {
    LogQueueErrorNoexcept(
        "[RHIExecutor][Vulkan] direct Execute is unsupported; "
        "publish work through RHIExecutor"
    );
    RejectForRuntime(std::move(submit), VK_ERROR_UNKNOWN, true);
    return {0, 0};
}

VulkanPendingSubmission VulkanCommandQueue::ReserveSubmission(CmdSubmit&& submit) noexcept {
    assert(executor_claimed.load(std::memory_order_acquire));
    assert(GetCurrentRHIThreadRole() == ERHIThreadRole::Translate);

    auto                    execution_lease = runtime_execution_gate.Acquire();
    VulkanPendingSubmission pending{
        std::move(submit),
        VulkanOperationContext{
            .operation  = EVulkanFaultOperation::QueueSubmit,
            .queue_type = queue.GetType(),
            .queue      = queue.GetHandle(),
        },
        0
    };
    pending.execution_lease = std::move(execution_lease);
    try {
        std::lock_guard execution_lock(exec_mtx);
        pending.timeline            = last_reserved_timeline.fetch_add(1, std::memory_order_relaxed) + 1;
        pending.context.timeline    = pending.timeline;
        pending.context.work_serial = pending.timeline;
    } catch (...) {
        pending.submission_outcome = VulkanOperationResult{EVulkanOperationStatus::Faulted, VK_ERROR_UNKNOWN};
        vk_device.RecordRejectedSubmit();
        LogQueueErrorNoexcept("[VulkanQueue] failed to reserve a submission timeline");
    }
    // Both ready and rejected requests retain their owners until Submission
    // publishes the batch outcome and hands the packet to Completion.
    return pending;
}

VulkanSubmissionResult VulkanCommandQueue::SubmitRecordedForRuntime(VulkanPendingSubmission& recorded) noexcept {
    assert(
        GetCurrentRHIThreadRole() == ERHIThreadRole::Submission &&
        "runtime native submit must run on the Submission owner"
    );
    assert(recorded.execution_lease.OwnsGate() && "runtime recorded submit must retain queue execution ownership");
    assert(recorded.context.queue_type == queue.GetType());
    const uint64 submitted_timeline = recorded.timeline;
    const bool   split_profiling_frame =
        recorded.submit.EmitsProfilingQueries() && recorded.submit.ProfilingPhase() != ERHIProfilingPhase::Complete;

    if (!recorded.submission_outcome.has_value()) {
        try {
            std::unique_lock<std::mutex> execution_lock(exec_mtx);
            const VulkanOperationResult  submit_result = SubmitRecorded(recorded, &runtime_dependency_waits_enabled);
            if (split_profiling_frame && !submit_result.Succeeded()) {
                vk_device.GetCommandRecorder(queue.GetType()).ResetProfiling();
            }
        } catch (const std::exception& error) {
            LogQueueErrorNoexcept(
                "[RHIExecutor][Vulkan] recorded submission threw before retirement: {}", error.what()
            );
        } catch (...) {
            LogQueueErrorNoexcept("[RHIExecutor][Vulkan] recorded submission threw before retirement");
        }
    }

    if (!recorded.submission_outcome.has_value()) {
        queue.DiscardPendingSubmitState();
        vk_device.RecordRejectedSubmit();
        recorded.submission_outcome    = MakeUnsubmittedOutcome(VK_ERROR_UNKNOWN, false);
        recorded.recoverable_rejection = false;
    }

    VulkanSubmissionResult runtime_result{
        .outcome               = *recorded.submission_outcome,
        .recoverable_rejection = recorded.recoverable_rejection,
    };
    if (recorded.submission_outcome->Succeeded()) {
        runtime_result.completion = WaitEvent{uint64(timeline.Get()), submitted_timeline};
    }
    if (split_profiling_frame && !recorded.submission_outcome->Succeeded()) {
        vk_device.GetCommandRecorder(queue.GetType()).ResetProfiling();
    }
    return runtime_result;
}

void VulkanCommandQueue::RejectRecordedForRuntime(
    VulkanPendingSubmission&& recorded,
    VkResult                  result,
    bool                      recoverable
) noexcept {
    assert(
        recorded.execution_lease.OwnsGate() && "a failed Translate -> Submission handoff must retain queue ownership"
    );
    vk_device.GetCommandRecorder(queue.GetType()).ResetProfiling();
    if (!recorded.submission_outcome.has_value()) {
        vk_device.RecordRejectedSubmit();
        recorded.submission_outcome    = MakeUnsubmittedOutcome(result, recoverable);
        recorded.recoverable_rejection = recoverable;
    }
    if (!recorded.completion_enqueued) {
        CommitRuntimeSubmitCompletion(recorded, *recorded.submission_outcome);
    }
}

void VulkanCommandQueue::RejectForRuntime(
    CmdSubmit&& submit,
    VkResult    result,
    bool        recoverable
) noexcept {
    // This request never acquired recording ownership. Reject only its own
    // work; an active Translate/Submission packet may still own profiling state.
    const VulkanOperationResult outcome = MakeUnsubmittedOutcome(result, recoverable);
    vk_device.RecordRejectedSubmit();

    try {
        const std::string_view          rejection_reason = "Vulkan runtime rejected the submit before GPU completion";
        const GpuCompletionPublishBatch completion_batch = submit.gpu_completion_publish_batch.Valid() ?
                                                               submit.gpu_completion_publish_batch :
                                                               GpuCompletionBackendAccess::BeginPublishBatch();
        submit.PublishPendingGpuCompletionErrors(rejection_reason, completion_batch);
        PublishUnsubmittedQueryErrors(submit, {}, rejection_reason);
        Array<SignalEvent> rejected_signals           = std::move(submit.signal_events);
        Array<FenceRef>    rejected_signal_keepalives = std::move(submit.signal_rejection_keepalives);
        submit.signal_events.clear();
        submit.signal_rejection_keepalives.clear();
        TerminalizeUnsubmittedSignals(vk_device, rejected_signals, outcome);
        std::unique_lock<std::mutex> lock(event_mutex);
        const uint64                 retirement_serial = retirement_enqueued_serial + 1;
        event_queue.emplace_back(
            0,
            retirement_serial,
            outcome,
            VulkanOperationContext{
                .operation  = EVulkanFaultOperation::QueueSubmit,
                .queue_type = queue.GetType(),
                .queue      = queue.GetHandle(),
            },
            false,
            false,
            std::move(submit),
            VulkanRecordingContexts{},
            Array<VulkanDescriptorBufferLease>{},
            Array<RHIResource*>{}
        );
        retirement_enqueued_serial = retirement_serial;
        (void)rejected_signal_keepalives;
    } catch (...) {
        // Continuing would destroy callbacks/signals outside Completion and
        // violate the ownership contract. Allocation failure is therefore
        // treated as an unrecoverable runtime bookkeeping failure.
        std::terminate();
    }
    // CompleteAll shares this CV; notify_one could leave the worker asleep.
    queue_cv.notify_all();
}

VulkanOperationResult
VulkanCommandQueue::SubmitRecorded(VulkanPendingSubmission& pending, const std::atomic_bool* continue_waiting) {
    assert(
        !pending.submission_outcome.has_value() && !pending.completion_enqueued &&
        "a terminal submission cannot be replayed"
    );
    const auto reject = [&](const VulkanOperationResult& outcome, std::string_view reason) {
        LogQueueErrorNoexcept(
            "[VulkanQueue] submission rejected: timeline={} reason={} VkResult={}",
            pending.timeline,
            reason,
            static_cast<int32>(outcome.result)
        );
        vk_device.RecordRejectedSubmit();
        pending.submission_outcome    = outcome;
        pending.recoverable_rejection = outcome.status == EVulkanOperationStatus::Rejected && !vk_device.IsFaulted() &&
                                         outcome.result != VK_ERROR_DEVICE_LOST;
        return outcome;
    };

    if (!WaitForSubmittedDependencies(vk_device, pending.submit.wait_events, queue.GetType(), continue_waiting)) {
        return reject(
            {EVulkanOperationStatus::Rejected, GetRejectedSubmitResult(vk_device)},
            "submission dependency was rejected or cancelled"
        );
    }

    std::optional<VulkanResourceStateValidator> resource_validation;
    try {
        resource_validation.emplace(vk_device, queue.GetType(), pending.resource_state_program, &pending.submit, timeline.Get(), pending.timeline);
    } catch (const std::logic_error& error) {
        return reject({EVulkanOperationStatus::Rejected, VK_ERROR_FEATURE_NOT_PRESENT}, error.what());
    } catch (const std::bad_alloc& error) {
        return reject({EVulkanOperationStatus::Rejected, VK_ERROR_OUT_OF_HOST_MEMORY}, error.what());
    } catch (const std::exception& error) {
        return reject({EVulkanOperationStatus::Faulted, VK_ERROR_UNKNOWN}, error.what());
    } catch (...) {
        return reject(
            {EVulkanOperationStatus::Faulted, VK_ERROR_UNKNOWN}, "resource-state contract validation failed"
        );
    }

    constexpr VkPipelineStageFlags2 completion_stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    queue.Signal(timeline.Get(), pending.timeline, completion_stage);
    for (const WaitEvent& event : pending.submit.wait_events) {
        queue.Wait(reinterpret_cast<VulkanTimeline*>(event.timeline_handle), event.value, completion_stage);
    }
    for (const SignalEvent& event : pending.submit.signal_events) {
        queue.Signal(reinterpret_cast<VulkanTimeline*>(event.timeline_handle), event.value, completion_stage);
    }
    for (const VkSemaphoreSubmitInfo& wait : pending.native_waits) {
        queue.Wait(wait.semaphore, wait.stageMask);
    }
    for (const VkSemaphoreSubmitInfo& signal : pending.native_signals) {
        queue.Signal(signal.semaphore, signal.stageMask);
    }
    const auto submit_commands = [&]() {
        if (!pending.has_native_commands) return queue.SubmitEmpty(pending.context);
        if (pending.command_contexts.size() == 1)
            return queue.Submit(pending.command_contexts.front()->GetCommandList(), pending.context);

        Array<VulkanCommandList*> lists;
        lists.reserve(pending.command_contexts.size());
        for (const auto& owner : pending.command_contexts) lists.push_back(&owner->GetCommandList());
        return queue.Submit(std::span<VulkanCommandList* const>(lists.data(), lists.size()), pending.context);
    };
    const VulkanOperationResult outcome = submit_commands();
    // Once accepted, later bookkeeping failure must still retire this packet
    // as GPU-submitted. Save the decision before publishing observable state.
    pending.submission_outcome = outcome;
    if (outcome.Succeeded()) {
        resource_validation->Commit();
        MarkSubmissionAccepted(timeline.Get(), pending.timeline, pending.submit.signal_events);
    }
    return outcome;
}

void VulkanCommandQueue::CommitRuntimeSubmitCompletion(
    VulkanPendingSubmission&     recorded,
    const VulkanOperationResult& outcome
) noexcept {
    assert(!recorded.completion_enqueued);
    try {
        if (!outcome.Succeeded()) {
            PublishUnsubmittedSubmissionErrors(
                vk_device, timeline.Get(), recorded, outcome,
                "Vulkan submission was rejected before GPU completion"
            );
        }

        std::unique_lock<std::mutex> lock(event_mutex);
        const uint64                 retirement_serial = retirement_enqueued_serial + 1;
        event_queue.emplace_back(
            recorded.timeline,
            retirement_serial,
            outcome,
            recorded.context,
            outcome.Succeeded(),
            outcome.Succeeded(),
            std::move(recorded.submit),
            std::move(recorded.command_contexts),
            std::move(recorded.descriptor_leases),
            std::move(recorded.deferred_releases)
        );
        retirement_enqueued_serial    = retirement_serial;
        recorded.completion_enqueued = true;
    } catch (...) {
        // The packet may own command pools already submitted to the GPU. It is
        // never safe to unwind and destroy it on the Submission owner.
        std::terminate();
    }
    // CompleteAll shares this CV; notify_one could leave the worker asleep.
    queue_cv.notify_all();
}

void VulkanCommandQueue::Sync() {
    if (GetCurrentRHIThreadRole() == ERHIThreadRole::Completion) {
        LogQueueErrorNoexcept(
            "[RHIExecutor][Vulkan] queue={} Completion owner cannot block "
            "on a retirement queue",
            static_cast<uint32>(queue.GetType())
        );
        return;
    }
    uint64 target_timeline = 0;
    {
        std::unique_lock<std::mutex> lock(exec_mtx);
        target_timeline = last_reserved_timeline.load(std::memory_order_relaxed);
    }

    CompleteAll(target_timeline);

    if (vk_device.IsFaulted()) {
        return;
    }

    Array<RHIResource*> deleted_resources;
    if (queue.GetType() != EQueueType::Graphics) {
        return;
    }
    {
        std::unique_lock<std::mutex> lock(exec_mtx);
        if (last_reserved_timeline.load(std::memory_order_relaxed) == target_timeline) {
            vk_device.deferred_release_queue.PopAll(deleted_resources);
        }
    }
    for (auto* resource : deleted_resources) {
        MoerDelete(resource);
    }
}

ProfileData VulkanCommandQueue::GetProfilerEntry() {
    return vk_device.GetCommandRecorder(queue.GetType()).GetProfilerEntry();
}

} // namespace Moer::Render
