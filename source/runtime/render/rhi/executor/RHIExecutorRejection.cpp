#include "rhi/executor/RHIExecutorInternal.h"

#include "log/LogSystem.h"

#include <algorithm>
#include <cassert>
#include <exception>
#include <utility>

namespace Moer::Render::RHIExecutorDetail {

namespace {
void PublishPayloadCompletionErrors(
    std::span<RHISubmissionRequest>         submits,
    std::span<PreparedCommandListRejection> prepared,
    std::string_view                        reason,
    GpuCompletionPublishBatch               batch
) noexcept {
    for (RHISubmissionRequest& entry : submits) {
        const GpuCompletionPublishBatch entry_batch =
            entry.submit.gpu_completion_publish_batch.Valid() ?
                entry.submit.gpu_completion_publish_batch :
                batch;
        entry.submit.PublishPendingGpuCompletionErrors(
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
    std::span<RHISubmissionRequest>         submits,
    std::span<PreparedCommandListRejection> prepared,
    std::string_view                        reason,
    QueryPublishBatch                       batch
) noexcept {
    for (RHISubmissionRequest& entry : submits) {
        const QueryPublishBatch entry_batch =
            entry.submit.query_publish_batch.Valid() ?
                entry.submit.query_publish_batch :
                batch;
        entry.submit.PublishPendingQueryErrors(reason, entry_batch);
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
    std::span<RHISubmissionRequest>         submits,
    std::span<PreparedCommandListRejection> prepared,
    GpuCompletionPublishBatch               batch
) noexcept {
    for (RHISubmissionRequest& entry : submits) {
        entry.submit.NotifyPendingGpuCompletions(
            entry.submit.gpu_completion_publish_batch.Valid() ?
                entry.submit.gpu_completion_publish_batch :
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
    std::span<RHISubmissionRequest>         submits,
    std::span<PreparedCommandListRejection> prepared,
    QueryPublishBatch                       batch
) noexcept {
    for (RHISubmissionRequest& entry : submits) {
        entry.submit.NotifyPendingQueries(
            entry.submit.query_publish_batch.Valid() ?
                entry.submit.query_publish_batch :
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
    std::span<RHISubmissionRequest>         submits,
    std::span<PreparedCommandListRejection> prepared
) noexcept {
    for (RHISubmissionRequest& entry : submits) {
        entry.submit.RejectPendingSignals();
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
            LOG_ERROR("[RHIExecutor] rejected Present receipt resolver threw");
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
void FinalizeRejectedSubmissions(
    Array<RHISubmissionRequest>&& submits,
    std::string_view              reason,
    RHIPresentRequest*            present
) noexcept {
    size_t callback_count         = 0;
    size_t success_callback_count = 0;
    size_t signal_count           = 0;
    for (const RHISubmissionRequest& entry : submits) {
        callback_count += entry.submit.callbacks.size();
        success_callback_count += entry.submit.success_callbacks.size();
        signal_count += entry.submit.signal_events.size();
    }

    try {
        LOG_ERROR(
            "[RHIExecutor] rejected {} frontend submit(s): {}; callbacks={} "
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

    for (RHISubmissionRequest& entry : submits) {
        InvokeCallbacksNoThrow(entry.submit.callbacks, "[RHIExecutor] rejected submit");
    }
}

// Value-owned CommandList batches are one frontend transaction just like
// asynchronously recorded source groups. If sealing one member fails, both
// already-materialized submits and the untouched suffix must become terminal
// before any Query or ordinary cleanup callback is allowed to run.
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

    FinalizeRejectedSubmissions(std::move(submits), reason);

    const size_t cleanup_callback_count =
        CleanupPreparedRejections(prepared, "[RHIExecutor] rejected CommandList group");
    try {
        LOG_ERROR(
            "[RHIExecutor] rejected {} CommandList source(s): {}; "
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

bool CanDrainRecordingSource(
    const RHIRecordingSource& source
) noexcept {
    if (!source.completion ||
        source.completion.Status() ==
            ERHIRecordingStatus::Pending) {
        return false;
    }
    if (source.commit &&
        source.commit.Status() ==
            ERHIRecordingStatus::Pending) {
        return false;
    }
    // The recording and optional commit gates are the synchronization handoff
    // for the producer-owned, non-atomic lease counter. Never inspect it while
    // either gate remains Pending: RenderGraph releases the lease immediately
    // before signaling its transaction gate.
    return !source.command_list ||
           !source.command_list->HasManagedRecordingLease();
}

bool PrepareNewlyDrainableSources(
    std::span<RHIRecordingSource>                         sources,
    std::span<CommandList::RecordingRejectionPreparation> rejection_preparations,
    std::span<PreparedCommandListRejection>               prepared,
    std::span<ERecordingRejectionState>                   rejection_states,
    size_t&                                               drained_source_count,
    size_t&                                               cleanup_callback_count
) noexcept {
    bool prepared_any = false;
    for (size_t source_index = 0;
         source_index < sources.size();
         ++source_index) {
        if (rejection_states[source_index] != ERecordingRejectionState::ProducerOwned) {
            continue;
        }
        RHIRecordingSource& source = sources[source_index];
        if (!CanDrainRecordingSource(source)) {
            continue;
        }

        rejection_states[source_index] = ERecordingRejectionState::SignalRejectionPending;
        ++drained_source_count;
        prepared_any = true;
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
    return prepared_any;
}

// Future cancellation is one transaction across the complete recording group.
// Completion/Query errors are published before any Fence rejection. A later
// pass notifies only sources whose ownership and signal rejection are complete.
// Mutable sources publish Error so Wait/Get remain bounded during shutdown,
// but defer callback notification until their CommandList is safely owned.
void PublishRecordingErrorsAndNotifyOwnedSources(
    Array<RHIRecordingSource>&                sources,
    std::string_view                          reason,
    std::span<const ERecordingRejectionState> rejection_states,
    std::span<PreparedCommandListRejection>   prepared
) noexcept {
    // Notification follows recorded rejection progress. Never resample producer
    // gates between signal rejection and callback notification.
    assert(rejection_states.size() == sources.size());

    const GpuCompletionPublishBatch completion_batch =
        GpuCompletionBackendAccess::BeginPublishBatch();
    for (RHIRecordingSource& source : sources) {
        (void)source.gpu_completion_cancellation.PublishCancellation(reason, completion_batch);
    }
    PublishPayloadCompletionErrors({}, prepared, reason, completion_batch);

    const QueryPublishBatch query_batch =
        QueryBackendAccess::BeginPublishBatch();
    for (RHIRecordingSource& source : sources) {
        (void)source.query_cancellation.PublishCancellation(
            reason, query_batch
        );
    }
    PublishPayloadQueryErrors({}, prepared, reason, query_batch);
    for (size_t source_index = 0; source_index < sources.size();
         ++source_index) {
        if (rejection_states[source_index] != ERecordingRejectionState::ProducerOwned) {
            sources[source_index].gpu_completion_cancellation.NotifyCancellation(
                completion_batch
            );
            sources[source_index].gpu_completion_cancellation.NotifyPublishedCancellation();
        }
    }
    NotifyPayloadCompletions({}, prepared, completion_batch);
    for (size_t source_index = 0; source_index < sources.size();
         ++source_index) {
        if (rejection_states[source_index] == ERecordingRejectionState::ProducerOwned) {
            continue;
        }
        sources[source_index].query_cancellation.NotifyCancellation(
            query_batch
        );
        sources[source_index].query_cancellation.NotifyPublishedCancellation();
    }
    NotifyPayloadQueries({}, prepared, query_batch);
}

} // namespace

void FinalizeRejectedBackendBatch(RHISubmissionBatch&& batch, std::string_view reason) noexcept {
    RHIPresentRequest* present =
        batch.present.has_value() ? &*batch.present : nullptr;
    FinalizeRejectedSubmissions(
        std::move(batch.submits), reason, present
    );
}

void FinalizeCancelledRecordingSources(
    Array<RHIRecordingSource>&& sources,
    std::string_view            reason,
    Array<CommandList::RecordingRejectionPreparation>&
                                         rejection_preparations,
    Array<PreparedCommandListRejection>& prepared,
    Array<ERecordingRejectionState>&     rejection_states
) noexcept {
    // A source protected by an incomplete recording gate must remain opaque:
    // even reading IsEmpty(), let alone draining callbacks, races its producer.
    // Once both gates are terminal and the managed lease is released, ordinary
    // callbacks still own CPU/resource cleanup even when shutdown cancels the
    // FIFO before the source can be materialized. Success-only callbacks must
    // never run because no GPU submission was published.
    assert(
        rejection_preparations.size() == sources.size() &&
        prepared.size() == sources.size() &&
        rejection_states.size() == sources.size()
    );
    std::fill(
        rejection_states.begin(),
        rejection_states.end(),
        ERecordingRejectionState::ProducerOwned
    );
    size_t drained_source_count   = 0;
    size_t cleanup_callback_count = 0;
    // Publish host Errors for the complete group before invoking any
    // Fence::Reject hook. Initially every rejection state is ProducerOwned, so
    // no callback is released. The fixed-point loop below discovers and detaches
    // drainable sources, while opaque sources remain callback-deferred.
    PublishRecordingErrorsAndNotifyOwnedSources(
        sources, reason, rejection_states, prepared
    );

    // Detach every newly drainable source before its metadata or
    // payload Fence rejection. A rejection hook may synchronously complete
    // another producer/commit gate; the next iteration detaches that newly
    // owned generation before touching any of its re-entrant observers.
    while (PrepareNewlyDrainableSources(
        sources, rejection_preparations, prepared, rejection_states, drained_source_count, cleanup_callback_count
    )) {
        for (size_t source_index = 0; source_index < sources.size(); ++source_index) {
            if (rejection_states[source_index] == ERecordingRejectionState::SignalRejectionPending) {
                RejectRecordingSignalMetadata(sources[source_index], 0);
            }
        }
        for (size_t source_index = 0;
             source_index < prepared.size();
             ++source_index) {
            if (rejection_states[source_index] != ERecordingRejectionState::SignalRejectionPending) {
                continue;
            }
            if (prepared[source_index].payload) {
                prepared[source_index].payload->RejectPendingSignals();
            }
            rejection_states[source_index] = ERecordingRejectionState::SignalRejectionComplete;
        }
    }

    // Sources still absent from the fixed point remain opaque and receive
    // Error publication without callback release.
    const size_t opaque_source_count =
        sources.size() - drained_source_count;
    PublishRecordingErrorsAndNotifyOwnedSources(
        sources, reason, rejection_states, prepared
    );
    CleanupPreparedRejections(prepared, "[RHIExecutor] cancelled recording");

    try {
        LOG_WARNING(
            "[RHIExecutor] rejected {} recording source(s): {}; "
            "terminal_sources={} opaque_sources={} cleanup_callbacks={}",
            sources.size(),
            reason,
            drained_source_count,
            opaque_source_count,
            cleanup_callback_count
        );
    } catch (...) {
    }
}

void FinalizeFailedRecordingSources(
    Array<RHIRecordingSource>&&                        sources,
    std::string_view                                   reason,
    Array<CommandList::RecordingRejectionPreparation>& rejection_preparations,
    Array<PreparedCommandListRejection>&               prepared,
    Array<ERecordingRejectionState>&                   rejection_states,
    Array<RHISubmissionRequest>                        materialized_submits,
    std::span<const size_t>                            metadata_signal_transfer_prefixes
) noexcept {
    // Reject normally follows terminal producer/commit gates and released
    // managed leases. Failed/partial CommandLists are then immutable and may be
    // destructively drained for their ordinary cleanup callbacks.
    // Detach every generation before publishing errors or invoking observers;
    // rejected payloads retain cleanup ownership and never reach a backend.
    const bool all_sources_drainable = std::all_of(
        sources.begin(),
        sources.end(),
        [](const RHIRecordingSource& source) {
            return CanDrainRecordingSource(source);
        }
    );
    if (!all_sources_drainable) {
        try {
            LOG_ERROR(
                "[RHIExecutor] failed recording group resolved before every producer became terminal"
            );
        } catch (...) {
        }
        // Materialization is entered only after the Executor work queue observes
        // every prerequisite terminal. Keep this invariant explicit: an
        // immutable prefix combined with an opaque producer cannot be safely
        // notified as one transaction.
        assert(materialized_submits.empty());
        FinalizeCancelledRecordingSources(
            std::move(sources),
            "failed recording group still has a mutable producer",
            rejection_preparations,
            prepared,
            rejection_states
        );
        if (!materialized_submits.empty()) {
            FinalizeRejectedSubmissions(
                std::move(materialized_submits),
                "failed recording group still has a mutable producer"
            );
        }
        return;
    }

    const size_t source_count = sources.size();
    assert(
        rejection_preparations.size() == sources.size() &&
        prepared.size() == sources.size() &&
        rejection_states.size() == sources.size()
    );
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
    for (RHIRecordingSource& source : sources) {
        (void)source.gpu_completion_cancellation.PublishCancellation(
            reason, completion_batch
        );
    }
    PublishPayloadCompletionErrors(materialized_submits, prepared, reason, completion_batch);

    const QueryPublishBatch query_batch =
        QueryBackendAccess::BeginPublishBatch();
    for (RHIRecordingSource& source : sources) {
        (void)source.query_cancellation.PublishCancellation(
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

    for (RHIRecordingSource& source : sources) {
        source.gpu_completion_cancellation.NotifyCancellation(
            completion_batch
        );
        source.gpu_completion_cancellation.NotifyPublishedCancellation();
    }
    NotifyPayloadCompletions(materialized_submits, prepared, completion_batch);
    for (RHIRecordingSource& source : sources) {
        source.query_cancellation.NotifyCancellation(query_batch);
        source.query_cancellation.NotifyPublishedCancellation();
    }
    NotifyPayloadQueries(materialized_submits, prepared, query_batch);

    for (RHISubmissionRequest& entry : materialized_submits) {
        cleanup_callback_count += entry.submit.callbacks.size();
        InvokeCallbacksNoThrow(
            entry.submit.callbacks,
            "[RHIExecutor] rejected materialized recording"
        );
        entry.submit.callbacks.clear();
        entry.submit.success_callbacks.clear();
    }
    CleanupPreparedRejections(prepared, "[RHIExecutor] rejected recording");
    try {
        LOG_ERROR(
            "[RHIExecutor] rejected {} completed recording source(s): {}; "
            "materialized_submits={} cleanup_callbacks={}",
            source_count,
            reason,
            materialized_submits.size(),
            cleanup_callback_count
        );
    } catch (...) {
    }
}

} // namespace Moer::Render::RHIExecutorDetail
