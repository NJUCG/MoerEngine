#include "taskgraph/TaskPipe.h"

namespace Moer {

TaskPipe::~TaskPipe() {
    if (m_last_event) {
        m_last_event->Wait();
    }
}

GraphEventRef TaskPipe::Enqueue(
    std::function<void()>&& function,
    GraphEventArray&&       dependencies,
    EThread::Type           thread
) {
    if (m_last_event) {
        dependencies.push_back(m_last_event);
    }
    auto task = LambdaTask::Create(std::move(function), thread);
    task.Wait(std::move(dependencies));
    m_last_event = task.GetCompletionEvent();
    return task.Dispatch();
}

GraphEventRef TaskPipe::GetLastEvent() const {
    return m_last_event;
}

} // namespace Moer
