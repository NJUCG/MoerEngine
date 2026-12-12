#include "taskgraph/Thread.h"
#include "misc/RAII.h"
#include "taskgraph/TaskGraph.h"

Moer::uint32 TaskThreadAnyThread::Run() {
    TaskGraph::SetCurrentWorkerThread(m_thread_type);
    auto clear_thread = OnScopeExit([] { TaskGraph::ClearCurrentWorkerThread(); });
    return TaskThreadBase::Run();
}

BaseGraphTask* TaskThreadAnyThread::FindTaskToDo() {
    return TaskGraph::GetInterface().DequeueTask(GetIndex());
}

Moer::uint32 TaskThreadAnyThread::ProcessTasks() {
    assert(m_queue.call_amount == 0);
    ++m_queue.call_amount;
    auto leave = OnScopeExit([this] { --m_queue.call_amount; });
    while (true) {
        if (BaseGraphTask* task = FindTaskToDo()) {
            task->Execute(m_thread_type);
            TaskGraph::GetInterface().NotifyAnyThreadTaskCompleted();
        } else {
            m_queue.m_hang_event.Wait();
            if (m_queue.m_close) {
                return 0;
            }
        }
    }
}

Moer::uint32 NamedThread::ProcessTasks(QueueIndex queueIndex, bool allowHang) {
    auto& queue = m_queue[queueIndex];
    assert(queue.call_amount == 0);
    ++queue.call_amount;
    auto leave = OnScopeExit([&queue] { --queue.call_amount; });
    while (!queue.m_should_return) {
        if (BaseGraphTask* task = queue.m_queue.Pop(0, allowHang)) {
            task->Execute(m_thread_type);
        } else if (allowHang) {
            queue.m_hang_event.Wait();
            if (queue.m_close) {
                break;
            }
        } else {
            break;
        }
    }
    return 0;
}
