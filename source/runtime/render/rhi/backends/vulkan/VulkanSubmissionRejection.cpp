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

VulkanSubmissionExecutor::BatchExecution::BatchExecution(RHISubmissionBatch& _batch, bool _pipeline) :
    sequence(_batch.sequence) {
    if (_pipeline) {
        submission_tasks_done.emplace();
    }
    sources.reserve(_batch.submits.size());
    const GpuCompletionPublishBatch common_completion_batch =
        GpuCompletionBackendAccess::BeginPublishBatch();
    const QueryPublishBatch common_query_batch =
        QueryBackendAccess::BeginPublishBatch();

    for (size_t source_index = 0;
         source_index < _batch.submits.size();
         ++source_index) {
        RHISubmissionRequest& entry = _batch.submits[source_index];
        SubmissionSource      source{};
        source.source_index      = source_index;
        source.queue_type        = entry.queue;
        source.async_queue_scope = entry.submit.async_queue_scope;
        const auto& plan         = _batch.topology.source_plans[source_index];
        if (plan.segment_plan_count != 0) {
            source.key = _batch.topology.segments[plan.segment_plan_begin].key;
        }
        source.signals.reserve(entry.submit.signal_events.size());
        for (const SignalEvent& signal : entry.submit.signal_events) {
            auto* fence = reinterpret_cast<Fence*>(signal.timeline_handle);
            if (fence != nullptr) {
                source.signals.emplace_back(FenceRef(fence), signal.value);
            }
        }

        source.gpu_completion_tokens =
            entry.submit.gpu_completion_tokens;
        if (!source.gpu_completion_tokens.empty()) {
            source.gpu_completion_batch =
                entry.submit.gpu_completion_publish_batch.Valid() ?
                    entry.submit.gpu_completion_publish_batch :
                    common_completion_batch;
            entry.submit.gpu_completion_publish_batch =
                source.gpu_completion_batch;
        }
        source.query_tokens = entry.submit.query_tokens;
        if (!source.query_tokens.empty()) {
            source.query_batch =
                entry.submit.query_publish_batch.Valid() ?
                    entry.submit.query_publish_batch :
                    common_query_batch;
            // Install the notification ticket before the CmdSubmit can move
            // into either a recorded packet or a per-queue Completion packet.
            entry.submit.query_publish_batch = source.query_batch;
        }
        sources.emplace_back(std::move(source));
    }
}

void VulkanSubmissionExecutor::BatchExecution::PublishSuffixRejection(
    size_t           _reject_from,
    int32            _result,
    bool             _recoverable,
    std::string_view _reason
) noexcept {
    const size_t   begin = std::min(_reject_from, sources.size());
    const VkResult result =
        _result == static_cast<int32>(VK_SUCCESS) ?
            VK_ERROR_UNKNOWN :
            static_cast<VkResult>(_result);

    const std::string_view reason =
        _reason.empty() ?
            "Vulkan submission suffix was rejected before GPU completion" :
            _reason;

    uint64          publication_epoch = 0;
    std::lock_guard lock(publication_mutex);
    publication_epoch = next_publication_epoch++;
    if (publication_epoch == 0) {
        publication_epoch = next_publication_epoch++;
    }
    for (size_t source_index = begin;
         source_index < sources.size();
         ++source_index) {
        SubmissionSource& source = sources[source_index];
        if (source.publication_epoch != 0) {
            continue;
        }
        if (source.gpu_completion_batch.Valid()) {
            GpuCompletionBackendAccess::PublishErrorsIfPending(
                source.gpu_completion_tokens,
                reason,
                source.gpu_completion_batch
            );
        }
        if (source.query_batch.Valid()) {
            QueryBackendAccess::PublishErrorsIfPending(
                source.query_tokens, reason, source.query_batch
            );
        }
        source.publication_epoch = publication_epoch;
    }

    // All matching host observations are terminal before external Fence code.
    // Fence::Reject/Fail may synchronously re-enter this publication object;
    // the recursive mutex lets that call observe the already-claimed sources
    // while keeping concurrent publishers behind the complete signal phase.
    // The epoch prevents the nested call from replaying any Fence operation.
    for (size_t source_index = begin;
         source_index < sources.size();
         ++source_index) {
        SubmissionSource& source = sources[source_index];
        if (source.publication_epoch != publication_epoch) {
            continue;
        }
        for (const auto& [fence_ref, value] : source.signals) {
            auto* fence =
                reinterpret_cast<VulkanTimeline*>(fence_ref.Get());
            if (fence == nullptr) {
                continue;
            }
            if (_recoverable) {
                fence->Reject(value);
                continue;
            }
            try {
                fence->Fail(result);
            } catch (...) {
                // Preserve terminal progress even if platform synchronization
                // bookkeeping itself cannot publish the richer hard-fault
                // classification.
                fence->Reject(value);
            }
        }
    }
}

void VulkanSubmissionExecutor::BatchExecution::AddWork() noexcept {
    work_state.AddWork();
}

void VulkanSubmissionExecutor::BatchExecution::FinishWork() noexcept {
    if (work_state.FinishWork()) {
        submission_tasks_done->set_value();
    }
}

void VulkanSubmissionExecutor::BatchExecution::Seal() noexcept {
    if (work_state.Seal()) {
        submission_tasks_done->set_value();
    }
}

void VulkanSubmissionExecutor::BatchExecution::PublishFailure(size_t first, int32 result, bool recoverable) noexcept {
    {
        std::lock_guard lock(failure_mutex);
        if (first >= reject_from) {
            return;
        }
        reject_from = first;
        failure     = {
                .outcome               = {EVulkanOperationStatus::Rejected, result == VK_SUCCESS ? VK_ERROR_UNKNOWN : static_cast<VkResult>(result)},
                .recoverable_rejection = recoverable,
        };
    }
    PublishSuffixRejection(first, result, recoverable, recoverable ? "Vulkan submission pipeline suffix was rejected by a dependency" : "Vulkan submission pipeline suffix was rejected after a hard failure");
}

std::optional<VulkanSubmissionResult> VulkanSubmissionExecutor::BatchExecution::ReadFailure(size_t source_index) const noexcept {
    std::lock_guard lock(failure_mutex);
    return source_index >= reject_from ? std::optional{failure} : std::nullopt;
}


void VulkanSubmissionExecutor::RejectRecordedSourceForRuntime(
    VulkanPendingSubmission&& _packet,
    VkResult                  _result,
    bool                      _recoverable
) noexcept {
    if (_result == VK_SUCCESS) {
        _result = VK_ERROR_UNKNOWN;
    }
    const EQueueType queue_type = _packet.context.queue_type;
    if (queue_type == EQueueType::Copy) {
        auto& queue = static_cast<VulkanCopyQueue&>(RenderDevice::Get().GetCopyQueue());
        queue.RejectRecordedForRuntime(std::move(_packet), _result, _recoverable);
    } else {
        auto& queue = static_cast<VulkanCommandQueue&>(RenderDevice::Get().GetCommandQueue(queue_type));
        queue.RejectRecordedForRuntime(std::move(_packet), _result, _recoverable);
    }
}

void VulkanSubmissionExecutor::RejectSourceForRuntime(
    EQueueType  _queue,
    CmdSubmit&& _submit,
    VkResult    _result,
    bool        _recoverable
) noexcept {
    if (_queue == EQueueType::Copy) {
        auto& copy_queue =
            static_cast<VulkanCopyQueue&>(
                RenderDevice::Get().GetCopyQueue()
            );
        copy_queue.RejectForRuntime(
            std::move(_submit),
            _result,
            _recoverable
        );
        return;
    }
    if (_queue == EQueueType::Graphics ||
        _queue == EQueueType::Compute) {
        auto& queue = static_cast<VulkanCommandQueue&>(
            RenderDevice::Get().GetCommandQueue(_queue)
        );
        queue.RejectForRuntime(
            std::move(_submit),
            _result,
            _recoverable
        );
        return;
    }

    try {
        LOG_ERROR(
            "[RHIExecutor][Vulkan] cannot terminalize unsupported queue type={}",
            static_cast<uint32>(_queue)
        );
    } catch (...) {
    }
}

VkResult VulkanSubmissionExecutor::GetQueueFaultResult(
    EQueueType _queue
) const noexcept {
    if (_queue == EQueueType::Copy) {
        auto& copy_queue =
            static_cast<VulkanCopyQueue&>(
                RenderDevice::Get().GetCopyQueue()
            );
        return copy_queue.device.IsFaulted() ?
                   copy_queue.device.GetFirstFaultResult() :
                   VK_ERROR_UNKNOWN;
    }
    if (_queue == EQueueType::Graphics ||
        _queue == EQueueType::Compute) {
        auto& queue = static_cast<VulkanCommandQueue&>(
            RenderDevice::Get().GetCommandQueue(_queue)
        );
        return queue.vk_device.IsFaulted() ?
                   queue.vk_device.GetFirstFaultResult() :
                   VK_ERROR_UNKNOWN;
    }
    return VK_ERROR_UNKNOWN;
}


void VulkanSubmissionExecutor::ReportRequestFailure(
    ERequestKind                                       _kind,
    VulkanSubmissionDetail::EWorkerRequestFailurePhase _phase,
    const std::exception_ptr&                          _exception
) noexcept {
    const char* kind_name = "Submit";
    switch (_kind) {
        case ERequestKind::Submit:
            break;
        case ERequestKind::Sync:
            kind_name = "Sync";
            break;
        case ERequestKind::Stop:
            kind_name = "Stop";
            break;
    }

    const char* phase_name = "process";
    switch (_phase) {
        case VulkanSubmissionDetail::EWorkerRequestFailurePhase::Process:
            break;
        case VulkanSubmissionDetail::EWorkerRequestFailurePhase::Reject:
            phase_name = "reject";
            break;
        case VulkanSubmissionDetail::EWorkerRequestFailurePhase::Complete:
            phase_name = "complete";
            break;
    }

    try {
        if (_exception) {
            std::rethrow_exception(_exception);
        }
    } catch (const std::exception& error) {
        try {
            LOG_ERROR(
                "[RHIExecutor][Vulkan] request={} phase={} threw: {}",
                kind_name,
                phase_name,
                error.what()
            );
        } catch (...) {
        }
        return;
    } catch (...) {
    }

    try {
        LOG_ERROR(
            "[RHIExecutor][Vulkan] request={} phase={} threw an unknown exception",
            kind_name,
            phase_name
        );
    } catch (...) {
    }
}

void VulkanSubmissionExecutor::RejectBatch(
    RHISubmissionBatch&& _batch,
    int32                _result,
    std::string_view     _reason,
    bool                 _recoverable,
    size_t               _first_source,
    size_t*              _next_unconsumed_source
) {
    const size_t   first_source = std::min(_first_source, _batch.submits.size());
    const VkResult result =
        _result == static_cast<int32>(VK_SUCCESS) ?
            VK_ERROR_UNKNOWN :
            static_cast<VkResult>(_result);

    const GpuCompletionPublishBatch completion_batch =
        GpuCompletionBackendAccess::BeginPublishBatch();
    for (size_t source_index = first_source;
         source_index < _batch.submits.size();
         ++source_index) {
        CmdSubmit&                      submit = _batch.submits[source_index].submit;
        const GpuCompletionPublishBatch source_completion_batch =
            submit.gpu_completion_publish_batch.Valid() ?
                submit.gpu_completion_publish_batch :
                completion_batch;
        submit.PublishPendingGpuCompletionErrors(
            _reason, source_completion_batch
        );
    }

    const QueryPublishBatch query_batch =
        QueryBackendAccess::BeginPublishBatch();
    for (size_t source_index = first_source;
         source_index < _batch.submits.size();
         ++source_index) {
        CmdSubmit& submit = _batch.submits[source_index].submit;
        // Batch admission may already have installed the winning notification
        // ticket. Rejection must publish through that owner instead of
        // replacing it with the fallback shared by previously unsnapshotted
        // entries.
        const QueryPublishBatch source_query_batch =
            submit.query_publish_batch.Valid() ?
                submit.query_publish_batch :
                query_batch;
        submit.PublishPendingQueryErrors(_reason, source_query_batch);
    }

    // Terminal publication is atomic at the runtime-batch frontier. Publish
    // every host-visible state first so synchronous Fence rejection observers
    // cannot block before their matching Future/Query becomes terminal.
    for (size_t source_index = first_source;
         source_index < _batch.submits.size();
         ++source_index) {
        CmdSubmit& submit = _batch.submits[source_index].submit;
        if (_recoverable) {
            submit.RejectPendingSignals();
            continue;
        }
        Array<SignalEvent> rejected_signals =
            std::move(submit.signal_events);
        Array<FenceRef> rejected_signal_keepalives =
            std::move(submit.signal_rejection_keepalives);
        submit.signal_events.clear();
        submit.signal_rejection_keepalives.clear();
        for (const SignalEvent& signal : rejected_signals) {
            auto* fence =
                reinterpret_cast<VulkanTimeline*>(signal.timeline_handle);
            if (fence == nullptr) {
                continue;
            }
            try {
                fence->Fail(result);
            } catch (...) {
                fence->Reject(signal.value);
            }
        }
        (void)rejected_signal_keepalives;
    }

    // A Present receipt is also user-visible batch state. Resolve it only
    // after every host state and signal in the rejected suffix is terminal,
    // so a receipt waiter cannot observe a partially published batch.
    ResolveRejectedPresent(_batch.present);

    for (size_t source_index = first_source;
         source_index < _batch.submits.size();
         ++source_index) {
        RHISubmissionRequest& entry = _batch.submits[source_index];
        if (entry.queue == EQueueType::Copy) {
            auto& queue = static_cast<VulkanCopyQueue&>(RenderDevice::Get().GetCopyQueue());
            queue.RejectForRuntime(
                std::move(entry.submit),
                result,
                _recoverable
            );
            if (_next_unconsumed_source != nullptr) {
                *_next_unconsumed_source = source_index + 1;
            }
            continue;
        }

        const EQueueType queue_type =
            IsNativeQueue(entry.queue) && entry.queue != EQueueType::Copy ?
                entry.queue :
                EQueueType::Graphics;
        auto& queue = static_cast<VulkanCommandQueue&>(
            RenderDevice::Get().GetCommandQueue(queue_type)
        );
        queue.RejectForRuntime(
            std::move(entry.submit),
            result,
            _recoverable
        );
        if (_next_unconsumed_source != nullptr) {
            *_next_unconsumed_source = source_index + 1;
        }
    }

    LOG_ERROR(
        "[RHIExecutor][Vulkan] reject batch={} sources={} reason={}",
        _batch.sequence,
        _batch.submits.size() - first_source,
        _reason
    );
}


void VulkanSubmissionExecutor::DrainBatchSubmissionTasks(const std::shared_ptr<BatchExecution>& _execution) {
    if (_execution->submission_tasks_done) {
        // Seal before waiting: this batch is itself among the pending futures.
        _execution->Seal();
        DrainPipelineBatches();
    }
}

void VulkanSubmissionExecutor::RejectRemainingSources(
    RHISubmissionBatch&                    _batch,
    const std::shared_ptr<BatchExecution>& _execution,
    size_t                                 _begin,
    VkResult                               _result,
    std::string_view                       _reason,
    bool                                   _recoverable,
    size_t&                                _first_unconsumed_source
) {
    if (_result == VK_SUCCESS) {
        _result = VK_ERROR_UNKNOWN;
    }
    _execution->PublishSuffixRejection(_begin, static_cast<int32>(_result), _recoverable, _reason);
    if (_execution->submission_tasks_done) {
        _execution->PublishFailure(_begin, static_cast<int32>(_result), _recoverable);
        DrainBatchSubmissionTasks(_execution);
    } else {
        // Preserve accepted GPU tails while ending the failed async scope.
        ResetStreamScope();
    }
    if (!_recoverable) {
        LatchHardFailure({_batch.sequence, _begin}, static_cast<int32>(_result));
    }
    _first_unconsumed_source = std::min(_begin, _batch.submits.size());
    RejectBatch(std::move(_batch), static_cast<int32>(_result), _reason, _recoverable, _first_unconsumed_source, &_first_unconsumed_source);
    _first_unconsumed_source = _batch.submits.size();
}


void VulkanSubmissionExecutor::RejectUnhandedSources(
    RHISubmissionBatch& _batch,
    const std::shared_ptr<BatchExecution>& execution,
    std::span<SubmissionSource> sources,
    VkResult result
) noexcept {
    assert(!sources.empty());
    const size_t group_end = sources.back().source_index + 1;
    if (result == VK_SUCCESS) {
        result = VK_ERROR_UNKNOWN;
    }
    if (execution->submission_tasks_done) {
        DrainBatchSubmissionTasks(execution);
    }
    size_t rejection_begin = group_end;
    for (const auto& slot : sources) {
        if (!slot.handed_off) {
            rejection_begin = std::min(rejection_begin, slot.source_index);
        }
    }
    if (rejection_begin < group_end) {
        execution->PublishSuffixRejection(rejection_begin, static_cast<int32>(result), false, "parallel Translate group failed before Completion notification");
    }
    for (auto& slot : sources) {
        if (slot.handed_off) {
            continue;
        }
        auto& entry = _batch.submits[slot.source_index];
        if (slot.recorded) {
            RejectRecordedSourceForRuntime(std::move(*slot.recorded), result, false);
            slot.recorded.reset();
        } else if (!slot.attempted) {
            RejectSourceForRuntime(slot.queue_type, std::move(entry.submit), result, false);
        }
        slot.handed_off = true;
    }
}


} // namespace Moer::Render
