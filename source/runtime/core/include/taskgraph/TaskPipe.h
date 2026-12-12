#ifndef TASK_PIPE_H
#define TASK_PIPE_H

#include "taskgraph/TaskGraph.h"
#include <functional>

namespace Moer {

// A single producer appends tasks. Each completion event covers the entire prefix.
class TaskPipe {
public:
    TaskPipe()                           = default;
    TaskPipe(const TaskPipe&)            = delete;
    TaskPipe& operator=(const TaskPipe&) = delete;
    CORE_API ~TaskPipe();

    // Run on the requested thread after the previous task and all explicit dependencies.
    CORE_API GraphEventRef Enqueue(
        std::function<void()>&& function,
        GraphEventArray&&       dependencies = {},
        EThread::Type           thread       = EThread::AnyThread_NormalPri
    );

    // A snapshot covers all tasks queued so far. Later tasks still depend on it.
    CORE_API GraphEventRef GetLastEvent() const;

private:
    GraphEventRef m_last_event;
};

} // namespace Moer

#endif // TASK_PIPE_H
