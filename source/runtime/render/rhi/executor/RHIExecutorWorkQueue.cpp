#include "rhi/executor/RHIExecutorWorkQueue.h"

#include "log/LogSystem.h"
#include "platform/Platform.h"
#include "profile/ProfileScope.h"
#include "rhi/RHIThreadOwnership.h"

#include <algorithm>
#include <cassert>
#include <stdexcept>
#include <exception>
#include <utility>

namespace Moer::Render {

RHIExecutorWorkQueue::~RHIExecutorWorkQueue() {
    ShutDown();
}

void RHIExecutorWorkQueue::Start() {
    std::lock_guard lock(mutex);
    if (accepting) {
        return;
    }
    assert(!worker.joinable());
    assert(pending.empty());
    worker = std::jthread([this] { Run(); });
    accepting = true;
}

void RHIExecutorWorkQueue::TrackProducer(const std::shared_ptr<const RHISubmissionProducer>& producer) {
    if (!producer || !producer->wait || !producer->cancel)
        throw std::invalid_argument("invalid submission producer");
    std::lock_guard lock(mutex);
    if (!accepting) throw std::runtime_error("submission queue is stopped");
    std::erase_if(producers, [](const auto& weak) { return weak.expired(); });
    producers.emplace_back(producer);
}

void RHIExecutorWorkQueue::EnqueueSync(RHIExecutorWork&& work) {
    std::vector<std::shared_ptr<const RHISubmissionProducer>> snapshot;
    {
        std::lock_guard lock(mutex);
        for (const auto& weak : producers) {
            if (auto producer = weak.lock()) snapshot.emplace_back(std::move(producer));
        }
    }
    // Publication itself needs the queue mutex. Do not take a FIFO position
    // until every producer in the snapshot has published or abandoned its work.
    for (const auto& producer : snapshot) producer->wait();
    Enqueue(std::move(work));
}

void RHIExecutorWorkQueue::Enqueue(RHIExecutorWork&& work) {
    {
        std::lock_guard lock(mutex);
        if (accepting) {
            pending.emplace_back(std::move(work));
            work_cv.notify_one();
            return;
        }
    }
    InvokeCallbackNoThrow(work, ERHIExecutorWorkAction::Cancel);
}

void RHIExecutorWorkQueue::ShutDown() {
    // The executor has already closed producer admission. Let a producer
    // racing cancellation finish its publication against this generation.
    decltype(producers) closing;
    {
        std::lock_guard lock(mutex);
        closing.swap(producers);
    }
    for (const auto& weak : closing) {
        if (auto producer = weak.lock()) producer->cancel();
    }
    {
        std::lock_guard lock(mutex);
        accepting = false;
    }
    work_cv.notify_one();
    if (worker.joinable()) worker.join();
}

void RHIExecutorWorkQueue::Run() noexcept {
    Platform::SetCurrentThreadName("Moer RHI Executor");
    RHIThreadRoleScope owner_scope(ERHIThreadRole::Executor);
    for (;;) {
        RHIExecutorWork work;
        {
            std::unique_lock lock(mutex);
            work_cv.wait(lock, [this] { return !pending.empty() || !accepting; });
            if (pending.empty()) return;
            work = std::move(pending.front());
            pending.pop_front();
        }
        MOER_PROFILE_SCOPE("RHI.Executor.Work");
        InvokeCallbackNoThrow(work, ERHIExecutorWorkAction::Execute);
    }
}

void RHIExecutorWorkQueue::InvokeCallbackNoThrow(
    RHIExecutorWork&       work,
    ERHIExecutorWorkAction action
) noexcept {
    if (!work) {
        return;
    }
    MOER_PROFILE_SCOPE("RHI.Executor.WorkCallback");
    try {
        work(action);
    } catch (const std::exception& exception) {
        try {
            LOG_ERROR(
                "[RHIExecutor] work callback threw: {}",
                exception.what()
            );
        } catch (...) {
        }
    } catch (...) {
        try {
            LOG_ERROR("[RHIExecutor] work callback threw");
        } catch (...) {
        }
    }
}

} // namespace Moer::Render
