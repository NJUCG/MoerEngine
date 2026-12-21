#include "rhi/RHICommandSubmissionInternal.h"
#include "rhi/executor/RHIExecutorInternal.h"
#include "rhi/RHIThreadOwnership.h"

#include "rhi/executor/testing/RHIExecutorTestHooksInternal.h"

#include <algorithm>
#include <exception>
#include <stdexcept>
#include <utility>

namespace Moer::Render {
using namespace RHIExecutorDetail;
using namespace RHISubmissionDetail;

std::shared_ptr<RHIRecordingGate> RHIRecordingGate::Create(bool initially_complete) {
    return std::shared_ptr<RHIRecordingGate>(new RHIRecordingGate(initially_complete));
}

bool RHIRecordingGate::Signal() noexcept {
    return Complete(ERHIRecordingStatus::Succeeded);
}

bool RHIRecordingGate::Fail() noexcept {
    return Complete(ERHIRecordingStatus::Failed);
}

bool RHIRecordingGate::Complete(ERHIRecordingStatus _status) noexcept {
    assert(_status != ERHIRecordingStatus::Pending);
    {
        std::lock_guard lock(mutex);
        if (status != ERHIRecordingStatus::Pending) {
            return false;
        }
        status = _status;
    }
    cv.notify_all();
    return true;
}

bool RHIRecordingGate::IsComplete() const noexcept {
    return Status() != ERHIRecordingStatus::Pending;
}

ERHIRecordingStatus RHIRecordingGate::Status() const noexcept {
    std::lock_guard lock(mutex);
    return status;
}

ERHIRecordingStatus RHIRecordingGate::Wait() const noexcept {
    std::unique_lock lock(mutex);
    cv.wait(lock, [this] {
        return status != ERHIRecordingStatus::Pending;
    });
    return status;
}

// The registry never owns a CommandList or takes a position in the submission
// queue. Sync observes producers already active at its call boundary.
struct RHIRecordingObservers {
    std::mutex mutex;
    std::shared_ptr<const RHISubmissionProducer> registration;
    RHIRecordingGateRef joined = RHIRecordingGate::Create();
    Array<RecordingWaiters> waiters;
    bool cancelled = false;

    // Reserved before dispatch so the producer can drain all generations on
    // failure without allocating. Sync and shutdown never access this storage.
    Array<CommandList::RecordingRejectionPreparation> rejection_preparations;
    Array<PreparedCommandListRejection> prepared_rejections;

    ~RHIRecordingObservers() {
        if (!joined->IsComplete()) joined->Fail();
    }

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

namespace {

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
std::optional<Array<CmdSubmit>> MaterializeRecordingSources(
    Array<RHIRecordingSource>& sources, RHIRecordingObservers& observers
) {
    Array<CmdSubmit> submits{};
    Array<size_t>               materialized_source_indices{};
    Array<size_t>               metadata_signal_transfer_prefixes{};
    try {
        submits.reserve(sources.size());
        materialized_source_indices.reserve(
            sources.size()
        );
        metadata_signal_transfer_prefixes.resize(
            sources.size(), size_t{0}
        );
        // Validate the entire immutable group before transferring the
        // first source. An unclosed query must not run rejection
        // callbacks while a later source in the transaction is still
        // Pending.
        ValidateRecordedSources(sources);

        // First seal every source. Only after the whole recording
        // group owns immutable CmdSubmit payloads may metadata be
        // applied. If a later metadata copy fails, the existing
        // frontend rejection path can then terminalize callbacks and
        // rollback payload for the complete materialized group.
        for (size_t source_index = 0; source_index < sources.size();
             ++source_index) {
            RHIRecordingSource& source = sources[source_index];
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
                sources[materialized_source_indices[submit_index]];
            ApplyRecordingExecutionMetadata(submits[submit_index], source.submit_metadata);
            AppendRecordingFenceEvents(
                submits[submit_index],
                source.submit_metadata,
                metadata_signal_transfer_prefixes[materialized_source_indices[submit_index]]
            );
        }
    } catch (...) {
        FinalizeFailedRecordingSources(
            std::move(sources), observers.waiters,
            "recording source finalization failed",
            observers.rejection_preparations,
            observers.prepared_rejections,
            std::move(submits),
            metadata_signal_transfer_prefixes
        );
        ReportExecutorFailure("SubmitRecorded", "source materialization", std::current_exception());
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

void SubmitCommandLists(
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
            "SubmitCommandLists cannot consume a CommandList group while a managed recording lease is active"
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
    RHIExecutor::Get().Submit(std::move(preparation.submits), flags, present);
}

void ObserveRecording(RHIRecordingObserverRef& observers, std::span<const RHIRecordingSource> sources) {
    for (const auto& source : sources) {
        if (!source.command_list || !IsSubmissionQueue(source.command_list->GetQueueType())) {
            throw std::invalid_argument("invalid graph recording source");
        }
    }
    if (!observers) {
        auto entry = std::make_shared<RHIRecordingObservers>();
        // Sync retains only the event. Holding the owner here would prevent
        // an abandoned producer from waking waiters in its destructor.
        entry->registration = std::make_shared<RHISubmissionProducer>(
            [gate = entry->joined] { (void)gate->Wait(); },
            [weak = std::weak_ptr(entry)] {
                if (auto owner = weak.lock()) owner->Cancel();
            }
        );
        RHIExecutor::Get().TrackProducer(entry->registration);
        observers = std::move(entry);
    }

    std::lock_guard lock(observers->mutex);
    if (observers->cancelled) throw std::runtime_error("recording cancelled by shutdown");
    const size_t total = observers->waiters.size() + sources.size();
    observers->rejection_preparations.resize(total);
    observers->prepared_rejections.resize(total);
    observers->waiters.reserve(total);
    for (const auto& source : sources) {
        observers->waiters.push_back({
            source.command_list->GetGpuCompletionCancellationView(),
            source.command_list->GetQueryCancellationView()
        });
    }
}

void DiscardRecording(RHIRecordingObserverRef& observers, Array<RHIRecordingSource>& sources) noexcept {
    if (!observers) return;
    RHIThreadRoleScope owner(ERHIThreadRole::RecordWorker);
    if (!sources.empty()) {
        FinalizeFailedRecordingSources(
            std::move(sources), observers->waiters, "graph recording abandoned",
            observers->rejection_preparations, observers->prepared_rejections
        );
        sources.clear();
    }
    observers->joined->Fail();
    observers.reset();
}

bool SubmitRecorded(RHIRecordingObserverRef& observers, Array<RHIRecordingSource>& sources) {
    if (!observers || sources.size() != observers->waiters.size()) {
        throw std::logic_error("recorded sources do not match the observed group");
    }
    bool failed = false;
    for (const auto& source : sources) {
        if (source.command_list->HasManagedRecordingLease() ||
            (source.completion && !source.completion.IsComplete()) ||
            (source.commit && !source.commit.IsComplete())) {
            throw std::logic_error("recorded source still has an active producer");
        }
        failed |= (source.completion && source.completion.Status() == ERHIRecordingStatus::Failed) ||
                  (source.commit && source.commit.Status() == ERHIRecordingStatus::Failed);
    }
    {
        std::lock_guard lock(observers->mutex);
        failed |= observers->cancelled;
    }
    if (failed) {
        DiscardRecording(observers, sources);
        return false;
    }

    RHIThreadRoleScope recording_owner(ERHIThreadRole::RecordWorker);
    auto entry = std::move(observers);
    auto submits = MaterializeRecordingSources(sources, *entry);
    sources.clear(); // Failure already drained the whole group.
    if (!submits) {
        entry->joined->Fail();
        return false;
    }
    {
        std::lock_guard lock(entry->mutex);
        if (!entry->cancelled) {
            // Shutdown takes the same lock before the queue can stop. Work
            // recorded on an earlier device cannot enter a new one.
            RHIExecutor::Get().Submit(std::move(*submits), ERHIExecSubmitFlags::None);
            return entry->joined->Signal();
        }
    }
    FinalizeRejectedSubmissions(std::move(*submits), "shutdown during graph publication");
    return false;
}

} // namespace Moer::Render
