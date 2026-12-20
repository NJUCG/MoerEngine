#include "rhi/executor/RHIExecutorInternal.h"
#include "rhi/RHIThreadOwnership.h"

#include "rhi/executor/testing/RHIExecutorTestHooksInternal.h"

#include <algorithm>
#include <exception>
#include <stdexcept>
#include <utility>

namespace Moer::Render {
using namespace RHIExecutorDetail;
namespace {

struct RecordingSourcePayload {
    Array<RHIRecordingSource> sources{};
    Array<CommandList::RecordingRejectionPreparation>
        rejection_preparations{};
    Array<PreparedCommandListRejection> prepared_rejections{};
};

void ApplyRecordingExecutionMetadata(
    CmdSubmit&                        submit,
    const RHIRecordingSubmitMetadata& metadata
) {
    if (metadata.debug_label) {
        submit.DebugLabel(*metadata.debug_label, metadata.debug_label_color);
    }
    if (metadata.profiling_phase) {
        submit.SetProfilingPhase(*metadata.profiling_phase);
    }
    if (metadata.translate_execution_class) {
        // SerialControl is a scheduling floor. Graph-declared
        // sources also carry it on the CommandList, so a
        // publisher may add a stronger metadata policy but
        // cannot weaken the immutable source frontier.
        if (submit.translate_execution_class !=
                ERHITranslateExecutionClass::SerialControl ||
            *metadata.translate_execution_class ==
                ERHITranslateExecutionClass::SerialControl) {
            submit.SetTranslateExecutionClass(
                *metadata.translate_execution_class
            );
        }
    }
    submit.async_queue_scope = metadata.async_queue_scope;
}

void AppendRecordingFenceEvents(
    CmdSubmit&                        submit,
    const RHIRecordingSubmitMetadata& metadata,
    size_t&                           transferred_signal_count
) {
    if (metadata.wait_fences.empty() && metadata.signal_fences.empty()) { return; }
    auto sync_keepalive = std::make_shared<Array<FenceRef>>();
    sync_keepalive->reserve(
        metadata.wait_fences.size() +
        metadata.signal_fences.size()
    );
    submit.wait_events.reserve(
        submit.wait_events.size() +
        metadata.wait_fences.size()
    );
    submit.signal_events.reserve(
        submit.signal_events.size() +
        metadata.signal_fences.size()
    );
    submit.signal_rejection_keepalives.reserve(
        submit.signal_rejection_keepalives.size() +
        metadata.signal_fences.size()
    );
    submit.callbacks.reserve(
        submit.callbacks.size() + 1
    );
    for (const RHIRecordingFencePoint& point :
         metadata.wait_fences) {
        if (!point.fence.IsValid() || point.value == 0) {
            throw std::invalid_argument(
                "recording wait fence point is invalid"
            );
        }
        submit.wait_events.emplace_back(
            uint64(point.fence.Get()), point.value
        );
        sync_keepalive->emplace_back(point.fence);
    }
    for (const RHIRecordingFencePoint& point :
         metadata.signal_fences) {
        if (!point.fence.IsValid() || point.value == 0) {
            throw std::invalid_argument(
                "recording signal fence point is invalid"
            );
        }
        submit.signal_rejection_keepalives.emplace_back(
            point.fence
        );
        sync_keepalive->emplace_back(point.fence);
        submit.signal_events.emplace_back(
            uint64(point.fence.Get()), point.value
        );
        ++transferred_signal_count;
    }
    if (!sync_keepalive->empty()) {
        // CmdSubmit callbacks are retained by the native
        // completion packet on success and rejection alike.
        submit.callbacks.emplace_back([sync_keepalive] {});
    }
}

void ValidateRecordedSources(const Array<RHIRecordingSource>& sources) {
    for (const RHIRecordingSource& source : sources) {
        const EQueueType queue =
            source.command_list->GetQueueType();
        if (!IsSubmissionQueue(queue)) {
            throw std::runtime_error(
                "recorded source changed to an invalid queue"
            );
        }
        if (source.command_list->HasOpenQueries()) {
            throw std::logic_error(
                "recorded source contains an unclosed query"
            );
        }
    }
}

// The producer seals all sources together. On failure the partial prefix and
// remaining lists are rejected in a single notification transaction.
std::optional<Array<CmdSubmit>> MaterializeRecordingSources(RecordingSourcePayload& payload) {
    Array<CmdSubmit> submits{};
    Array<size_t>               materialized_source_indices{};
    Array<size_t>               metadata_signal_transfer_prefixes{};
    try {
        submits.reserve(payload.sources.size());
        materialized_source_indices.reserve(
            payload.sources.size()
        );
        metadata_signal_transfer_prefixes.resize(
            payload.sources.size(), size_t{0}
        );
        // Validate the entire immutable group before transferring the
        // first source. An unclosed query must not run rejection
        // callbacks while a later source in the transaction is still
        // Pending.
        ValidateRecordedSources(payload.sources);

        // First seal every source. Only after the whole recording
        // group owns immutable CmdSubmit payloads may metadata be
        // applied. If a later metadata copy fails, the existing
        // frontend rejection path can then terminalize callbacks and
        // rollback payload for the complete materialized group.
        for (size_t source_index = 0; source_index < payload.sources.size();
             ++source_index) {
            RHIRecordingSource& source = payload.sources[source_index];
            const bool          metadata_queue_work =
                !source.submit_metadata.wait_fences.empty() ||
                !source.submit_metadata.signal_fences.empty();
            if (source.command_list->IsEmpty() && !metadata_queue_work) {
                continue;
            }
            submits.emplace_back(source.command_list->FinishRecording());
            materialized_source_indices.emplace_back(source_index);
        }

        for (size_t submit_index = 0; submit_index < submits.size(); ++submit_index) {
            RHIRecordingSource& source =
                payload.sources[materialized_source_indices[submit_index]];
            ApplyRecordingExecutionMetadata(submits[submit_index], source.submit_metadata);
            AppendRecordingFenceEvents(
                submits[submit_index],
                source.submit_metadata,
                metadata_signal_transfer_prefixes[materialized_source_indices[submit_index]]
            );
        }
    } catch (...) {
        FinalizeFailedRecordingSources(
            std::move(payload.sources),
            "recording source finalization failed",
            payload.rejection_preparations,
            payload.prepared_rejections,
            std::move(submits),
            metadata_signal_transfer_prefixes
        );
        ReportExecutorFailure("RHIRecordingBatch::Publish", "source materialization", std::current_exception());
        return std::nullopt;
    }

    return submits;
}

// Owns the existing direct-submit scratch arrays until sealing succeeds or
// the complete group is rejected. No work is published during preparation.
struct DirectSubmissionPreparation {
    Array<CmdSubmit>          submits{};
    Array<GpuCompletionCancellationView> completion_cancellations{};
    Array<QueryCancellationView>         query_cancellations{};
    Array<CommandList::RecordingRejectionPreparation>
                                        rejection_preparations{};
    Array<PreparedCommandListRejection> prepared_rejections{};
    Array<size_t>                       materialized_source_indices{};

    void Prepare(Array<CommandList>& command_lists) {
        submits.reserve(command_lists.size());
        completion_cancellations.reserve(command_lists.size());
        query_cancellations.reserve(command_lists.size());
        materialized_source_indices.reserve(command_lists.size());
        rejection_preparations.resize(command_lists.size());
        prepared_rejections.resize(command_lists.size());
        for (CommandList& command_list : command_lists) {
            completion_cancellations.emplace_back(
                command_list.GetGpuCompletionCancellationView()
            );
            query_cancellations.emplace_back(
                command_list.GetQueryCancellationView()
            );
        }
    }

    void SealCommandLists(Array<CommandList>& command_lists) {
        for (size_t source_index = 0;
             source_index < command_lists.size();
             ++source_index) {
            CommandList& command_list = command_lists[source_index];
            if (command_list.IsEmpty()) {
                continue;
            }
            InvokeDirectCommandListMaterializationOverrideForTesting(
                source_index
            );
            submits.emplace_back(command_list.FinishRecording());
            materialized_source_indices.emplace_back(source_index);
        }
    }

    void Reject(
        Array<CommandList>& command_lists,
        RHIPresentRequest*  present,
        std::string_view    reason
    ) noexcept {
        FinalizeRejectedCommandListGroup(
            command_lists,
            completion_cancellations,
            query_cancellations,
            rejection_preparations,
            prepared_rejections,
            materialized_source_indices,
            std::move(submits),
            present,
            reason
        );
    }
};

} // namespace

void RHIExecutor::Submit(
    Array<CommandList>&& command_lists,
    ERHIExecSubmitFlags  flags,
    RHIPresentRequest*   present
) {
    // A managed recording lease is an exclusive mutable-owner capability.
    // There is no cooperative cancellation handoff in this direct value-owned
    // API, so rejection cannot safely inspect, drain, or notify that
    // generation. Fail before capturing views or mutating any sibling; the
    // caller may release the lease and retry the intact transaction.
    if (std::any_of(
            command_lists.begin(),
            command_lists.end(),
            [](const CommandList& command_list) {
                return command_list.HasManagedRecordingLease();
            }
        )) {
        throw std::logic_error(
            "RHIExecutor::Submit cannot consume a CommandList group while a managed recording lease is active"
        );
    }

    DirectSubmissionPreparation preparation{};
    try {
        preparation.Prepare(command_lists);
    } catch (...) {
        // The entire caller-owned group is still intact.
        ReportExecutorFailure("Submit", "CommandList group preparation", std::current_exception());
        throw;
    }

    const bool group_valid = std::all_of(
        command_lists.begin(), command_lists.end(), [](const CommandList& command_list) {
            return IsSubmissionQueue(command_list.GetQueueType()) && !command_list.HasOpenQueries();
        }
    );
    if (!group_valid) {
        preparation.Reject(command_lists, present, "CommandList group contains an invalid queue or open query");
        return;
    }

    try {
        preparation.SealCommandLists(command_lists);
    } catch (...) {
        ReportExecutorFailure("Submit", "CommandList group materialization", std::current_exception());
        preparation.Reject(command_lists, present, "CommandList group materialization failed");
        return;
    }
    Submit(std::move(preparation.submits), flags, present);
}

// The registry never owns a CommandList or takes a position in the submission
// queue. Sync observes producers already active at its call boundary.
struct RHIRecordingObservers {
    struct Waiters {
        GpuCompletionCancellationView completion;
        QueryCancellationView query;
    };
    std::mutex mutex;
    RHIRecordingGateRef joined = RHIRecordingGate::Create();
    Array<Waiters> waiters;
    bool cancelled = false;

    void Cancel() noexcept {
        std::lock_guard lock(mutex);
        if (joined->IsComplete()) return;
        cancelled = true;
        const auto completions = GpuCompletionBackendAccess::BeginPublishBatch();
        const auto queries = QueryBackendAccess::BeginPublishBatch();
        for (const auto& waiter : waiters) {
            (void)waiter.completion.PublishCancellation("recording cancelled by shutdown", completions);
            (void)waiter.query.PublishCancellation("recording cancelled by shutdown", queries);
        }
        joined->Fail();
    }
};

void RHIExecutor::JoinOpenRecordings() {
    Array<RHIRecordingGateRef> joins;
    {
        std::lock_guard lock(submit_mutex);
        for (auto& weak : open_recordings) {
            if (auto observers = weak.lock()) joins.push_back(observers->joined);
        }
    }
    for (const auto& joined : joins) (void)joined->Wait();
}

void RHIExecutor::CancelOpenRecordings() noexcept {
    Array<std::weak_ptr<RHIRecordingObservers>> pending;
    {
        std::lock_guard lock(submit_mutex);
        pending.swap(open_recordings);
    }
    for (auto& weak : pending) {
        if (auto observers = weak.lock()) observers->Cancel();
    }
}

struct RHIRecordingBatch::Impl {
    std::shared_ptr<RHIRecordingObservers> observers = std::make_shared<RHIRecordingObservers>();
    RecordingSourcePayload        payload;

    ~Impl() {
        if (!payload.sources.empty()) {
            RHIThreadRoleScope owner(ERHIThreadRole::RecordWorker);
            FinalizeFailedRecordingSources(
                std::move(payload.sources), "graph recording abandoned",
                payload.rejection_preparations, payload.prepared_rejections
            );
        }
        if (!observers->joined->IsComplete()) observers->joined->Fail();
    }
};

RHIRecordingBatch::RHIRecordingBatch() : impl(std::make_unique<Impl>()) {
    auto& executor = RHIExecutor::Get();
    std::lock_guard lock(executor.submit_mutex);
    if (executor.lifecycle_state != RHIExecutor::ELifecycleState::Running) {
        throw std::runtime_error("cannot start graph recording on a stopped executor");
    }
    std::erase_if(executor.open_recordings, [](const auto& entry) { return entry.expired(); });
    executor.open_recordings.emplace_back(impl->observers);
}
RHIRecordingBatch::~RHIRecordingBatch() = default;

void RHIRecordingBatch::AddSources(Array<RHIRecordingSource>&& sources) {
    if (!impl) { throw std::logic_error("recording batch already published"); }
    auto& payload = impl->payload;
    auto& observers = *impl->observers;
    for (auto& source : sources) {
        if (!source.command_list || !IsSubmissionQueue(source.command_list->GetQueueType())) {
            throw std::invalid_argument("invalid graph recording source");
        }
        source.gpu_completion_cancellation = source.command_list->GetGpuCompletionCancellationView();
        source.query_cancellation = source.command_list->GetQueryCancellationView();
    }

    // Allocate rejection scratch before handing the first list to a producer.
    const auto total = payload.sources.size() + sources.size();
    payload.sources.reserve(total);
    payload.rejection_preparations.resize(total);
    payload.prepared_rejections.resize(total);
    std::lock_guard lock(observers.mutex);
    if (observers.cancelled) { throw std::runtime_error("recording cancelled by shutdown"); }
    observers.waiters.reserve(total);
    for (auto& source : sources) {
        observers.waiters.push_back({source.gpu_completion_cancellation, source.query_cancellation});
        payload.sources.emplace_back(std::move(source));
    }
}

bool RHIRecordingBatch::Publish() {
    if (!impl) { throw std::logic_error("recording batch already published"); }
    for (const auto& source : impl->payload.sources) {
        if (source.command_list->HasManagedRecordingLease() ||
            (source.completion && !source.completion.IsComplete()) ||
            (source.commit && !source.commit.IsComplete())) {
            throw std::logic_error("recording batch still has an active producer");
        }
    }
    auto owner = std::move(impl);
    for (const auto& source : owner->payload.sources) {
        if ((source.completion && source.completion.Status() == ERHIRecordingStatus::Failed) ||
            (source.commit && source.commit.Status() == ERHIRecordingStatus::Failed)) {
            return false;
        }
    }
    auto& observers = *owner->observers;
    {
        std::lock_guard lock(observers.mutex);
        if (observers.cancelled) { return false; }
    }

    RHIThreadRoleScope recording_owner(ERHIThreadRole::RecordWorker);
    auto submits = MaterializeRecordingSources(owner->payload);
    owner->payload.sources.clear(); // Failure already drained the whole group.
    if (!submits) { return false; }

    {
        std::lock_guard lock(observers.mutex);
        if (!observers.cancelled) {
            // CancelOpenRecordings takes the same lock before the work queue
            // can stop. No producer from an earlier device can enter a new one.
            RHIExecutor::Get().Submit(std::move(*submits), ERHIExecSubmitFlags::None);
            return observers.joined->Signal();
        }
    }
    FinalizeRejectedSubmissions(std::move(*submits), "shutdown during graph publication");
    return false;
}

} // namespace Moer::Render
