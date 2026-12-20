#include "misc/Types.h"
#include "rendergraph/RenderGraph.h"
#include "rendergraph/RenderGraphInternal.h"
#include "rendergraph/RenderGraphLowering.h"
#include "rendergraph/RenderGraphRecordingPlan.h"

#include "log/LogSystem.h"
#include "profile/ProfileScope.h"
#include "rhi/RHIThreadOwnership.h"
#include "taskgraph/TaskGraph.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <exception>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>

namespace Moer::Render {

namespace {

// Group-local join state. Every job, including one that failed to dispatch,
// completes one slot; the first error is reported after the group becomes terminal.
struct FrontendGroupCompletion {
    explicit FrontendGroupCompletion(size_t job_count) : remaining(job_count) {}

    void Finish(std::string error_message = {}) noexcept {
        bool notify = false;
        {
            std::lock_guard lock(mutex);
            if (error.empty() && !error_message.empty()) {
                error = std::move(error_message);
            }
            if (remaining != 0) {
                --remaining;
            }
            notify = remaining == 0;
        }
        if (notify) {
            cv.notify_all();
        }
    }

    [[nodiscard]] bool Wait(std::string& out_error) {
        std::unique_lock lock(mutex);
        cv.wait(lock, [this] { return remaining == 0; });
        out_error = error;
        return error.empty();
    }

private:
    std::mutex              mutex{};
    std::condition_variable cv{};
    size_t                  remaining = 0;
    std::string             error{};
};

using FrontendRecordCallbacks = std::vector<RenderGraph::RecordCallback>;

struct FrontendRecordJob {
    Detail::RecordingRange      range{};
    SharedPtr<CommandList>      frontend_command_list{};
    std::shared_ptr<FrontendRecordCallbacks> callbacks{};
    bool                        gpu_profile_requested = false;
    bool                        gpu_profile_bound     = false;
    ERHITranslateExecutionClass native_translate_class{
        ERHITranslateExecutionClass::Parallel
    };
};

} // namespace

RenderGraph::ExecutedPassInfo RenderGraph::MakeExecutedPassInfo(
    PassHandle pass_handle
) const {
    const auto& pass = passes[pass_handle.pass_id];
    return ExecutedPassInfo{
        .handle          = pass_handle,
        .name            = pass.name,
        .domain          = pass.domain,
        .side_effect     = pass.side_effect,
        .record_policy = pass.record_policy,
        .translate_execution_class = pass.translate_execution_class,
    };
}

// Bind profiling to an empty stream and verify that the hook changed no
// recording contract beyond installing its recorder.
RenderGraph::GpuProfileBindOutcome RenderGraph::BindGpuProfileSource(
    const GpuProfilingOptions& options,
    const ExecutedPassInfo&    pass_info,
    CommandList&               command_list,
    RHIQueueBinding            queue_binding,
    uint64                     source_order
) {
    if (!options.try_bind_source) {
        return GpuProfileBindOutcome::Dropped;
    }
    if (!command_list.IsEmpty() || command_list.HasGpuScopeRecorder() ||
        command_list.IsLegacyGpuProfilingSuppressedForGeneration()) {
        compile_error =
            "GPU profiling source binding requires an empty, unbound, "
            "unsuppressed CommandList for pass '" +
            std::string(pass_info.name) + "'";
        return GpuProfileBindOutcome::Failed;
    }

    const uint64 seal_generation = command_list.GetSealGeneration();
    const ERHITranslateExecutionClass translate_execution =
        command_list.GetTranslateExecutionClass();
    const bool legacy_profiling_suppressed =
        command_list.IsLegacyGpuProfilingSuppressedForGeneration();

    bool bound = false;
    try {
        RHIThreadRoleScope configuration_owner(ERHIThreadRole::RecordWorker);
        bound = options.try_bind_source(
            pass_info,
            command_list,
            queue_binding,
            source_order
        );
    } catch (const std::exception& exception) {
        compile_error =
            "GPU profiling source binding failed for pass '" +
            std::string(pass_info.name) + "': " + exception.what();
        return GpuProfileBindOutcome::Failed;
    } catch (...) {
        compile_error =
            "GPU profiling source binding failed for pass '" +
            std::string(pass_info.name) + "'";
        return GpuProfileBindOutcome::Failed;
    }

    if (!command_list.IsEmpty() ||
        command_list.GetSealGeneration() != seal_generation ||
        command_list.GetTranslateExecutionClass() != translate_execution ||
        command_list.IsLegacyGpuProfilingSuppressedForGeneration() !=
            legacy_profiling_suppressed ||
        command_list.HasGpuScopeRecorder() != bound) {
        compile_error =
            "GPU profiling source binding illegally mutated CommandList state "
            "for pass '" +
            std::string(pass_info.name) + "'";
        return GpuProfileBindOutcome::Failed;
    }
    if (bound) {
        return GpuProfileBindOutcome::Bound;
    }

    try {
        command_list.SuppressLegacyGpuProfilingForGeneration();
    } catch (const std::exception& exception) {
        compile_error =
            "GPU profiling source drop suppression failed for pass '" +
            std::string(pass_info.name) + "': " + exception.what();
        return GpuProfileBindOutcome::Failed;
    } catch (...) {
        compile_error =
            "GPU profiling source drop suppression failed for pass '" +
            std::string(pass_info.name) + "'";
        return GpuProfileBindOutcome::Failed;
    }
    return GpuProfileBindOutcome::Dropped;
}

class RenderGraph::FrontendRecordMergeExecutor {
public:
    FrontendRecordMergeExecutor(
        RenderGraph&               graph,
        CommandList&               destination,
        bool                       parallel_recording_enabled,
        const GpuProfilingOptions& gpu_profiling,
        RenderGraphTransientAllocator* transient_allocator,
        RenderGraphRecordingProfile*   recording_profile
    ) :
        graph(graph),
        destination(destination),
        parallel_recording_enabled(parallel_recording_enabled),
        gpu_profiling(gpu_profiling),
        transient_allocator(transient_allocator),
        recording_profile(parallel_recording_enabled ? recording_profile : nullptr) {
    }

    [[nodiscard]] bool Execute() {
        struct TransientBindingReleaseGuard {
            RenderGraph& graph;
            RenderGraphTransientAllocator* allocator = nullptr;
            ~TransientBindingReleaseGuard() {
                if (allocator) allocator->ReleaseNonExported(graph);
            }
        } transient_bindings{graph};

        try {
            if (!Validate(transient_bindings.allocator)) {
                return false;
            }
            MOER_PROFILE_SCOPE("RenderGraph.RecordAndMergeFrontendCommands");
            graph.executed = true;
            // Only range-sized streams are retained; no per-pass CommandList slots.
            frontend_streams.reserve(
                graph.compiled_plan.frontend_record_units.size()
            );
            const auto dispatches = Detail::BuildRecordingDispatches(
                graph.compiled_plan, parallel_recording_enabled
            );
            timings.Prepare(graph, recording_profile);
            // Respect CPU recording boundaries; commit only after every range succeeds.
            for (const auto& dispatch : dispatches) {
                if (!RecordFrontendDispatchGroup(dispatch)) {
                    return false;
                }
            }
        } catch (const std::exception& exception) {
            return Fail(
                std::string("failed to prepare frontend recording: ") +
                exception.what()
            );
        } catch (...) {
            return Fail("failed to prepare frontend recording");
        }
        if (!AppendFrontendStreamsInCompiledOrder()) return false;
        timings.Commit(graph);
        return true;
    }

private:
    [[nodiscard]] bool Fail(std::string message) {
        graph.compile_error = std::move(message);
        return false;
    }

    [[nodiscard]] bool Validate(RenderGraphTransientAllocator*& prepared_allocator) {
        ProfileDump::ScopedCpuProfile profile_scope("RenderGraph.PrepareMergedRecording", graph.name);
        if (!graph.compiled) {
            return Fail(
                "RecordAndMergeFrontendCommands called before a successful Compile"
            );
        }
        if (graph.executed) {
            return Fail(
                "a per-frame RenderGraph can only be executed once"
            );
        }
        if (destination.GetQueueType() != EQueueType::Graphics) {
            return Fail(
                "RecordAndMergeFrontendCommands requires a Graphics CommandList"
            );
        }

        const bool has_allocation_backed_transient = std::any_of(
            graph.compiled_plan.resources.begin(),
            graph.compiled_plan.resources.end(),
            [](const CompiledResource& resource) {
                return !resource.imported &&
                       resource.first_use != InvalidIndex &&
                       resource.transient_slot != InvalidIndex;
            }
        );

        for (const CompiledFrontendRecordUnit& unit :
             graph.compiled_plan.frontend_record_units) {
            if (!ValidateRecordUnit(unit)) {
                return false;
            }
        }
        if (!ValidateDispatchGroups()) { return false; }
        if (has_allocation_backed_transient) {
            auto& allocator = transient_allocator ? *transient_allocator : RenderGraphTransientAllocator::Global();
            if (!allocator.Prepare(graph, graph.compile_error)) { return false; }
            // Graph bindings survive all worker joins. Each stream retains the resources it uses.
            prepared_allocator = &allocator;
        }
        if (!RenderGraphLowering::Lower(graph, lowered, graph.compile_error)) { return false; }
        if (!lowered.queue_syncs.empty()) { return Fail("merged recording cannot execute queue synchronization"); }
        if (lowered.passes.size() != graph.compiled_plan.frontend_record_units.size()) {
            return Fail("lowered passes do not cover the merged recording order");
        }
        // Materialize before launching workers so invalid bindings cannot leave a partial frame.
        ProfileDump::ScopedCpuProfile materialize_scope("RenderGraph.MaterializeBarriers", graph.name);
        before.resize(graph.passes.size());
        after.resize(graph.passes.size());
        const auto append = [&](const auto& instruction, auto& barriers) {
            std::optional<BarrierCreateInfo> barrier;
            if (!RenderGraphLowering::MaterializeInstruction(instruction, barrier, graph.compile_error)) {
                return false;
            }
            if (barrier) { barriers.push_back(std::move(*barrier)); }
            return true;
        };
        for (const auto& instruction : lowered.prologue) {
            if (!append(instruction, before.at(instruction.dst_pass.pass_id))) { return false; }
        }
        for (const auto& pass : lowered.passes) {
            for (const auto& instruction : pass.before) {
                if (!append(instruction, before.at(pass.pass.pass_id))) { return false; }
            }
            for (const auto& instruction : pass.after) {
                if (!append(instruction, after.at(pass.pass.pass_id))) { return false; }
            }
        }
        return true;
    }

    [[nodiscard]] bool ValidateRecordUnit(
        const CompiledFrontendRecordUnit& unit
    ) {
        const PassHandle pass_handle = unit.pass;
        const auto&      pass = graph.passes[pass_handle.pass_id];
        if (!pass.record) {
            return Fail(
                "merged recording pass has an invalid callback shape: " +
                pass.name
            );
        }
        if (pass.domain.queue != QueueRole::Graphics) {
            return Fail(
                "merged recording only supports Graphics passes; pass '" +
                pass.name + "' declared another queue"
            );
        }
        if (gpu_profiling.try_bind_source &&
            gpu_profiling.source_order_base >
                std::numeric_limits<uint64>::max() -
                    static_cast<uint64>(unit.source_index)) {
            return Fail("GPU profiling source order overflow");
        }
        return true;
    }

    [[nodiscard]] bool ValidateDispatchGroups() {
        size_t expected_first_unit = 0;
        for (const CompiledFrontendDispatchGroup& group :
             graph.compiled_plan.frontend_dispatch_groups) {
            if (group.first_unit != expected_first_unit ||
                group.unit_count == 0 ||
                group.first_unit + group.unit_count >
                    graph.compiled_plan.frontend_record_units.size()) {
                return Fail("compiled frontend dispatch groups are inconsistent");
            }
            expected_first_unit += group.unit_count;
        }
        if (expected_first_unit !=
            graph.compiled_plan.frontend_record_units.size()) {
            return Fail(
                "compiled frontend dispatch groups do not cover every pass"
            );
        }
        return true;
    }

    [[nodiscard]] bool CreateFrontendRecordJobs(
        const Detail::RecordingDispatch& dispatch,
        Array<FrontendRecordJob>&         jobs
    ) {
        try {
            const uint32 worker_count = TaskGraph::IsInitialized() ?
                                            TaskGraph::GetInterface().GetWorkerThreadCount() :
                                            1;
            const auto ranges = Detail::PartitionRecordingRange(
                graph.compiled_plan.frontend_record_units, dispatch, worker_count, {}, timings.estimates
            );
            jobs.reserve(ranges.size());
            for (const auto range : ranges) {
                const auto& first_unit =
                    graph.compiled_plan.frontend_record_units[range.first_unit];
                auto command_list = MakeShared<CommandList>(EQueueType::Graphics);
                command_list->SetTranslateExecutionClass(first_unit.native_translate_class);

                auto callbacks = std::make_shared<FrontendRecordCallbacks>();
                callbacks->reserve(range.unit_count);
                for (uint32 offset = 0; offset < range.unit_count; ++offset) {
                    const auto pass_handle =
                        graph.compiled_plan.frontend_record_units[range.first_unit + offset].pass;
                    // Execute is one-shot. The stream lifetime now owns the callback and its captures.
                    callbacks->push_back(std::move(graph.passes[pass_handle.pass_id].record));
                }
                bool gpu_profile_bound = false;
                if (gpu_profiling.try_bind_source) {
                    const GpuProfileBindOutcome bind_outcome = graph.BindGpuProfileSource(
                        gpu_profiling,
                        graph.MakeExecutedPassInfo(first_unit.pass),
                        *command_list,
                        first_unit.target_queue,
                        gpu_profiling.source_order_base + static_cast<uint64>(first_unit.source_index)
                    );
                    if (bind_outcome == GpuProfileBindOutcome::Failed) { return false; }
                    gpu_profile_bound = bind_outcome == GpuProfileBindOutcome::Bound;
                }
                // Upload spans and completion callbacks may borrow the recording captures.
                command_list->KeepAlive(callbacks);

                frontend_streams.emplace_back(command_list);
                jobs.emplace_back(FrontendRecordJob{
                    .range = range,
                    .frontend_command_list = std::move(command_list),
                    .callbacks = std::move(callbacks),
                    .gpu_profile_requested = static_cast<bool>(gpu_profiling.try_bind_source),
                    .gpu_profile_bound = gpu_profile_bound,
                    .native_translate_class = first_unit.native_translate_class,
                });
            }
        } catch (const std::exception& exception) {
            return Fail(std::string("failed to create frontend record jobs: ") + exception.what());
        } catch (...) {
            return Fail("failed to create frontend record jobs");
        }
        return true;
    }

    [[nodiscard]] std::string RecordFrontendRange(FrontendRecordJob job, RHITranslationBatch* worker = nullptr) noexcept {
        std::string_view pass_name{};
        try {
            RHIThreadRoleScope record_owner(ERHIThreadRole::RecordWorker);
            CommandList& commands = *job.frontend_command_list;
            const auto samples = timings.ForRange(job.range);
            for (uint32 offset = 0; offset < job.range.unit_count; ++offset) {
                const auto handle =
                    graph.compiled_plan.frontend_record_units[job.range.first_unit + offset].pass;
                pass_name = graph.passes[handle.pass_id].name;
                ProfileDump::ScopedCpuProfile profile_scope("RenderGraph.Record", pass_name);
                RecordingTimings::PassTimer timer{samples.empty() ? nullptr : &samples[offset], commands};
                const uint64 seal_generation = commands.GetSealGeneration();
                const auto record_body = [&] {
                        if (!before[handle.pass_id].empty()) {
                        commands.Barriers(before[handle.pass_id]);
                    }
                        const auto& pass = lowered.passes[job.range.first_unit + offset];
                        assert(pass.pass == handle);
                        for (auto* resource : pass.references) { commands.RetainResource(resource); }
                        commands.BeginResourceAccesses(pass.accesses, pass_name);
                        (*job.callbacks)[offset](commands);
                    commands.EndResourceAccesses();
                        if (!after[handle.pass_id].empty()) {
                        commands.Barriers(after[handle.pass_id]);
                    }
                };
                if (job.gpu_profile_requested) {
                    ScopedGpuMarker pass_marker(
                        commands, pass_name, GpuMarkerPalette::Pass(),
                        job.gpu_profile_bound ? EGpuMarkerMode::Timestamp : EGpuMarkerMode::Label
                    );
                    record_body();
                } else {
                    record_body();
                }
                // Validate after every callback, before another pass can write the shared stream.
                if (commands.GetSealGeneration() != seal_generation) {
                    throw std::logic_error("record callback sealed its CommandList");
                }
                if (commands.GetTranslateExecutionClass() != job.native_translate_class) {
                    throw std::logic_error("record callback changed its translation class");
                }
            }
            if (worker) commands.FinishTranslationRange(worker, samples);
            return {};
        } catch (const std::exception& exception) {
            try {
                return "record pass '" + std::string(pass_name) + "' failed: " + exception.what();
            } catch (...) {
                return "frontend record job failed";
            }
        } catch (...) {
            try {
                return "record pass '" + std::string(pass_name) + "' failed";
            } catch (...) {
                return "frontend record job failed";
            }
        }
    }

    [[nodiscard]] bool RecordFrontendDispatchGroup(const Detail::RecordingDispatch& dispatch) {
        Array<FrontendRecordJob> jobs{};
        if (!CreateFrontendRecordJobs(dispatch, jobs)) { return false; }
        if (jobs.empty()) return true;
        // A nested graph may draw attachments declared only by its parent. Compile
        // the complete parent scope once, after its callback has returned.
        const bool independent = GetCurrentRHIThreadRole() != ERHIThreadRole::RecordWorker &&
                                 !destination.HasManagedRecordingLease();
        if (translators.empty()) translators.push_back(independent ? CommandList::CreateTranslationBatch() : nullptr);
        const bool can_dispatch_parallel = dispatch.parallel && jobs.size() > 1;
        // Serial regions share a private stream and need neither a task nor a completion mutex.
        if (!can_dispatch_parallel) {
            for (auto& job : jobs) {
                auto error = RecordFrontendRange(std::move(job), translators.front().get());
                if (!error.empty()) { return Fail(std::move(error)); }
            }
            return true;
        }

        // A task owns its translator until it exhausts the group's ranges. Reuse the
        // same slots in later groups only after their previous writers have joined.
        const size_t count = std::min<size_t>(jobs.size(), TaskGraph::GetInterface().GetWorkerThreadCount());
        while (translators.size() < count) translators.push_back(independent ? CommandList::CreateTranslationBatch() : nullptr);
        auto completion = std::make_shared<FrontendGroupCompletion>(count);
        std::atomic<size_t> next{count};
        GraphEventArray record_task_events{};
        record_task_events.reserve(count);
        size_t dispatched_count = 0;
        std::exception_ptr dispatch_error;
        try {
            for (; dispatched_count < count; ++dispatched_count) {
                record_task_events.emplace_back(LambdaTask::Dispatch(
                    [this, &jobs, &next, slot = dispatched_count, completion] {
                        std::string error;
                        for (size_t i = slot; i < jobs.size(); i = next.fetch_add(1, std::memory_order_relaxed)) {
                            error = RecordFrontendRange(std::move(jobs[i]), translators[slot].get());
                            if (!error.empty()) break;
                        }
                        completion->Finish(std::move(error));
                    }
                ));
            }
        } catch (...) {
            dispatch_error = std::current_exception();
            for (size_t i = dispatched_count; i < count; ++i) completion->Finish();
        }
        std::string group_error{};
        // A plain join cannot pump another RenderFrame re-entrantly on the caller.
        if (!completion->Wait(group_error)) { return Fail(std::move(group_error)); }
        if (dispatch_error) {
            try {
                std::rethrow_exception(dispatch_error);
            } catch (const std::exception& exception) {
                return Fail(std::string("failed to dispatch recording task: ") + exception.what());
            } catch (...) {
                return Fail("failed to dispatch recording task");
            }
        }
        static std::once_flag logged_parallel_merge;
        std::call_once(logged_parallel_merge, [&] {
            LOG_INFO(
                "[RenderGraph][CompiledMerge] graph={} dispatch=task-graph worker_jobs={} completed=true",
                graph.name, count
            );
        });
        return true;
    }

    [[nodiscard]] bool AppendFrontendStreamsInCompiledOrder() {
        // Assemble privately first: a later merge-contract failure must not
        // leave an earlier range in the caller's destination.
        try {
            if (frontend_streams.empty()) { return true; }
            auto& assembled = *frontend_streams.front();
            for (size_t index = 1; index < frontend_streams.size(); ++index) {
                assembled.AppendRecorded(std::move(*frontend_streams[index]));
            }
            destination.AppendRecorded(std::move(assembled));
        } catch (const std::exception& exception) {
            return Fail(
                std::string("failed to merge frontend CommandLists: ") +
                exception.what()
            );
        } catch (...) {
            return Fail("failed to merge frontend CommandLists");
        }
        return true;
    }

    RenderGraph&               graph;
    CommandList&               destination;
    bool                       parallel_recording_enabled = true;
    const GpuProfilingOptions& gpu_profiling;
    RenderGraphTransientAllocator* transient_allocator = nullptr;
    RenderGraphRecordingProfile* recording_profile = nullptr;
    RecordingTimings timings;
    Array<std::shared_ptr<RHITranslationBatch>> translators;
    Array<SharedPtr<CommandList>> frontend_streams{};
    RenderGraphLowering::LoweredPlan lowered{};
    std::vector<std::vector<BarrierCreateInfo>> before{}, after{};
};

bool RenderGraph::RecordAndMergeFrontendCommands(
    CommandList&               command_list,
    bool                       parallel_recording_enabled,
    const GpuProfilingOptions& gpu_profiling,
    RenderGraphTransientAllocator* transient_allocator,
    RenderGraphRecordingProfile*   recording_profile
) {
    return FrontendRecordMergeExecutor(
        *this,
        command_list,
        parallel_recording_enabled,
        gpu_profiling,
        transient_allocator,
        recording_profile
    ).Execute();
}

} // namespace Moer::Render
