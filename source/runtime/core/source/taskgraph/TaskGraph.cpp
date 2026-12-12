#include "taskgraph/TaskGraph.h"
#include "AnyThreadScheduler.h"
#include "misc/Types.h"
#include "platform/Platform.h"
#include "taskgraph/GraphTask.h"
#include "taskgraph/ThreadManager.h"

namespace {
thread_local EThread::Type g_task_graph_worker_thread = EThread::UNKNOWN_THREAD;
}

TaskGraph* TaskGraph::instance = nullptr;

TaskGraph& TaskGraph::GetInterface() {
    assert(instance != nullptr);
    return *instance;
}

bool TaskGraph::IsInitialized() noexcept {
    return instance != nullptr;
}

void TaskGraph::Init() {
    if (instance == nullptr) {
        void* storage = Memory::Malloc(sizeof(TaskGraph));
        if (storage == nullptr) {
            throw std::bad_alloc();
        }
        try {
            MoerPlacementNew(storage) TaskGraph();
        } catch (...) {
            Memory::Free(storage);
            throw;
        }
    }
}
void TaskGraph::Shutdown() {
    if (instance != nullptr) {
        // A worker cannot wait for pending==0 while its own executing task is
        // still part of that count. Shutdown is an external-owner operation.
        if (!EThread::IsUnKnownThread(g_task_graph_worker_thread)) {
            Platform::FailFast("TaskGraph shutdown requested from an AnyThread worker");
        }
        MoerDelete(instance);
    }
}

void TaskGraph::WakeWorkerCallback(void* context, Moer::int32 threadIndex) noexcept {
    auto& workers = static_cast<TaskGraph*>(context)->m_workers;
    assert(threadIndex >= EThread::NamedThreadCount && threadIndex < workers.size());
    workers[threadIndex].task_thread->Wake(EThread::MAIN_QUEUE);
}
void TaskGraph::SetCurrentWorkerThread(EThread::Type thread) noexcept {
    g_task_graph_worker_thread = thread;
}
void TaskGraph::ClearCurrentWorkerThread() noexcept {
    g_task_graph_worker_thread = EThread::UNKNOWN_THREAD;
}
void TaskGraph::NotifyAnyThreadTaskCompleted() noexcept {
    m_any_thread_scheduler->NotifyTaskCompleted();
}
void TaskGraph::WaitUntilTaskComplete(const GraphEventRef& task, EThread::Type currentThread) {
    WaitUntilTasksComplete({task}, currentThread);
}
void TaskGraph::WaitUntilTaskComplete(GraphEventRef&& task, EThread::Type currentThread) {
    WaitUntilTasksComplete({std::move(task)}, currentThread);
};
TaskGraph::TaskGraph() {
    assert(instance == nullptr);

    // The all-ones 8-bit index is reserved for UNKNOWN_THREAD. Give each priority at least one worker.
    constexpr Moer::int32 min_threads = EThread::NamedThreadCount + EThread::PriorityCount;
    const auto thread_count = std::clamp<Moer::int32>(
        Platform::GetProcessorCoreCount(), min_threads, EThread::UNKNOWN_THREAD
    );
    m_worker_topology = Moer::TaskGraphDetail::BuildWorkerPoolTopology(
        EThread::NamedThreadCount, thread_count - EThread::NamedThreadCount
    );
    m_any_thread_scheduler = std::make_unique<AnyThreadScheduler>(
        m_worker_topology, &TaskGraph::WakeWorkerCallback, this
    );

    // All queues and pooled events must exist before the first worker can wake a peer.
    m_workers.resize(thread_count);
    for (Moer::int32 i = 0; i < EThread::NamedThreadCount; ++i) {
        m_workers[i].task_thread = std::make_unique<NamedThread>(static_cast<EThread::Type>(i));
    }
    for (Moer::int32 i = EThread::NamedThreadCount; i < thread_count; ++i) {
        const auto priority = m_worker_topology.PriorityForThread(i);
        const auto type = EThread::SetPriority(static_cast<EThread::Type>(i), priority << EThread::PRIORITY_SHEFT);
        m_workers[i].task_thread = std::make_unique<TaskThreadAnyThread>(type);
    }

    instance = this; // Worker entry resolves the graph through the singleton.
    try {
        for (Moer::int32 i = EThread::NamedThreadCount; i < thread_count; ++i) {
            const auto priority = m_worker_topology.PriorityForThread(i);
            const auto name = "WorkerThread_" + GetPriorityStr(priority) + "_" +
                              std::to_string(m_worker_topology.LocalIndex(i, priority));
            m_workers[i].actual_thread.reset(RunnableThread::Create(
                m_workers[i].task_thread.get(),
                ThreadAttributes{.affinity = Affinity::AnyOf(i, Affinity::All()), .name = name}
            ));
        }
    } catch (...) {
        StopWorkers();
        instance = nullptr;
        throw;
    }
}

TaskGraph::~TaskGraph() {
    // Named owners have already stopped. Drain published work, including nested continuations.
    m_any_thread_scheduler->BeginDrain();
    m_any_thread_scheduler->WaitUntilIdle();
    StopWorkers();
    instance = nullptr;
}

void TaskGraph::StopWorkers() noexcept {
    // Keep the scheduler, singleton and every queue alive until all started workers are joined.
    for (auto& worker : m_workers) {
        if (worker.actual_thread) {
            worker.task_thread->RequestQuit(QUIT);
        }
    }
    for (auto& worker : m_workers) {
        if (worker.actual_thread) {
            worker.actual_thread->WaitUntilFinished();
            worker.actual_thread.reset();
        }
    }
}

EThread::Type TaskGraph::GetCurrentThread(bool localQueue) {
    if (!EThread::IsUnKnownThread(g_task_graph_worker_thread)) {
        return EThread::Type(
            g_task_graph_worker_thread |
            (localQueue ? EThread::LOCAL_QUEUE : EThread::MAIN_QUEUE)
        );
    }

    const Moer::uint32 current_thread_id = Platform::GetCurrentThreadID();
    if (current_thread_id == ThreadManager::g_game_thread_id)
        return EThread::Type(
            localQueue ? (EThread::EMainThread | EThread::LOCAL_QUEUE) : EThread::EMainThread
        );
    if (current_thread_id == ThreadManager::g_render_thread_id)
        return EThread::Type(
            localQueue ? (EThread::ERenderThread | EThread::LOCAL_QUEUE) : EThread::ERenderThread
        );
    // Dedicated runtime owners such as the RHI Executor are intentionally not
    // TaskGraph workers. Treat them as external callers so GraphEvent::Wait()
    // installs an ordinary completion event instead of indexing a named
    // worker queue. This matches the dev_parallel_rhi ownership model.
    return EThread::SetPriority(EThread::UNKNOWN_THREAD, EThread::NORMAL_PRI);
}
bool TaskGraph::IsDraining() const noexcept {
    return m_any_thread_scheduler->IsDraining();
}
bool TaskGraph::IsWaitingForIdle() const noexcept {
    return m_any_thread_scheduler->IsWaitingForIdle();
}
bool TaskGraph::IsThreadProcessingTask(EThread::Type index) {
    return m_workers[EThread::GetThreadIndex(index)].task_thread->IsProcessingTask(
        EThread::GetQueueIndex(index)
    );
}
void TaskGraph::ProcessThreadUntilIdle(EThread::Type index) {};
void TaskGraph::ProcessThreadUntilReturn(EThread::Type index) {
    m_workers[EThread::GetThreadIndex(index)].task_thread->ProcessTaskUntilQuit(EThread::GetQueueIndex(index)
    );
};
void TaskGraph::ReturnThread(EThread::Type index) {
    QueueIndex queue_index = EThread::GetQueueIndex(index);
    m_workers[EThread::GetThreadIndex(index)].task_thread->RequestQuit(queue_index);
};
void TaskGraph::WaitUntilTasksComplete(const GraphEventArray& task_events, EThread::Type currentThread) {
    // Avoid allocating a waiter for small, already-completed sets.
    if (task_events.size() < 8 && std::none_of(task_events.begin(), task_events.end(), [](const auto& event) {
            return event && !event->IsComplete();
        })) {
        return;
    }

    if (EThread::IsUnKnownThread(currentThread)) {
        const auto priority = EThread::GetThreadPriority(currentThread);
        currentThread = EThread::SetPriority(GetCurrentThread(), priority << EThread::PRIORITY_SHEFT);
    }
    if (EThread::GetThreadIndex(currentThread) < EThread::NamedThreadCount &&
        !IsThreadProcessingTask(currentThread)) {
        // A named thread may itself own a prerequisite, so pump its queue until the return task fires.
        GraphTask<ReturnGraphTask>::Create(currentThread).Wait(task_events).Dispatch();
        ProcessThreadUntilReturn(currentThread);
    } else {
        EventRef event;
        GraphTask<TriggerEventGraphTask>::Create(static_cast<Event*>(event), EThread::AnyThread_HighPri)
            .Wait(task_events)
            .Dispatch();
        event.Wait();
    }
}

void TaskGraph::QueueTask(
    BaseGraphTask* task,
    EThread::Type  _prefered_thread,
    EThread::Type  _current_thread,
    bool           wake_worker
) noexcept {
    if (EThread::GetThreadIndex(_prefered_thread) == EThread::UNKNOWN_THREAD) { //any thread is ok
        // Scheduler ownership comes only from trusted worker TLS, never from
        // ThreadManager's mutable registry or the caller-supplied hint.
        const EThread::Type actual_current_thread = g_task_graph_worker_thread;
        m_any_thread_scheduler->Enqueue(task, actual_current_thread, wake_worker);
        return;
    }
    //named thread
    // Shutdown only owns/drains the AnyThread pools. Keep the drain check and
    // named-queue publication under the same admission gate so BeginDrain
    // cannot linearize between them and strand a continuation after shutdown.
    [[maybe_unused]] auto named_admission =
        m_any_thread_scheduler->AcquireNamedPublication();

    ThreadIndex index       = EThread::GetThreadIndex(_prefered_thread);
    QueueIndex  queue_index = EThread::GetQueueIndex(_prefered_thread);
    if (EThread::GetThreadIndex(GetCurrentThread()) == index) {
        m_workers[index].task_thread->EnqueueFromCurrentThread(queue_index, task);
    } else {
        m_workers[index].task_thread->EnqueueFromExternThread(queue_index, task);
    }
}
BaseGraphTask* TaskGraph::DequeueTask(Moer::int32 threadIndex) {
    return m_any_thread_scheduler->DequeueOrPrepareToPark(threadIndex);
}
