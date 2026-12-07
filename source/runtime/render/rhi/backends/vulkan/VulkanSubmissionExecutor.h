#pragma once

#include "VulkanSubmission.h"
#include "VulkanSubmissionRequestDispatch.h"
#include "rhi/RHISubmissionPipelinePolicy.h"
#include "rhi/executor/RHIExecutorBackend.h"

#include <condition_variable>
#include <deque>
#include <exception>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>

namespace Moer::Render {
namespace VulkanSubmissionDetail {
struct VulkanSegmentMaterializationResult;
}

// Schedules Vulkan recording and ordered native submission.
// Translate may record independent lanes in parallel; Submission owns queue operations.
// Native queues handle GPU completion and resource retirement.
class VulkanSubmissionExecutor final : public RHIBackendExecutor {
public:
    // Executor lifetime and native queue ownership.
    explicit VulkanSubmissionExecutor(uint32 batch_window = 2);
    ~VulkanSubmissionExecutor() override;

    // Publish ordered work and request explicit host synchronization.
    void Enqueue(RHISubmissionBatch&& batch) override;
    void Sync(ERHISyncDepth depth = ERHISyncDepth::RHI) override;
    void Flush() override;

    // Cancel dependency waits and stop the worker threads.
    void BeginShutdown() noexcept override;
    void ShutDown() override;

private:
    // Types used by input dispatch, GPU dependencies and failure ordering.
    using QueueFrontier      = StaticArray<std::optional<WaitEvent>, static_cast<size_t>(EQueueType::Num)>;
    using ERequestKind       = VulkanSubmissionDetail::EWorkerRequestKind;
    using SubmissionWork     = std::packaged_task<void()>;
    using SubmissionPosition = std::pair<uint64, size_t>; // Batch sequence, executable source index.

    // One input operation. Sync/Stop carry a CPU reply, independent of GPU completion.
    struct WorkerRequest {
        ERequestKind                      kind{ERequestKind::Submit};
        RHISubmissionBatch                batch{};
        ERHISyncDepth                     sync_depth{ERHISyncDepth::RHI};
        std::optional<std::promise<void>> reply{};
    };

    // One executable source throughout Translate and Submission. After handoff,
    // only Submission touches recorded; failure observers remain strongly owned.
    struct SubmissionSource {
        // Executable identity, destination queue and async dependency scope.
        size_t        source_index{0};
        SubmissionKey key{};
        EQueueType    queue_type{EQueueType::Ignore};
        uint64        async_queue_scope{0};

#if MOER_VULKAN_TEST_SUPPORT
        // Test-only provenance from the original source and its segments.
        uint32 original_source_index{0};
        uint32 source_segment_index{0};
        uint32 source_segment_count{1};
        bool   cross_native_predecessor_wait{false};
#endif

        // Recording progress and packet ownership during the thread handoff.
        bool                                   attempted{false};  // Translation started.
        bool                                   handed_off{false}; // Translate no longer owns the source.
        std::optional<VulkanPendingSubmission> recorded{};

        // Notification handles survive packet moves; publication_mutex protects their state.
        Array<std::pair<FenceRef, uint64>> signals{};
        Array<GpuCompletionToken>          gpu_completion_tokens{};
        GpuCompletionPublishBatch          gpu_completion_batch{};
        Array<QueryToken>                  query_tokens{};
        QueryPublishBatch                  query_batch{};
        uint64                             publication_epoch{0}; // Zero until failure publication claims this source.
    };

    // Owns source records, early failure publication and bounded CPU dispatch.
    // GPU completion and resource retirement stay with each native queue.
    struct BatchExecution {
        explicit BatchExecution(RHISubmissionBatch& batch, bool pipeline);

        // Track CPU Submission tasks; sealing prevents further additions.
        void AddWork() noexcept;
        void FinishWork() noexcept;
        void Seal() noexcept;

        // Reject a source suffix and publish its terminal observations.
        void                                                PublishSuffixRejection(size_t first, int32 result, bool recoverable, std::string_view reason) noexcept;
        void                                                PublishFailure(size_t reject_from, int32 result, bool recoverable) noexcept;
        [[nodiscard]] std::optional<VulkanSubmissionResult> ReadFailure(size_t source_index) const noexcept;

        // Batch identity and source records retained across thread handoff.
        uint64                  sequence{0};
        Array<SubmissionSource> sources{};

        // CPU Submission work has drained; GPU completion remains queue-owned.
        std::optional<std::promise<void>>                   submission_tasks_done{};
        RHISubmissionPipelinePolicy::PipelineBatchWorkState work_state{};

        // Suffix failure state and reentrant notification publication.
        std::recursive_mutex                                publication_mutex{};
        mutable std::mutex                                  failure_mutex{}; // Released before publishing external notifications.
        size_t                                              reject_from{std::numeric_limits<size_t>::max()};
        VulkanSubmissionResult                              failure{};
        uint64                                              next_publication_epoch{1};
    };

    // Worker loops and dispatch to the single Submission owner.
    void RunTranslateThread();
    void RunSubmissionThread();
    bool EnqueueSubmissionWork(SubmissionWork&& work);
    void StopSubmissionThread();

    template<typename Function>
    auto RunOnSubmissionThreadAndWait(Function&& function) -> std::invoke_result_t<Function> {
        using Result = std::invoke_result_t<Function>;

        std::packaged_task<Result()> typed_task(std::forward<Function>(function));
        std::future<Result>          result = typed_task.get_future();
        SubmissionWork               work([task = std::move(typed_task)]() mutable {
            task();
        });
        if (!EnqueueSubmissionWork(std::move(work))) {
            throw std::runtime_error("Vulkan Submission owner is not accepting work");
        }
        return result.get();
    }

    // Batch admission and ordered source scheduling on Translate.
    void ProcessBatch(RHISubmissionBatch& batch, size_t& first_unconsumed_source, std::shared_ptr<BatchExecution>& execution_state);
    bool PrepareBatch(
        RHISubmissionBatch&                                         batch,
        size_t&                                                     first_unconsumed_source,
        VulkanSubmissionDetail::VulkanSegmentMaterializationResult& materialization
    );
    bool CanPipelineBatch(const RHISubmissionBatch& batch) const;
    bool PrepareSource(RHISubmissionBatch& batch, size_t source_index, bool pipeline);
    void RejectUnhandedSources(
        RHISubmissionBatch& batch,
        const std::shared_ptr<BatchExecution>& execution,
        std::span<SubmissionSource> sources,
        VkResult result
    ) noexcept;
    bool ProcessParallelSources(
        RHISubmissionBatch&                    batch,
        const std::shared_ptr<BatchExecution>& execution,
        size_t                                 begin,
        size_t                                 end,
        size_t&                                first_unconsumed_source
    );
    bool ProcessSerialSource(
        RHISubmissionBatch&                    batch,
        const std::shared_ptr<BatchExecution>& execution,
        size_t                                 source_index,
        size_t&                                first_unconsumed_source
    );

    // Record RHI commands into owning Vulkan submission packets.
    void RecordSource(uint64 sequence, SubmissionSource& source, CmdSubmit&& submit) noexcept;
    bool TranslateWave(RHISubmissionBatch& batch, std::span<SubmissionSource*> sources);
    [[nodiscard]] std::optional<VulkanPendingSubmission> TranslateSourceForRuntime(
        EQueueType  queue,
        CmdSubmit&& submit
    ) noexcept;

    // Hand recorded packets to Submission and commit native submission decisions.
    bool EnqueuePipelineSource(const std::shared_ptr<BatchExecution>& execution, size_t source_index);
    void ExecutePipelineSource(const std::shared_ptr<BatchExecution>& batch, size_t source_index) noexcept;
    VulkanSubmissionResult SubmitSourceAndWait(
        const std::shared_ptr<BatchExecution>& execution,
        size_t                                 source_index,
        VulkanPendingSubmission&               packet
    );
    [[nodiscard]] VulkanSubmissionResult SubmitRecordedSourceForRuntime(
        VulkanPendingSubmission packet,
        BatchExecution*         execution   = nullptr,
        size_t                  reject_from = 0
    ) noexcept;

    // Bound outstanding CPU submission batches and drain their tasks.
    void WaitForPipelineCapacity();
    void DrainPipelineBatches();
    void DrainBatchSubmissionTasks(const std::shared_ptr<BatchExecution>& execution);

    // GPU dependency tails and entry dependencies for async queue scopes.
    void PrepareStreamSubmit(CmdSubmit& submit, EQueueType queue);
    void AdvanceSourceFrontier(const SubmissionSource& source, WaitEvent completion);
    void UpdateStreamFrontier(EQueueType queue, WaitEvent completion, bool collapse);
    void AppendFrontierWaits(CmdSubmit& submit, EQueueType queue, const QueueFrontier& frontier) const;
    bool HasForeignAliasedFrontier(EQueueType queue) const;
    void ResetStreamScope() noexcept;

    // Present and explicit synchronization boundaries.
    void ProcessPresent(
        RHISubmissionBatch&                    batch,
        const std::shared_ptr<BatchExecution>& execution,
        size_t&                                first_unconsumed_source
    );
    void ProcessSync(ERHISyncDepth depth);

    // Reject unconsumed work and retain the earliest hard-failure boundary.
    void RejectRemainingSources(
        RHISubmissionBatch&                    batch,
        const std::shared_ptr<BatchExecution>& execution,
        size_t                                 begin,
        VkResult                               result,
        std::string_view                       reason,
        bool                                   recoverable,
        size_t&                                first_unconsumed_source
    );
    void RejectBatch(
        RHISubmissionBatch&& batch,
        int32                result,
        std::string_view     reason,
        bool                 recoverable,
        size_t               first_source           = 0,
        size_t*              next_unconsumed_source = nullptr
    );
    void RejectRecordedSourceForRuntime(VulkanPendingSubmission&& packet, VkResult result, bool recoverable) noexcept;
    void RejectSourceForRuntime(
        EQueueType  queue,
        CmdSubmit&& submit,
        VkResult    result,
        bool        recoverable
    ) noexcept;
    [[nodiscard]] VkResult GetQueueFaultResult(EQueueType queue) const noexcept;
    void                   LatchHardFailure(SubmissionPosition position, int32 result) noexcept;
    [[nodiscard]] bool     IsHardFailureAtOrBefore(SubmissionPosition position, int32* result = nullptr) const noexcept;

    // Reply to control requests and report worker exceptions.
    void CompleteRequest(std::optional<std::promise<void>>& completion, std::exception_ptr failure = {});
    void ReportRequestFailure(
        ERequestKind                                       kind,
        VulkanSubmissionDetail::EWorkerRequestFailurePhase phase,
        const std::exception_ptr&                          exception
    ) noexcept;

    // Input FIFO, Translate worker lifetime and native queue ownership.
    std::mutex                    mutex{};
    std::condition_variable_any   cv{};
    std::deque<WorkerRequest>     requests{};
    std::jthread                  translate_thread{};
    bool                          accepting{true};
    bool                          constructor_abort{false};
    bool                          stopped{false};
    bool                          claims_owned{false};

    // One-time topology and scheduling diagnostics.
    bool                          logged_multi_source_topology{false};
    bool                          logged_multi_segment_topology{false};
    bool                          logged_async_queue_scope{false};
    bool                          logged_parallel_translate_wave{false};
    bool                          logged_cross_batch_pipeline{false};

    // Shared Stop reply for concurrent shutdown callers.
    std::shared_future<void>      stop_completion{};

    // Bounded CPU pipeline window and pending batch task completions.
    size_t                        batch_window{2};
    bool                          runtime_queues_share_native_lane{false};
    std::deque<std::future<void>> pending_submission_batches{};

    // Global hard-failure position shared by Translate and Submission.
    mutable std::mutex                hard_failure_mutex{};
    std::optional<SubmissionPosition> hard_failure_position{};
    int32                             hard_failure_result{0};

    // Accepted GPU tails used by ordinary submissions, Present and Sync.
    uint64                                                  last_copy_timeline{0};
    QueueFrontier                                           gpu_frontier{};

    // Async-scope entry snapshot and the native lanes already attached to it.
    uint64                                                  active_async_queue_scope{0};
    QueueFrontier                                           async_scope_entry_frontier{};
    StaticArray<bool, static_cast<size_t>(EQueueType::Num)> async_scope_seen_queues{};

    // Internal FIFO and lifetime of the single Submission owner.
    std::mutex                  submission_mutex{};
    std::condition_variable_any submission_cv{};
    std::deque<SubmissionWork>  submission_work{};
    std::jthread                submission_thread{};
    bool                        submission_accepting{true};
};

} // namespace Moer::Render
