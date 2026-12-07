#pragma once

#include "rhi/executor/RHIExecutor.h"

#include <exception>
#include <span>
#include <string_view>

// Implementation details shared by request preparation, publication and rejection.
namespace Moer::Render::RHIExecutorDetail {

inline bool IsSubmissionQueue(EQueueType queue) {
    return queue == EQueueType::Graphics || queue == EQueueType::Compute || queue == EQueueType::Copy;
}

inline bool SubmitHasWork(const CmdSubmit& submit) {
    return submit.lifetime || !submit.cmds.empty() || !submit.callbacks.empty() ||
           !submit.success_callbacks.empty() ||
           !submit.gpu_completion_tokens.empty() ||
           !submit.query_tokens.empty() ||
           !submit.wait_events.empty() ||
           !submit.signal_events.empty() || submit.b_sync ||
           submit.b_tick_profiling || submit.b_delete_resources;
}

struct PreparedCommandListRejection {
    std::optional<CmdSubmit> payload{};
};

// Per-source cancellation progress: acquire the producer generation, reject its
// metadata and payload signals, then allow callback notification.
enum class ERecordingRejectionState : uint8 {
    ProducerOwned,
    SignalRejectionPending,
    SignalRejectionComplete,
};

void ReportExecutorFailure(
    std::string_view          operation,
    std::string_view          stage,
    const std::exception_ptr& failure
) noexcept;

std::shared_ptr<RHIBackendExecutor> CreateBackendExecutor(uint32 submission_batch_window);

void FinalizeRejectedSubmissions(
    Array<RHISubmissionRequest>&& submits,
    std::string_view              reason,
    RHIPresentRequest*            present = nullptr
) noexcept;

void FinalizeRejectedCommandListGroup(
    Array<CommandList>&                                command_lists,
    const Array<GpuCompletionCancellationView>&        completion_cancellations,
    const Array<QueryCancellationView>&                query_cancellations,
    Array<CommandList::RecordingRejectionPreparation>& rejection_preparations,
    Array<PreparedCommandListRejection>&               prepared,
    const Array<size_t>&                               materialized_source_indices,
    Array<RHISubmissionRequest>&&                      submits,
    RHIPresentRequest*                                 present,
    std::string_view                                   reason
) noexcept;

void FinalizeCancelledRecordingSources(
    Array<RHIRecordingSource>&& sources,
    std::string_view            reason,
    Array<CommandList::RecordingRejectionPreparation>&
                                         rejection_preparations,
    Array<PreparedCommandListRejection>& prepared,
    Array<ERecordingRejectionState>&     rejection_states
) noexcept;

void FinalizeFailedRecordingSources(
    Array<RHIRecordingSource>&&                        sources,
    std::string_view                                   reason,
    Array<CommandList::RecordingRejectionPreparation>& rejection_preparations,
    Array<PreparedCommandListRejection>&               prepared,
    Array<ERecordingRejectionState>&                   rejection_states,
    Array<RHISubmissionRequest>                        materialized_submits              = {},
    std::span<const size_t>                            metadata_signal_transfer_prefixes = {}
) noexcept;

void FinalizeRejectedBackendBatch(RHISubmissionBatch&& batch, std::string_view reason) noexcept;

} // namespace Moer::Render::RHIExecutorDetail
