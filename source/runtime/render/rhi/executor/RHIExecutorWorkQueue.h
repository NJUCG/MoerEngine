#pragma once

#include "RenderAPI.h"

#include "misc/Types.h"
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <thread>
#include <vector>

namespace Moer::Render {

// An outstanding producer may delay a Sync caller, never the FIFO worker.
// Neither callback may extend the lifetime of the producer's mutable state.
struct RHISubmissionProducer {
    std::function<void()> wait;
    std::function<void()> cancel;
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

    // Wait on the caller before enqueueing Sync. Shutdown cancels outstanding
    // producers without waiting for their application-owned work to finish.
    void TrackProducer(const std::shared_ptr<const RHISubmissionProducer>& producer);
    void EnqueueSync(RHIExecutorWork&& work);

    // The worker drains accepted work in order. A stopped queue cancels new
    // work synchronously on the calling thread.
    void Enqueue(RHIExecutorWork&& work);
    void ShutDown();

private:
    void EnqueueReady(RHIExecutorWork&& work, const std::stop_token& lifetime);
    void Run() noexcept;
    static void InvokeCallbackNoThrow(RHIExecutorWork& work, ERHIExecutorWorkAction action) noexcept;

    std::vector<std::weak_ptr<const RHISubmissionProducer>> producers;
    std::mutex                  mutex;
    std::condition_variable     work_cv;
    std::deque<RHIExecutorWork> pending;
    std::jthread                worker;
    bool                        accepting{false};
};

} // namespace Moer::Render
