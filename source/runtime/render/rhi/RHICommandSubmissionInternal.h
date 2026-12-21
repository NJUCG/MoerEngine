#pragma once

#include "rhi/RHICommandSubmission.h"

namespace Moer::Render::RHISubmissionDetail {

struct RecordingWaiters {
    GpuCompletionCancellationView completion;
    QueryCancellationView         query;
};

struct PreparedCommandListRejection {
    std::optional<CmdSubmit> payload{};
};

void FinalizeRejectedCommandListGroup(
    Array<CommandList>&                                command_lists,
    const Array<GpuCompletionCancellationView>&        completion_cancellations,
    const Array<QueryCancellationView>&                query_cancellations,
    Array<CommandList::RecordingRejectionPreparation>& rejection_preparations,
    Array<PreparedCommandListRejection>&               prepared,
    const Array<size_t>&                               materialized_source_indices,
    Array<CmdSubmit>&&                      submits,
    RHIPresentRequest*                                 present,
    std::string_view                                   reason
) noexcept;

void FinalizeFailedRecordingSources(
    Array<RHIRecordingSource>&&                        sources,
    std::span<const RecordingWaiters>                  waiters,
    std::string_view                                   reason,
    Array<CommandList::RecordingRejectionPreparation>& rejection_preparations,
    Array<PreparedCommandListRejection>&               prepared,
    Array<CmdSubmit>                        materialized_submits              = {},
    std::span<const size_t>                            metadata_signal_transfer_prefixes = {}
) noexcept;

} // namespace Moer::Render::RHISubmissionDetail
