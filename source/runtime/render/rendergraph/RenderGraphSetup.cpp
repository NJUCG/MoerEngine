#include "rendergraph/RenderGraph.h"
#include "misc/Types.h"
#include "profile/ProfileScope.h"
#include "rhi/RHIThreadOwnership.h"
#include "taskgraph/TaskGraph.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <new>
#include <string>
#include <utility>

namespace Moer::Render {

namespace {

struct InjectedSetupDispatchFault {};

} // namespace

struct RenderGraph::SetupBatchState {
    enum class Status : uint8 {
        Pending,
        Succeeded,
        Failed,
    };

    enum class JobStatus : uint8 {
        Pending,
        Running,
        Succeeded,
        Failed,
    };

    struct JobRuntime {
        std::atomic<JobStatus> status{JobStatus::Pending};
        std::string            diagnostic{};
    };

    [[nodiscard]] static std::vector<JobRuntime> CreateRuntimes(
        size_t job_count,
        uint8  faults_for_testing
    ) {
        if ((faults_for_testing &
             static_cast<uint8>(SetupFaultForTesting::BatchRuntimeCreate)) != 0) {
            throw std::bad_alloc{};
        }
        return std::vector<JobRuntime>(job_count);
    }

    SetupBatchState(size_t job_count, uint8 faults_for_testing) :
        runtimes(CreateRuntimes(job_count, faults_for_testing)),
        fault_mask(faults_for_testing) {
    }

    void AdoptJobs(std::vector<SetupPassDeclaration>&& declarations) noexcept {
        assert(declarations.size() == runtimes.size());
        static_assert(std::is_nothrow_move_assignable_v<
                      std::vector<SetupPassDeclaration>>);
        jobs = std::move(declarations);
    }

    void RunSynchronously() noexcept {
        try {
            for (size_t index = 0; index < jobs.size(); ++index) {
                if (!DependenciesSucceeded(index)) {
                    FailDependency(index);
                    continue;
                }
                RunJob(index);
            }
            CompleteFromJobs();
        } catch (...) {
            TerminalizeAllPending(kCallbackFailed);
            CompleteFailedWithoutDiagnostic(kCallbackFailed);
        }
    }

    void DispatchAsync(const SharedPtr<SetupBatchState>& owner) {
        GraphEventArray events(jobs.size());
        for (size_t index = 0; index < jobs.size(); ++index) {
            GraphEventArray prerequisites{};
            prerequisites.reserve(jobs[index].dependencies.size());
            for (const uint32 dependency : jobs[index].dependencies) {
                prerequisites.emplace_back(events[dependency]);
            }
            auto task = LambdaTask::Create([owner, index] {
                if (!owner->DependenciesSucceeded(index)) {
                    owner->FailDependency(index);
                    return;
                }
                owner->RunJob(index);
            });
            if (!prerequisites.empty()) {
                task.Wait(std::move(prerequisites));
            }
            events[index] = task.Dispatch();
        }

        auto completion_task = LambdaTask::Create(
            [owner] { owner->CompleteFromJobs(); },
            EThread::AnyThread_HighPri
        );
        if (!events.empty()) {
            completion_task.Wait(std::move(events));
        }
        completion_event = completion_task.Dispatch();
    }

    void FailBeforeDispatch(const char* reason) noexcept {
        cancelled.store(true, std::memory_order_release);
        TerminalizeAllPending(kDispatchFailed);

        std::string diagnostic{};
        const bool diagnostic_available = TryBuildDispatchDiagnostic(
            reason,
            diagnostic
        );
        if (diagnostic_available) {
            AnnotateAllFailed(diagnostic);
        }
        CompleteFailed(
            kDispatchFailed,
            std::move(diagnostic),
            !diagnostic_available
        );
    }

    [[nodiscard]] bool Wait(std::string& out_error) noexcept {
        try {
            std::unique_lock lock(mutex);
            completion.wait(lock, [&] { return status != Status::Pending; });
            if (status == Status::Succeeded) {
                try {
                    out_error.clear();
                } catch (...) {
                }
                return true;
            }

            const char* fallback = diagnostic_storage_failed ?
                                       kDiagnosticUnavailable :
                                       fallback_error;
            try {
                out_error = error.empty() ? fallback : error;
            } catch (...) {
            }
            return false;
        } catch (...) {
            return false;
        }
    }

private:
    static constexpr const char* kCallbackFailed =
        "asynchronous RenderGraph setup failed";
    static constexpr const char* kDispatchFailed =
        "failed to dispatch asynchronous RenderGraph setup";
    static constexpr const char* kDiagnosticUnavailable =
        "asynchronous RenderGraph setup failed (diagnostic unavailable)";

    [[nodiscard]] bool HasFault(SetupFaultForTesting fault) const noexcept {
        return (fault_mask & static_cast<uint8>(fault)) != 0;
    }

    void RecordExecutionFailure(size_t failed_index, const char* reason) noexcept {
        FailJob(jobs[failed_index], kCallbackFailed);
        std::string diagnostic{};
        const bool diagnostic_available = TryBuildCallbackDiagnostic(
            failed_index,
            reason,
            diagnostic
        );
        if (diagnostic_available) {
            AnnotateJob(jobs[failed_index], diagnostic);
        }
        try {
            runtimes[failed_index].diagnostic = std::move(diagnostic);
        } catch (...) {
            runtimes[failed_index].diagnostic.clear();
        }
        runtimes[failed_index].status.store(JobStatus::Failed, std::memory_order_release);
    }

    void RunJob(size_t index) noexcept {
        if (cancelled.load(std::memory_order_acquire)) {
            return;
        }
        JobStatus expected = JobStatus::Pending;
        if (!runtimes[index].status.compare_exchange_strong(
                expected,
                JobStatus::Running,
                std::memory_order_acq_rel
            )) {
            return;
        }
        try {
            ProfileDump::ScopedCpuProfile profile_scope("RenderGraph.SetupJob", jobs[index].name);
            RHICommandAccessRestrictionScope access_scope(
                jobs[index].safety == SetupPassSafety::Restricted
            );
            jobs[index].execute();
            if (!cancelled.load(std::memory_order_acquire)) {
                runtimes[index].status.store(
                    JobStatus::Succeeded,
                    std::memory_order_release
                );
            }
        } catch (const std::exception& exception) {
            RecordExecutionFailure(index, exception.what());
        } catch (...) {
            RecordExecutionFailure(index, nullptr);
        }
    }

    [[nodiscard]] bool DependenciesSucceeded(size_t index) const noexcept {
        for (const uint32 dependency : jobs[index].dependencies) {
            if (runtimes[dependency].status.load(std::memory_order_acquire) !=
                JobStatus::Succeeded) {
                return false;
            }
        }
        return true;
    }

    void FailDependency(size_t index) noexcept {
        JobStatus expected = JobStatus::Pending;
        if (!runtimes[index].status.compare_exchange_strong(
                expected,
                JobStatus::Failed,
                std::memory_order_acq_rel
            )) {
            return;
        }
        const std::string_view message =
            "asynchronous RenderGraph setup skipped after a dependency failure";
        FailJob(jobs[index], message);
        try {
            runtimes[index].diagnostic = "async setup pass '" + jobs[index].name +
                                         "' skipped after a dependency failure";
            AnnotateJob(jobs[index], runtimes[index].diagnostic);
        } catch (...) {
            runtimes[index].diagnostic.clear();
        }
    }

    void CompleteFromJobs() noexcept {
        MOER_PROFILE_SCOPE("RenderGraph.SetupBatchComplete");
        for (size_t index = 0; index < runtimes.size(); ++index) {
            if (runtimes[index].status.load(std::memory_order_acquire) ==
                JobStatus::Failed) {
                const std::string& diagnostic = runtimes[index].diagnostic;
                CompleteFailed(
                    kCallbackFailed,
                    diagnostic,
                    diagnostic.empty()
                );
                return;
            }
        }
        CompleteSucceeded();
    }

    [[nodiscard]] bool TryBuildCallbackDiagnostic(
        size_t       failed_index,
        const char*  reason,
        std::string& diagnostic
    ) const noexcept {
        if (HasFault(SetupFaultForTesting::FailureDiagnostic)) {
            return false;
        }
        try {
            diagnostic = "async setup pass '";
            diagnostic += jobs[failed_index].name;
            diagnostic += "' failed";
            if (reason != nullptr && reason[0] != '\0') {
                diagnostic += ": ";
                diagnostic += reason;
            } else {
                diagnostic += " with an unknown exception";
            }
            return true;
        } catch (...) {
            diagnostic.clear();
            return false;
        }
    }

    [[nodiscard]] bool TryBuildDispatchDiagnostic(
        const char*  reason,
        std::string& diagnostic
    ) const noexcept {
        if (HasFault(SetupFaultForTesting::FailureDiagnostic)) {
            return false;
        }
        try {
            diagnostic = kDispatchFailed;
            if (reason != nullptr && reason[0] != '\0') {
                diagnostic += ": ";
                diagnostic += reason;
            }
            return true;
        } catch (...) {
            diagnostic.clear();
            return false;
        }
    }

    void TerminalizeAllPending(std::string_view message) noexcept {
        for (size_t index = 0; index < jobs.size(); ++index) {
            const JobStatus previous = runtimes[index].status.exchange(
                JobStatus::Failed,
                std::memory_order_acq_rel
            );
            if (previous == JobStatus::Pending || previous == JobStatus::Running) {
                FailJob(jobs[index], message);
            }
        }
    }

    void AnnotateAllFailed(std::string_view message) noexcept {
        for (const auto& job : jobs) {
            AnnotateJob(job, message);
        }
    }

    static void FailJob(
        const SetupPassDeclaration& job,
        std::string_view            message
    ) noexcept {
        try {
            if (job.fail) {
                job.fail(message);
            }
        } catch (...) {
        }
    }

    static void AnnotateJob(
        const SetupPassDeclaration& job,
        std::string_view            message
    ) noexcept {
        try {
            if (job.annotate_failure) {
                job.annotate_failure(message);
            }
        } catch (...) {
        }
    }

    void CompleteSucceeded() noexcept {
        try {
            {
                std::lock_guard lock(mutex);
                if (status != Status::Pending) {
                    return;
                }
                status = Status::Succeeded;
            }
            completion.notify_all();
        } catch (...) {
        }
    }

    void CompleteFailed(
        const char* fallback,
        std::string diagnostic,
        bool        diagnostic_unavailable
    ) noexcept {
        try {
            {
                std::lock_guard lock(mutex);
                if (status != Status::Pending) {
                    return;
                }
                // Aggregate failure is published before retaining diagnostics.
                status                    = Status::Failed;
                fallback_error            = fallback;
                diagnostic_storage_failed = diagnostic_unavailable;
                try {
                    error = std::move(diagnostic);
                } catch (...) {
                    error.clear();
                    diagnostic_storage_failed = true;
                }
            }
            completion.notify_all();
        } catch (...) {
            CompleteFailedWithoutDiagnostic(fallback);
        }
    }

    void CompleteFailedWithoutDiagnostic(const char* fallback) noexcept {
        try {
            {
                std::lock_guard lock(mutex);
                if (status == Status::Pending) {
                    status         = Status::Failed;
                    fallback_error = fallback;
                    diagnostic_storage_failed = true;
                }
            }
            completion.notify_all();
        } catch (...) {
        }
    }

    std::vector<SetupPassDeclaration> jobs{};
    std::vector<JobRuntime>           runtimes{};
    GraphEventRef                     completion_event{};
    std::mutex                        mutex{};
    std::condition_variable           completion{};
    std::string                       error{};
    const char*                       fallback_error = kCallbackFailed;
    Status                            status = Status::Pending;
    uint8                             fault_mask                = 0;
    bool                              diagnostic_storage_failed = false;
    std::atomic<bool>                 cancelled{false};
};

RenderGraph::~RenderGraph() {
    if (!setup_dispatched) {
        for (const auto& setup : setup_passes) {
            try {
                if (setup.fail) {
                    setup.fail(
                        "RenderGraph was destroyed before async setup ran"
                    );
                }
            } catch (...) {
            }
        }
        return;
    }
    try {
        std::string ignored{};
        (void)WaitSetupPasses(ignored);
    } catch (...) {
    }
}

RenderGraph::SetupPassHandle RenderGraph::RegisterSetupPass(
    std::string_view                         setup_name,
    std::span<const SetupPassHandle>         dependencies,
    SetupPassSafety                          safety,
    std::function<void()>                    execute,
    std::function<void(std::string_view)>    fail,
    std::function<void(std::string_view)>    annotate_failure
) {
    if (!InvalidateCompile()) {
        return {};
    }
    if (setup_name.empty()) {
        declaration_errors.emplace_back("setup pass name cannot be empty");
        return {};
    }
    if (!execute || !fail || !annotate_failure) {
        declaration_errors.emplace_back(
            "setup pass has no prepare callback: " +
            std::string(setup_name)
        );
        return {};
    }
    if (std::any_of(
            setup_passes.begin(),
            setup_passes.end(),
            [&](const SetupPassDeclaration& setup) {
                return setup.name == setup_name;
            }
        )) {
        declaration_errors.emplace_back(
            "duplicate setup pass name: " + std::string(setup_name)
        );
        return {};
    }

    std::vector<uint32> dependency_indices{};
    dependency_indices.reserve(dependencies.size());
    for (const SetupPassHandle dependency : dependencies) {
        if (!dependency.IsValid() || dependency.graph_id != graph_id ||
            dependency.setup_pass_id >= setup_passes.size()) {
            declaration_errors.emplace_back(
                "setup pass '" + std::string(setup_name) +
                "' has an invalid or forward dependency"
            );
            return {};
        }
        if (std::find(
                dependency_indices.begin(),
                dependency_indices.end(),
                dependency.setup_pass_id
            ) == dependency_indices.end()) {
            dependency_indices.emplace_back(dependency.setup_pass_id);
        }
    }

    setup_passes.emplace_back(SetupPassDeclaration{
        .name    = std::string(setup_name),
        .dependencies = std::move(dependency_indices),
        .safety  = safety,
        .execute = std::move(execute),
        .fail    = std::move(fail),
        .annotate_failure = std::move(annotate_failure),
    });
    return SetupPassHandle{
        .setup_pass_id = static_cast<uint32>(setup_passes.size() - 1),
        .graph_id      = graph_id,
    };
}

void RenderGraph::DispatchSetupPassesAsync() {
    ProfileDump::ScopedCpuProfile profile_scope("RenderGraph.DispatchSetup", name);
    if (setup_dispatched || setup_passes.empty()) {
        return;
    }

    // Finish every throwing allocation while setup_passes still owns all
    // failure callbacks. Adoption and publication are then noexcept commits.
    try {
        if ((setup_faults_for_testing &
             static_cast<uint8>(SetupFaultForTesting::BatchOwnerCreate)) != 0) {
            throw std::bad_alloc{};
        }
        auto candidate = std::make_shared<SetupBatchState>(
            setup_passes.size(),
            setup_faults_for_testing
        );
        candidate->AdoptJobs(std::move(setup_passes));
        setup_batch      = std::move(candidate);
        setup_dispatched = true;
    } catch (...) {
        setup_failed_before_batch = true;
        setup_dispatched          = true;
        FailUndispatchedSetupPasses(
            "RenderGraph async setup batch creation failed"
        );
        return;
    }

    if (!TaskGraph::IsInitialized()) {
        setup_batch->RunSynchronously();
        return;
    }

    // A Normal-priority worker cannot block waiting for work queued back to
    // the same bounded pool. If every worker compiled a graph concurrently,
    // asynchronous dispatch would otherwise starve all setup jobs. Main,
    // render, external, and other-priority callers still dispatch independent
    // setup jobs concurrently, but Compile always joins them before invoking
    // the graph compiler.
    const EThread::Type current_thread =
        TaskGraph::GetInterface().GetCurrentThread();
    const ThreadIndex current_index = EThread::GetThreadIndex(current_thread);
    const bool current_is_normal_worker =
        current_index >= EThread::NamedThreadCount &&
        current_index != EThread::UNKNOWN_THREAD &&
        EThread::GetThreadPriority(current_thread) ==
            EThread::GetThreadPriority(EThread::AnyThread_NormalPri);
    if (current_is_normal_worker) {
        setup_batch->RunSynchronously();
        return;
    }

    const auto batch = setup_batch;
    try {
        if ((setup_faults_for_testing &
             static_cast<uint8>(SetupFaultForTesting::TaskDispatchThrows)) != 0) {
            throw InjectedSetupDispatchFault{};
        }
        batch->DispatchAsync(batch);
    } catch (const std::exception& exception) {
        batch->FailBeforeDispatch(exception.what());
    } catch (...) {
        batch->FailBeforeDispatch(nullptr);
    }
}

void RenderGraph::FailUndispatchedSetupPasses(
    std::string_view reason
) noexcept {
    for (const auto& setup : setup_passes) {
        try {
            if (setup.fail) {
                setup.fail(reason);
            }
        } catch (...) {
        }
    }
    setup_passes.clear();
}

bool RenderGraph::WaitSetupPasses(std::string& error) noexcept {
    ProfileDump::ScopedCpuProfile profile_scope("RenderGraph.WaitSetup", name);
    if (setup_failed_before_batch) {
        try {
            error = "RenderGraph async setup batch creation failed";
        } catch (...) {
        }
        return false;
    }
    if (!setup_batch) {
        return true;
    }
    try {
        return setup_batch->Wait(error);
    } catch (const std::exception& exception) {
        try {
            error = std::string("failed to join asynchronous RenderGraph setup: ") +
                    exception.what();
        } catch (...) {
        }
    } catch (...) {
        try {
            error = "failed to join asynchronous RenderGraph setup";
        } catch (...) {
        }
    }
    return false;
}

} // namespace Moer::Render
