#include "taskgraph/TaskGraph.h"
#include "Core.h"
#include "misc/LockFree.h"
#include "misc/MMemory.h"
#include "misc/STL.h"
#include "misc/Types.h"
#include "taskgraph/GraphTask.h"
#include "taskgraph/TaskSystem.h"
#include <atomic>
#include <cassert>
#include <chrono>
#include <thread>

#if defined(_WIN32) || defined(_WIN64)
#include <mimalloc-new-delete.h>
#endif
struct A {
    explicit A() {
        a = 1;
        b = 2;
        c = 3;
        d = 4;
    }
    int a;
    int b;
    int c;
    int d;
};

void LockFreeQueueTest() {
    LockFreeQueueBase<class A> queue;

    A a;
    queue.Push(&a);

    std::jthread t2([&]() {
        for (int i = 0; i < 1000; ++i) {
            queue.Push(&a);
        }
    });

    std::jthread t4([&]() {
        for (int i = 0; i < 1099; ++i) {
            queue.Push(&a);
        }
    });

    //pop

    std::jthread t5([&]() {
        for (int i = 0; i < 1000; ++i) {
            queue.Pop();
        }
    });

    std::jthread t6([&]() {
        for (int i = 0; i < 1000; ++i) {
            queue.Pop();
        }
    });
}

void ClosableMpScStackTest() {
    ClosableLockFreeMpScStack<A> stack;
    LockFreeQueueBase<A>         queue;
    // StatMPSCQueue<A*, 40086>     stack1;
    Moer::Array<A*> array;
    A               a;

    std::atomic<Moer::int32> push_count    = 0;
    std::atomic<Moer::int32> consume_count = 0;

    auto push_operation = [&]() {
        for (int i = 0; i < 1; ++i) {
            bool b_pushed = stack.TryPush(&a);
            if (b_pushed)
                push_count++;
            if (!b_pushed) {
                assert(stack.IsClosed());
            }
        }
    };

    auto consume_operation = [&]() {
        stack.ComsumeAllAndClose(array);
        assert(stack.IsClosed());
    };

    auto queue_enque_operation = [&]() {
        for (int i = 0; i < 10; ++i) {
            queue.Push(&a);
        }
    };

    auto queue_deque_operation = [&]() {
        for (int i = 0; i < 10; ++i) {
            queue.Pop();
        }
    };

    std::jthread t1(push_operation);
    std::jthread t8(consume_operation);
    std::jthread t2(push_operation);
    std::jthread t3(push_operation);
    std::jthread t4(push_operation);
    std::jthread t5(push_operation);
    std::jthread t6(push_operation);
    std::jthread t7(push_operation);

    std::jthread t9(queue_enque_operation);
    std::jthread t10(queue_deque_operation);

    t1.join();
    t2.join();
    t3.join();
    t4.join();
    t5.join();
    t6.join();
    t7.join();
    t8.join();

    t9.join();
    t10.join();

    assert(push_count == array.size());
    std::reverse(array.begin(), array.end());
    for (auto& i : array) {
        assert(i != nullptr);
        assert(i->a == 1 && i->b == 2 && i->c == 3 && i->d == 4);
    }
    LOG_INFO("push count: {}", push_count.load());
}
void TestTaskGraph() {
    using namespace std::chrono_literals;
    // UE task graph test
    SPDLOG_INFO("===============test started================");
    { // task completes before it's waited for
        auto event = LambdaTask::Dispatch([] {
            SPDLOG_INFO("LambdaTask");
        });

        while (!event->IsComplete()) // in single-threaded mode tasks are executed only when waited for
        {
        }
        event->Wait(EThread::EMainThread);
    }
    SPDLOG_INFO("=============== task completes before it's waited for success ================");

    { // task completes after it's waited for
        for (int i = 0; i != 100; ++i) {
            GraphEventRef event = LambdaTask::Dispatch([]() {
                std::this_thread::sleep_for(30ms); // pause for a bit to let waiting start
            });
            assert(!event->IsComplete());
            event->Wait(EThread::EMainThread);
        }
    }
    SPDLOG_INFO("=============== task completes after it's waited for success ================");
    { // event w/o a task, signaled by explicit call to DispatchSubsequents before it's waited for
        for (int i = 0; i != 10000; ++i) {
            GraphEventRef event = GraphEvent::CreateGraphEvent();

            LambdaTask::Dispatch([event] {
                event->TryUnlockSubsequents();
            });
            while (!event->IsComplete()) // in single-threaded mode tasks are executed only when waited for
            {
            }
            event->Wait(EThread::EMainThread);
        }
    }
    SPDLOG_INFO("=============== task signaled by explicit call to DispatchSubsequents before it's waited "
                "for success ================");
    { // event w/o a task, signaled by explicit call to DispatchSubsequents after it's waited for
        for (int i = 0; i != 100; ++i) {
            GraphEventRef event  = GraphEvent::CreateGraphEvent();
            auto          lambda = [event] {
                std::this_thread::sleep_for(25ms); // pause for a bit to let waiting start
                event->TryUnlockSubsequents();
            };
            GraphEventRef task = LambdaTask::Dispatch(std::move(lambda));
            assert(!event->IsComplete());
            event->Wait();
            task->Wait();
        }
    }
    SPDLOG_INFO("=============== task signaled by explicit call to DispatchSubsequents after it's waited for "
                "success ================");
    { // wait for prereq by DontCompleteUntil
        for (int i = 0; i != 10000; ++i) {

            auto lambda = [](EThread::Type _current_thread, const GraphEventRef& _my_completion_graph_event) {
                GraphEventRef prereq_holder = GraphEvent::CreateGraphEvent();

                GraphEventRef prereq = LambdaTask::Dispatch([prereq_holder] {
                    prereq_holder->Wait(); // hold it until it's used for `DontCompleteUntil`
                });
                _my_completion_graph_event->WaitUntil(prereq);
                assert(!prereq->IsComplete()); // check that prereq was incomplete during DontCompleteUntil ^^

                // now that Prereq was registered in DontCompleteUntil, unlock it
                prereq_holder->TryUnlockSubsequents();
            };

            GraphEventRef event = LambdaTask::Dispatch(std::move(lambda));
            event->Wait(EThread::EMainThread);
        }
    }
    SPDLOG_INFO("=============== wait for prereq by waitUntil success ================");
    { // prereq is completed before DontCompleteUntil is called
        for (int i = 0; i != 100000; ++i) {
            GraphEventRef prereq = LambdaTask::Dispatch([] {

            });
            prereq->Wait(EThread::EMainThread);

            GraphEventRef event = LambdaTask::Dispatch(
                [&prereq](EThread::Type _current_thread, const GraphEventRef& _my_completion_graph_event) {
                    _my_completion_graph_event->WaitUntil(prereq);
                }
            );

            while (!event->IsComplete()) // in single-threaded mode tasks are executed only when waited for
            {
            }
            event->Wait(EThread::EMainThread);
        }
    }
    SPDLOG_INFO("=============== prereq is completed before waitUntil is called success ================");

    // dependencies

    { // a task is not executed until its prerequisite is completed
        for (int i = 0; i != 100000; ++i) {
            bool          b_executed = false;
            GraphEventRef prereq     = GraphEvent::CreateGraphEvent();
            GraphEventRef main_task = LambdaTask::Create([&b_executed] {
                                          b_executed = true;
                                      })
                                          .Wait(prereq)
                                          .Dispatch();

            // dummy task that is executed while the main task is waiting for its prereq
            LambdaTask::Dispatch([] {})->Wait();
            assert(!b_executed);
            prereq->TryUnlockSubsequents();
            main_task->Wait();
            assert(b_executed);
        }
    }
    SPDLOG_INFO(
        "=============== task is not executed until its prerequisite is completed success ================"
    );
    { // a task is not executed until all its prerequisites are completed
        for (int i = 0; i != 100000; ++i) {
            bool            b_executed = false;
            GraphEventArray prereqs{GraphEvent::CreateGraphEvent(), GraphEvent::CreateGraphEvent()};
            GraphEventRef   main_task = LambdaTask::Create([&b_executed] {
                                          b_executed = true;
                                      })
                                          .Wait(prereqs)
                                          .Dispatch();
            // dummy task that is executed while the main task is waiting for its prereqs
            LambdaTask::Dispatch([] {})->Wait();
            assert(!b_executed);

            prereqs[0]->TryUnlockSubsequents();
            LambdaTask::Dispatch([] {})->Wait();
            assert(!b_executed);

            prereqs[1]->TryUnlockSubsequents();
            main_task->Wait();
            assert(b_executed);
        }
    }
    SPDLOG_INFO("=============== a task is not executed until all its prerequisites are completed success "
                "================");
    { // holding a task
        struct FTask {

            EThread::Type GetPreferredThread() {
                return EThread::UNKNOWN_THREAD;
            }

            void Fire(EThread::Type _current_thread, const GraphEventRef& _my_completion_graph_event) {}
        };
        for (int i = 0; i != 100000; ++i) {
            auto          task  = GraphTask<FTask>::Create();
            GraphEventRef event = task.GetCompletionEvent();
            assert(!event->IsComplete());
            task.Dispatch();
            event->Wait();
            assert(event->IsComplete());
        }
    }
    SPDLOG_INFO("=============== holding a task success ================");
    { // check ref count for named thread tasks
        for (int i = 0; i != 100000; ++i) {
            GraphEventRef local_queue_task = LambdaTask::Dispatch([] {}, EThread::EMainThread);
            local_queue_task->Wait(EThread::EMainThread);
            assert(local_queue_task.GetRefCount() == 1);
        }
    }
    SPDLOG_INFO("=============== check ref count for named thread tasks ================");
    for (int i = 0; i != 100000;
         ++i) { // a particular real-life case that doesn't work in the old TaskGraph if run in single-threaded mode.
        // the culprit is that when a task is waited for, in single-threaded mode the queue it was pushed to is executed.
        // Here the (local queue) task  depends on a task that is not in the same queue and so it doesn't get executed

        GraphEventRef any_task = LambdaTask::Dispatch([] {});
        GraphEventRef local_queue_task =
            LambdaTask::Create([] {}).Wait(any_task).Dispatch(EThread::EMainThread);
        local_queue_task->Wait(EThread::EMainThread);
        assert(local_queue_task.GetRefCount() == 1);
    }
    SPDLOG_INFO("=============== (local queue) task  depends on a task that is not in the same queue succuss "
                "================");
    { // launch a GT task, then an any-thread task that depends on it. wait for the any-thread task. this was a deadlock on the new frontend
        GraphEventRef gt_task = LambdaTask::Dispatch(
            [] {
                return Moer::GetGameThreadId() == Platform::GetCurrentThreadID();
            },
            EThread::EMainThread
        );
        gt_task->Wait(); //delete this will cause dead lock
        GraphEventRef any_thread_task = LambdaTask::Create([] {}).Wait(gt_task).Dispatch();
        any_thread_task->Wait();
    }
    SPDLOG_INFO("=============== deadlock test succuss ================");
    SPDLOG_INFO("===============test over================");
}


void TestTaskOwnership() {
    auto owner = std::make_shared<int>(42);
    {
        auto unsubmitted = LambdaTask::Create([owner] {});
        assert(owner.use_count() == 2);
    }
    assert(owner.use_count() == 1);

    GraphEventRef first  = GraphEvent::CreateGraphEvent();
    GraphEventRef second = GraphEvent::CreateGraphEvent();
    auto task = LambdaTask::Create([owner] {});
    task.Wait(first).Wait(GraphEventArray{second, nullptr});
    auto completion = task.GetCompletionEvent();
    auto submitted  = task.Dispatch();
    assert(submitted.Get() == completion.Get());
    first->TryUnlockSubsequents();
    assert(!completion->IsComplete());
    second->TryUnlockSubsequents();
    completion->Wait();
    assert(owner.use_count() == 1);
}

void TestParallelForOwnership() {
    std::atomic<Moer::uint32> count{0};
    ParallelFor(0, [&](Moer::uint32) { ++count; });
    ParallelForAsync(0, [&](Moer::uint32) { ++count; })->Wait();
    assert(count == 0);

    auto event = ParallelForAsync(127, [step = std::make_unique<Moer::uint32>(2), &count](Moer::uint32) {
        count += *step;
    });
    event->Wait();
    assert(count == 254);
}

int main() {
    Moer::TaskSystem::Init();

    TestTaskGraph();
    TestTaskOwnership();
    TestParallelForOwnership();
    std::atomic<int> k = 0;
    ParallelFor(10, [&](int _idx) {
        k += 60;
    });
    assert(k == 600);

    auto finished = ParallelForAsync(10, [&](int _idx) {
        k += 60;
    });
    TaskGraph::GetInterface().WaitUntilTaskComplete(finished, EThread::EMainThread);
    assert(k == 1200);

    Moer::TaskSystem::ShutDown();
    return 0;
}
