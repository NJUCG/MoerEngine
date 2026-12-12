#ifndef TASK_GRAPH_H
#define TASK_GRAPH_H

#include "API_Macro.h"
#include "Thread.h"
#include "misc/CountableRef.h"
#include "misc/Types.h"
#include "taskgraph/WorkStealing.h"

#include <algorithm>
#include <functional>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

class AnyThreadScheduler;

class TaskGraph {
private:
    friend class TaskThreadAnyThread;
    static TaskGraph* instance;

public:
    CORE_API static TaskGraph& GetInterface();
    CORE_API static bool       IsInitialized() noexcept;
    CORE_API static void       Init();
    CORE_API static void       Shutdown();
    TaskGraph();
    ~TaskGraph();
    CORE_API void WaitUntilTasksComplete(const GraphEventArray& task_events, EThread::Type currentThread);
    CORE_API void WaitUntilTaskComplete(const GraphEventRef& task, EThread::Type currentThread);
    CORE_API void WaitUntilTaskComplete(GraphEventRef&& task, EThread::Type currentThread);
    // Task allocation and construction happen before this publication
    // boundary and may fail normally. Once QueueTask is entered, ownership
    // can become visible to a worker, so no exception may escape back to the
    // producer. A platform wake failure is therefore process-fatal.
    virtual void QueueTask(
        BaseGraphTask* task,
        EThread::Type  prefered_thread,
        EThread::Type  current_thread = EThread::UNKNOWN_THREAD,
        bool           wake_worker    = true
    ) noexcept;
    virtual void           ReturnThread(EThread::Type index);
    virtual BaseGraphTask* DequeueTask(Moer::int32 threadIndex);
    CORE_API virtual void  ProcessThreadUntilIdle(EThread::Type index);
    CORE_API virtual void  ProcessThreadUntilReturn(EThread::Type index);
    CORE_API bool          IsThreadProcessingTask(EThread::Type index);
    inline Moer::uint32    GetWorkerThreadCount() const {
        return static_cast<Moer::uint32>(m_worker_topology.worker_thread_count);
    }
    inline Moer::uint32 GetWorkerThreadCount(EThread::Type priority) const {
        const Moer::int32 priority_index = EThread::GetThreadPriority(priority);
        assert(priority_index >= 0 && priority_index < EThread::PriorityCount);
        return static_cast<Moer::uint32>(m_worker_topology.counts[priority_index]);
    }
    /** Returns the scheduler identity of the caller, or UNKNOWN for an external thread. */
    CORE_API EThread::Type GetCurrentThread(bool localQueue = false);
    /** True after shutdown has stopped accepting external AnyThread publications. */
    CORE_API bool IsDraining() const noexcept;
    /** Shutdown diagnostic used to verify that pending work is actively being drained. */
    CORE_API bool IsWaitingForIdle() const noexcept;

private:
    void        StopWorkers() noexcept;
    static void WakeWorkerCallback(void* context, Moer::int32 threadIndex) noexcept;
    static void SetCurrentWorkerThread(EThread::Type thread) noexcept;
    static void ClearCurrentWorkerThread() noexcept;
    void        NotifyAnyThreadTaskCompleted() noexcept;

    Moer::TaskGraphDetail::WorkerPoolTopology m_worker_topology{};
    std::unique_ptr<AnyThreadScheduler>       m_any_thread_scheduler;
    std::vector<WorkerThread>                 m_workers;
};

class CORE_API TriggerEventGraphTask {
public:
    TriggerEventGraphTask(Event* _event, EThread::Type _type) : m_event{_event}, m_preferred_thread{_type} {}
    EThread::Type GetPreferredThread() {
        return m_preferred_thread;
    }
    void Fire(EThread::Type _type, const GraphEventRef& _event);

private:
    Event*        m_event;
    EThread::Type m_preferred_thread;
};

class ReturnGraphTask {
public:
    ReturnGraphTask(EThread::Type _threadToReturn) : m_thread_to_return{_threadToReturn} {}
    EThread::Type GetPreferredThread() {
        return m_thread_to_return;
    }
    void Fire(EThread::Type _threadToReturn, const GraphEventRef& _event) {
        TaskGraph::GetInterface().ReturnThread(m_thread_to_return);
    }

private:
    EThread::Type m_thread_to_return;
};

class EmptyGraphTask {
public:
    EmptyGraphTask(EThread::Type _threadToReturn) : m_thread_to_return{_threadToReturn} {}
    EThread::Type GetPreferredThread() {
        return m_thread_to_return;
    }
    void Fire(EThread::Type _threadToReturn, const GraphEventRef& _event) {}

private:
    EThread::Type m_thread_to_return;
};

template<typename Signature>
class FunctionGraphTaskInner {
public:
    FunctionGraphTaskInner(std::function<Signature>&& function, EThread::Type thread) :
        m_preferred_thread(thread),
        m_function(std::move(function)) {}

    EThread::Type GetPreferredThread() const {
        return m_preferred_thread;
    }

    void Fire(EThread::Type thread, const GraphEventRef& event) {
        if constexpr (std::is_invocable_v<Signature>) {
            m_function();
        } else {
            m_function(thread, event);
        }
    }

private:
    EThread::Type            m_preferred_thread;
    std::function<Signature> m_function;
};

class LambdaTask {
public:
    using TGraphTask          = GraphTask<FunctionGraphTaskInner<void()>>;
    using TGraphTaskWithParam = GraphTask<FunctionGraphTaskInner<void(EThread::Type, const GraphEventRef&)>>;

    static TGraphTask::CreateInfo
    Create(std::function<void()>&& function, EThread::Type thread = EThread::AnyThread_NormalPri) {
        return TGraphTask::Create(std::move(function), thread);
    }

    static TGraphTask::CreateInfo
    Create(std::function<void()>& function, EThread::Type thread = EThread::AnyThread_NormalPri) {
        return Create(std::move(function), thread);
    }

    static GraphEventRef
    Dispatch(std::function<void()>&& function, EThread::Type thread = EThread::AnyThread_NormalPri) {
        return Create(std::move(function), thread).Dispatch();
    }

    static GraphEventRef
    Dispatch(std::function<void()>& function, EThread::Type thread = EThread::AnyThread_NormalPri) {
        return Dispatch(std::move(function), thread);
    }

    static GraphEventRef Dispatch(
        std::function<void(EThread::Type, const GraphEventRef&)>&& function,
        EThread::Type thread = EThread::AnyThread_NormalPri
    ) {
        return TGraphTaskWithParam::Create(std::move(function), thread).Dispatch();
    }

    static GraphEventRef Dispatch(
        std::function<void(EThread::Type, const GraphEventRef&)>& function,
        EThread::Type thread = EThread::AnyThread_NormalPri
    ) {
        return Dispatch(std::move(function), thread);
    }
};

namespace Moer::TaskGraphDetail {

template<typename Function>
GraphEventArray DispatchParallelFor(uint32 size, Function&& function) {
    if (size == 0) {
        return {};
    }

    // All chunks share one callable, including move-only captures in the async case.
    auto         callback = std::make_shared<std::decay_t<Function>>(std::forward<Function>(function));
    const uint32 workers  = TaskGraph::GetInterface().GetWorkerThreadCount();
    const uint32 chunk    = 1 + (size - 1) / workers;
    GraphEventArray events;
    events.reserve(1 + (size - 1) / chunk);
    for (uint32 begin = 0; begin < size;) {
        const uint32 end = begin + std::min(chunk, size - begin);
        events.push_back(LambdaTask::Dispatch([callback, begin, end] {
            for (uint32 index = begin; index < end; ++index) {
                std::invoke(*callback, index);
            }
        }));
        begin = end;
    }
    return events;
}

} // namespace Moer::TaskGraphDetail

template<typename Function>
    requires std::is_invocable_v<std::decay_t<Function>&, Moer::uint32>
void ParallelFor(Moer::uint32 size, Function&& function) {
    auto events = Moer::TaskGraphDetail::DispatchParallelFor(size, std::forward<Function>(function));
    TaskGraph::GetInterface().WaitUntilTasksComplete(events, EThread::UNKNOWN_THREAD);
}

template<typename Function>
    requires std::is_invocable_v<std::decay_t<Function>&, Moer::uint32>
GraphEventRef ParallelForAsync(Moer::uint32 size, Function&& function) {
    auto events = Moer::TaskGraphDetail::DispatchParallelFor(size, std::forward<Function>(function));
    return GraphTask<EmptyGraphTask>::Create(EThread::AnyThread_HighPri).Wait(std::move(events)).Dispatch();
}

#endif // !TASK_GRAPH_H
