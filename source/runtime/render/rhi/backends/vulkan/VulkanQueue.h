#pragma once

#include "VulkanSubmission.h"
#include "VulkanTimeline.h"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <span>
#include <string_view>
#include <thread>
#include <utility>

namespace Moer::Render {

class VulkanNativeQueue {
public:
    VulkanNativeQueue(EQueueType type, VulkanDevice& device);
    ~VulkanNativeQueue() = default;
    VulkanNativeQueue(const VulkanNativeQueue&) = delete;
    VulkanNativeQueue& operator=(const VulkanNativeQueue&) = delete;
    VulkanNativeQueue(VulkanNativeQueue&&) = delete;
    VulkanNativeQueue& operator=(VulkanNativeQueue&&) = delete;

    VulkanOperationResult
    Submit(VulkanCommandList& cmdlist, const VulkanOperationContext& context, VkFence fence = VK_NULL_HANDLE);
    VulkanOperationResult Submit(
        std::span<VulkanCommandList* const> cmdlists,
        const VulkanOperationContext&       context,
        VkFence                             fence = VK_NULL_HANDLE
    );
    VulkanOperationResult SubmitEmpty(const VulkanOperationContext& context, VkFence fence = VK_NULL_HANDLE);
    void
    Wait(VulkanTimeline* fence, uint64 timeline, VkPipelineStageFlags2 stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    void Wait(VkSemaphore sem, VkPipelineStageFlags2 stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    void Signal(
        VulkanTimeline*       fence,
        uint64                timeline,
        VkPipelineStageFlags2 stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT
    );
    void Signal(VkSemaphore semaphore, VkPipelineStageFlags2 stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    void DiscardPendingSubmitState() noexcept {
        wait_infos.clear();
        signal_infos.clear();
    }
    VkQueue GetHandle() const {
        return queue;
    }
    EQueueType GetType() const {
        return type;
    }

    void BeginLabel(std::string_view label, float4 color);
    void EndLabel();
    void InsertLabel(std::string_view label, float4 color);

private:
    Array<VkSemaphoreSubmitInfo> wait_infos;
    Array<VkSemaphoreSubmitInfo> signal_infos;
    VulkanDevice&                device;
    VkQueue                      queue;
    EQueueType                   type;

    // Borrow the device's canonical mutex for this native queue from construction.
    std::mutex& submit_mutex;
};

class VulkanCommandQueue : public CommandQueue {
public:
    VulkanCommandQueue(VulkanDevice& device, EQueueType type);
    ~VulkanCommandQueue();

    WaitEvent   Execute(CmdSubmit&& submit) override;
    void        Wait(WaitEvent event) override;
    void        Present(SwapchainRef viewport, TextureView view, PresentReceiptRef receipt = {}) override;
    void        Sync() override;
    ProfileData GetProfilerEntry() override;

private:
    friend class VulkanSubmissionExecutor;

    // Executor ownership and phase entry points.
    [[nodiscard]] bool ClaimRuntimeOwnership();
    void               ReleaseRuntimeOwnership() noexcept;
    void               CancelRuntimeDependencyWaits() noexcept;

    [[nodiscard]] VulkanPendingSubmission ReserveSubmission(CmdSubmit&& submit) noexcept;

    // Determines the native submission result without transferring ownership.
    // Executor publishes affected failures before committing Completion.
    VulkanSubmissionResult SubmitRecordedForRuntime(VulkanPendingSubmission& recorded) noexcept;
    void RejectRecordedForRuntime(VulkanPendingSubmission&& recorded, VkResult result, bool recoverable) noexcept;
    void RejectForRuntime(
        CmdSubmit&& submit,
        VkResult    result,
        bool        recoverable
    ) noexcept;
    VulkanSubmissionResult
    PresentForRuntime(SwapchainRef swapchain, TextureView source, PresentReceiptRef receipt) noexcept;

    // Native submission and transfer to Completion.
    VulkanOperationResult
                           SubmitRecorded(VulkanPendingSubmission& recorded, const std::atomic_bool* continue_waiting = nullptr);
    VulkanSubmissionResult PresentSwapchain(
        SwapchainRef&&    swapchain,
        TextureRef&&      source_texture,
        TextureView       source_view,
        PresentReceiptRef receipt,
        uint64            timeline,
        uint64            serial
    ) noexcept;
    void
    CommitRuntimeSubmitCompletion(VulkanPendingSubmission& recorded, const VulkanOperationResult& outcome) noexcept;

    // Completion confirmation, callbacks and resource retirement.
    void CompletionThreadMain();

    void ProcessCompletion(VulkanSubmissionCompletion& completion);
    void CompleteAll(uint64 timeline);

    VulkanDevice&     vk_device;
    VulkanNativeQueue queue;
    VulkanTimelineRef timeline{nullptr};

    // The gate transfers recording ownership with each submission packet.
    std::mutex                   exec_mtx;
    RHITransferableOwnershipGate runtime_execution_gate;
    std::atomic_bool             executor_claimed{false};
    std::atomic_bool             runtime_dependency_waits_enabled{true};
    std::atomic<uint64>          last_reserved_timeline{0};

    // CPU retirement also includes requests which never reached the GPU.
    std::mutex                          event_mutex;
    std::condition_variable_any         queue_cv;
    DEQueue<VulkanSubmissionCompletion> event_queue;
    bool                                completion_worker_running{false};
    std::jthread                        completion_thread;
    uint64                              cpu_retired_timeline{0}; // Protected by event_mutex.
    uint64                              retirement_enqueued_serial{0};
    uint64                              retirement_settled_serial{0}; // Protected by event_mutex.
};

class VulkanCopyQueue : public CopyQueue {
public:
    // RHI lifetime, submission and explicit synchronization.
    VulkanCopyQueue(VulkanDevice& device);
    ~VulkanCopyQueue();

    WaitEvent Execute(CmdSubmit&& submit) override;
    FenceRef  GetFenceHandle() override;
    void      Sync(uint64 timeline) override;

    void CopyFrom(BufferView src, BufferView dst) override {};
    void CopyFrom(TextureView src, TextureView dst) override {};
    void CopyFrom(TextureView src, BufferView dst) override {};
    void CopyFrom(BufferView src, TextureView dst) override {};
    void CopyFrom(std::span<byte> data, BufferView dst) override {};
    void CopyFrom(std::span<byte> data, TextureView dst) override {};

private:
    friend class VulkanDevice;
    friend class VulkanSubmissionExecutor;

    // Executor claim and cancellation of dependency admission waits.
    [[nodiscard]] bool      ClaimRuntimeOwnership();
    void                    ReleaseRuntimeOwnership() noexcept;
    void                    EnableRuntimeDependencyWaits() noexcept;
    void                    CancelRuntimeDependencyWaits() noexcept;

    // Translate reserves the packet; Submission decides acceptance.
    VulkanPendingSubmission ReserveSubmission(CmdSubmit&& submit) noexcept;
    // Retains the packet until Executor publishes failures and commits Completion.
    VulkanSubmissionResult SubmitRecordedForRuntime(VulkanPendingSubmission& recorded) noexcept;
    void
         RejectRecordedForRuntime(VulkanPendingSubmission&& recorded, VkResult result, bool recoverable) noexcept;
    void RejectForRuntime(
        CmdSubmit&& submit,
        VkResult    result,
        bool        recoverable
    ) noexcept;

    void CommitRuntimeSubmitCompletion(
        VulkanPendingSubmission&     recorded,
        const VulkanOperationResult& outcome
    ) noexcept;
    // Completion owns callbacks and retirement, including rejected work.
    void CompletionThreadMain();
    void CompleteAll(uint64 timeline);

    // Native queue and strongly owned completion timeline.
    VulkanDevice&     device;
    VulkanNativeQueue queue;
    VulkanTimelineRef timeline{nullptr};

    // Reservation state and the recording-to-Submission ownership transfer.
    std::mutex                   exec_mutex;
    RHITransferableOwnershipGate runtime_execution_gate;
    std::atomic_bool             executor_claimed{false};
    std::atomic_bool             dependency_waits_enabled{true};
    std::atomic<uint64>          last_reserved_timeline{0};

    // Queue contents and settled counters are protected by event_mutex.
    std::mutex                          event_mutex;
    std::condition_variable_any         queue_cv;
    std::condition_variable             settled_cv;
    DEQueue<VulkanSubmissionCompletion> event_queue;
    bool                                completion_worker_running{false}; // Protected by event_mutex.
    std::jthread                        completion_thread;
    uint64                              cpu_retired_timeline{0}; // Protected by event_mutex.
    uint64                              retirement_enqueued_serial{0};
    uint64                              retirement_settled_serial{0}; // Protected by event_mutex.
};

} // namespace Moer::Render
