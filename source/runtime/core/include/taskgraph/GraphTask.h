#ifndef GRAPH_TASK_H
#define GRAPH_TASK_H

#include "API_Macro.h"
#include "ThreadManager.h"
#include "misc/CountableRef.h"
#include "misc/LockFree.h"
#include "misc/STL.h"
#include "misc/Types.h"
#include <atomic>
#include <iterator>
#include <memory>
#include <type_traits>
#include <utility>

class GraphEvent;
using GraphEventRef   = CountableRef<GraphEvent>;
using GraphEventArray = Moer::Array<GraphEventRef>;

class BaseGraphTask {
public:
    virtual ~BaseGraphTask()                          = default;
    virtual void Execute(EThread::Type currentThread) = 0;

    ThreadPriority GetPriority() const {
        return EThread::GetThreadPriority(m_preferred_thread);
    }

    void QueueTask(EThread::Type currentThread, bool shouldWakeWorker) noexcept;

    CORE_API void
    PrerequestsComplete(EThread::Type currentThread, Moer::int32 finishedCount, bool unlock = true) noexcept;

    bool ConditionalQueueTask(EThread::Type currentThread, bool shouldWakeWorker) noexcept {
        if (m_remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            QueueTask(currentThread, shouldWakeWorker);
            return true;
        }
        return shouldWakeWorker;
    }

protected:
    EThread::Type            m_preferred_thread{EThread::Invalid};
    std::atomic<Moer::int32> m_remaining{0};
};

class GraphEvent : public Countable {
public:
    CORE_API static GraphEventRef CreateGraphEvent();
    CORE_API bool                 AddSubsequent(BaseGraphTask* subsequent);
    CORE_API bool                 IsComplete() const;
    CORE_API void                 TryUnlockSubsequents(EThread::Type currentThread = EThread::UNKNOWN_THREAD);
    CORE_API void                 Wait(EThread::Type currentThread = EThread::UNKNOWN_THREAD);

    void Destroy() override {
        delete this;
    }

    void WaitUntil(GraphEventRef event) {
        assert(!IsComplete());
        m_events_to_wait.emplace_back(std::move(event));
    }

private:
    ClosableLockFreeMpScStack<BaseGraphTask> m_subsequents;
    GraphEventArray                          m_events_to_wait;
};

template<typename TaskType>
class GraphTask final : public BaseGraphTask {
public:
    class CreateInfo {
    public:
        explicit CreateInfo(GraphTask* task) : m_task(task) {}

        CreateInfo& Wait(const GraphEventArray& events) {
            m_waits.insert(m_waits.end(), events.begin(), events.end());
            return *this;
        }

        CreateInfo& Wait(GraphEventArray&& events) {
            if (m_waits.empty()) {
                m_waits = std::move(events);
            } else {
                m_waits.insert(
                    m_waits.end(), std::make_move_iterator(events.begin()), std::make_move_iterator(events.end())
                );
            }
            return *this;
        }

        CreateInfo& Wait(GraphEventRef event) {
            m_waits.emplace_back(std::move(event));
            return *this;
        }

        CreateInfo& Next(GraphEventRef subsequent) {
            m_task->m_completion = std::move(subsequent);
            return *this;
        }

        GraphEventRef GetCompletionEvent() {
            if (!m_task->m_completion) {
                m_task->m_completion = GraphEvent::CreateGraphEvent();
            }
            return m_task->m_completion;
        }

        GraphEventRef Dispatch(EThread::Type target = EThread::Invalid) {
            assert(m_task);
            if (target != EThread::Invalid) {
                m_task->m_preferred_thread = target;
            }
            // The task may finish and delete itself before publication returns.
            GraphEventRef completion = GetCompletionEvent();
            m_task.release()->Publish(m_waits);
            return completion;
        }

    private:
        std::unique_ptr<GraphTask> m_task;
        GraphEventArray            m_waits;
    };

    template<typename... Args>
        requires std::is_constructible_v<TaskType, Args...>
    static CreateInfo Create(Args&&... args) {
        return CreateInfo(new GraphTask(std::forward<Args>(args)...));
    }

private:
    template<typename... Args>
    explicit GraphTask(Args&&... args) : m_task(std::forward<Args>(args)...) {
        const auto preferred = m_task.GetPreferredThread();
        m_preferred_thread   = preferred == EThread::Invalid ? EThread::AnyThread_NormalPri : preferred;
    }

    void Publish(const GraphEventArray& waits) noexcept {
        // The extra count holds the task until all dependencies have been registered.
        m_remaining.store(static_cast<Moer::int32>(waits.size()) + 1, std::memory_order_relaxed);
        Moer::int32 completed = 0;
        for (const auto& event : waits) {
            if (!event || !event->AddSubsequent(this)) {
                ++completed;
            }
        }
        PrerequestsComplete(EThread::UNKNOWN_THREAD, completed);
    }

    void Execute(EThread::Type currentThread) override {
        GraphEventRef completion = std::move(m_completion);
        {
            // Release captures before making completion visible to dependents.
            std::unique_ptr<GraphTask> owner(this);
            m_task.Fire(currentThread, completion);
        }
        std::atomic_thread_fence(std::memory_order_acq_rel);
        completion->TryUnlockSubsequents(currentThread);
    }

    TaskType      m_task;
    GraphEventRef m_completion;
};

#endif // !GRAPH_TASK_H
