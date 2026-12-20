#pragma once

#include "VulkanSubmission.h"
#include "misc/LockFree.h"

namespace Moer::Render {

class VulkanCommandProfiler;

// Device-owned recording workspace for one logical queue. It has no queue
// handle or submission thread; Executor supplies the reserved submission.
class VulkanCommandRecorder {
public:
    VulkanCommandRecorder(VulkanDevice& device, EQueueType queue_type);
    ~VulkanCommandRecorder();
    VulkanCommandRecorder(const VulkanCommandRecorder&)            = delete;
    VulkanCommandRecorder& operator=(const VulkanCommandRecorder&) = delete;

    // Executor reserves a packet before recording. Its lease serializes this
    // workspace through the native submission decision, including rejection.
    // Preparation failures stay in the owning packet for Submission/Completion.
    void Record(VulkanPendingSubmission& pending) noexcept;

    UniquePtr<VulkanCommandContext> AcquireContext();
    // Completion calls this after publishing queries and running context callbacks.
    void RecycleContext(
        UniquePtr<VulkanCommandContext> context,
        bool                            gpu_submitted,
        bool                            can_recycle_submitted
    );

    Array<RHIResource*> TakeDeferredReleases();
    void                ResetProfiling() noexcept;
    ProfileData         GetProfilerEntry();

private:
    void        RecordCopy(VulkanPendingSubmission& pending) noexcept;
    static bool SupportsCompiledCommands(const CmdSubmit& submit, EQueueType queue_type);
    void        RecordCopyCommands(
        VulkanCommandContext& context, VulkanCommandList& native, CmdSubmit& submit, bool suppress_timestamp_queries
    );
    void        RecordCommands(VulkanPendingSubmission& pending);
    struct RecordingRange;
    void PrepareRecordingBatch(VulkanPendingSubmission& pending, Array<RecordingRange>& ranges);
    double RecordPreparedCommands(VulkanPendingSubmission& pending, Array<RecordingRange>& ranges);
    void RejectRecording(
        VulkanPendingSubmission&     pending,
        const VulkanOperationResult& outcome,
        std::string_view             reason
    ) noexcept;

    VulkanDevice& device;
    EQueueType    queue_type;
    // Translate acquires; Completion returns only successfully reset contexts.
    LockFreeQueueBase<VulkanCommandContext, false> available_contexts;
    Array<UniquePtr<VulkanCommandContext>>         quarantined_contexts;
    UniquePtr<VulkanCommandProfiler>               profiler;
};

} // namespace Moer::Render
