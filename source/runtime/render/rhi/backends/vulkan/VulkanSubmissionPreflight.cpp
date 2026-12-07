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

namespace Moer::Render::VulkanSubmissionInternal {
using namespace VulkanSubmissionDetail;

bool SameNativeQueue(const RHIQueueTopology& _topology, EQueueType _lhs, EQueueType _rhs) {
    return _topology.Resolve(_lhs).native_queue_id == _topology.Resolve(_rhs).native_queue_id;
}

bool SubmitContainsQuery(const CmdSubmit& _submit) {
    return !_submit.query_tokens.empty() ||
           std::any_of(
               _submit.cmds.begin(),
               _submit.cmds.end(),
               [](const UniquePtr<Command>& _command) {
                   return _command &&
                          _command->Type() == Command::EType::Query;
               }
           );
}

bool IsNativeQueue(EQueueType _queue) {
    return _queue == EQueueType::Graphics || _queue == EQueueType::Compute ||
           _queue == EQueueType::Copy;
}

bool IsCopyCommand(Command::EType _type) {
    switch (_type) {
        case Command::EType::UploadBuffer:
        case Command::EType::CopyBackBuffer:
        case Command::EType::BufferToBuffer:
        case Command::EType::BufferToTexture:
        case Command::EType::TextureToBuffer:
        case Command::EType::UploadTexture:
        case Command::EType::TextureToTexture:
        case Command::EType::CopyBackTexture:
        case Command::EType::Barrier:
        case Command::EType::QueueTransfer:
        // Scope commands are queue-agnostic debug-label boundaries. Modern
        // GPU scopes lower to Scope + Query pairs; VulkanCopyQueue already routes
        // both through VulkanCommandVisitor, so rejecting the label half
        // would reject an otherwise legal Copy timestamp source.
        case Command::EType::Scope:
        case Command::EType::ResourceAccessScope:
        // Timestamp Query commands are legal ordering boundaries inside one
        // Copy segment. Multi-segment sources still reject all queries above,
        // and VulkanCopyQueue performs token/queue/LIFO preflight before native
        // command-buffer recording.
        case Command::EType::Query:
            return true;
        default:
            return false;
    }
}

bool IsParallelTranslateCandidate(const RHISubmissionRequest& _entry) {
    return IsNativeQueue(_entry.queue) &&
           _entry.submit.translate_execution_class == ERHITranslateExecutionClass::Parallel &&
           _entry.submit.HasExplicitResourceStateOwnership() && _entry.submit.async_queue_scope != 0;
}

BatchPreflightResult RejectPreflight(
    std::string_view _reason,
    size_t           _source_index  = std::numeric_limits<size_t>::max(),
    size_t           _command_index = std::numeric_limits<size_t>::max()
) {
    return {
        .valid         = false,
        .reason        = _reason,
        .source_index  = _source_index,
        .command_index = _command_index,
    };
}

BatchPreflightResult ValidateBatch(const RHISubmissionBatch& _batch) {
    const RHISubmissionTopologyPlan& topology = _batch.topology;
    if (!topology.IsValid()) {
        return RejectPreflight("invalid topology", topology.error_source_index);
    }
    if (topology.source_plans.size() != _batch.submits.size()) {
        return RejectPreflight("source/topology count mismatch");
    }
    if (_batch.present && (!_batch.present->swapchain || _batch.present->source.texture == nullptr)) {
        return RejectPreflight("invalid Present request");
    }

    size_t expected_segment_begin = 0;
    for (size_t source_index = 0; source_index < _batch.submits.size(); ++source_index) {
        const RHISubmissionRequest& entry           = _batch.submits[source_index];
        const CmdSubmit&            submit          = entry.submit;
        const RHISourceSubmitPlan&  source_plan     = topology.source_plans[source_index];
        const bool                  submit_has_work = !submit.cmds.empty() || SubmitHasSideEffects(submit);

        if (!IsNativeQueue(entry.queue)) {
            return RejectPreflight("invalid source queue", source_index);
        }
        if (source_plan.source_key.op_seq != _batch.sequence ||
            source_plan.source_key.submit_idx != source_index || source_plan.root_queue != entry.queue ||
            source_plan.command_count != submit.cmds.size() ||
            source_plan.execution_class != submit.translate_execution_class ||
            source_plan.has_side_effects != submit_has_work) {
            return RejectPreflight("source plan does not match payload", source_index);
        }
        if (source_plan.segment_plan_begin != expected_segment_begin) {
            return RejectPreflight("non-contiguous source plans", source_index);
        }

        const RHISubmitSegment synthesized_segment{
            .queue = source_plan.root_queue,
            .begin = 0,
            .end   = submit.cmds.size(),
        };
        const std::span<const RHISubmitSegment> source_segments =
            submit.segments.empty() ? std::span<const RHISubmitSegment>(&synthesized_segment, 1) :
                                      std::span<const RHISubmitSegment>(submit.segments);
        const size_t expected_segment_count = submit_has_work ? source_segments.size() : 0;
        if (source_plan.segment_plan_count != expected_segment_count) {
            return RejectPreflight("source retention does not match payload", source_index);
        }

        const bool multi_segment = expected_segment_count > 1;
        if (multi_segment && (!submit.HasExplicitResourceStateOwnership() || submit.async_queue_scope == 0)) {
            return RejectPreflight(
                "multi-segment source requires explicit state and async scope", source_index
            );
        }
        if (multi_segment && SubmitContainsQuery(submit)) {
            // A timestamp pair is allocator-local and must not cross
            // a materialized native command-buffer/queue segment boundary.
            return RejectPreflight(
                "multi-segment source contains timestamp query", source_index
            );
        }
        if (multi_segment && (submit.b_sync || submit.b_delete_resources ||
                              submit.ProfilingPhase() != ERHIProfilingPhase::Disabled)) {
            return RejectPreflight("multi-segment source contains unsupported control payload", source_index);
        }

        std::optional<size_t> runtime_payload_segment{};
        for (size_t segment_index = expected_segment_count; segment_index > 0; --segment_index) {
            if (source_segments[segment_index - 1].queue != EQueueType::Copy) {
                runtime_payload_segment = segment_index - 1;
                break;
            }
        }
        if (!runtime_payload_segment &&
            (!submit.cached_args.empty() || !submit.debug_label.empty() || submit.b_sync ||
             submit.b_delete_resources || submit.ProfilingPhase() != ERHIProfilingPhase::Disabled)) {
            return RejectPreflight("Copy-only source contains unsupported runtime payload", source_index);
        }

        for (size_t segment_index = 0; segment_index < expected_segment_count; ++segment_index) {
            const size_t flat_segment_index = expected_segment_begin + segment_index;
            if (flat_segment_index >= topology.segments.size()) {
                return RejectPreflight("source segment is out of range", source_index);
            }
            const RHISubmitSegment&         descriptor   = source_segments[segment_index];
            const RHISubmissionSegmentPlan& segment_plan = topology.segments[flat_segment_index];
            if (segment_plan.key.op_seq != _batch.sequence ||
                segment_plan.key.submit_idx != flat_segment_index ||
                segment_plan.source_key != source_plan.source_key ||
                segment_plan.source_segment_index != segment_index ||
                segment_plan.segment.queue != descriptor.queue ||
                segment_plan.segment.begin != descriptor.begin ||
                segment_plan.segment.end != descriptor.end ||
                segment_plan.execution_class != source_plan.execution_class ||
                segment_plan.inherit_source_wait_events != (segment_index == 0) ||
                segment_plan.inherit_source_signal_events_and_callbacks !=
                    (segment_index + 1 == expected_segment_count) ||
                segment_plan.inherit_source_runtime_payload !=
                    (runtime_payload_segment.has_value() && *runtime_payload_segment == segment_index)) {
                return RejectPreflight("segment plan does not match source", source_index);
            }
            for (const SubmissionKey& dependency : segment_plan.dependencies) {
                if (dependency.op_seq != _batch.sequence || dependency.submit_idx >= flat_segment_index) {
                    return RejectPreflight(
                        "source segment has an unknown or non-preceding dependency", source_index
                    );
                }
            }

            if (expected_segment_count == 1 &&
                (descriptor.queue != source_plan.root_queue || descriptor.begin != 0 ||
                 descriptor.end != submit.cmds.size())) {
                return RejectPreflight("single segment does not match root queue", source_index);
            }

            for (size_t command_index = descriptor.begin; command_index < descriptor.end; ++command_index) {
                const UniquePtr<Command>& command = submit.cmds[command_index];
                if (!command) {
                    return RejectPreflight("null command", source_index, command_index);
                }
                if (command->Type() >= Command::EType::Count) {
                    return RejectPreflight("invalid command type", source_index, command_index);
                }
                if (descriptor.queue == EQueueType::Copy && !IsCopyCommand(command->Type())) {
                    return RejectPreflight(
                        "unsupported command on Copy segment", source_index, command_index
                    );
                }
            }
        }

        for (const WaitEvent& wait : submit.wait_events) {
            if (wait.timeline_handle == 0) {
                return RejectPreflight("null wait fence", source_index);
            }
        }
        for (const SignalEvent& signal : submit.signal_events) {
            if (signal.timeline_handle == 0) {
                return RejectPreflight("null signal fence", source_index);
            }
        }

        if (expected_segment_count == 1 && source_segments.front().queue == EQueueType::Copy) {
            if (!submit.cached_args.empty()) {
                return RejectPreflight("Copy submit contains cached arguments", source_index);
            }
            if (submit.b_sync || submit.b_tick_profiling || submit.b_delete_resources) {
                return RejectPreflight("Copy submit contains unsupported control flags", source_index);
            }
            if (!submit.debug_label.empty()) {
                return RejectPreflight("Copy submit debug labels are not supported", source_index);
            }
        }

        expected_segment_begin += source_plan.segment_plan_count;
    }

    if (expected_segment_begin != topology.segments.size()) {
        return RejectPreflight("unclaimed topology segments");
    }
    return {};
}

const char* TopologyErrorName(ERHISubmissionTopologyError _error) {
    switch (_error) {
        case ERHISubmissionTopologyError::None:
            return "none";
        case ERHISubmissionTopologyError::InvalidRootQueue:
            return "invalid-root-queue";
        case ERHISubmissionTopologyError::InvalidExecutionClass:
            return "invalid-execution-class";
        case ERHISubmissionTopologyError::InvalidSegmentQueue:
            return "invalid-segment-queue";
        case ERHISubmissionTopologyError::InvalidSegmentRange:
            return "invalid-segment-range";
        case ERHISubmissionTopologyError::NonContiguousSegmentCoverage:
            return "non-contiguous-segment-coverage";
        case ERHISubmissionTopologyError::IndexOverflow:
            return "index-overflow";
    }
    return "unknown";
}

void ResolveRejectedPresent(std::optional<RHIPresentRequest>& _present) {
    if (_present && _present->receipt) {
        _present->receipt->Resolve(false, EPresentStatus::Rejected, EPresentStage::Validation);
    }
}

} // namespace Moer::Render::VulkanSubmissionInternal
