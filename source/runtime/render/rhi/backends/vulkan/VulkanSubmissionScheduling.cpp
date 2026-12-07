#include "VulkanSubmissionExecutor.h"
#include "VulkanSubmissionMaterialization.h"
#include "VulkanTimeline.h"

#include "VulkanCommandRecorder.h"
#include "VulkanDevice.h"
#include "VulkanQueue.h"
#include "log/LogSystem.h"
#include "misc/RAII.h"
#include "platform/Platform.h"
#include "profile/ProfileScope.h"
#include "rhi/RHI.h"
#include "rhi/RHISubmissionPipelinePolicy.h"
#include "rhi/RHIThreadOwnership.h"
#include "taskgraph/TaskGraph.h"
#if MOER_VULKAN_TEST_SUPPORT
#include "vulkan/VulkanSubmissionTestHooksInternal.h"
#endif
#include "VulkanTranslateWaveScheduler.h"

#include <algorithm>
#include <cassert>
#include <latch>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>

#include "VulkanSubmissionExecutorInternal.h"

namespace Moer::Render {
using namespace VulkanSubmissionDetail;
using namespace VulkanSubmissionInternal;

void VulkanSubmissionExecutor::ExecutePipelineSource(
    const std::shared_ptr<BatchExecution>& batch,
    size_t                                 source_index
) noexcept {
    auto finish_work = OnScopeExit([&]() noexcept {
        batch->FinishWork();
    });

    if (source_index >= batch->sources.size()) {
        LatchHardFailure(
            SubmissionPosition{batch->sequence, source_index},
            static_cast<int32>(VK_ERROR_UNKNOWN)
        );
        return;
    }

    SubmissionSource& slot = batch->sources[source_index];
    auto              reject_packet =
        [&](VkResult         result,
            bool             recoverable,
            std::string_view reason) noexcept {
            if (result == VK_SUCCESS) {
                result = VK_ERROR_UNKNOWN;
            }
            {
                batch->PublishSuffixRejection(
                    source_index,
                    static_cast<int32>(result),
                    recoverable,
                    reason
                );
            }
            if (slot.recorded.has_value()) {
                RejectRecordedSourceForRuntime(
                    std::move(*slot.recorded),
                    result,
                    recoverable
                );
                slot.recorded.reset();
            }
        };

    int32 hard_result = static_cast<int32>(VK_ERROR_UNKNOWN);
    if (IsHardFailureAtOrBefore(
            SubmissionPosition{batch->sequence, source_index},
            &hard_result
        )) {
        reject_packet(
            static_cast<VkResult>(hard_result),
            false,
            "Vulkan pipeline source was rejected after a hard failure"
        );
        return;
    }
    if (auto failure = batch->ReadFailure(source_index)) {
        reject_packet(
            failure->outcome.result,
            failure->IsRecoverableRejection(),
            failure->IsRecoverableRejection() ?
                "Vulkan pipeline source was rejected by a dependency" :
                "Vulkan pipeline source was rejected after a hard failure"
        );
        return;
    }

    if (!slot.recorded.has_value()) {
        {
            batch->PublishSuffixRejection(
                source_index,
                static_cast<int32>(VK_ERROR_UNKNOWN),
                false,
                "Vulkan pipeline source lost its recorded packet"
            );
        }
        LatchHardFailure(
            SubmissionPosition{batch->sequence, source_index + 1},
            static_cast<int32>(VK_ERROR_UNKNOWN)
        );
        batch->PublishFailure(
            source_index + 1,
            static_cast<int32>(VK_ERROR_UNKNOWN),
            false
        );
        ResetStreamScope();
        return;
    }
    try {
        PrepareStreamSubmit(slot.recorded->submit, slot.queue_type);
    } catch (...) {
        ReportRequestFailure(
            ERequestKind::Submit,
            VulkanSubmissionDetail::EWorkerRequestFailurePhase::Process,
            std::current_exception()
        );
        reject_packet(
            VK_ERROR_UNKNOWN,
            false,
            "Vulkan pipeline source preparation failed"
        );
        batch->PublishFailure(
            source_index + 1,
            static_cast<int32>(VK_ERROR_UNKNOWN),
            false
        );
        LatchHardFailure(
            SubmissionPosition{batch->sequence, source_index + 1},
            static_cast<int32>(VK_ERROR_UNKNOWN)
        );
        ResetStreamScope();
        return;
    }

    VulkanSubmissionResult submit_result =
        SubmitRecordedSourceForRuntime(
            std::move(*slot.recorded), batch.get(), source_index
        );
    slot.recorded.reset();

    if (submit_result.WasSubmitted()) {
        assert(submit_result.completion.has_value());
#if MOER_VULKAN_TEST_SUPPORT
        NotifyVulkanSourceSubmitted(
            batch->sequence,
            static_cast<uint32>(source_index),
            slot.original_source_index,
            slot.source_segment_index,
            slot.source_segment_count,
            slot.queue_type,
            slot.async_queue_scope,
            slot.cross_native_predecessor_wait
        );
#endif
        AdvanceSourceFrontier(slot, *submit_result.completion);
        return;
    }

    const int32 failure_result =
        submit_result.outcome.result == VK_SUCCESS ?
            static_cast<int32>(VK_ERROR_UNKNOWN) :
            static_cast<int32>(submit_result.outcome.result);
    const bool recoverable = submit_result.IsRecoverableRejection();
    batch->PublishFailure(
        source_index + 1, failure_result, recoverable
    );
    ResetStreamScope();
    if (!recoverable) {
        LatchHardFailure(
            SubmissionPosition{batch->sequence, source_index + 1},
            failure_result
        );
    }
}


bool VulkanSubmissionExecutor::PrepareBatch(
    RHISubmissionBatch&                 batch,
    size_t&                             first_unconsumed_source,
    VulkanSegmentMaterializationResult& materialization
) {
    int32 latched_failure_result = static_cast<int32>(VK_ERROR_UNKNOWN);
    if (IsHardFailureAtOrBefore(
            SubmissionPosition{batch.sequence, 0},
            &latched_failure_result
        )) {
        DrainPipelineBatches();
        RejectBatch(
            std::move(batch),
            latched_failure_result,
            "submission runtime is latched after a hard failure",
            false,
            0,
            &first_unconsumed_source
        );
        return false;
    }

    const BatchPreflightResult preflight = ValidateBatch(batch);
    if (!preflight.valid) {
        LOG_ERROR(
            "[RHIExecutor][Topology] batch={} preflight rejected reason={} "
            "topology_error={} source={} command={}",
            batch.sequence,
            preflight.reason,
            TopologyErrorName(batch.topology.error),
            preflight.source_index,
            preflight.command_index
        );
#if MOER_VULKAN_TEST_SUPPORT
        NotifyVulkanBatchPreflightRejected(batch.sequence, false);
#endif
        // Validation runs before the ordinary admission decision so a later
        // malformed batch can be discovered while an earlier pipeline batch
        // is still owned by Submission. Commit that accepted prefix before
        // its queue receives this batch's rejection markers.
        DrainPipelineBatches();
        LatchHardFailure(
            SubmissionPosition{batch.sequence, 0},
            static_cast<int32>(VK_ERROR_UNKNOWN)
        );
        RejectBatch(
            std::move(batch),
            static_cast<int32>(VK_ERROR_UNKNOWN),
            preflight.reason,
            true,
            0,
            &first_unconsumed_source
        );
        return false;
    }

    materialization = MaterializeMultiSegmentBatch(batch, RenderDevice::Get().GetQueueTopology());
    if (materialization.changed) {
        const BatchPreflightResult executable_preflight = ValidateBatch(batch);
        if (!executable_preflight.valid) {
            LOG_ERROR(
                "[RHIExecutor][Vulkan][MultiSegment] batch={} "
                "executable preflight rejected reason={} topology_error={} "
                "source={} command={}",
                batch.sequence,
                executable_preflight.reason,
                TopologyErrorName(batch.topology.error),
                executable_preflight.source_index,
                executable_preflight.command_index
            );
#if MOER_VULKAN_TEST_SUPPORT
            NotifyVulkanBatchPreflightRejected(batch.sequence, true);
#endif
            DrainPipelineBatches();
            LatchHardFailure(
                SubmissionPosition{batch.sequence, 0},
                static_cast<int32>(VK_ERROR_UNKNOWN)
            );
            RejectBatch(
                std::move(batch),
                static_cast<int32>(VK_ERROR_UNKNOWN),
                executable_preflight.reason,
                true,
                0,
                &first_unconsumed_source
            );
            return false;
        }
        if (!logged_multi_segment_topology) {
            logged_multi_segment_topology = true;
            LOG_INFO(
                "[RHIExecutor][Vulkan][MultiSegment] "
                "original_sources={} executable_segments={} "
                "cross_native_waits={} completion_aggregate=true",
                materialization.original_source_count,
                batch.submits.size(),
                materialization.cross_native_wait_count
            );
        }
    }

    if (!logged_multi_source_topology && batch.submits.size() > 1) {
        logged_multi_source_topology = true;
        LOG_INFO(
            "[RHIExecutor][Vulkan] upper submission topology active: batch={} "
            "sources={} segments={} present={}",
            batch.sequence,
            batch.submits.size(),
            batch.topology.segments.size(),
            batch.present.has_value()
        );
    }

    return true;
}

bool VulkanSubmissionExecutor::CanPipelineBatch(const RHISubmissionBatch& batch) const {
    const auto queue_topology                    = RenderDevice::Get().GetQueueTopology();
    bool       batch_crosses_aliased_native_lane = false;
    if (runtime_queues_share_native_lane) {
        for (size_t lhs = 0;
             lhs < batch.submits.size() &&
             !batch_crosses_aliased_native_lane;
             ++lhs) {
            const EQueueType      lhs_queue = batch.submits[lhs].queue;
            const RHIQueueBinding lhs_binding =
                queue_topology.Resolve(lhs_queue);
            for (size_t rhs = lhs + 1;
                 rhs < batch.submits.size();
                 ++rhs) {
                const EQueueType rhs_queue =
                    batch.submits[rhs].queue;
                if (lhs_queue == rhs_queue) {
                    continue;
                }
                const RHIQueueBinding rhs_binding =
                    queue_topology.Resolve(rhs_queue);
                if (lhs_binding.available &&
                    rhs_binding.available &&
                    lhs_binding.native_queue_id ==
                        rhs_binding.native_queue_id) {
                    batch_crosses_aliased_native_lane = true;
                    break;
                }
            }
        }
    }
    return !batch.present.has_value() && !batch.submits.empty() && !batch_crosses_aliased_native_lane &&
           std::all_of(batch.submits.begin(), batch.submits.end(), [](const RHISubmissionRequest& entry) {
               return IsParallelTranslateCandidate(entry) && !entry.submit.b_sync && !entry.submit.b_tick_profiling &&
                      !entry.submit.b_delete_resources && !entry.submit.EmitsProfilingQueries();
           });
}

bool VulkanSubmissionExecutor::PrepareSource(RHISubmissionBatch& batch, size_t source_index, bool pipeline) {
    auto&       entry = batch.submits[source_index];
    const auto& plan  = batch.topology.source_plans[source_index];
    if (plan.segment_plan_count == 0) {
        return false;
    }
    assert(plan.segment_plan_count == 1);
    const auto& segment   = batch.topology.segments[plan.segment_plan_begin];
    entry.submit.segments = {RHISubmitSegment{
        .queue = segment.segment.queue,
        .begin = 0,
        .end   = entry.submit.cmds.size(),
    }};
    if (!pipeline) {
        PrepareStreamSubmit(entry.submit, entry.queue);
    }
    return true;
}


bool VulkanSubmissionExecutor::EnqueuePipelineSource(const std::shared_ptr<BatchExecution>& execution, size_t source_index) {
    execution->AddWork();
    try {
        if (EnqueueSubmissionWork(SubmissionWork([this, state = execution, source_index] {
                ExecutePipelineSource(state, source_index);
            }))) {
            return true;
        }
    } catch (...) {
        ReportRequestFailure(ERequestKind::Submit, VulkanSubmissionDetail::EWorkerRequestFailurePhase::Process, std::current_exception());
    }
    execution->FinishWork();
    return false;
}

void VulkanSubmissionExecutor::RecordSource(uint64 sequence, SubmissionSource& source, CmdSubmit&& submit) noexcept {
    source.attempted = true;
#if MOER_VULKAN_TEST_SUPPORT
    const uint32 native_queue_id = RenderDevice::Get().GetQueueTopology().Resolve(source.queue_type).native_queue_id;
    auto         notify          = [&](EVulkanSourceTranslationPhase phase) noexcept {
        NotifyVulkanSourceTranslation(
            sequence,
            static_cast<uint32>(source.source_index),
            source.original_source_index,
            source.source_segment_index,
            source.source_segment_count,
            source.queue_type,
            native_queue_id,
            source.async_queue_scope,
            phase
        );
    };
    notify(EVulkanSourceTranslationPhase::Begin);
#else
    (void)sequence;
#endif
    source.recorded = TranslateSourceForRuntime(source.queue_type, std::move(submit));
#if MOER_VULKAN_TEST_SUPPORT
    notify(source.recorded ? EVulkanSourceTranslationPhase::Recorded : EVulkanSourceTranslationPhase::Failed);
#endif
}

bool VulkanSubmissionExecutor::TranslateWave(RHISubmissionBatch& batch, std::span<SubmissionSource*> sources) {
    if (sources.size() <= 1 || !TaskGraph::IsInitialized()) {
        for (auto* source : sources) {
            RecordSource(batch.sequence, *source, std::move(batch.submits[source->source_index].submit));
        }
        return true;
    }
    // Join even after dispatch allocation fails: queued workers retain references
    // to this latch and to the batch until they have all finished recording.
    std::latch completed(static_cast<std::ptrdiff_t>(sources.size()));
    size_t     dispatched = 0;
    bool       succeeded  = true;
    for (; dispatched < sources.size(); ++dispatched) {
        auto* source = sources[dispatched];
        try {
            auto* entry = &batch.submits[source->source_index];
            (void)LambdaTask::Dispatch([this, source, entry, &completed, sequence = batch.sequence] {
                RHIThreadRoleScope translate_worker(ERHIThreadRole::Translate);
                MOER_PROFILE_SCOPE("Vulkan.TranslateSubmission");
                RecordSource(sequence, *source, std::move(entry->submit));
                completed.count_down();
            },
                                       EThread::AnyThread_NormalPri);
        } catch (...) {
            succeeded = false;
            completed.count_down(static_cast<std::ptrdiff_t>(sources.size() - dispatched));
            break;
        }
    }
    completed.wait();
    return succeeded;
}

VulkanSubmissionResult VulkanSubmissionExecutor::SubmitSourceAndWait(
    const std::shared_ptr<BatchExecution>& _execution,
    size_t                                 source_index,
    VulkanPendingSubmission&               packet
) {
    try {
        return RunOnSubmissionThreadAndWait([this, execution = _execution, source_index, &packet] {
            auto submit = [&] {
                return SubmitRecordedSourceForRuntime(std::move(packet), execution.get(), source_index);
            };
#if MOER_VULKAN_TEST_SUPPORT
            const bool                             serial_control = packet.submit.translate_execution_class == ERHITranslateExecutionClass::SerialControl;
            const auto&                            source         = execution->sources[source_index];
            const VulkanSubmissionBoundaryIdentity boundary{
                .batch_sequence  = execution->sequence,
                .operation_index = static_cast<uint32>(source_index),
                .queue           = source.queue_type,
                .kind            = EVulkanSubmissionBoundaryKind::SerialControl,
            };
            const auto result = serial_control ? ExecuteObservedSubmissionBoundary(boundary, submit) : submit();
            if (result.WasSubmitted()) {
                NotifyVulkanSourceSubmitted(
                    execution->sequence,
                    static_cast<uint32>(source_index),
                    source.original_source_index,
                    source.source_segment_index,
                    source.source_segment_count,
                    source.queue_type,
                    source.async_queue_scope,
                    source.cross_native_predecessor_wait
                );
            }
            return result;
#else
            return submit();
#endif
        });
    } catch (...) {
        ReportRequestFailure(ERequestKind::Submit, VulkanSubmissionDetail::EWorkerRequestFailurePhase::Process, std::current_exception());
        _execution->PublishSuffixRejection(source_index, static_cast<int32>(VK_ERROR_UNKNOWN), false, "Submission handoff failed before Completion notification");
        RejectRecordedSourceForRuntime(std::move(packet), VK_ERROR_UNKNOWN, false);
        return {.outcome = {EVulkanOperationStatus::Rejected, VK_ERROR_UNKNOWN}};
    }
}

void VulkanSubmissionExecutor::AdvanceSourceFrontier(const SubmissionSource& source, WaitEvent completion) {
    if (source.queue_type == EQueueType::Copy) {
        last_copy_timeline = std::max(last_copy_timeline, completion.value);
    }
    UpdateStreamFrontier(source.queue_type, completion, source.async_queue_scope == 0);
}

bool VulkanSubmissionExecutor::ProcessSerialSource(
    RHISubmissionBatch&                    batch,
    const std::shared_ptr<BatchExecution>& execution,
    size_t                                 source_index,
    size_t&                                first_unconsumed_source
) {
    if (!PrepareSource(batch, source_index, false)) {
        first_unconsumed_source = source_index + 1;
        return true;
    }
    auto& entry    = batch.submits[source_index];
    auto  recorded = TranslateSourceForRuntime(entry.queue, std::move(entry.submit));
    if (!recorded) {
        RejectRemainingSources(batch, execution, source_index, GetQueueFaultResult(entry.queue), "serial command translation failure", false, first_unconsumed_source);
        return false;
    }
    const auto result = SubmitSourceAndWait(execution, source_index, *recorded);
    // The current source has been submitted or terminalized. Later exceptions
    // must only reject the remaining suffix.
    first_unconsumed_source = source_index + 1;
    if (result.WasSubmitted()) {
        AdvanceSourceFrontier(execution->sources[source_index], *result.completion);
    } else if (result.IsRecoverableRejection() || result.IsHardFailure()) {
        RejectRemainingSources(
            batch,
            execution,
            source_index + 1,
            result.outcome.result,
            "command submission failed",
            result.IsRecoverableRejection(),
            first_unconsumed_source
        );
        return false;
    }
    return true;
}

namespace {
bool BuildTranslateSchedule(
    const RHISubmissionBatch& batch,
    size_t group_begin,
    size_t group_end,
    VulkanTranslateWaveDetail::TranslateWaveScheduler& scheduler
) {
    using namespace VulkanTranslateWaveDetail;
    const auto queue_topology = RenderDevice::Get().GetQueueTopology();

    assert(group_begin < group_end);
    assert(group_end <= batch.submits.size());

    const size_t                group_size = group_end - group_begin;
    Array<Array<SubmissionKey>> dependency_storage(group_size);
    Array<TranslateWaveNode>    schedule_nodes{};
    schedule_nodes.reserve(group_size);

    const size_t first_segment = batch.topology.source_plans[group_begin].segment_plan_begin;
    const size_t last_segment  = batch.topology.source_plans[group_end - 1].segment_plan_begin;
    for (size_t local_index = 0; local_index < group_size; ++local_index) {
        const size_t               source_index = group_begin + local_index;
        const RHISourceSubmitPlan& source_plan  = batch.topology.source_plans[source_index];
        assert(source_plan.segment_plan_count == 1);
        const RHISubmissionSegmentPlan& segment_plan =
            batch.topology.segments[source_plan.segment_plan_begin];

        Array<SubmissionKey>& dependencies = dependency_storage[local_index];
        dependencies.reserve(segment_plan.dependencies.size());
        for (const SubmissionKey& dependency : segment_plan.dependencies) {
            // A dependency outside this contiguous explicit-RDG
            // group belongs to an already terminalized prefix.
            if (dependency.submit_idx >= first_segment && dependency.submit_idx <= last_segment) {
                dependencies.emplace_back(dependency);
            }
        }

        schedule_nodes.emplace_back(TranslateWaveNode{
            .key             = segment_plan.key,
            .native_queue_id = queue_topology.Resolve(batch.submits[source_index].queue).native_queue_id,
            .async_translate = true,
            .dependencies    = dependencies,
        });
    }

    return scheduler.Build(schedule_nodes);
}
} // namespace


bool VulkanSubmissionExecutor::ProcessParallelSources(
    RHISubmissionBatch&                    batch,
    const std::shared_ptr<BatchExecution>& execution,
    size_t                                 group_begin,
    size_t                                 group_end,
    size_t&                                first_unconsumed_source
) {
    const bool pipeline_mode  = execution->submission_tasks_done.has_value();
    using namespace VulkanTranslateWaveDetail;
    const size_t group_size = group_end - group_begin;
    const size_t first_segment = batch.topology.source_plans[group_begin].segment_plan_begin;
    TranslateWaveScheduler scheduler{};
    if (!BuildTranslateSchedule(batch, group_begin, group_end, scheduler)) {
        const size_t error_node = scheduler.GetErrorNodeIndex();
        LOG_ERROR(
            "[RHIExecutor][Vulkan][ParallelTranslate] "
            "schedule rejected batch={} source={} error={} "
            "dependency={}",
            batch.sequence,
            error_node == TranslateWaveScheduler::NoIndex ? group_begin : group_begin + error_node,
            static_cast<uint32>(scheduler.GetBuildError()),
            scheduler.GetErrorDependencyIndex()
        );
        RejectRemainingSources(batch, execution, group_begin, VK_ERROR_UNKNOWN, "parallel Translate schedule rejected", false, first_unconsumed_source);
        return false;
    }

    auto slots          = std::span(execution->sources).subspan(group_begin, group_size);
    bool group_finished = false;
    auto finish_group   = [&]() noexcept {
        first_unconsumed_source = std::max(first_unconsumed_source, group_end);
        group_finished           = true;
    };
    // The scope guard closes every packet still owned by Translate, after
    // earlier handed-off work has published its Submission decisions.
    auto reject_group = [&](VkResult result) noexcept {
        if (group_finished) {
            return;
        }
        RejectUnhandedSources(batch, execution, slots, result);
        finish_group();
    };
    auto reject_on_exit = OnScopeExit([&]() noexcept {
        reject_group(VK_ERROR_UNKNOWN);
    });

    auto slot_for_key = [&](const SubmissionKey& key) -> SubmissionSource& {
        assert(key.op_seq == batch.sequence);
        assert(key.submit_idx >= first_segment);
        const size_t local_index = key.submit_idx - first_segment;
        assert(local_index < slots.size());
        assert(slots[local_index].key == key);
        return slots[local_index];
    };
    auto fail_group = [&](size_t                failure_source,
                          VkResult              failure_result,
                          bool                  recoverable_failure,
                          std::string_view      failure_reason,
                          std::optional<size_t> rejection_source =
                              std::nullopt) {
        if (failure_result == VK_SUCCESS) {
            failure_result = VK_ERROR_UNKNOWN;
        }
        scheduler.Cancel();
        size_t rejection_begin = group_end;
        for (const SubmissionSource& slot : slots) {
            if (!slot.handed_off) {
                rejection_begin =
                    std::min(rejection_begin, slot.source_index);
            }
        }
        // Include the failed source even when Translate could not return
        // a terminal packet. Its Query state must be published before any
        // earlier same-queue callback can run.
        rejection_begin = std::min(
            rejection_begin,
            rejection_source.value_or(failure_source)
        );
        execution->PublishSuffixRejection(
            rejection_begin,
            static_cast<int32>(failure_result),
            recoverable_failure,
            failure_reason
        );
        reject_group(failure_result);
        LOG_ERROR(
            "[RHIExecutor][Vulkan][ParallelTranslate] "
            "batch={} failure_source={} reason={} result={} "
            "recoverable={}",
            batch.sequence,
            failure_source,
            failure_reason,
            static_cast<int32>(failure_result),
            recoverable_failure
        );
        RejectRemainingSources(batch, execution, group_end, failure_result, failure_reason, recoverable_failure, first_unconsumed_source);
        return false;
    };

    size_t next_release_local = 0;
    for (;;) {
        std::vector<SubmissionKey> wave = scheduler.NextWave();
        if (wave.empty()) {
            if (scheduler.IsComplete()) {
                assert(next_release_local == slots.size());
                finish_group();
                return true;
            }
            return fail_group(
                group_begin + next_release_local,
                VK_ERROR_UNKNOWN,
                false,
                "parallel Translate schedule stalled"
            );
        }

        Array<SubmissionSource*> wave_slots{};
        wave_slots.reserve(wave.size());
        for (const SubmissionKey& key : wave) {
            SubmissionSource& slot = slot_for_key(key);
            if (!PrepareSource(batch, slot.source_index, pipeline_mode)) {
                return fail_group(
                    slot.source_index,
                    VK_ERROR_UNKNOWN,
                    false,
                    "parallel Translate source lost its segment"
                );
            }
            wave_slots.emplace_back(&slot);
        }

        const bool dispatch_failed = !TranslateWave(batch, wave_slots);

        std::optional<size_t> translation_failure_source{};
        VkResult              translation_failure_result = VK_ERROR_UNKNOWN;
        std::string_view      translation_failure_reason{"parallel Translate task dispatch failure"};
        for (SubmissionSource* slot : wave_slots) {
            if (!slot->attempted) {
                if (!translation_failure_source) {
                    translation_failure_source = slot->source_index;
                    translation_failure_reason = "parallel Translate task dispatch failure";
                }
                continue;
            }

            if (!scheduler.MarkTranslated(slot->key) && !translation_failure_source) {
                translation_failure_source = slot->source_index;
                translation_failure_reason = "parallel Translate scheduler state failure";
            }
            if (!slot->recorded.has_value()) {
                // Runtime Translate normally returns a terminal packet
                // for native-record failures. A missing packet is an
                // unexpected handoff failure and has no Completion packet
                // left for the group terminalizer to retire.
                slot->handed_off = true;
                if (!translation_failure_source) {
                    translation_failure_source = slot->source_index;
                    translation_failure_result =
                        GetQueueFaultResult(slot->queue_type);
                    translation_failure_reason = "parallel command translation failure";
                }
            }
        }

        if (dispatch_failed || translation_failure_source) {
            return fail_group(
                translation_failure_source.value_or(group_begin + next_release_local),
                translation_failure_result,
                false,
                translation_failure_reason
            );
        }

        if (!logged_parallel_translate_wave && wave_slots.size() > 1) {
            logged_parallel_translate_wave = true;
            LOG_INFO(
                "[RHIExecutor][Vulkan][ParallelTranslate] "
                "mode=ready-native-lanes workers=TaskGraph "
                "native_lanes={} ordered_submit_owner=serial "
                "batch_window={}",
                wave_slots.size(),
                batch_window
            );
        }

        // Translation readiness is a native-lane ready set, while
        // submission remains a distinct stable cursor. A later
        // independent lane may already hold a recorded packet here;
        // it is released only after every earlier source is ready.
        while (next_release_local < slots.size()) {
            SubmissionSource& slot  = slots[next_release_local];
            const auto        state = scheduler.GetState(slot.key);
            if (!state || *state != ETranslateWaveNodeState::Translated) {
                break;
            }
            assert(slot.recorded.has_value());
            assert(!slot.handed_off);

            if (pipeline_mode) {
                if (!EnqueuePipelineSource(execution, slot.source_index)) {
                    return fail_group(slot.source_index, VK_ERROR_UNKNOWN, false, "parallel Translate pipeline handoff failure");
                }

                slot.handed_off = true;
                first_unconsumed_source =
                    slot.source_index + 1;
                if (!scheduler.MarkReleased(slot.key)) {
                    return fail_group(
                        slot.source_index,
                        VK_ERROR_UNKNOWN,
                        false,
                        "parallel Translate scheduler handoff release failure",
                        slot.source_index + 1
                    );
                }
                ++next_release_local;
                continue;
            }

            const auto submit_result = SubmitSourceAndWait(execution, slot.source_index, *slot.recorded);
            slot.recorded.reset();
            slot.handed_off          = true;
            first_unconsumed_source = slot.source_index + 1;
            if (!scheduler.MarkReleased(slot.key)) {
                return fail_group(
                    slot.source_index,
                    VK_ERROR_UNKNOWN,
                    false,
                    "parallel Translate scheduler release failure",
                    submit_result.WasSubmitted() ?
                        slot.source_index + 1 :
                        slot.source_index
                );
            }
            ++next_release_local;

            if (submit_result.WasSubmitted()) {
                AdvanceSourceFrontier(slot, *submit_result.completion);
                continue;
            }

            const VkResult         failure_result      = submit_result.outcome.result == VK_SUCCESS ?
                                                             VK_ERROR_UNKNOWN :
                                                             submit_result.outcome.result;
            const bool             recoverable_failure = submit_result.IsRecoverableRejection();
            const std::string_view failure_reason =
                recoverable_failure ? "parallel command submission dependency rejection" :
                                      "parallel command submission hard failure";
            return fail_group(slot.source_index, failure_result, recoverable_failure, failure_reason);
        }
    }
}

void VulkanSubmissionExecutor::ProcessPresent(
    RHISubmissionBatch&                    batch,
    const std::shared_ptr<BatchExecution>& execution,
    size_t&                                first_unconsumed_source
) {
    ResetStreamScope();
    auto&     present        = *batch.present;
    auto&     graphics_queue = static_cast<VulkanCommandQueue&>(RenderDevice::Get().GetCommandQueue(EQueueType::Graphics));
    CmdSubmit bridge         = CommandList(EQueueType::Graphics).Submit();
    AppendFrontierWaits(bridge, EQueueType::Graphics, gpu_frontier);
    // Aliased logical queues need no GPU semaphore wait, but their independent
    // Completion owners still require a Graphics retirement marker.
    if (!bridge.wait_events.empty() || HasForeignAliasedFrontier(EQueueType::Graphics)) {
#if MOER_VULKAN_TEST_SUPPORT
        const VulkanSubmissionBoundaryIdentity boundary{
            .batch_sequence        = batch.sequence,
            .operation_index       = static_cast<uint32>(batch.submits.size()),
            .queue                 = EQueueType::Graphics,
            .kind                  = EVulkanSubmissionBoundaryKind::PresentBridge,
            .dependency_wait_count = static_cast<uint32>(bridge.wait_events.size()),
        };
#endif
        auto recorded = graphics_queue.ReserveSubmission(std::move(bridge));
        graphics_queue.vk_device.GetCommandRecorder(EQueueType::Graphics).Record(recorded);
        VulkanSubmissionResult bridge_result;
        try {
            bridge_result = RunOnSubmissionThreadAndWait([&] {
                auto submit = [&] {
                    return SubmitRecordedSourceForRuntime(std::move(recorded));
                };
#if MOER_VULKAN_TEST_SUPPORT
                return ExecuteObservedSubmissionBoundary(boundary, submit);
#else
                return submit();
#endif
            });
        } catch (...) {
            ReportRequestFailure(ERequestKind::Submit, VulkanSubmissionDetail::EWorkerRequestFailurePhase::Process, std::current_exception());
            RejectRecordedSourceForRuntime(std::move(recorded), VK_ERROR_UNKNOWN, false);
            bridge_result.outcome = {EVulkanOperationStatus::Rejected, VK_ERROR_UNKNOWN};
        }
        if (!bridge_result.WasSubmitted()) {
            LOG_ERROR("[RHIExecutor][Vulkan] batch={} Present bridge failed status={} result={}", batch.sequence, static_cast<uint32>(bridge_result.outcome.status), static_cast<int32>(bridge_result.outcome.result));
            const bool recoverable = bridge_result.IsRecoverableRejection();
            RejectRemainingSources(
                batch,
                execution,
                batch.submits.size(),
                bridge_result.outcome.result,
                recoverable ? "Present bridge dependency rejection" : "Present bridge submission failure",
                recoverable,
                first_unconsumed_source
            );
            return;
        }
        UpdateStreamFrontier(EQueueType::Graphics, *bridge_result.completion, true);
    }

    const auto present_result = RunOnSubmissionThreadAndWait([&] {
        auto submit = [&] {
            // Keep the request's receipt copy until Submission returns so the
            // outer exception barrier can resolve an interrupted request.
            return graphics_queue.PresentForRuntime(std::move(present.swapchain), present.source, present.receipt);
        };
#if MOER_VULKAN_TEST_SUPPORT
        const PresentReceiptRef receipt = present.receipt;
        return ExecuteObservedSubmissionBoundary(VulkanSubmissionBoundaryIdentity{
                                                     .batch_sequence  = batch.sequence,
                                                     .operation_index = static_cast<uint32>(batch.submits.size() + 1),
                                                     .queue           = EQueueType::Graphics,
                                                     .kind            = EVulkanSubmissionBoundaryKind::Present,
                                                 },
                                                 submit,
                                                 receipt);
#else
        return submit();
#endif
    });
    // Submission has terminalized or retained the receipt. Clear the request
    // copy before later bookkeeping can throw and try to reject it again.
    batch.present.reset();
    if (present_result.WasSubmitted()) {
        UpdateStreamFrontier(EQueueType::Graphics, *present_result.completion, true);
    }
    if (present_result.IsHardFailure()) {
        LOG_ERROR("[RHIExecutor][Vulkan] batch={} Present failed status={} result={}", batch.sequence, static_cast<uint32>(present_result.outcome.status), static_cast<int32>(present_result.outcome.result));
        LatchHardFailure({batch.sequence, batch.submits.size()}, static_cast<int32>(present_result.outcome.result));
    }
    // Retry/Recreate produces no GPU tail. Preserve the preceding stream tail,
    // including any bridge; Queue Sync still drains the CPU retirement marker.
}

void VulkanSubmissionExecutor::ProcessBatch(
    RHISubmissionBatch&              batch,
    size_t&                          first_unconsumed_source,
    std::shared_ptr<BatchExecution>& execution_state
) {
    VulkanSegmentMaterializationResult materialization;
    if (!PrepareBatch(batch, first_unconsumed_source, materialization)) {
        return;
    }
    const bool pipeline_mode = CanPipelineBatch(batch);
    if (pipeline_mode) {
        WaitForPipelineCapacity();
    } else {
        // Present, legacy/direct state inference, serial control, and a batch
        // crossing distinct logical wrappers of one native lane remain
        // explicit pipeline boundaries. Once the tail marker completes, this
        // coordinator may safely reuse the synchronous path and its existing
        // failure semantics.
        DrainPipelineBatches();
    }

    int32 latched_failure_result = static_cast<int32>(VK_ERROR_UNKNOWN);
    if (IsHardFailureAtOrBefore(
            SubmissionPosition{batch.sequence, 0},
            &latched_failure_result
        )) {
        // Windowed admission can leave an already-accepted batch behind the
        // capacity item just retired above. Its Submission work must publish
        // terminal markers before this later batch is rejected directly.
        DrainPipelineBatches();
        RejectBatch(
            std::move(batch),
            latched_failure_result,
            "submission runtime latched while waiting for pipeline admission",
            false,
            0,
            &first_unconsumed_source
        );
        return;
    }

    // Retain failure observers before any command payload is moved.
    auto execution   = std::make_shared<BatchExecution>(batch, pipeline_mode);
    execution_state = execution;
#if MOER_VULKAN_TEST_SUPPORT
    for (size_t index = 0; index < execution->sources.size(); ++index) {
        auto&       source                   = execution->sources[index];
        const auto& metadata                 = materialization.sources[index];
        source.original_source_index         = metadata.original_source_index;
        source.source_segment_index          = metadata.source_segment_index;
        source.source_segment_count          = metadata.source_segment_count;
        source.cross_native_predecessor_wait = metadata.cross_native_predecessor_wait;
    }
#endif
    auto seal_on_exit = OnScopeExit([&]() noexcept {
        if (pipeline_mode) {
            execution->Seal();
        }
    });
    if (pipeline_mode) {
        pending_submission_batches.emplace_back(execution->submission_tasks_done->get_future());
        if (!logged_cross_batch_pipeline) {
            logged_cross_batch_pipeline = true;
            LOG_INFO("[RHIExecutor][Vulkan][SubmissionPipeline] mode=bounded-cross-batch batch_window={} per_native_lane_recorded_limit=1 ordered_submission=stable", batch_window);
        }
    }
    auto is_parallel_source = [&](size_t index) {
        return index < batch.submits.size() &&
               batch.topology.source_plans[index].segment_plan_count == 1 &&
               IsParallelTranslateCandidate(batch.submits[index]);
    };
    for (size_t source_index = 0; source_index < batch.submits.size(); ++source_index) {
        if (is_parallel_source(source_index)) {
            const uint64 scope     = batch.submits[source_index].submit.async_queue_scope;
            size_t       group_end = source_index + 1;
            while (is_parallel_source(group_end) && batch.submits[group_end].submit.async_queue_scope == scope) {
                ++group_end;
            }
            if (pipeline_mode || group_end - source_index > 1) {
                if (!ProcessParallelSources(batch, execution, source_index, group_end, first_unconsumed_source)) {
                    return;
                }
                source_index = group_end - 1;
                continue;
            }
        }
        if (!ProcessSerialSource(batch, execution, source_index, first_unconsumed_source)) {
            return;
        }
    }
    if (batch.present) {
        ProcessPresent(batch, execution, first_unconsumed_source);
    }
}


} // namespace Moer::Render
