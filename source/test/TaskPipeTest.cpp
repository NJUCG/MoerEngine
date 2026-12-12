#include "taskgraph/TaskPipe.h"
#include "taskgraph/TaskSystem.h"
#include <atomic>
#include <cassert>

using namespace Moer;

void TestTaskPipeOrderAndDependencies() {
    TaskPipe         pipe;
    std::atomic<int> counter{0};
    auto             start = GraphEvent::CreateGraphEvent();
    auto             pause = GraphEvent::CreateGraphEvent();
    assert(!pipe.GetLastEvent());

    pipe.Enqueue([&] { ++counter; }, {start});
    auto prefix = pipe.Enqueue([&] {
        assert(counter == 1);
        ++counter;
    });
    assert(prefix.Get() == pipe.GetLastEvent().Get());
    pipe.Enqueue([&] {
        assert(counter == 2);
        ++counter;
    }, {pause});
    auto last = pipe.Enqueue([&] {
        assert(counter == 3);
        ++counter;
    });

    assert(!prefix->IsComplete() && counter == 0);
    start->TryUnlockSubsequents();
    TaskGraph::GetInterface().WaitUntilTaskComplete(prefix, EThread::EMainThread);
    assert(!last->IsComplete() && counter == 2);
    pause->TryUnlockSubsequents();
    last->Wait();
    assert(counter == 4);
}

void TestTaskPipeThreadAndLifetime() {
    TaskPipe pipe;

    // Queue both tasks before releasing the first, forcing a change of execution thread.
    GraphEventRef gate  = GraphEvent::CreateGraphEvent();
    GraphEventRef extra = GraphEvent::CreateGraphEvent();
    auto first = pipe.Enqueue([] {}, {gate});
    auto second = pipe.Enqueue(
        [&] {
            assert(first->IsComplete());
            assert(extra->IsComplete());
            assert(TaskGraph::GetInterface().GetCurrentThread() == EThread::EMainThread);
        },
        {extra},
        EThread::EMainThread
    );
    gate->TryUnlockSubsequents();
    first->Wait();
    assert(!second->IsComplete());
    extra->TryUnlockSubsequents();
    second->Wait();

    // The old tail may have been reclaimed by its worker before a new append.
    for (int i = 0; i < 100; ++i) {
        auto done = pipe.Enqueue([] {});
        done->Wait();
        assert(pipe.GetLastEvent().Get() == done.Get());
    }
    assert(pipe.GetLastEvent()->IsComplete());
}

int main() {
    TaskSystem::Init();
    TestTaskPipeOrderAndDependencies();
    TestTaskPipeThreadAndLifetime();

    TaskSystem::ShutDown();
    return 0;
}
