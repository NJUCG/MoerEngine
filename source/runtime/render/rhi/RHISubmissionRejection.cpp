#include "rhi/RHICommandSubmissionInternal.h"
#include "rhi/executor/RHIExecutorInternal.h"

#include "log/LogSystem.h"

#include <algorithm>
#include <cassert>
#include <exception>
#include <utility>

namespace Moer::Render {
using namespace RHISubmissionDetail;

namespace {
void PublishPayloadCompletionErrors(
    std::span<CmdSubmit>         submits,
    std::span<PreparedCommandListRejection> prepared,
    std::string_view                        reason,
    GpuCompletionPublishBatch               batch
) noexcept {
    for (CmdSubmit& entry : submits) {
        const GpuCompletionPublishBatch entry_batch =
            entry.gpu_completion_publish_batch.Valid() ?
                entry.gpu_completion_publish_batch :
                batch;
        entry.PublishPendingGpuCompletionErrors(
            reason, entry_batch
        );
    }
    for (PreparedCommandListRejection& source : prepared) {
        if (source.payload) {
            source.payload->PublishPendingGpuCompletionErrors(
                reason, batch
            );
        }
    }
}

void PublishPayloadQueryErrors(
    std::span<CmdSubmit>         submits,
    std::span<PreparedCommandListRejection> prepared,
    std::string_view                        reason,
    QueryPublishBatch                       batch
) noexcept {
    for (CmdSubmit& entry : submits) {
        const QueryPublishBatch entry_batch =
            entry.query_publish_batch.Valid() ?
                entry.query_publish_batch :
                batch;
        entry.PublishPendingQueryErrors(reason, entry_batch);
    }
    for (PreparedCommandListRejection& source : prepared) {
        if (source.payload) {
            source.payload->PublishPendingQueryErrors(
                reason, batch
            );
        }
    }
}

void NotifyPayloadCompletions(
    std::span<CmdSubmit>         submits,
    std::span<PreparedCommandListRejection> prepared,
    GpuCompletionPublishBatch               batch
) noexcept {
    for (CmdSubmit& entry : submits) {
        entry.NotifyPendingGpuCompletions(
            entry.gpu_completion_publish_batch.Valid() ?
                entry.gpu_completion_publish_batch :
                batch
        );
    }
    for (PreparedCommandListRejection& source : prepared) {
        if (source.payload) {
            source.payload->NotifyPendingGpuCompletions(
                batch
            );
        }
    }
}

void NotifyPayloadQueries(
    std::span<CmdSubmit>         submits,
    std::span<PreparedCommandListRejection> prepared,
    QueryPublishBatch                       batch
) noexcept {
    for (CmdSubmit& entry : submits) {
        entry.NotifyPendingQueries(
            entry.query_publish_batch.Valid() ?
                entry.query_publish_batch :
                batch
        );
    }
    for (PreparedCommandListRejection& source : prepared) {
        if (source.payload) {
            source.payload->NotifyPendingQueries(batch);
        }
    }
}

void RejectPayloadSignals(
    std::span<CmdSubmit>         submits,
    std::span<PreparedCommandListRejection> prepared
) noexcept {
    for (CmdSubmit& entry : submits) {
        entry.RejectPendingSignals();
    }
    for (PreparedCommandListRejection& source : prepared) {
        if (source.payload) {
            source.payload->RejectPendingSignals();
        }
    }
}

void InvokeCallbacksNoThrow(
    Array<std::function<void()>>& callbacks,
    std::string_view              context
) noexcept {
    for (std::function<void()>& callback : callbacks) {
        if (!callback) {
            continue;
        }
        try {
            callback();
        } catch (const std::exception& exception) {
            try {
                LOG_ERROR("{} cleanup callback threw: {}", context, exception.what());
            } catch (...) {
            }
        } catch (...) {
            try {
                LOG_ERROR("{} cleanup callback threw", context);
            } catch (...) {
            }
        }
    }
}

size_t CleanupPreparedRejections(
    std::span<PreparedCommandListRejection> prepared,
    std::string_view                        context
) noexcept {
    size_t callback_count = 0;
    for (PreparedCommandListRejection& source : prepared) {
        if (!source.payload) {
            continue;
        }
        callback_count += source.payload->callbacks.size();
        InvokeCallbacksNoThrow(source.payload->callbacks, context);
        source.payload->callbacks.clear();
        source.payload->success_callbacks.clear();
    }
    return callback_count;
}

void PrepareUnsubmittedCommandLists(
    std::span<CommandList>                                command_lists,
    std::span<CommandList::RecordingRejectionPreparation> rejection_preparations,
    std::span<PreparedCommandListRejection>               prepared,
    std::span<const size_t>                               materialized_source_indices
) noexcept {
    size_t materialized_cursor = 0;
    for (size_t source_index = 0;
         source_index < command_lists.size();
         ++source_index) {
        if (materialized_cursor < materialized_source_indices.size() &&
            materialized_source_indices[materialized_cursor] ==
                source_index) {
            ++materialized_cursor;
            continue;
        }
        prepared[source_index].payload.emplace(
            command_lists[source_index].PrepareRecordingRejectionDrain(
                std::move(
                    rejection_preparations[source_index]
                )
            )
        );
    }
}

void ResolveRejectedPresent(RHIPresentRequest* present) noexcept {
    if (present == nullptr || !present->receipt) {
        return;
    }
    try {
        present->receipt->Resolve(false);
    } catch (...) {
        try {
            LOG_ERROR("[RHISubmission] rejected Present receipt resolver threw");
        } catch (...) {
        }
    }
}

} // namespace

// A frontend rejection can only happen for invalid input or after the executor
// has stopped accepting work.  Normal completion callbacks still own cleanup
// responsibilities, while success callbacks must never run for work that did
// not reach a GPU queue.  Keep this path backend-neutral and, importantly, run
// user code only after all executor locks have been released.
void RHIExecutorDetail::FinalizeRejectedSubmissions(
    Array<CmdSubmit>&& submits,
    std::string_view              reason,
    RHIPresentRequest*            present
) noexcept {
    size_t callback_count         = 0;
    size_t success_callback_count = 0;
    size_t signal_count           = 0;
    for (const CmdSubmit& entry : submits) {
        callback_count += entry.callbacks.size();
        success_callback_count += entry.success_callbacks.size();
        signal_count += entry.signal_events.size();
    }

    try {
        LOG_ERROR(
            "[RHISubmission] rejected {} frontend submit(s): {}; callbacks={} "
            "success_callbacks_skipped={} signal_events_rejected={}",
            submits.size(),
            reason,
            callback_count,
            success_callback_count,
            signal_count
        );
    } catch (...) {
    }

    // Terminalize every host observation in the rejected batch before
    // invoking Fence::Reject or any user callback. A Fence rejection hook may
    // synchronously wait on a Future from this batch.
    // A callback from an earlier submit is allowed to inspect or
    // wait on a query from a later submit without depending on callback order.
    const GpuCompletionPublishBatch completion_batch =
        GpuCompletionBackendAccess::BeginPublishBatch();
    PublishPayloadCompletionErrors(submits, {}, reason, completion_batch);
    const QueryPublishBatch query_batch =
        QueryBackendAccess::BeginPublishBatch();
    PublishPayloadQueryErrors(submits, {}, reason, query_batch);

    // Publication wakes Wait/Get but deliberately does not release callbacks.
    // Signals must be terminal before callback notification, while publication
    // first prevents a synchronous Fence::Reject hook from self-deadlocking.
    RejectPayloadSignals(submits, {});

    // A Present receipt is a public observation boundary for the complete
    // frontend batch. Publish every sibling Signal and Query terminal state
    // before waking its waiter, but resolve it before Query/ordinary callback
    // notification so user code can safely wait for the receipt.
    ResolveRejectedPresent(present);

    NotifyPayloadCompletions(submits, {}, completion_batch);
    NotifyPayloadQueries(submits, {}, query_batch);

    for (CmdSubmit& entry : submits) {
        InvokeCallbacksNoThrow(entry.callbacks, "[RHISubmission] rejected submit");
    }
}

// Value-owned CommandList batches are one frontend transaction just like
// asynchronously recorded source groups. If sealing one member fails, both
// already-materialized submits and the untouched suffix must become terminal
// before any Query or ordinary cleanup callback is allowed to run.
void RHISubmissionDetail::FinalizeRejectedCommandListGroup(
    Array<CommandList>&                                command_lists,
    const Array<GpuCompletionCancellationView>&        completion_cancellations,
    const Array<QueryCancellationView>&                query_cancellations,
    Array<CommandList::RecordingRejectionPreparation>& rejection_preparations,
    Array<PreparedCommandListRejection>&               prepared,
    const Array<size_t>&                               materialized_source_indices,
    Array<CmdSubmit>&&                      submits,
    RHIPresentRequest*                                 present,
    std::string_view                                   reason
) noexcept {
    assert(
        completion_cancellations.size() == command_lists.size() &&
        query_cancellations.size() == command_lists.size() &&
        rejection_preparations.size() == command_lists.size() &&
        prepared.size() == command_lists.size()
    );
    PrepareUnsubmittedCommandLists(
        command_lists, rejection_preparations, prepared, materialized_source_indices
    );

    const GpuCompletionPublishBatch completion_batch =
        GpuCompletionBackendAccess::BeginPublishBatch();
    for (const GpuCompletionCancellationView& cancellation :
         completion_cancellations) {
        (void)cancellation.PublishCancellation(
            reason, completion_batch
        );
    }
    PublishPayloadCompletionErrors(submits, prepared, reason, completion_batch);

    const QueryPublishBatch query_batch =
        QueryBackendAccess::BeginPublishBatch();
    for (const QueryCancellationView& cancellation :
         query_cancellations) {
        (void)cancellation.PublishCancellation(reason, query_batch);
    }
    PublishPayloadQueryErrors(submits, prepared, reason, query_batch);

    // Every sibling host state is terminal before synchronous Fence rejection.
    // Callback tickets remain retained until the notification phase below.
    RejectPayloadSignals(submits, prepared);

    // Query state publication is distinct from callback notification. Resolve
    // Present only after the complete group is terminal, then release Query
    // callbacks so they may synchronously observe or wait for that receipt.
    ResolveRejectedPresent(present);

    for (const GpuCompletionCancellationView& cancellation :
         completion_cancellations) {
        cancellation.NotifyCancellation(completion_batch);
        cancellation.NotifyPublishedCancellation();
    }
    NotifyPayloadCompletions(submits, prepared, completion_batch);

    for (const QueryCancellationView& cancellation :
         query_cancellations) {
        cancellation.NotifyCancellation(query_batch);
        cancellation.NotifyPublishedCancellation();
    }
    NotifyPayloadQueries(submits, prepared, query_batch);

    RHIExecutorDetail::FinalizeRejectedSubmissions(std::move(submits), reason);

    const size_t cleanup_callback_count =
        CleanupPreparedRejections(prepared, "[RHISubmission] rejected CommandList group");
    try {
        LOG_ERROR(
            "[RHISubmission] rejected {} CommandList source(s): {}; "
            "cleanup_callbacks={}",
            command_lists.size(),
            reason,
            cleanup_callback_count
        );
    } catch (...) {
    }
}

namespace {

void RejectRecordingSignalMetadata(
    const RHIRecordingSource& source,
    size_t                    transferred_signal_prefix
) noexcept {
    // The transferred prefix belongs to an immutable CmdSubmit, whose rejection
    // handles those signals. Reject only the remaining source-owned metadata so
    // transferred entries are not rejected twice and published metadata stays immutable.
    const auto& signal_fences = source.submit_metadata.signal_fences;
    for (size_t signal_index = std::min(transferred_signal_prefix, signal_fences.size());
         signal_index < signal_fences.size();
         ++signal_index) {
        const RHIRecordingFencePoint& point = signal_fences[signal_index];
        if (!point.fence.IsValid() || point.value == 0) {
            continue;
        }
        try {
            point.fence->Reject(point.value);
        } catch (...) {
        }
    }
}

} // namespace

void RHIExecutorDetail::FinalizeRejectedBackendBatch(RHISubmissionBatch&& batch, std::string_view reason) noexcept {
    RHIPresentRequest* present =
        batch.present.has_value() ? &*batch.present : nullptr;
    FinalizeRejectedSubmissions(
        std::move(batch.submits), reason, present
    );
}

void RHISubmissionDetail::FinalizeFailedRecordingSources(
    Array<RHIRecordingSource>&&                        sources,
    std::span<const RecordingWaiters>                  waiters,
    std::string_view                                   reason,
    Array<CommandList::RecordingRejectionPreparation>& rejection_preparations,
    Array<PreparedCommandListRejection>&               prepared,
    Array<CmdSubmit>                        materialized_submits,
    std::span<const size_t>                            metadata_signal_transfer_prefixes
) noexcept {
    // The graph has joined every producer and released all managed leases.
    // Detach every generation before publishing errors or invoking observers.
    const size_t source_count = sources.size();
    assert(waiters.size() == source_count);
    assert(rejection_preparations.size() >= source_count && prepared.size() >= source_count);
    size_t cleanup_callback_count = 0;
    for (size_t source_index = 0; source_index < sources.size();
         ++source_index) {
        RHIRecordingSource& source = sources[source_index];
        if (!source.command_list) {
            continue;
        }
        prepared[source_index].payload.emplace(
            source.command_list->PrepareRecordingRejectionDrain(
                std::move(
                    rejection_preparations[source_index]
                )
            )
        );
        cleanup_callback_count +=
            prepared[source_index].payload->callbacks.size();
    }

    // Publish every source-owned and already-materialized Future before
    // notifying any one of them. A callback from either half may therefore
    // synchronously wait on every sibling without depending on callback order.
    const GpuCompletionPublishBatch completion_batch =
        GpuCompletionBackendAccess::BeginPublishBatch();
    for (const auto& waiter : waiters) {
        (void)waiter.completion.PublishCancellation(
            reason, completion_batch
        );
    }
    PublishPayloadCompletionErrors(materialized_submits, prepared, reason, completion_batch);

    const QueryPublishBatch query_batch =
        QueryBackendAccess::BeginPublishBatch();
    for (const auto& waiter : waiters) {
        (void)waiter.query.PublishCancellation(
            reason, query_batch
        );
    }
    PublishPayloadQueryErrors(materialized_submits, prepared, reason, query_batch);

    // Batch phase B: every sibling has installed a fresh generation and every
    // host observation is terminal before synchronous Fence rejection. A
    // prefix may already be an immutable CmdSubmit; its signals remain owned
    // here and must be rejected before callback notification.
    for (size_t source_index = 0; source_index < sources.size(); ++source_index) {
        const size_t transferred_prefix =
            source_index < metadata_signal_transfer_prefixes.size() ?
                metadata_signal_transfer_prefixes[source_index] :
                0;
        RejectRecordingSignalMetadata(sources[source_index], transferred_prefix);
    }
    RejectPayloadSignals(materialized_submits, prepared);

    for (const auto& waiter : waiters) {
        waiter.completion.NotifyCancellation(
            completion_batch
        );
        waiter.completion.NotifyPublishedCancellation();
    }
    NotifyPayloadCompletions(materialized_submits, prepared, completion_batch);
    for (const auto& waiter : waiters) {
        waiter.query.NotifyCancellation(query_batch);
        waiter.query.NotifyPublishedCancellation();
    }
    NotifyPayloadQueries(materialized_submits, prepared, query_batch);

    for (CmdSubmit& entry : materialized_submits) {
        cleanup_callback_count += entry.callbacks.size();
        InvokeCallbacksNoThrow(
            entry.callbacks,
            "[RHISubmission] rejected materialized recording"
        );
        entry.callbacks.clear();
        entry.success_callbacks.clear();
    }
    CleanupPreparedRejections(prepared, "[RHISubmission] rejected recording");
    try {
        LOG_ERROR(
            "[RHISubmission] rejected {} completed recording source(s): {}; "
            "materialized_submits={} cleanup_callbacks={}",
            source_count,
            reason,
            materialized_submits.size(),
            cleanup_callback_count
        );
    } catch (...) {
    }
}

} // namespace Moer::Render
