#include "VulkanQueueInternal.h"
#include "VulkanDevice.h"
#include "log/LogSystem.h"
#if MOER_VULKAN_TEST_SUPPORT
#include "vulkan/VulkanSubmissionTestHooksInternal.h"
#endif

#include <exception>

namespace Moer::Render {

void FinalizeBindlessUpdatesOnce(
    BindlessArrayRef                         array,
    const Array<BindlessArray::UpdateCmd>&   updates,
    const std::shared_ptr<std::atomic_bool>& finalized,
    bool                                     gpu_update_succeeded
) {
    if (!array || !finalized || finalized->exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    try {
        static_cast<VulkanBindlessArray*>(array.Get())->FinalizeUpdateCommand(updates, gpu_update_succeeded);
    } catch (const std::exception& error) {
        LogQueueErrorNoexcept("Failed to finalize bindless update lifecycle: {}", error.what());
    } catch (...) {
        LogQueueErrorNoexcept("Failed to finalize bindless update lifecycle: unknown error");
    }
}

void FinalizeRejectedBindlessUpdates(const CmdSubmit& submit) {
    for (const UniquePtr<Command>& command : submit.cmds) {
        if (!command || command->Type() != Command::EType::UpdateBindlessArray) {
            continue;
        }
        const auto& update = *static_cast<const UpdateBindlessArrayCmd*>(command.get());
        if (!update.UpdatesHandedOff()) {
            continue;
        }
        FinalizeBindlessUpdatesOnce(
            BindlessArrayRef(update.Handle()), update.UpdateCommands(), update.UpdateFinalizationToken(), false
        );
    }
}

void InvokeCallbacksNoexcept(Array<std::function<void()>>& callbacks, std::string_view context) noexcept {
    for (std::function<void()>& callback : callbacks) {
        if (!callback) {
            continue;
        }
        try {
            callback();
        } catch (const std::exception& error) {
            LogQueueErrorNoexcept("{} callback threw: {}", context, error.what());
        } catch (...) {
            LogQueueErrorNoexcept("{} callback threw an unknown exception", context);
        }
    }
}

bool WaitForSubmittedDependencies(
    VulkanDevice&           device,
    const Array<WaitEvent>& wait_events,
    EQueueType              queue,
    const std::atomic_bool* continue_waiting
) {
    if (!wait_events.empty()) {
#if MOER_VULKAN_TEST_SUPPORT
        NotifyVulkanSubmissionDependencyWaitBegin(queue, static_cast<uint32>(wait_events.size()));
#endif
    }
    for (const WaitEvent& event : wait_events) {
        auto* fence = reinterpret_cast<VulkanTimeline*>(event.timeline_handle);
        if (fence == nullptr || !fence->WaitSubmitted(event.value, continue_waiting)) {
            return false;
        }
    }
    return !device.IsFaulted();
}

VkResult GetRejectedSubmitResult(VulkanDevice& device) {
    return device.IsFaulted() ? device.GetFirstFaultResult() : VK_ERROR_UNKNOWN;
}

VulkanOperationResult MakeUnsubmittedOutcome(VkResult result, bool recoverable) {
    if (result == VK_SUCCESS) {
        result = VK_ERROR_UNKNOWN;
    }
    return {recoverable ? EVulkanOperationStatus::Rejected : EVulkanOperationStatus::Faulted, result};
}

void MarkSubmissionAccepted(
    VulkanTimeline*           queue_timeline,
    uint64                    timeline,
    const Array<SignalEvent>& signal_events
) {
    queue_timeline->MarkSubmitted(timeline);
    for (const SignalEvent& event : signal_events) {
        reinterpret_cast<VulkanTimeline*>(event.timeline_handle)->MarkSubmitted(event.value);
    }
}

static bool IsRecoverableUnsubmittedSignal(VulkanDevice& device, const VulkanOperationResult& outcome) {
    // A skipped Present reserves a logical value without submitting a GPU
    // signal. Cancel only that value; later submissions still use this fence.
    return (outcome.status == EVulkanOperationStatus::Rejected || outcome.status == EVulkanOperationStatus::Retry ||
            outcome.status == EVulkanOperationStatus::Recreate) &&
           !device.IsFaulted() && outcome.result != VK_ERROR_DEVICE_LOST;
}

void TerminalizeUnsubmittedSignal(
    VulkanDevice&                device,
    VulkanTimeline*              fence,
    uint64                       value,
    const VulkanOperationResult& outcome
) {
    if (fence == nullptr) {
        return;
    }
    if (IsRecoverableUnsubmittedSignal(device, outcome)) {
        fence->Reject(value);
    } else {
        const VkResult result = outcome.result != VK_SUCCESS ? outcome.result : VK_ERROR_UNKNOWN;
        fence->Fail(result);
    }
}

void TerminalizeUnsubmittedSignals(
    VulkanDevice&                device,
    const Array<SignalEvent>&    signal_events,
    const VulkanOperationResult& outcome
) {
    for (const SignalEvent& event : signal_events) {
        TerminalizeUnsubmittedSignal(
            device, reinterpret_cast<VulkanTimeline*>(event.timeline_handle), event.value, outcome
        );
    }
}

void PublishUnsubmittedSubmissionErrors(
    VulkanDevice& device,
    VulkanTimeline* queue_timeline,
    VulkanPendingSubmission& packet,
    const VulkanOperationResult& outcome,
    std::string_view reason
) {
    const auto completion_batch = packet.submit.gpu_completion_publish_batch.Valid() ?
        packet.submit.gpu_completion_publish_batch : GpuCompletionBackendAccess::BeginPublishBatch();
    packet.submit.PublishPendingGpuCompletionErrors(reason, completion_batch);
    PublishUnsubmittedQueryErrors(packet.submit, packet.command_context.get(), reason);
    TerminalizeUnsubmittedSignal(device, queue_timeline, packet.timeline, outcome);
    auto signals = std::move(packet.submit.signal_events);
    auto keepalives = std::move(packet.submit.signal_rejection_keepalives);
    packet.submit.signal_events.clear();
    packet.submit.signal_rejection_keepalives.clear();
    TerminalizeUnsubmittedSignals(device, signals, outcome);
    (void)keepalives;
}

QueryPublishBatch PublishUnsubmittedQueryErrors(
    CmdSubmit&            submit,
    VulkanCommandContext* command_context,
    std::string_view      reason
) noexcept {
    const QueryPublishBatch query_batch =
        submit.query_publish_batch.Valid() ? submit.query_publish_batch : QueryBackendAccess::BeginPublishBatch();

    if (command_context != nullptr) {
        command_context->PublishQueriesAfterGpuCompletion(query_batch, false, reason);
    }
    // The submit-token pass is also the malformed/native-record fallback in
    // the opposite direction: a token without a command context record still
    // becomes terminal in the same transaction.
    submit.PublishPendingQueryErrors(reason, query_batch);
    return query_batch;
}

} // namespace Moer::Render
