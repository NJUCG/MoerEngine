#include "rhi/executor/RHIExecutorInternal.h"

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
    Array<PreparedCommandListRejection>
                                    prepared_rejections{};
    Array<ERecordingRejectionState> rejection_states{};
    ERHIExecSubmitFlags             flags{ERHIExecSubmitFlags::FlushGPU};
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

// An engaged result, including an empty array, continues to submission. nullopt
// means rejection has been handled and callers must not repeat cleanup; it does
// not guarantee that every producer has stopped.
std::optional<Array<RHISubmissionRequest>> MaterializeRecordingSources(RecordingSourcePayload& payload) {
    Array<RHISubmissionRequest> submits{};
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
            const EQueueType    queue  = source.command_list->GetQueueType();
            const bool          metadata_queue_work =
                !source.submit_metadata.wait_fences.empty() ||
                !source.submit_metadata.signal_fences.empty();
            if (source.command_list->IsEmpty() && !metadata_queue_work) {
                continue;
            }
            submits.emplace_back(queue, source.command_list->FinishRecording());
            materialized_source_indices.emplace_back(source_index);
        }

        for (size_t submit_index = 0; submit_index < submits.size(); ++submit_index) {
            RHIRecordingSource& source =
                payload.sources[materialized_source_indices[submit_index]];
            ApplyRecordingExecutionMetadata(submits[submit_index].submit, source.submit_metadata);
            AppendRecordingFenceEvents(
                submits[submit_index].submit,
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
            payload.rejection_states,
            std::move(submits),
            metadata_signal_transfer_prefixes
        );
        ReportExecutorFailure("SubmitRecording", "source materialization", std::current_exception());
        return std::nullopt;
    }

    payload.sources.clear();
    return std::move(submits);
}

// An engaged result, including an empty array, continues to submission. nullopt
// means rejection/cancellation has been handled and callers must not repeat
// cleanup; producers may still own sources that could not be drained.
std::optional<Array<RHISubmissionRequest>> PrepareRecordingSubmissionRequests(
    RecordingSourcePayload& payload,
    ERHIExecutorWorkAction  action
) {
    if (action == ERHIExecutorWorkAction::Cancel) {
        FinalizeCancelledRecordingSources(
            std::move(payload.sources), "completion gate cancelled during shutdown", payload.rejection_preparations, payload.prepared_rejections, payload.rejection_states
        );
        return std::nullopt;
    }
    if (action == ERHIExecutorWorkAction::Reject) {
        FinalizeFailedRecordingSources(
            std::move(payload.sources), "recording completion gate failed", payload.rejection_preparations, payload.prepared_rejections, payload.rejection_states
        );
        return std::nullopt;
    }
    return MaterializeRecordingSources(payload);
}

// Owns the existing direct-submit scratch arrays until sealing succeeds or
// the complete group is rejected. No work is published during preparation.
struct DirectSubmissionPreparation {
    Array<RHISubmissionRequest>          submits{};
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
            const EQueueType queue = command_list.GetQueueType();
            submits.emplace_back(queue, command_list.FinishRecording());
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

void RHIExecutor::SubmitRecording(
    SharedPtr<CommandList> command_list,
    RHIRecordingGateRef    completion,
    ERHIExecSubmitFlags    flags
) {
    Array<SharedPtr<CommandList>> command_lists{};
    command_lists.emplace_back(std::move(command_list));
    SubmitRecording(std::move(command_lists), std::move(completion), flags);
}

void RHIExecutor::SubmitRecording(
    Array<SharedPtr<CommandList>>&& command_lists,
    RHIRecordingGateRef             batch_completion,
    ERHIExecSubmitFlags             flags
) {
    Array<RHIRecordingSource> sources{};
    sources.reserve(command_lists.size());
    for (SharedPtr<CommandList>& command_list : command_lists) {
        if (!command_list) {
            continue;
        }
        sources.emplace_back(RHIRecordingSource{
            .command_list = std::move(command_list),
            .completion   = batch_completion,
        });
    }
    SubmitRecording(std::move(sources), flags);
}

std::vector<RHIRecordingGateRef> RHIExecutor::CollectRecordingPrerequisites(
    const Array<RHIRecordingSource>& sources
) {
    std::vector<RHIRecordingGateRef> prerequisites{};
    prerequisites.reserve(sources.size() * 2);
    for (const RHIRecordingSource& source : sources) {
        prerequisites.emplace_back(source.completion.gate);
        if (source.commit &&
            std::find(
                prerequisites.begin(),
                prerequisites.end(),
                source.commit.gate
            ) == prerequisites.end()) {
            prerequisites.emplace_back(source.commit.gate);
        }
    }

    return prerequisites;
}

void RHIExecutor::SubmitRecording(
    Array<RHIRecordingSource>&& sources,
    ERHIExecSubmitFlags         flags
) {
    std::erase_if(sources, [](const RHIRecordingSource& source) {
        return !source.command_list;
    });

    for (RHIRecordingSource& source : sources) {
        // Publication seals the current CommandList generation. Never trust a
        // caller-supplied valid view: it may belong to an earlier FinishRecording() and
        // would leave the actual producer generation Pending on shutdown.
        source.gpu_completion_cancellation =
            source.command_list->GetGpuCompletionCancellationView();
        source.query_cancellation =
            source.command_list->GetQueryCancellationView();
    }

    if (sources.empty()) {
        Array<RHISubmissionRequest> submits{};
        Submit(std::move(submits), flags, nullptr);
        return;
    }

    Array<CommandList::RecordingRejectionPreparation>
                                        rejection_preparations{};
    Array<PreparedCommandListRejection> prepared_rejections{};
    Array<ERecordingRejectionState>     rejection_states{};
    rejection_preparations.resize(sources.size());
    prepared_rejections.resize(sources.size());
    rejection_states.resize(sources.size(), ERecordingRejectionState::ProducerOwned);

    const bool sources_valid = std::all_of(
        sources.begin(),
        sources.end(),
        [](const RHIRecordingSource& source) {
            return source.completion &&
                   IsSubmissionQueue(source.command_list->GetQueueType());
        }
    );
    if (!sources_valid) {
        FinalizeCancelledRecordingSources(
            std::move(sources),
            "missing completion gate or invalid queue",
            rejection_preparations,
            prepared_rejections,
            rejection_states
        );
        return;
    }

    std::vector<RHIRecordingGateRef> prerequisites = CollectRecordingPrerequisites(sources);

    auto payload     = std::make_shared<RecordingSourcePayload>();
    payload->sources = std::move(sources);
    payload->rejection_preparations =
        std::move(rejection_preparations);
    payload->prepared_rejections =
        std::move(prepared_rejections);
    payload->rejection_states =
        std::move(rejection_states);
    payload->flags = flags;

    try {
        RHIExecutorWork work{
            .prerequisites = std::move(prerequisites),
            .callback      = [this, payload](ERHIExecutorWorkAction action) {
                auto submits = PrepareRecordingSubmissionRequests(*payload, action);
                if (!submits) {
                    return;
                }
                ProcessSubmissionRequests(std::move(*submits), payload->flags, nullptr);
            },
        };
        work_queue.Enqueue(std::move(work));
    } catch (...) {
        // Work construction/queue admission is still part of preparation.
        // No producer generation has been inspected or sealed, so restore the
        // exact source transaction to the caller and propagate the failure.
        sources = std::move(payload->sources);
        throw;
    }
}

} // namespace Moer::Render
