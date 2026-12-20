#pragma once

#include "RenderAPI.h"
#include "rhi/RHISubmissionPipelinePolicy.h"
#include "rhi/executor/RHIExecutorBackend.h"
#include "rhi/executor/RHIExecutorWorkQueue.h"

#include <condition_variable>
#include <memory>
#include <mutex>

namespace Moer::Render {

struct RHIRecordingFencePoint {
    FenceRef fence{};
    uint64   value{0};
};

struct RHIRecordingSubmitMetadata {
    std::optional<std::string>                 debug_label{};
    float4                                     debug_label_color{GpuMarkerPalette::Pass()};
    std::optional<ERHIProfilingPhase>          profiling_phase{};
    std::optional<ERHITranslateExecutionClass> translate_execution_class{};
    Array<RHIRecordingFencePoint> wait_fences{};
    Array<RHIRecordingFencePoint> signal_fences{};
    /**
     * Non-zero scopes opt a contiguous graph transaction into dependency-led
     * cross-native-queue overlap. Zero preserves the legacy total GPU order.
     */
    uint64 async_queue_scope{0};
};

// Producer-side description. Only the graph and its recording hooks observe
// per-range progress. The executor receives a complete immutable batch.
struct RHIRecordingSource {
    SharedPtr<CommandList>     command_list{};
    RHIRecordingGateView       completion{};
    RHIRecordingGateView       commit{};
    RHIRecordingSubmitMetadata submit_metadata{};
    // Refreshed when the graph registers this command generation.
    GpuCompletionCancellationView gpu_completion_cancellation{};
    QueryCancellationView         query_cancellation{};
};

// One FIFO position for an entire graph. The producer owns this object, adds
// ranges before dispatch and joins every worker before publishing or abandoning
// it. Shutdown can cancel host waits without acquiring any mutable command list.
class RENDER_API RHIRecordingBatch final {
public:
    RHIRecordingBatch(const RHIRecordingBatch&) = delete;
    RHIRecordingBatch& operator=(const RHIRecordingBatch&) = delete;
    ~RHIRecordingBatch();

    void AddSources(Array<RHIRecordingSource>&& sources);
    [[nodiscard]] bool Publish();

private:
    friend class RHIExecutor;
    RHIRecordingBatch();
    struct Impl;
    std::unique_ptr<Impl> impl;
};

class RENDER_API RHIExecutor {
public:
    static RHIExecutor& Get();
    static void         StartUp();
    static void         StartUp(uint32 submission_batch_window);

    void Submit(
        CmdSubmit&&         submit,
        ERHIExecSubmitFlags flags   = ERHIExecSubmitFlags::FlushGPU,
        RHIPresentRequest*  present = nullptr
    );
    void Submit(
        Array<CmdSubmit>&& submits,
        ERHIExecSubmitFlags           flags   = ERHIExecSubmitFlags::FlushGPU,
        RHIPresentRequest*            present = nullptr
    );
    void Submit(
        Array<CommandList>&& command_lists,
        ERHIExecSubmitFlags  flags   = ERHIExecSubmitFlags::FlushGPU,
        RHIPresentRequest*   present = nullptr
    );

    [[nodiscard]] std::unique_ptr<RHIRecordingBatch> ReserveRecording(
        ERHIExecSubmitFlags flags = ERHIExecSubmitFlags::None
    );

    void Present(RHIPresentRequest&& present, bool flush = true);

    // Request publication of preceding pending submissions in Executor FIFO
    // order. Return does not guarantee backend publication, native GPU
    // submission, or GPU completion.
    void Flush();
    // Blocking lifecycle boundaries must not be called recursively from an
    // RHI completion callback whose completion they are waiting for.
    // Normal return confirms the preceding work has reached the requested
    // completion boundary; individual submissions may have been rejected.
    // Throws if this Sync is cancelled, rejected or fails to reach that boundary.
    // Failure does not make in-flight resources safe to release.
    void        Sync(ERHISyncDepth depth = ERHISyncDepth::RHI);
    static void ShutDown();

private:
    enum class ELifecycleState : uint8 {
        Stopped,
        Running,
        Stopping,
    };

    struct PendingBatchPublication;
    // Caller holds submit_mutex; publication additionally requires dispatch_mutex.
    PendingBatchPublication             PreparePendingBatchLocked();
    std::shared_ptr<RHIBackendExecutor> GetOrCreateBackendExecutorLocked();
    RHISubmissionBatch                  TakePendingSubmissionBatchLocked();

    void AppendPendingRequestsLocked(Array<CmdSubmit>& submits, RHIPresentRequest* present);

    // A value makes this caller responsible for finishing that shutdown
    // generation. No value means shutdown is already complete or this call
    // waited for another caller to complete it; no further work is needed.
    // _backend_to_cancel is valid only when a generation is returned.
    std::optional<uint64>                  BeginShutdown(std::shared_ptr<RHIBackendExecutor>& backend_to_cancel);
    void                                  FinishShutdown(uint64 generation);
    // Run on the Executor worker after preceding work has been processed.
    void ProcessSubmissionRequests(
        Array<CmdSubmit>&& submits,
        ERHIExecSubmitFlags           flags,
        RHIPresentRequest*            present
    );
    void ProcessFlushRequest();
    void ProcessSyncRequest(ERHISyncDepth depth);

    std::mutex                          submit_mutex;
    std::condition_variable             lifecycle_cv;
    std::mutex                          dispatch_mutex;
    std::shared_ptr<RHIBackendExecutor> backend_executor{};
    Array<CmdSubmit>         pending_submits{};
    std::optional<RHIPresentRequest>    pending_present{};
    uint64                              next_batch_sequence{1};
    size_t                              active_sync_calls{0};
    uint64                              shutdown_generation{0};
    uint64                              completed_shutdown_generation{0};
    uint32                              submission_batch_window{RHISubmissionPipelinePolicy::DefaultBatchWindow};
    ELifecycleState                     lifecycle_state{ELifecycleState::Stopped};
    RHIExecutorWorkQueue                work_queue{};
};

} // namespace Moer::Render
