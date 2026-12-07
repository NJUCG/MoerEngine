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

VulkanSubmissionExecutor::VulkanSubmissionExecutor(uint32 _batch_window) :
    batch_window(
        RHISubmissionPipelinePolicy::ClampBatchWindow(_batch_window)
    ) {
    const size_t           configured_batch_window = batch_window;
    const RHIQueueTopology queue_topology =
        RenderDevice::Get().GetQueueTopology();
    runtime_queues_share_native_lane =
        RHISubmissionPipelinePolicy::HasAvailableNativeLaneAlias(
            queue_topology
        );
    // Logical queue wrappers own independent transferable gates. Keep one
    // batch in flight whenever any available Graphics/Compute/Copy pair
    // aliases so those gates cannot admit two packets for one native lane.
    batch_window =
        RHISubmissionPipelinePolicy::ResolveEffectiveBatchWindow(
            _batch_window, queue_topology
        );

    auto& graphics_queue = static_cast<VulkanCommandQueue&>(
        RenderDevice::Get().GetCommandQueue(EQueueType::Graphics)
    );
    auto& compute_queue = static_cast<VulkanCommandQueue&>(
        RenderDevice::Get().GetCommandQueue(EQueueType::Compute)
    );
    auto& copy_queue =
        static_cast<VulkanCopyQueue&>(RenderDevice::Get().GetCopyQueue());
    bool graphics_claimed = false;
    bool compute_claimed  = false;
    bool copy_claimed     = false;
    try {
        graphics_claimed = graphics_queue.ClaimRuntimeOwnership();
        if (!graphics_claimed) {
            throw std::runtime_error(
                "Vulkan Graphics queue is already claimed by an executor"
            );
        }
        compute_claimed = compute_queue.ClaimRuntimeOwnership();
        if (!compute_claimed) {
            throw std::runtime_error(
                "Vulkan Compute queue is already claimed by an executor"
            );
        }
        copy_claimed = copy_queue.ClaimRuntimeOwnership();
        if (!copy_claimed) {
            throw std::runtime_error(
                "Vulkan Copy queue is already claimed by an executor"
            );
        }
        claims_owned = true;

        submission_thread = std::jthread([this] {
            RunSubmissionThread();
        });
        translate_thread  = std::jthread([this] {
            RunTranslateThread();
        });
        LOG_INFO(
            "[RHIExecutor][Vulkan] ownership runtime started "
            "Executor=1 TranslateCoordinator=1 TranslateWorkers=TaskGraph "
            "Submission=1 configured_batch_window={} batch_window={} "
            "runtime_native_alias={}",
            configured_batch_window,
            batch_window,
            runtime_queues_share_native_lane
        );
    } catch (...) {
        graphics_queue.CancelRuntimeDependencyWaits();
        compute_queue.CancelRuntimeDependencyWaits();
        copy_queue.CancelRuntimeDependencyWaits();
        if (translate_thread.joinable()) {
            {
                std::lock_guard lock(mutex);
                accepting         = false;
                constructor_abort = true;
            }
            cv.notify_all();
            translate_thread.join();
        }
        if (submission_thread.joinable()) {
            StopSubmissionThread();
        }
        if (copy_claimed) {
            copy_queue.ReleaseRuntimeOwnership();
        }
        if (compute_claimed) {
            compute_queue.ReleaseRuntimeOwnership();
        }
        if (graphics_claimed) {
            graphics_queue.ReleaseRuntimeOwnership();
        }
        claims_owned = false;
        throw;
    }
}

VulkanSubmissionExecutor::~VulkanSubmissionExecutor() {
    ShutDown();
    if (claims_owned) {
        auto& graphics_queue = static_cast<VulkanCommandQueue&>(
            RenderDevice::Get().GetCommandQueue(EQueueType::Graphics)
        );
        auto& compute_queue = static_cast<VulkanCommandQueue&>(
            RenderDevice::Get().GetCommandQueue(EQueueType::Compute)
        );
        auto& copy_queue =
            static_cast<VulkanCopyQueue&>(RenderDevice::Get().GetCopyQueue());
        copy_queue.ReleaseRuntimeOwnership();
        compute_queue.ReleaseRuntimeOwnership();
        graphics_queue.ReleaseRuntimeOwnership();
        claims_owned = false;
    }
}


void VulkanSubmissionExecutor::Enqueue(RHISubmissionBatch&& _batch) {
    static_assert(
        std::is_nothrow_move_assignable_v<RHISubmissionBatch>,
        "backend FIFO publication requires a nonthrowing batch handoff"
    );
    bool rejected = false;
    {
        std::lock_guard lock(mutex);
        if (!accepting) {
            rejected = true;
        } else {
            // Allocate the deque slot before moving the batch. If allocation
            // throws, RHIExecutor still owns an intact batch and can reject
            // every signal/receipt. The subsequent assignment is statically
            // required to be nonthrowing.
            requests.emplace_back();
            WorkerRequest& request = requests.back();
            request.kind           = ERequestKind::Submit;
            request.batch          = std::move(_batch);
        }
    }
    if (rejected) {
        // User completion callbacks must never run while the backend FIFO lock
        // is held: they may enqueue more RHI work or acquire unrelated locks.
        RejectBatch(
            std::move(_batch),
            static_cast<int32>(VK_ERROR_UNKNOWN),
            "submission runtime is stopping or stopped",
            true
        );
        return;
    }
    cv.notify_one();
}

void VulkanSubmissionExecutor::Sync(ERHISyncDepth _depth) {
    std::promise<void> reply;
    auto               completion = reply.get_future();
    {
        std::lock_guard lock(mutex);
        if (!accepting) {
            throw std::runtime_error("Sync rejected during shutdown");
        }
        requests.emplace_back(
            WorkerRequest{
                .kind       = ERequestKind::Sync,
                .sync_depth = _depth,
                .reply      = std::move(reply),
            }
        );
    }
    cv.notify_one();
#if MOER_VULKAN_TEST_SUPPORT
    NotifyVulkanBackendSyncWait();
#endif
    completion.get();
}

void VulkanSubmissionExecutor::Flush() {
    // Enqueue publishes directly to the runtime FIFO and wakes its owner.
    // Flush does not wait; Sync is the explicit host boundary.
    cv.notify_one();
}

void VulkanSubmissionExecutor::BeginShutdown() noexcept {
    try {
        auto& graphics_queue = static_cast<VulkanCommandQueue&>(
            RenderDevice::Get().GetCommandQueue(EQueueType::Graphics)
        );
        auto& compute_queue = static_cast<VulkanCommandQueue&>(
            RenderDevice::Get().GetCommandQueue(EQueueType::Compute)
        );
        auto& copy_queue =
            static_cast<VulkanCopyQueue&>(RenderDevice::Get().GetCopyQueue());

        // A Submission owner can be blocked waiting for a producer timeline
        // which shutdown has stopped admitting. Publish cancellation without
        // waiting for the backend FIFO so concurrent Sync calls can drain.
        graphics_queue.CancelRuntimeDependencyWaits();
        compute_queue.CancelRuntimeDependencyWaits();
        copy_queue.CancelRuntimeDependencyWaits();
    } catch (...) {
        // RenderDevice queue access is expected to remain valid until backend
        // destruction. Keep this hook noexcept so lifecycle cleanup can still
        // advance if that contract is broken by an exceptional teardown.
    }
}

void VulkanSubmissionExecutor::ShutDown() {
    BeginShutdown();
    bool                     join_owner = false;
    std::shared_future<void> completion;
    {
        std::lock_guard lock(mutex);
        if (stopped) {
            return;
        }
        completion = stop_completion;
    }
    // Allocate the reply before changing lifecycle state; failure remains retryable.
    std::optional<std::promise<void>> reply;
    std::shared_future<void>          candidate;
    if (!completion.valid()) {
        reply.emplace();
        candidate = reply->get_future().share();
    }
    {
        std::lock_guard lock(mutex);
        if (stopped) {
            return;
        }
        if (!stop_completion.valid()) {
            requests.emplace_back(WorkerRequest{
                .kind       = ERequestKind::Stop,
                .sync_depth = ERHISyncDepth::Present,
                .reply      = std::move(reply),
            });
            stop_completion = std::move(candidate);
            join_owner      = true;
        }
        accepting  = false;
        completion = stop_completion;
    }
    cv.notify_one();
    completion.get();
    if (join_owner) {
        if (translate_thread.joinable()) {
            translate_thread.join();
        }
        {
            std::lock_guard lock(mutex);
            stopped = true;
        }
        cv.notify_all();
    } else {
        std::unique_lock lock(mutex);
        cv.wait(lock, [this] {
            return stopped;
        });
    }
}

void VulkanSubmissionExecutor::RunTranslateThread() {
    Platform::SetCurrentThreadName("Moer Vulkan Translate");
    RHIThreadRoleScope owner_scope(ERHIThreadRole::Translate);
    while (true) {
        WorkerRequest request{};
        {
            std::unique_lock lock(mutex);
            cv.wait(lock, [this] {
                return constructor_abort || !requests.empty();
            });
            if (constructor_abort && requests.empty()) {
                break;
            }
            request = std::move(requests.front());
            requests.pop_front();
        }

        MOER_PROFILE_SCOPE("Vulkan.ProcessWorkerRequest");
        size_t                                                    first_unconsumed_source = 0;
        std::shared_ptr<BatchExecution>                           execution;
        const VulkanSubmissionDetail::WorkerRequestDispatchResult dispatch_result =
            VulkanSubmissionDetail::DispatchWorkerRequestNoexcept(
                request.kind,
                [&] {
                    if (request.kind == ERequestKind::Submit) {
                        ProcessBatch(request.batch, first_unconsumed_source, execution);
                    } else {
                        DrainPipelineBatches();
                        ProcessSync(request.sync_depth);
                    }
                },
                [&] {
                    // ProcessBatch may throw before it reaches the ordinary
                    // pipeline admission/drain decision. Preserve the
                    // already-admitted stream prefix before publishing any
                    // rejection markers for this request.
                    DrainPipelineBatches();
                    LatchHardFailure(
                        SubmissionPosition{
                            request.batch.sequence,
                            first_unconsumed_source,
                        },
                        static_cast<int32>(VK_ERROR_UNKNOWN)
                    );
                    RejectBatch(
                        std::move(request.batch),
                        static_cast<int32>(VK_ERROR_UNKNOWN),
                        "unhandled submission request exception",
                        false,
                        first_unconsumed_source,
                        &first_unconsumed_source
                    );
                },
                [&](const std::exception_ptr& _failure) {
                    // Stop must still release its waiter so ShutDown can join
                    // the owners. Sync reports failure for every requested depth.
                    CompleteRequest(
                        request.reply,
                        request.kind == ERequestKind::Sync ?
                            _failure :
                            std::exception_ptr{}
                    );
                },
                [&](VulkanSubmissionDetail::EWorkerRequestFailurePhase _phase,
                    const std::exception_ptr&                          _exception) {
                    LatchHardFailure(
                        SubmissionPosition{
                            request.batch.sequence,
                            first_unconsumed_source,
                        },
                        static_cast<int32>(VK_ERROR_UNKNOWN)
                    );
                    ReportRequestFailure(request.kind, _phase, _exception);
                }
            );
        if (dispatch_result.stop) {
            break;
        }
    }
    StopSubmissionThread();
}

bool VulkanSubmissionExecutor::EnqueueSubmissionWork(SubmissionWork&& _work) {
    {
        std::lock_guard lock(submission_mutex);
        if (!submission_accepting) {
            return false;
        }
        submission_work.emplace_back(std::move(_work));
    }
    submission_cv.notify_one();
    return true;
}

void VulkanSubmissionExecutor::RunSubmissionThread() {
    Platform::SetCurrentThreadName("Moer Vulkan Submission");
    RHIThreadRoleScope owner_scope(ERHIThreadRole::Submission);
    while (true) {
        SubmissionWork work{};
        {
            std::unique_lock lock(submission_mutex);
            submission_cv.wait(lock, [this] {
                return !submission_accepting || !submission_work.empty();
            });
            if (submission_work.empty()) {
                assert(!submission_accepting);
                break;
            }
            work = std::move(submission_work.front());
            submission_work.pop_front();
        }
        if (work.valid()) {
            MOER_PROFILE_SCOPE("Vulkan.ExecuteSubmissionWork");
            // packaged_task captures exceptions and publishes them to the
            // waiting Translate owner; none may escape this service thread.
            work();
        }
    }
}

void VulkanSubmissionExecutor::StopSubmissionThread() {
    {
        std::lock_guard lock(submission_mutex);
        submission_accepting = false;
    }
    submission_cv.notify_all();
    if (submission_thread.joinable()) {
        submission_thread.join();
    }
}

void VulkanSubmissionExecutor::WaitForPipelineCapacity() {
    while (pending_submission_batches.size() >= batch_window) {
        MOER_PROFILE_SCOPE("Vulkan.WaitForPipelineCapacity");
        auto completion = std::move(pending_submission_batches.front());
        pending_submission_batches.pop_front();
        completion.get();
    }
}

void VulkanSubmissionExecutor::DrainPipelineBatches() {
    assert(
        GetCurrentRHIThreadRole() != ERHIThreadRole::Submission &&
        "Submission owner must not wait on its own pipeline work"
    );
    while (!pending_submission_batches.empty()) {
        auto completion = std::move(pending_submission_batches.front());
        pending_submission_batches.pop_front();
        completion.get();
    }
}

void VulkanSubmissionExecutor::ResetStreamScope() noexcept {
    active_async_queue_scope = 0;
    async_scope_entry_frontier.fill(std::nullopt);
    async_scope_seen_queues.fill(false);
}

void VulkanSubmissionExecutor::AppendFrontierWaits(
    CmdSubmit&           _submit,
    EQueueType           _queue,
    const QueueFrontier& _frontier
) const {
    const auto topology = RenderDevice::Get().GetQueueTopology();
    for (size_t index = 0; index < _frontier.size(); ++index) {
        if (!_frontier[index] || SameNativeQueue(topology, static_cast<EQueueType>(index), _queue)) {
            continue;
        }
        const WaitEvent event  = *_frontier[index];
        const bool      exists = std::any_of(
            _submit.wait_events.begin(), _submit.wait_events.end(), [&](const WaitEvent& candidate) {
                return candidate.timeline_handle == event.timeline_handle && candidate.value == event.value;
            }
        );
        if (!exists) {
            _submit.wait_events.emplace_back(event);
        }
    }
}

bool VulkanSubmissionExecutor::HasForeignAliasedFrontier(EQueueType _queue) const {
    const auto topology = RenderDevice::Get().GetQueueTopology();
    for (size_t index = 0; index < gpu_frontier.size(); ++index) {
        const auto source_queue = static_cast<EQueueType>(index);
        if (gpu_frontier[index] && source_queue != _queue && SameNativeQueue(topology, source_queue, _queue)) {
            return true;
        }
    }
    return false;
}

void VulkanSubmissionExecutor::PrepareStreamSubmit(
    CmdSubmit& _submit,
    EQueueType _queue
) {
    const RHIQueueTopology queue_topology =
        RenderDevice::Get().GetQueueTopology();
    auto mark_scope_queue_seen = [&] {
        for (size_t index = 0; index < async_scope_seen_queues.size();
             ++index) {
            if (SameNativeQueue(queue_topology, static_cast<EQueueType>(index), _queue)) {
                async_scope_seen_queues[index] = true;
            }
        }
    };

    const uint64 async_scope = _submit.async_queue_scope;
    if (async_scope == 0) {
        ResetStreamScope();
        AppendFrontierWaits(_submit, _queue, gpu_frontier);
        return;
    }

    if (active_async_queue_scope != async_scope) {
        active_async_queue_scope   = async_scope;
        async_scope_entry_frontier = gpu_frontier;
        async_scope_seen_queues.fill(false);
        if (!logged_async_queue_scope) {
            LOG_INFO(
                "[RHIExecutor][Vulkan][AsyncQueueScope] "
                "mode=dependency-led native_submit_owner=serial "
                "legacy_boundary=frontier"
            );
            logged_async_queue_scope = true;
        }
    }

    const size_t queue_index = static_cast<size_t>(_queue);
    if (!async_scope_seen_queues[queue_index]) {
        AppendFrontierWaits(_submit, _queue, async_scope_entry_frontier);
        mark_scope_queue_seen();
    }
}

void VulkanSubmissionExecutor::UpdateStreamFrontier(
    EQueueType _queue,
    WaitEvent  _completion,
    bool       _collapse
) {
    const RHIQueueTopology queue_topology =
        RenderDevice::Get().GetQueueTopology();
    if (_collapse) {
        gpu_frontier.fill(std::nullopt);
    } else {
        for (size_t index = 0; index < gpu_frontier.size(); ++index) {
            if (SameNativeQueue(queue_topology, static_cast<EQueueType>(index), _queue)) {
                gpu_frontier[index].reset();
            }
        }
    }
    gpu_frontier[static_cast<size_t>(_queue)] = _completion;
}

void VulkanSubmissionExecutor::LatchHardFailure(
    SubmissionPosition _position,
    int32              _result
) noexcept {
    std::lock_guard lock(hard_failure_mutex);
    const bool      earlier =
        !hard_failure_position || _position < *hard_failure_position;
    if (!earlier) {
        return;
    }
    hard_failure_position = _position;
    hard_failure_result =
        _result == static_cast<int32>(VK_SUCCESS) ?
            static_cast<int32>(VK_ERROR_UNKNOWN) :
            _result;
}

bool VulkanSubmissionExecutor::IsHardFailureAtOrBefore(
    SubmissionPosition _position,
    int32*             _result
) const noexcept {
    std::lock_guard lock(hard_failure_mutex);
    if (!hard_failure_position.has_value()) {
        return false;
    }
    const bool rejected =
        *hard_failure_position <= _position;
    if (rejected && _result != nullptr) {
        *_result = hard_failure_result;
    }
    return rejected;
}

std::optional<VulkanPendingSubmission> VulkanSubmissionExecutor::TranslateSourceForRuntime(
    EQueueType  _queue,
    CmdSubmit&& _submit
) noexcept {
    if (_queue == EQueueType::Copy) {
        auto& queue   = static_cast<VulkanCopyQueue&>(RenderDevice::Get().GetCopyQueue());
        auto  pending = queue.ReserveSubmission(std::move(_submit));
        queue.device.GetCommandRecorder(_queue).Record(pending);
        return pending;
    }
    if (_queue == EQueueType::Graphics || _queue == EQueueType::Compute) {
        auto& queue   = static_cast<VulkanCommandQueue&>(RenderDevice::Get().GetCommandQueue(_queue));
        auto  pending = queue.ReserveSubmission(std::move(_submit));
        queue.vk_device.GetCommandRecorder(_queue).Record(pending);
        return pending;
    }

    RejectSourceForRuntime(
        _queue,
        std::move(_submit),
        VK_ERROR_UNKNOWN,
        false
    );
    return {};
}

VulkanSubmissionResult VulkanSubmissionExecutor::SubmitRecordedSourceForRuntime(
    VulkanPendingSubmission _packet,
    BatchExecution*         _execution,
    size_t                  _reject_from
) noexcept {
    // Own the packet and execution lease through failure publication and the
    // transfer to Completion. No exception may unwind accepted GPU work.
    auto submit_and_enqueue_completion = [&](auto& _queue) noexcept {
        const VulkanSubmissionResult result = _queue.SubmitRecordedForRuntime(_packet);
        if (!result.outcome.Succeeded() && !result.WasSubmitted() && _execution != nullptr) {
            const int32 failure_result = result.outcome.result == VK_SUCCESS ?
                                             static_cast<int32>(VK_ERROR_UNKNOWN) :
                                             static_cast<int32>(result.outcome.result);
            const bool  recoverable    = result.IsRecoverableRejection();
            _execution->PublishSuffixRejection(
                _reject_from,
                failure_result,
                recoverable,
                recoverable ? "Vulkan submission suffix was rejected before Completion notification" :
                              "Vulkan submission suffix failed before Completion notification"
            );
        }
        if (!_packet.completion_enqueued) {
            _queue.CommitRuntimeSubmitCompletion(_packet, *_packet.submission_outcome);
        }
        return result;
    };

    const EQueueType queue_type = _packet.context.queue_type;
    if (queue_type == EQueueType::Copy) {
        auto& queue = static_cast<VulkanCopyQueue&>(RenderDevice::Get().GetCopyQueue());
        return submit_and_enqueue_completion(queue);
    }
    assert(queue_type == EQueueType::Graphics || queue_type == EQueueType::Compute);
    auto& queue = static_cast<VulkanCommandQueue&>(RenderDevice::Get().GetCommandQueue(queue_type));
    return submit_and_enqueue_completion(queue);
}


void VulkanSubmissionExecutor::ProcessSync(ERHISyncDepth _depth) {
    RunOnSubmissionThreadAndWait([this, _depth] {
        LOG_INFO(
            "[RHIExecutor][Vulkan] sync begin depth={} copy_timeline={}",
            static_cast<uint32>(_depth),
            last_copy_timeline
        );
        // Runtime-side rejections deliberately own no GPU timeline.  Drain
        // every Completion queue by its independent CPU retirement serial so
        // Sync also observes callbacks/fence failure for those packets.
        RenderDevice::Get().GetCommandQueue(EQueueType::Graphics).Sync();
        RenderDevice::Get().GetCommandQueue(EQueueType::Compute).Sync();
        RenderDevice::Get().GetCopyQueue().Sync(last_copy_timeline);
        if (_depth == ERHISyncDepth::Present) {
            // Without per-Present fences, swapchain lifecycle boundaries
            // require a coarse idle wait after queue-local completion.
            RenderDevice::Get().WaitIdle();
        }
    });
    gpu_frontier.fill(std::nullopt);
    ResetStreamScope();
    last_copy_timeline = 0;
    LOG_INFO("[RHIExecutor][Vulkan] sync complete depth={}", static_cast<uint32>(_depth));
}

void VulkanSubmissionExecutor::CompleteRequest(std::optional<std::promise<void>>& completion, std::exception_ptr failure) {
    if (!completion) {
        return;
    }
    if (failure) {
        completion->set_exception(std::move(failure));
    } else {
        completion->set_value();
    }
    completion.reset();
}

} // namespace Moer::Render
