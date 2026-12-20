#include "VulkanSubmissionExecutor.h"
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

bool SameNativeQueue(const RHIQueueTopology& topology, EQueueType lhs, EQueueType rhs) {
    return topology.Resolve(lhs).native_queue_id == topology.Resolve(rhs).native_queue_id;
}

bool IsNativeQueue(EQueueType queue) {
    return queue == EQueueType::Graphics || queue == EQueueType::Compute ||
           queue == EQueueType::Copy;
}

bool IsCopyCommand(Command::EType type) {
    switch (type) {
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
        // Copy queue.
        // and VulkanCopyQueue performs token/queue/LIFO preflight before native
        // command-buffer recording.
        case Command::EType::Query:
            return true;
        default:
            return false;
    }
}

bool IsParallelTranslateCandidate(const CmdSubmit& entry) {
    return IsNativeQueue(entry.queue) &&
           entry.translate_execution_class == ERHITranslateExecutionClass::Parallel &&
           entry.async_queue_scope != 0;
}

BatchPreflightResult RejectPreflight(
    std::string_view reason,
    size_t           source_index  = std::numeric_limits<size_t>::max(),
    size_t           command_index = std::numeric_limits<size_t>::max()
) {
    return {
        .valid         = false,
        .reason        = reason,
        .source_index  = source_index,
        .command_index = command_index,
    };
}

BatchPreflightResult ValidateBatch(const RHISubmissionBatch& batch) {
    if (batch.submits.size() > std::numeric_limits<uint32>::max()) {
        return RejectPreflight("too many submissions in one batch");
    }
    if (batch.present && (!batch.present->swapchain || batch.present->source.texture == nullptr)) {
        return RejectPreflight("invalid Present request");
    }

    for (size_t source_index = 0; source_index < batch.submits.size(); ++source_index) {
        const CmdSubmit& submit = batch.submits[source_index];
        if (!IsNativeQueue(submit.queue)) {
            return RejectPreflight("invalid source queue", source_index);
        }
        if (submit.translate_execution_class != ERHITranslateExecutionClass::Parallel &&
            submit.translate_execution_class != ERHITranslateExecutionClass::SerialControl) {
            return RejectPreflight("invalid translation class", source_index);
        }
        for (size_t command_index = 0; command_index < submit.cmds.size(); ++command_index) {
            const auto& command = submit.cmds[command_index];
            if (!command || command->Type() >= Command::EType::Count) {
                return RejectPreflight("invalid command", source_index, command_index);
            }
            if (submit.queue == EQueueType::Copy && !IsCopyCommand(command->Type())) {
                return RejectPreflight("unsupported command on Copy queue", source_index, command_index);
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

        if (!submit.recordings.empty() && (submit.queue == EQueueType::Copy || !submit.cmds.empty() ||
                                           !submit.cached_args.empty())) {
            return RejectPreflight("invalid native recording payload", source_index);
        }
        if (submit.queue == EQueueType::Copy) {
            if (!submit.cached_args.empty()) {
                return RejectPreflight("Copy submit contains cached arguments", source_index);
            }
            if (submit.b_sync || submit.EmitsProfilingQueries()) {
                return RejectPreflight("Copy submit contains unsupported control flags", source_index);
            }
            if (!submit.debug_label.empty()) {
                return RejectPreflight("Copy submit debug labels are not supported", source_index);
            }
        }
    }
    return {};
}

void ResolveRejectedPresent(std::optional<RHIPresentRequest>& present) {
    if (present && present->receipt) {
        present->receipt->Resolve(false, EPresentStatus::Rejected, EPresentStage::Validation);
    }
}

} // namespace Moer::Render::VulkanSubmissionInternal
