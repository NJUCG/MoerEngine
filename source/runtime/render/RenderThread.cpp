#include "RenderThread.h"
#include "log/LogSystem.h"
#include "taskgraph/TaskGraph.h"
#include "taskgraph/ThreadManager.h"

namespace Moer {

RenderThreadService::~RenderThreadService() {
    MOER_ASSERT(!m_thread, "RenderThreadService::Stop must be called before destruction");
}

void RenderThreadService::Start() {
    MOER_ASSERT(IsCurrentlyGameThread(), "Render thread must be started from the game thread");
    if (m_thread) {
        return;
    }
    MOER_ASSERT(!IsRenderThreadInitialized(), "Only one service can own the render thread");

    m_thread.reset(RunnableThread::Create(
        this,
        ThreadAttributes{
            .affinity = Affinity::AnyOf(EThread::GetThreadIndex(EThread::ERenderThread), Affinity::All()),
            .name     = "RenderThread"
        }
    ));
    // RunnableThread::Create waits for the OS thread, not for Runnable::Init.
    m_ready.Wait();
}

void RenderThreadService::Init() {
    ThreadManager::SetRenderThreadID(Platform::GetCurrentThreadID());
    m_ready.Trigger();
}

uint32 RenderThreadService::Run() {
    LOG_INFO("[RENDER THREAD] thread id:{} executing", GetRenderThreadId());
    TaskGraph::GetInterface().ProcessThreadUntilReturn(EThread::ERenderThread);
    LOG_INFO("[RENDER THREAD] thread id:{} end", GetRenderThreadId());
    return 0;
}

void RenderThreadService::Exit() {
    ThreadManager::SetRenderThreadID(0);
}

void RenderThreadService::Stop() {
    MOER_ASSERT(IsCurrentlyGameThread(), "Render thread must be stopped from the game thread");
    if (!m_thread) {
        return;
    }

    LOG_INFO("Wait for Rendering Thread To Stop.");
    MOER_ASSERT(
        !TaskGraph::GetInterface().IsThreadProcessingTask(EThread::EMainThread),
        "Game thread must not process main-thread tasks while stopping the render thread"
    );
    // Drain queued work before requesting loop exit. Destroying RunnableThread joins the worker.
    RunAndWait([]() {});
    Wait(GraphTask<ReturnGraphTask>::Create(EThread::ERenderThread).Dispatch());
    m_thread.reset();
    LOG_INFO("Rendering Thread Stopped.");
}

void RenderThreadService::Wait(const GraphEventRef& event) {
    MOER_ASSERT(m_thread, "Cannot wait after the render thread stops");
    MOER_ASSERT(
        IsCurrentlyGameThread(),
        "RenderThreadService waits must run on the game thread"
    );
    TaskGraph::GetInterface().WaitUntilTaskComplete(event, EThread::EMainThread);
}

void RenderThreadService::Wait(const RenderFrameFence& fence) {
    MOER_ASSERT(
        static_cast<bool>(fence.rt_done),
        "Cannot wait on an empty render frame fence"
    );
    Wait(fence.rt_done);
}

void RunRenderThreadControlAndWait(std::function<void()> task) {
    MOER_ASSERT(
        static_cast<bool>(task),
        "Render control work must contain a callable"
    );
    if (!IsRenderThreadInitialized() || IsCurrentlyRenderThread()) {
        task();
        return;
    }

    MOER_ASSERT(
        IsCurrentlyGameThread(),
        "Render control work must be submitted from the game thread"
    );
    auto event = LambdaTask::Dispatch(std::move(task), EThread::ERenderThread);
    TaskGraph::GetInterface().WaitUntilTaskComplete(event, EThread::EMainThread);
}

} // namespace Moer
