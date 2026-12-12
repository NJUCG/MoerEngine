#include "taskgraph/GraphTask.h"
#include "misc/STL.h"
#include "misc/Types.h"
#include "taskgraph/Event.h"
#include "taskgraph/TaskGraph.h"

GraphEventRef GraphEvent::CreateGraphEvent() {
    return new GraphEvent();
}

bool GraphEvent::AddSubsequent(BaseGraphTask* subsequent) {
    assert(subsequent != nullptr);
    return m_subsequents.TryPush(subsequent);
}
bool GraphEvent::IsComplete() const {
    return m_subsequents.IsClosed();
}
void BaseGraphTask::QueueTask(EThread::Type currentThread, bool shouldWakeupWorker) noexcept {
    TaskGraph::GetInterface().QueueTask(this, m_preferred_thread, currentThread, shouldWakeupWorker);
}

void BaseGraphTask::PrerequestsComplete(
    EThread::Type currentThread,
    Moer::int32   finishedCount,
    bool          unlock
) noexcept {
    Moer::int32 finished = finishedCount + (unlock ? 1 : 0);
    if (m_remaining.fetch_sub(finished) == finished) {
        QueueTask(currentThread, true);
    }
}

void GraphEvent::TryUnlockSubsequents(EThread::Type currentThread) {
    if (!m_events_to_wait.empty()) {
        GraphEventArray waits;
        waits.swap(m_events_to_wait);
        if (std::any_of(waits.begin(), waits.end(), [](const GraphEventRef& event) {
                return !event->IsComplete();
            })) {
            GraphTask<EmptyGraphTask>::Create(EThread::AnyThread_HighPri)
                .Wait(std::move(waits))
                .Next(GraphEventRef(this))
                .Dispatch();
            return;
        }
    }

    Moer::Array<BaseGraphTask*> tasks;
    m_subsequents.ComsumeAllAndClose(tasks);
    bool wake_worker = false;
    for (auto it = tasks.rbegin(); it != tasks.rend(); ++it) {
        wake_worker = (*it)->ConditionalQueueTask(currentThread, wake_worker);
    }
}

void GraphEvent::Wait(EThread::Type currentThread) {
    TaskGraph::GetInterface().WaitUntilTaskComplete(this, currentThread);
}

void TriggerEventGraphTask::Fire(EThread::Type _type, const GraphEventRef& _event) {
    m_event->Trigger();
}
