#pragma once

#include "RenderAPI.h"

#include "misc/Types.h"
#include <cassert>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

namespace Moer::Render {

enum class ERHIRecordingStatus : uint8 {
    Pending,
    Succeeded,
    Failed,
};

// A producer publishes success or failure once. Graph observers and Sync
// can join this CPU work without occupying the executor thread.
class RENDER_API RHIRecordingGate final {
public:
    static std::shared_ptr<RHIRecordingGate> Create(bool initially_complete = false);

    // Idempotent. Returns true only for the transition to the complete state.
    bool                              Signal() noexcept;
    bool                              Fail() noexcept;
    [[nodiscard]] bool                IsComplete() const noexcept;
    [[nodiscard]] ERHIRecordingStatus Status() const noexcept;
    [[nodiscard]] ERHIRecordingStatus Wait() const noexcept;

private:
    explicit RHIRecordingGate(bool initially_complete) :
        status(
            initially_complete ? ERHIRecordingStatus::Succeeded :
                                  ERHIRecordingStatus::Pending
        ) {}
    bool Complete(ERHIRecordingStatus status) noexcept;

    mutable std::mutex              mutex;
    mutable std::condition_variable cv;
    ERHIRecordingStatus             status{ERHIRecordingStatus::Pending};
};

using RHIRecordingGateRef = std::shared_ptr<RHIRecordingGate>;

// Read-only publication capability. Producers retain RHIRecordingGateRef and
// therefore the only Signal/Fail authority; setup/publisher extensions and the
// RHI consumer may observe status but cannot complete a gate early.
class RENDER_API RHIRecordingGateView final {
public:
    RHIRecordingGateView() = default;
    RHIRecordingGateView(const RHIRecordingGateRef& gate) : gate(gate) {}

    [[nodiscard]] explicit operator bool() const noexcept {
        return static_cast<bool>(gate);
    }

    [[nodiscard]] bool IsComplete() const noexcept {
        return gate && gate->IsComplete();
    }

    // Requires a valid view; an absent gate has no recording status.
    [[nodiscard]] ERHIRecordingStatus Status() const noexcept {
        assert(gate);
        return gate->Status();
    }

    friend bool operator==(
        const RHIRecordingGateView& lhs,
        const RHIRecordingGateView& rhs
    ) noexcept {
        return lhs.gate == rhs.gate;
    }

private:
    RHIRecordingGateRef gate{};
};

enum class ERHIExecutorWorkAction : uint8 {
    Execute,
    Cancel,
};

using RHIExecutorWork = std::function<void(ERHIExecutorWorkAction)>;

// Only sealed submissions and ready control operations enter the FIFO.
class RENDER_API RHIExecutorWorkQueue final {
public:
    RHIExecutorWorkQueue() = default;
    ~RHIExecutorWorkQueue();

    RHIExecutorWorkQueue(const RHIExecutorWorkQueue&)            = delete;
    RHIExecutorWorkQueue& operator=(const RHIExecutorWorkQueue&) = delete;

    void Start();

    // The worker drains accepted work in order. A stopped queue cancels new
    // work synchronously on the calling thread.
    void Enqueue(RHIExecutorWork&& work);
    void ShutDown();

private:
    void Run() noexcept;
    static void InvokeCallbackNoThrow(RHIExecutorWork& work, ERHIExecutorWorkAction action) noexcept;

    std::mutex                  mutex;
    std::condition_variable     work_cv;
    std::deque<RHIExecutorWork> pending;
    std::jthread                worker;
    bool                        accepting{false};
};

} // namespace Moer::Render
