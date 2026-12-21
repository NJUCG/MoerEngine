#include "rendergraph/RenderGraph.h"
#include "log/LogSystem.h"
#include "misc/Types.h"
#include "profile/ProfileScope.h"
#include "rendergraph/RenderGraphInternal.h"
#include "rendergraph/RenderGraphLowering.h"
#include "rendergraph/RenderGraphRecordingPlan.h"
#include "rhi/RHI.h"
#include "rhi/RHIThreadOwnership.h"
#include "rhi/executor/RHIExecutor.h"
#include "taskgraph/TaskGraph.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <exception>
#include <latch>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>

namespace Moer::Render {

const RenderGraph::ActiveRecordingOptions& RenderGraph::DefaultActiveRecordingOptions() {
    static const ActiveRecordingOptions options{};
    return options;
}

const RenderGraph::GpuProfilingOptions& RenderGraph::DefaultGpuProfilingOptions() {
    static const GpuProfilingOptions options{};
    return options;
}

namespace {

struct MaterializedPassState {
    std::vector<RHIResourceAccess>                    accesses{};
    std::vector<BarrierCreateInfo>                    before{};
    std::vector<BarrierCreateInfo>                    after{};
    std::vector<RHIResource*>                        references{};
    Array<RHIRecordingFencePoint>                     wait_fences{};
    Array<RHIRecordingFencePoint>                     signal_fences{};
    uint64                                            async_queue_scope{0};
};

// Workers retain their slots for the duration of a group. Always join even
// after a partial launch. The caller owns every referenced job and stream.
template<typename Run>
void DispatchRanges(size_t count, size_t width, Run&& run) {
    std::atomic<size_t> next{width};
    std::latch joined(static_cast<std::ptrdiff_t>(width));
    GraphEventArray events;
    events.reserve(width);
    size_t launched = 0;
    try {
        for (; launched < width; ++launched) {
            events.emplace_back(LambdaTask::Dispatch([&, slot = launched] {
                for (size_t i = slot; i < count; i = next.fetch_add(1, std::memory_order_relaxed)) {
                    run(i, slot);
                }
                joined.count_down();
            }));
        }
    } catch (...) {
        joined.count_down(static_cast<std::ptrdiff_t>(width - launched));
        joined.wait();
        throw;
    }
    joined.wait();
}

struct GraphicsSection {
    Array<SharedPtr<CommandList>> streams;
    const RenderGraph::ExternalPass* external = nullptr;
};

// The graph already lowered all transitions into and out of GENERAL. Keep
// release at the end of this section and acquire before the next one's barriers.
SharedPtr<CommandList> SplitExternalTransfers(MaterializedPassState& state) {
    if (state.accesses.empty()) throw std::logic_error("external pass has no shared images");
    auto acquire = MakeShared<CommandList>(EQueueType::Graphics);
    auto after = std::exchange(state.after, {});
    for (const auto& access : state.accesses) {
        const auto& texture = std::get<TextureView>(access.resource);
        auto barrier = BarrierCreateInfo::Transition(texture, access.state, access.state, access.texture_aspects);
        barrier.queue_transfer = BarrierQueueTransfer::ReleaseToExternal(EQueueType::Graphics);
        state.after.push_back(barrier);
        barrier.queue_transfer = BarrierQueueTransfer::AcquireFromExternal(EQueueType::Graphics);
        acquire->Barriers({barrier});
    }
    if (!after.empty()) acquire->Barriers(after);
    return acquire;
}

} // namespace

bool RenderGraph::ExecuteFrontendRecordingPlan(
    const RecordingSourceSetupCallback& configure_recording_source,
    bool                                parallel_recording_enabled,
    const FrontendSourcePublisher&       publish_frontend_sources,
    const ActiveRecordingOptions&       active_recording,
    const GpuProfilingOptions&          gpu_profiling,
    RenderGraphRecordingProfile*        recording_profile
) {
    return RecordPlan(nullptr, nullptr, configure_recording_source, parallel_recording_enabled, publish_frontend_sources,
                      active_recording, gpu_profiling, recording_profile);
}

CmdSubmit RenderGraph::GraphicsExecution::FinishRecording(CommandList& commands) {
    auto submit = commands.FinishRecording();
    if (wait.fence) {
        submit.Wait(wait.fence.Get(), wait.value);
        submit.callbacks.emplace_back([owner = wait.fence] {});
    }
    if (profile_frame) {
        submit.SetProfilingPhase(wait.fence ? ERHIProfilingPhase::End : ERHIProfilingPhase::Complete);
    }
    wait = {};
    return submit;
}

void RenderGraph::GraphicsExecution::SubmitBeforeExternal(CommandList& commands, const ExternalPass& external) {
    const bool continuation = bool(wait.fence);
    commands.Signal(external.release.fence, external.release.value);
    auto prefix = FinishRecording(commands);
    if (profile_frame) {
        prefix.SetProfilingPhase(continuation ? ERHIProfilingPhase::Continue : ERHIProfilingPhase::Begin);
    }
    RHIExecutor::Get().Submit(std::move(prefix), ERHIExecSubmitFlags::FlushGPU);
    if (!external.release.fence->WaitSubmitted(external.release.value)) {
        throw std::runtime_error("graphics release was rejected before external work");
    }
    external.execute();
    // The launch has returned. No other producer can publish a missing signal.
    const std::atomic_bool do_not_wait{false};
    if (!external.acquire.fence->WaitSubmitted(external.acquire.value, &do_not_wait)) {
        throw std::runtime_error("external work did not publish the graphics acquire signal");
    }
    wait = external.acquire;
}

bool RenderGraph::ExecuteGraphicsPlan(
    CommandList& commands, GraphicsExecution& execution, bool parallel_recording_enabled,
    const GpuProfilingOptions& gpu_profiling, RenderGraphRecordingProfile* recording_profile
) {
    if (commands.GetQueueType() != EQueueType::Graphics || commands.HasManagedRecordingLease() ||
        execution.wait.fence || GetCurrentRHIThreadRole() == ERHIThreadRole::RecordWorker) {
        compile_error = "graphics execution requires an independent graphics stream";
        return false;
    }
    try {
        return RecordPlan(&commands, &execution, {}, parallel_recording_enabled, {}, {.enabled = true},
                          gpu_profiling, recording_profile);
    } catch (const std::exception& error) {
        compile_error = std::string("graphics plan failed: ") + error.what();
    } catch (...) {
        compile_error = "graphics plan failed";
    }
    return false;
}

bool RenderGraph::RecordPlan(
    CommandList* destination,
    GraphicsExecution* graphics_execution,
    const RecordingSourceSetupCallback& configure_recording_source,
    bool parallel_recording_enabled,
    const FrontendSourcePublisher& publish_frontend_sources,
    const ActiveRecordingOptions& active_recording,
    const GpuProfilingOptions& gpu_profiling,
    RenderGraphRecordingProfile* recording_profile
) {
    if (!compiled) {
        compile_error =
            "ExecuteFrontendRecordingPlan called before a successful Compile";
        return false;
    }
    if (executed) {
        compile_error = "a per-frame RenderGraph can only be executed once";
        return false;
    }
    if (!graphics_execution && std::any_of(passes.begin(), passes.end(), [](const auto& pass) {
            return bool(pass.external);
        })) {
        compile_error = "external work requires ExecuteGraphicsPlan";
        return false;
    }
    MOER_PROFILE_SCOPE("RenderGraph.ExecuteFrontendRecordingPlan");

    // Reject optional-mode contract errors before publishing any RHI source.
    if (gpu_profiling.try_bind_source) {
        for (const CompiledFrontendRecordUnit& unit :
             compiled_plan.frontend_record_units) {
            if (!IsValidPass(unit.pass)) {
                compile_error =
                    "GPU profiling found an invalid frontend record unit";
                return false;
            }
            if (unit.source_index >= compiled_plan.execution_order.size() ||
                compiled_plan.execution_order[unit.source_index] != unit.pass) {
                compile_error =
                    "GPU profiling frontend source order does not match "
                    "compiled execution order";
                return false;
            }
            if (gpu_profiling.source_order_base >
                std::numeric_limits<uint64>::max() -
                    static_cast<uint64>(unit.source_index)) {
                compile_error = "GPU profiling source order overflow";
                return false;
            }
        }
    }

    struct TransientBindingReleaseGuard {
        RenderGraphTransientAllocator* allocator{nullptr};
        RenderGraph*                   graph{nullptr};
        bool                           armed{false};

        ~TransientBindingReleaseGuard() {
            if (armed && allocator != nullptr && graph != nullptr) {
                allocator->ReleaseNonExported(*graph);
            }
        }
    };

    // Active recording materializes logical RDG state into physical resources,
    // barriers, lifetimes, and cross-queue synchronization for each pass.
    const bool has_active_allocation_backed_transient = std::any_of(
        compiled_plan.resources.begin(),
        compiled_plan.resources.end(),
        [](const CompiledResource& resource) {
            return !resource.imported &&
                   resource.first_use != InvalidIndex &&
                   resource.transient_slot != InvalidIndex;
        }
    );
    if (has_active_allocation_backed_transient && !active_recording.enabled) {
        compile_error =
            "allocation-backed transient resources require active recording";
        return false;
    }

    if (!active_recording.enabled && !publish_frontend_sources) {
        compile_error = "direct RDG submission requires active recording";
        return false;
    }

    std::vector<MaterializedPassState> active_pass_states(passes.size());
    TransientBindingReleaseGuard transient_release_guard{};
    bool active_async_multiqueue          = false;
    RenderGraphTransientAllocator* active_transient_allocator = nullptr;
    if (active_recording.enabled) {
        active_transient_allocator =
            active_recording.transient_allocator != nullptr ?
                active_recording.transient_allocator :
                &RenderGraphTransientAllocator::Global();
        std::string allocation_error{};
        if (!active_transient_allocator->Prepare(*this, allocation_error)) {
            compile_error = std::move(allocation_error);
            return false;
        }
        transient_release_guard.allocator = active_transient_allocator;
        transient_release_guard.graph     = this;
        transient_release_guard.armed     = true;

        RenderGraphLowering::LoweredPlan lowered_plan{};
        std::string                      lowering_error{};
        if (!RenderGraphLowering::Lower(*this, lowered_plan, lowering_error)) {
            compile_error = std::move(lowering_error);
            return false;
        }
        const bool active_uses_non_graphics_queue = std::any_of(
            compiled_plan.queue_batches.begin(),
            compiled_plan.queue_batches.end(),
            [](const CompiledQueueBatch& batch) {
                return batch.queue.queue != QueueRole::Graphics;
            }
        );
        if (destination && (active_uses_non_graphics_queue || !lowered_plan.queue_syncs.empty())) {
            compile_error = "merged recording only supports Graphics passes without queue synchronization";
            return false;
        }
        if (active_uses_non_graphics_queue) {
            if (!RenderDevice::IsInitialized()) {
                compile_error =
                    "active non-Graphics queue lowering requires an initialized RHI";
                return false;
            }
            const QueueTopology runtime_topology = RenderGraph::DeviceQueueTopology();
            for (const auto& batch : compiled_plan.queue_batches) {
                if (batch.queue.queue == QueueRole::Ignore ||
                    batch.queue != runtime_topology.Resolve(batch.queue.queue)) {
                    compile_error =
                        "compiled queue topology does not match the initialized "
                        "RHI; construct the graph with RenderGraph::DeviceQueueTopology()";
                    return false;
                }
            }
        }
        if (!compiled_plan.queue_batches.empty()) {
            const uint32 first_native_queue =
                compiled_plan.queue_batches.front().queue.native_queue_id;
            active_async_multiqueue = std::any_of(
                compiled_plan.queue_batches.begin() + 1,
                compiled_plan.queue_batches.end(),
                [&](const CompiledQueueBatch& batch) {
                    return batch.queue.native_queue_id != first_native_queue;
                }
            );
        }
        if (active_async_multiqueue &&
            (configure_recording_source || publish_frontend_sources)) {
            compile_error =
                "active multi-queue lowering requires the built-in immutable "
                "RHI graph handoff";
            return false;
        }

        auto append_instruction =
            [&](const RenderGraphLowering::LoweredInstruction& instruction,
                std::vector<BarrierCreateInfo>&                 destination,
                std::string_view                                placement) {
                std::optional<BarrierCreateInfo> barrier;
                std::string       materialization_error{};
                if (!RenderGraphLowering::MaterializeInstruction(instruction, barrier, materialization_error)) {
                    compile_error =
                        "RenderGraph active lowering " + std::string(placement) +
                        " instruction " + std::to_string(instruction.correlation_id) +
                        " failed: " + materialization_error;
                    return false;
                }
                if (barrier) { destination.emplace_back(std::move(*barrier)); }
                return true;
            };

        for (const auto& instruction : lowered_plan.prologue) {
            if (!IsValidPass(instruction.dst_pass) ||
                !append_instruction(
                    instruction,
                    active_pass_states[instruction.dst_pass.pass_id].before,
                    "prologue"
                )) {
                if (compile_error.empty()) {
                    compile_error =
                        "RenderGraph active lowering prologue has no valid destination pass";
                }
                return false;
            }
        }
        for (auto& pass_instructions : lowered_plan.passes) {
            if (!IsValidPass(pass_instructions.pass)) {
                compile_error = "RenderGraph active lowering references an invalid pass";
                return false;
            }
            auto& materialized = active_pass_states[pass_instructions.pass.pass_id];
            materialized.references = std::move(pass_instructions.references);
            materialized.accesses   = std::move(pass_instructions.accesses);
            for (const auto& instruction : pass_instructions.before) {
                if (!append_instruction(instruction, materialized.before, "before-pass")) {
                    return false;
                }
            }
            for (const auto& instruction : pass_instructions.after) {
                if (!append_instruction(instruction, materialized.after, "after-pass")) {
                    return false;
                }
            }
            if (active_async_multiqueue) {
                materialized.async_queue_scope = graph_id;
            }
        }

        try {
            for (const auto& sync : lowered_plan.queue_syncs) {
                FenceRef fence = RenderDevice::Get().CreateFence();
                if (!fence.IsValid()) {
                    compile_error =
                        "RHI returned no fence for active multi-queue sync " +
                        std::to_string(sync.correlation_id);
                    return false;
                }
                active_pass_states[sync.signal_pass.pass_id]
                    .signal_fences.emplace_back(
                        RHIRecordingFencePoint{.fence = fence, .value = 1}
                    );
                active_pass_states[sync.wait_pass.pass_id]
                    .wait_fences.emplace_back(
                        RHIRecordingFencePoint{.fence = std::move(fence), .value = 1}
                    );
            }
        } catch (const std::exception& exception) {
            compile_error =
                std::string("failed to create active multi-queue synchronization: ") +
                exception.what();
            return false;
        } catch (...) {
            compile_error =
                "failed to create active multi-queue synchronization";
            return false;
        }
    }

    struct RecordingPass {
        PassHandle          pass{};
        std::string         pass_name{};
        RHIPassRecordingSample* sample = nullptr;
        std::vector<RHIResourceAccess>                    accesses{};
        std::vector<BarrierCreateInfo>                    before{};
        std::vector<BarrierCreateInfo>                    after{};
        std::vector<RHIResource*>                        references{};
    };
    struct RecordingJob {
        std::span<RHIPassRecordingSample> samples{};
        Array<RecordingPass> passes{};
        std::shared_ptr<Array<RecordCallback>> callbacks{};
        SharedPtr<CommandList> command_list{};
        RHIRecordingGateRef completion{};
        RHIQueueBinding     gpu_profile_queue_binding{};
        uint64              gpu_profile_source_order{0};
        bool                gpu_profile_requested{false};
        bool                gpu_profile_bound{false};
        ERHITranslateExecutionClass translate_execution_class{
            ERHITranslateExecutionClass::Parallel
        };
    };
    struct RecordingError {
        std::mutex  mutex{};
        std::string message{};
    };
    struct PendingGateGuard {
        const Array<RHIRecordingGateRef>* gates{nullptr};
        bool                              armed{true};

        ~PendingGateGuard() {
            if (!armed || gates == nullptr) {
                return;
            }
            for (const auto& gate : *gates) {
                if (gate && gate->Status() == ERHIRecordingStatus::Pending) {
                    gate->Fail();
                }
            }
        }

        void Disarm() noexcept {
            armed = false;
        }
    };
    struct ProducerGateGuard {
        RHIRecordingGateRef gate{};
        bool                armed{true};

        ~ProducerGateGuard() {
            if (armed && gate &&
                gate->Status() == ERHIRecordingStatus::Pending) {
                gate->Fail();
            }
        }

        void Disarm() noexcept {
            armed = false;
        }
    };
    struct ManagedRecordingOwner {
        // Members are destroyed in reverse declaration order: release the
        // lease before dropping the strong CommandList owner.
        SharedPtr<CommandList>                    command_list{};
        CommandList::ManagedRecordingLease        lease{};
    };
    struct ManagedRecordings {
        Array<ManagedRecordingOwner> owners;
        RHIRecordingGateRef          observer;
        Array<RHIRecordingSource>    sources;
        RHIRecordingObserverRef      executor_observers;

        void Track(Array<RHIRecordingSource>&& ranges) {
            // Registration captures this generation's waiters. The remaining
            // handoff must not strand an observed range outside the owner.
            static_assert(std::is_nothrow_move_constructible_v<RHIRecordingSource>);
            sources.reserve(sources.size() + ranges.size());
            RHIExecutor::Get().ObserveRecording(executor_observers, ranges);
            for (auto& range : ranges) sources.emplace_back(std::move(range));
        }

        ~ManagedRecordings() {
            owners.clear();
            if (observer) { observer->Fail(); }
            if (executor_observers) RHIExecutor::Get().DiscardRecording(executor_observers, sources);
        }

        bool Finish() noexcept {
            owners.clear();
            auto gate = std::move(observer);
            return !gate || gate->Signal();
        }
    };

    ManagedRecordings recordings;
    Array<GraphicsSection> sections;
    if (destination) sections.emplace_back();
    Array<std::shared_ptr<RHITranslationWorker>> translators;
    try {
        if (active_recording.enabled && publish_frontend_sources) {
            recordings.observer = RHIRecordingGate::Create();
        }
    } catch (const std::exception& exception) {
        compile_error =
            std::string("failed to create active recording transaction: ") +
            exception.what();
        return false;
    } catch (...) {
        compile_error = "failed to create active recording transaction";
        return false;
    }
    executed = true;

    auto store_error = [](const std::shared_ptr<RecordingError>& error, std::string message) {
        std::lock_guard lock(error->mutex);
        if (error->message.empty()) {
            error->message = std::move(message);
        }
    };
    const auto& units = compiled_plan.frontend_record_units;
    std::vector<uint8> split_before(units.size(), 0);
    for (size_t index = 0; index < units.size(); ++index) {
        if (!IsValidPass(units[index].pass)) {
            compile_error = "frontend recording found an invalid compiled record unit";
            return false;
        }
        if (active_recording.enabled) {
            const auto& state = active_pass_states[units[index].pass.pass_id];
            if (!state.wait_fences.empty()) { split_before[index] = 1; }
            if (!state.signal_fences.empty() && index + 1 < units.size()) {
                split_before[index + 1] = 1;
            }
        }
    }
    const auto dispatches = Detail::BuildRecordingDispatches(compiled_plan, parallel_recording_enabled);
    RecordingTimings timings;
    timings.Prepare(*this, parallel_recording_enabled ? recording_profile : nullptr);
    const uint32 worker_count = TaskGraph::IsInitialized() ?
                                    TaskGraph::GetInterface().GetWorkerThreadCount() :
                                    1;
    // Nested graphs share their enclosing scope. Decide this before dispatch
    // so no independently recorded child ever has to be replayed.
    const bool translate_ranges = active_recording.enabled && !publish_frontend_sources &&
                                  GetCurrentRHIThreadRole() != ERHIThreadRole::RecordWorker &&
                                  (!destination || destination->CanAppendNativeRanges());
    // Keep CPU dispatch boundaries, but allocate one exclusively owned stream
    // per serial region or weighted parallel range.
    for (const auto& dispatch_group : dispatches) {
        const auto first_pass = units[dispatch_group.first_unit].pass.pass_id;
        const auto* external = passes[first_pass].external.get();
        SharedPtr<CommandList> acquire;
        if (external) {
            if (!graphics_execution || dispatch_group.unit_count != 1) {
                compile_error = "external work must have a dedicated recording group";
                return false;
            }
            acquire = SplitExternalTransfers(active_pass_states[first_pass]);
        }
        const auto ranges = Detail::PartitionRecordingRange(
            units, dispatch_group, worker_count, split_before, timings.estimates
        );

        Array<RecordingJob>        jobs{};
        Array<RHIRecordingSource>  frontend_sources{};
        Array<RHIRecordingGateRef> producer_gates{};
        jobs.reserve(ranges.size());
        frontend_sources.reserve(ranges.size());
        producer_gates.reserve(ranges.size());

        for (const auto& range : ranges) {
            const auto samples = timings.ForRange(range);
            const auto& unit = units[range.first_unit];
            const auto  handle = unit.pass;
            auto&       pass   = passes[handle.pass_id];
            const auto  queue  = unit.target_queue.queue;
            if (!pass.record || queue == EQueueType::Ignore) {
                compile_error = "compiled recording pass has an invalid callback or queue: " + pass.name;
                return false;
            }

            RecordingJob job{
                .samples = samples,
                .command_list = MakeShared<CommandList>(queue),
                .completion   = RHIRecordingGate::Create(),
                .gpu_profile_queue_binding =
                    unit.target_queue,
                .gpu_profile_source_order =
                    gpu_profiling.try_bind_source ?
                        gpu_profiling.source_order_base +
                            static_cast<uint64>(unit.source_index) :
                        0,
                .gpu_profile_requested =
                    static_cast<bool>(gpu_profiling.try_bind_source),
                .translate_execution_class =
                    unit.native_translate_class,
            };
            job.command_list->SetTranslateExecutionClass(
                job.translate_execution_class
            );
            job.passes.reserve(range.unit_count);
            job.callbacks = std::make_shared<Array<RecordCallback>>();
            job.callbacks->reserve(range.unit_count);
            Array<ExecutedPassInfo> source_passes;
            if (configure_recording_source) { source_passes.reserve(range.unit_count); }
            for (uint32 offset = 0; offset < range.unit_count; ++offset) {
                const auto& member_unit = units[range.first_unit + offset];
                auto& member = passes[member_unit.pass.pass_id];
                if (!member.record || member_unit.target_queue.queue == EQueueType::Ignore) {
                    compile_error = "compiled recording pass has an invalid callback or queue: " + member.name;
                    return false;
                }
                RecordingPass recording_pass{
                    .pass = member_unit.pass,
                    .pass_name = member.name,
                    .sample = samples.empty() ? nullptr : &samples[offset],
                };
                if (active_recording.enabled) {
                    auto& pass_state = active_pass_states[member_unit.pass.pass_id];
                    recording_pass.before = std::move(pass_state.before);
                    recording_pass.after = std::move(pass_state.after);
                    recording_pass.references = std::move(pass_state.references);
                    recording_pass.accesses  = std::move(pass_state.accesses);
                }
                // Logical-only recording has no GPU handoff. Its graph still
                // owns the declared parameters even if the observer drops the stream.
                if (active_recording.enabled) {
                    job.callbacks->emplace_back(std::move(member.record));
                } else {
                    job.callbacks->emplace_back(member.record);
                }
                job.passes.emplace_back(std::move(recording_pass));
                if (configure_recording_source) {
                    source_passes.emplace_back(MakeExecutedPassInfo(member_unit.pass));
                }
            }
            RHIRecordingSource source{
                .command_list = job.command_list,
                .completion   = job.completion,
                .commit       = recordings.observer,
            };
            if (unit.native_translate_class !=
                ERHITranslateExecutionClass::Parallel) {
                source.submit_metadata.translate_execution_class =
                    unit.native_translate_class;
            }
            if (active_recording.enabled) {
                const auto& first_state = active_pass_states[handle.pass_id];
                const auto& last_state = active_pass_states[
                    units[range.first_unit + range.unit_count - 1].pass.pass_id];
                source.submit_metadata.wait_fences =
                    first_state.wait_fences;
                source.submit_metadata.signal_fences =
                    last_state.signal_fences;
                source.submit_metadata.async_queue_scope =
                    first_state.async_queue_scope;
            }
            if (active_recording.enabled) {
                try {
                    auto lease =
                        job.command_list->AcquireManagedRecordingLease();
                    recordings.owners.emplace_back(
                        ManagedRecordingOwner{
                            .command_list = job.command_list,
                            .lease        = std::move(lease),
                        }
                    );
                } catch (const std::exception& exception) {
                    compile_error =
                        "failed to acquire managed recording lease for pass '" +
                        pass.name + "': " + exception.what();
                    return false;
                } catch (...) {
                    compile_error =
                        "failed to acquire managed recording lease for pass '" +
                        pass.name + "'";
                    return false;
                }
            }
            if (configure_recording_source) {
                try {
                    // Configuration may run while an earlier transaction
                    // group is already waiting in the handoff FIFO. Treat it
                    // as an admission owner so Sync/Flush cannot self-join
                    // behind the pending graph commit gate.
                    RHIThreadRoleScope configuration_owner(
                        ERHIThreadRole::RecordWorker
                    );
                    configure_recording_source(source_passes, source);
                } catch (const std::exception& exception) {
                    compile_error = "recording source configuration failed for pass '" + pass.name +
                                    "': " + exception.what();
                    return false;
                } catch (...) {
                    compile_error = "recording source configuration failed for pass '" + pass.name + "'";
                    return false;
                }
                if (source.command_list != job.command_list ||
                    source.completion != job.completion ||
                    source.commit != recordings.observer) {
                    compile_error = "recording source configuration changed ownership for pass '" +
                                    pass.name + "'";
                    return false;
                }
                if (unit.native_translate_class ==
                        ERHITranslateExecutionClass::SerialControl &&
                    source.submit_metadata.translate_execution_class !=
                        ERHITranslateExecutionClass::SerialControl) {
                    compile_error =
                        "recording source configuration weakened the declared "
                        "SerialControl translation policy for pass '" +
                        pass.name + "'";
                    return false;
                }
                if (job.completion->Status() != ERHIRecordingStatus::Pending) {
                    compile_error =
                        "recording source configuration completed the producer gate for pass '" +
                        pass.name + "'; the gate must remain pending until recording finishes";
                    return false;
                }
                if (recordings.observer &&
                    recordings.observer->Status() !=
                        ERHIRecordingStatus::Pending) {
                    compile_error =
                        "recording source configuration completed the active "
                        "transaction gate for pass '" +
                        pass.name + "'";
                    return false;
                }
                if (!source.command_list->IsEmpty() ||
                    source.command_list->HasGpuScopeRecorder() ||
                    source.command_list
                        ->IsLegacyGpuProfilingSuppressedForGeneration() ||
                    source.command_list->GetTranslateExecutionClass() !=
                        unit.native_translate_class) {
                    compile_error =
                        "recording source configuration may only change submit metadata "
                        "for pass '" +
                        pass.name + "'";
                    return false;
                }
            }
            producer_gates.emplace_back(job.completion);
            jobs.emplace_back(std::move(job));
            frontend_sources.emplace_back(std::move(source));
        }

        if (gpu_profiling.try_bind_source) {
            for (RecordingJob& job : jobs) {
                const GpuProfileBindOutcome bind_outcome =
                    BindGpuProfileSource(
                        gpu_profiling,
                        MakeExecutedPassInfo(job.passes.front().pass),
                        *job.command_list,
                        job.gpu_profile_queue_binding,
                        job.gpu_profile_source_order
                    );
                if (bind_outcome == GpuProfileBindOutcome::Failed) {
                    return false;
                }
                job.gpu_profile_bound =
                    bind_outcome == GpuProfileBindOutcome::Bound;
            }
        } else if (graphics_execution && parallel_recording_enabled) {
            // The legacy profiler owns one mutable timestamp table for a whole
            // submission. Keep labels on workers and use per-range queries
            // only when the caller has explicitly bound a capture source.
            for (auto& job : jobs) job.command_list->SuppressLegacyGpuProfilingForGeneration();
        }

        PendingGateGuard pending_gate_guard{.gates = &producer_gates};

        const auto error = std::make_shared<RecordingError>();
        auto run_job =
            [error, store_error,
             owns_explicit_state = active_recording.enabled](RecordingJob job, RHITranslationWorker* worker) noexcept {
            RHIThreadRoleScope record_owner(ERHIThreadRole::RecordWorker);
            ProducerGateGuard producer_gate_guard{.gate = job.completion};
            std::string_view pass_name = job.passes.front().pass_name;
            auto fail_job =
                [&](std::string_view detail, bool has_detail) noexcept {
                    try {
                        std::string message =
                            "record pass '" + std::string(pass_name) + "' failed";
                        if (has_detail) {
                            message += ": ";
                            message += detail;
                        }
                        store_error(error, std::move(message));
                    } catch (...) {
                    }
                    job.completion->Fail();
                    producer_gate_guard.Disarm();
                };
            try {
                // A callback may own bytes borrowed by an upload or a completion callback.
                // Attach it before recording, including on the failure path.
                job.command_list->KeepAlive(job.callbacks);
                for (size_t index = 0; index < job.passes.size(); ++index) {
                    auto& pass = job.passes[index];
                    auto& record = (*job.callbacks)[index];
                    for (auto* resource : pass.references) { job.command_list->RetainResource(resource); }
                    pass_name = pass.pass_name;
                    ProfileDump::ScopedCpuProfile profile_scope("RenderGraph.Record", pass.pass_name);
                    RecordingTimings::PassTimer timer{pass.sample, *job.command_list};
                    if (!pass.before.empty()) { job.command_list->Barriers(pass.before); }
                    if (owns_explicit_state) {
                        job.command_list->BeginResourceAccesses(pass.accesses, pass.pass_name);
                    }
                    const uint64 seal_generation = job.command_list->GetSealGeneration();
                    if (job.gpu_profile_requested) {
                        ScopedGpuMarker pass_marker(
                            *job.command_list,
                            pass.pass_name,
                            GpuMarkerPalette::Pass(),
                            job.gpu_profile_bound ? EGpuMarkerMode::Timestamp : EGpuMarkerMode::Label
                        );
                        record(*job.command_list);
                    } else {
                        record(*job.command_list);
                    }
                    if (job.command_list->GetSealGeneration() != seal_generation) {
                        throw std::logic_error("record callback sealed its managed CommandList");
                    }
                    if (job.command_list->GetTranslateExecutionClass() != job.translate_execution_class) {
                        throw std::logic_error("record callback changed its managed translation class");
                    }
                    if (owns_explicit_state) {
                        job.command_list->EndResourceAccesses();
                    }
                    if (!pass.after.empty()) { job.command_list->Barriers(pass.after); }
                }
                if (worker) job.command_list->RecordNativeCommands(worker, job.samples);
                if (!job.completion->Signal()) {
                    throw std::logic_error(
                        "recording completion gate was completed before its producer"
                    );
                }
                producer_gate_guard.Disarm();
            } catch (const std::exception& exception) {
                fail_job(exception.what(), true);
            } catch (...) {
                fail_job({}, false);
            }
        };

        // The graph keeps the command lists. Only custom hooks see unfinished
        // sources, so only that path needs a mutation check.
        Array<uint64> publication_generations{};
        if (publish_frontend_sources) {
            publication_generations.reserve(jobs.size());
            for (const auto& job : jobs) {
                publication_generations.emplace_back(job.command_list->GetSealGeneration());
            }
        }
        try {
            // Publication is an admission-only phase. The producers have not
            // started yet, so a custom publisher must not block on their gates
            // or on RHI work routed behind this pending handoff.
            RHIThreadRoleScope publication_owner(
                ERHIThreadRole::RecordWorker
            );
            if (publish_frontend_sources) {
                publish_frontend_sources(std::move(frontend_sources));
            } else if (destination) {
                for (auto& source : frontend_sources) {
                    sections.back().streams.push_back(std::move(source.command_list));
                }
            } else {
                recordings.Track(std::move(frontend_sources));
            }
        } catch (const std::exception& exception) {
            compile_error =
                std::string("failed to publish frontend sources: ") +
                exception.what();
            return false;
        } catch (...) {
            compile_error = "failed to publish frontend sources";
            return false;
        }
        for (size_t index = 0; index < publication_generations.size(); ++index) {
            const auto& job = jobs[index];
            const bool expected_gpu_profile_recorder =
                job.gpu_profile_requested &&
                job.gpu_profile_bound;
            const bool expected_legacy_profile_suppression =
                job.gpu_profile_requested &&
                !job.gpu_profile_bound;
            if (job.completion->Status() != ERHIRecordingStatus::Pending ||
                job.command_list->GetSealGeneration() !=
                    publication_generations[index] ||
                !job.command_list->IsEmpty() ||
                job.command_list->HasGpuScopeRecorder() !=
                    expected_gpu_profile_recorder ||
                job.command_list
                        ->IsLegacyGpuProfilingSuppressedForGeneration() !=
                    expected_legacy_profile_suppression ||
                job.command_list->GetTranslateExecutionClass() !=
                    job.translate_execution_class ||
                (recordings.observer &&
                 recordings.observer->Status() !=
                     ERHIRecordingStatus::Pending)) {
                compile_error =
                    "frontend source publisher mutated pending source state for pass '" +
                    job.passes.front().pass_name + "'";
                return false;
            }
        }

        const bool can_dispatch_parallel = dispatch_group.parallel && jobs.size() > 1;
        const size_t width = can_dispatch_parallel ? std::min<size_t>(jobs.size(), worker_count) : 1;
        // Merged lists share a single GPU retirement point. Independent submissions
        // need separate workspaces even when the same task records both of them.
        if (translate_ranges) {
            const size_t needed = destination ? width : jobs.size();
            if (!destination) translators.clear();
            while (translators.size() < needed) {
                const auto queue = destination ? destination->GetQueueType() :
                                   jobs[translators.size()].command_list->GetQueueType();
                translators.push_back(CommandList::CreateTranslationWorker(queue));
            }
        }
        const auto run = [&](size_t i, size_t slot) noexcept {
            run_job(std::move(jobs[i]), translate_ranges ? translators[destination ? slot : i].get() : nullptr);
        };
        if (can_dispatch_parallel) {
            try {
                DispatchRanges(jobs.size(), width, run);
            } catch (...) {
                compile_error = "failed to dispatch recording task";
                return false;
            }
        } else {
            for (size_t i = 0; i < jobs.size(); ++i) {
                run(i, 0);
                if (producer_gates[i]->Status() != ERHIRecordingStatus::Succeeded) break;
            }
        }
        const bool group_succeeded = std::all_of(producer_gates.begin(), producer_gates.end(),
            [](const auto& gate) { return gate->Status() == ERHIRecordingStatus::Succeeded; });
        if (!group_succeeded) {
            std::lock_guard lock(error->mutex);
            compile_error =
                error->message.empty() ?
                    "frontend dispatch group failed" :
                    error->message;
            return false;
        }
        if (can_dispatch_parallel) {
            std::ostringstream pass_list;
            for (size_t index = dispatch_group.first_unit;
                 index < dispatch_group.first_unit + dispatch_group.unit_count; ++index) {
                if (index != dispatch_group.first_unit) {
                    pass_list << ',';
                }
                const auto pass_handle =
                    compiled_plan.frontend_record_units[index].pass;
                pass_list << passes[pass_handle.pass_id].name;
            }

            const std::string pass_names = pass_list.str();
            const std::string dispatch_key = name + '\n' + pass_names;
            static std::mutex                      logged_dispatch_mutex;
            static std::unordered_set<std::string> logged_dispatches;
            bool                                   first_dispatch = false;
            {
                std::lock_guard lock(logged_dispatch_mutex);
                first_dispatch = logged_dispatches.emplace(dispatch_key).second;
            }
            if (first_dispatch) {
                LOG_INFO(
                    "[RenderGraph][ParallelRecordDispatch] graph={} passes=[{}] "
                    "dispatch=task-graph worker_jobs={} completed=true",
                    name,
                    pass_names,
                    jobs.size()
                );
            }
        }
        if (external) {
            sections.back().external = external;
            sections.emplace_back().streams.push_back(std::move(acquire));
            translators.clear();
        }
        pending_gate_guard.Disarm();
    }
    // All workers have joined. Release leases before sealing the complete graph.
    if (!recordings.Finish()) {
        compile_error =
            "active recording transaction gate completed before graph commit";
        return false;
    }
    // Assemble all private lists before the first irreversible queue handoff.
    for (auto& section : sections) {
        if (section.streams.empty()) continue;
        auto& streams = section.streams;
        auto& assembled = *streams.front();
        for (size_t i = 1; i < streams.size(); ++i) assembled.AppendRecorded(std::move(*streams[i]));
    }
    for (auto& section : sections) {
        if (!section.streams.empty()) destination->AppendRecorded(std::move(*section.streams.front()));
        if (section.external) graphics_execution->SubmitBeforeExternal(*destination, *section.external);
    }
    if (recordings.executor_observers &&
        !RHIExecutor::Get().SubmitRecorded(recordings.executor_observers, recordings.sources)) {
        compile_error = "failed to publish the completed graph recording";
        return false;
    }
    timings.Commit(*this);
    return true;
}

} // namespace Moer::Render
