#pragma once

#include "VulkanBindlessArray.h"
#include "VulkanSubmission.h"
#include "VulkanTimeline.h"
#include "log/LogSystem.h"

#include <utility>

namespace Moer::Render {

// Diagnostics must not interrupt ownership handoff or failure retirement.
template<typename... Args>
void LogQueueErrorNoexcept(spdlog::format_string_t<Args...> format, Args&&... args) noexcept {
    try {
        LOG_ERROR(format, std::forward<Args>(args)...);
    } catch (...) {
    }
}

// Shared queue implementation operations. Ownership remains with the queue,
// recorded submission and its existing completion records.
void FinalizeRejectedBindlessUpdates(const CmdSubmit& submit);

void FinalizeBindlessUpdatesOnce(
    BindlessArrayRef                         array,
    const Array<BindlessArray::UpdateCmd>&   updates,
    const std::shared_ptr<std::atomic_bool>& finalized,
    bool                                     gpu_update_succeeded
);

void InvokeCallbacksNoexcept(Array<std::function<void()>>& callbacks, std::string_view context) noexcept;

bool WaitForSubmittedDependencies(
    VulkanDevice&           device,
    const Array<WaitEvent>& wait_events,
    EQueueType              queue,
    const std::atomic_bool* continue_waiting = nullptr
);

VkResult GetRejectedSubmitResult(VulkanDevice& device);

VulkanOperationResult MakeUnsubmittedOutcome(VkResult result, bool recoverable);

void MarkSubmissionAccepted(
    VulkanTimeline*           queue_timeline,
    uint64                    timeline,
    const Array<SignalEvent>& signal_events
);

void TerminalizeUnsubmittedSignal(
    VulkanDevice&                device,
    VulkanTimeline*              fence,
    uint64                       value,
    const VulkanOperationResult& outcome
);

void TerminalizeUnsubmittedSignals(
    VulkanDevice&                device,
    const Array<SignalEvent>&    signal_events,
    const VulkanOperationResult& outcome
);

// Publish all host observations before Fence code can synchronously re-enter.
void PublishUnsubmittedSubmissionErrors(
    VulkanDevice& device,
    VulkanTimeline* queue_timeline,
    VulkanPendingSubmission& packet,
    const VulkanOperationResult& outcome,
    std::string_view reason
);

QueryPublishBatch PublishUnsubmittedQueryErrors(
    CmdSubmit&            submit,
    VulkanCommandContext* command_context,
    std::string_view      reason
) noexcept;

} // namespace Moer::Render
