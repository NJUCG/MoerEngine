#include "rhi/executor/RHIExecutorWorkQueue.h"

#include "log/LogSystem.h"
#include "platform/Platform.h"
#include "profile/ProfileScope.h"
#include "rhi/RHIThreadOwnership.h"

#include <cassert>
#include <exception>
#include <utility>

namespace Moer::Render {

std::shared_ptr<RHIRecordingGate> RHIRecordingGate::Create(bool initially_complete) {
    return std::shared_ptr<RHIRecordingGate>(new RHIRecordingGate(initially_complete));
}

bool RHIRecordingGate::Signal() noexcept {
    return Complete(ERHIRecordingStatus::Succeeded);
}

bool RHIRecordingGate::Fail() noexcept {
    return Complete(ERHIRecordingStatus::Failed);
}

bool RHIRecordingGate::Complete(ERHIRecordingStatus _status) noexcept {
    assert(_status != ERHIRecordingStatus::Pending);
    {
        std::lock_guard lock(mutex);
        if (status != ERHIRecordingStatus::Pending) {
            return false;
        }
        status = _status;
    }
    cv.notify_all();
    return true;
}

bool RHIRecordingGate::IsComplete() const noexcept {
    return Status() != ERHIRecordingStatus::Pending;
}

ERHIRecordingStatus RHIRecordingGate::Status() const noexcept {
    std::lock_guard lock(mutex);
    return status;
}

ERHIRecordingStatus RHIRecordingGate::Wait() const noexcept {
    std::unique_lock lock(mutex);
    cv.wait(lock, [this] {
        return status != ERHIRecordingStatus::Pending;
    });
    return status;
}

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
