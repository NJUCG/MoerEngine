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
#include <condition_variable>
#include <exception>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>

namespace Moer::Render {

using RenderGraphDetail::ToRHIQueue;
using RenderGraphDetail::ToRHIQueueBinding;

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
    std::vector<RenderGraphLowering::PhysicalBinding> keepalive{};
    Array<RHIRecordingFencePoint>                     wait_fences{};
    Array<RHIRecordingFencePoint>                     signal_fences{};
    uint64                                            async_queue_scope{0};

    [[nodiscard]] bool RequiresCompletionLifetime() const {
        return !before.empty() || !after.empty() || !keepalive.empty();
    }
};

} // namespace

/**
 * Publishes ordered frontend CommandLists before their producers run. Serial
 * recording joins each neighboring group; native translation and submission
 * remain owned by RHI.
 */
bool RenderGraph::ExecuteFrontendRecordingPlan(
    const RecordingSourceSetupCallback& configure_recording_source,
    bool                                parallel_recording_enabled,
    const FrontendSourcePublisher&       publish_frontend_sources,
    const ActiveRecordingOptions&       active_recording,
    const GpuProfilingOptions&          gpu_profiling,
    RenderGraphRecordingProfile*        recording_profile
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

    std::vector<MaterializedPassState> active_pass_states(passes.size());
    TransientBindingReleaseGuard transient_release_guard{};
    bool active_async_multiqueue          = false;
    RenderGraphTransientAllocator* active_transient_allocator = nullptr;
    if (active_recording.enabled) {
        if (active_recording.state_ownership != ERHIResourceStateOwnership::Compiled) {
            compile_error = "active RDG recording requires compiled state ownership";
            return false;
        }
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
                return batch.queue.role != QueueRole::Graphics;
            }
        );
        if (active_uses_non_graphics_queue) {
            if (!RenderDevice::IsInitialized()) {
                compile_error =
                    "active non-Graphics queue lowering requires an initialized RHI";
                return false;
            }
            const QueueTopology runtime_topology = QueueTopology::FromRHI();
            for (const auto& batch : compiled_plan.queue_batches) {
                if (batch.queue.role == QueueRole::None ||
                    batch.queue != runtime_topology.Resolve(batch.queue.role)) {
                    compile_error =
                        "compiled queue topology does not match the initialized "
                        "RHI; construct the graph with QueueTopology::FromRHI()";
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
        for (const auto& pass_instructions : lowered_plan.passes) {
            if (!IsValidPass(pass_instructions.pass)) {
                compile_error = "RenderGraph active lowering references an invalid pass";
                return false;
            }
            auto& materialized = active_pass_states[pass_instructions.pass.pass_id];
            materialized.keepalive = pass_instructions.keepalive;
            materialized.accesses  = pass_instructions.accesses;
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

        for (uint32 pass_index = 0; pass_index < passes.size(); ++pass_index) {
            const auto& state = active_pass_states[pass_index];
            if (!state.RequiresCompletionLifetime()) {
                continue;
            }
            if (state.keepalive.empty()) {
                compile_error =
                    "RenderGraph active lowering produced physical commands without keepalive "
                    "ownership for pass '" +
                    passes[pass_index].name + "'";
                return false;
            }
        }
    }

    struct RecordingPass {
        PassHandle          pass{};
        std::string         pass_name{};
        RecordCallback      record{};
        RHIPassRecordingSample* sample = nullptr;
        std::vector<RHIResourceAccess>                    accesses{};
        std::vector<BarrierCreateInfo>                    before{};
        std::vector<BarrierCreateInfo>                    after{};
        std::vector<RenderGraphLowering::PhysicalBinding> keepalive{};
    };
    struct RecordingJob {
        Array<RecordingPass> passes{};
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
    struct RecordingLifetime {
        std::vector<RenderGraphLowering::PhysicalBinding> keepalive{};
        Array<RecordCallback>                            records{};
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
    struct ActiveRecordingTransactionGuard {
        RHIRecordingGateRef* commit{nullptr};
        Array<ManagedRecordingOwner>* owners{nullptr};
        bool armed{false};

        void ReleaseLeases() noexcept {
            if (owners == nullptr) {
                return;
            }
            for (auto& owner : *owners) {
                owner.lease.Release();
            }
            owners->clear();
        }

        ~ActiveRecordingTransactionGuard() {
            if (!armed) {
                return;
            }
            // Release the frontend mutation lock before failing the commit
            // gate. The RHI handoff may wake immediately and drain rejected
            // sources on its executor thread.
            ReleaseLeases();
            if (commit != nullptr && *commit) {
                (*commit)->Fail();
            }
        }

        bool Commit() noexcept {
            if (!armed || commit == nullptr || !*commit) {
                return true;
            }
            // A successful commit is the only point at which the RHI worker
            // may seal graph-managed CommandLists.
            ReleaseLeases();
            if (!(*commit)->Signal()) {
                return false;
            }
            armed = false;
            return true;
        }
    };

    // One shared commit gate prevents a partially recorded active graph from
    // becoming visible to RHI when a later pass fails.
    RHIRecordingGateRef active_recording_commit{};
    Array<ManagedRecordingOwner> active_recording_owners{};
    try {
        if (active_recording.enabled) {
            active_recording_commit = RHIRecordingGate::Create();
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
    ActiveRecordingTransactionGuard active_transaction_guard{
        .commit = &active_recording_commit,
        .owners = &active_recording_owners,
        .armed  = active_recording.enabled,
    };
    executed = true;

    auto store_error = [](const std::shared_ptr<RecordingError>& error, std::string message) {
        std::lock_guard lock(error->mutex);
        if (error->message.empty()) {
            error->message = std::move(message);
        }
    };
    auto attach_recording_lifetime = [](RecordingJob& job) {
        auto lifetime = std::make_shared<RecordingLifetime>();
        size_t resource_count = 0;
        for (const auto& pass : job.passes) {
            resource_count += pass.keepalive.size();
        }
        lifetime->keepalive.reserve(resource_count);
        lifetime->records.reserve(job.passes.size());
        for (auto& pass : job.passes) {
            for (auto& resource : pass.keepalive) {
                lifetime->keepalive.emplace_back(std::move(resource));
            }
            lifetime->records.emplace_back(std::move(pass.record));
        }
        job.command_list->KeepAlive(std::move(lifetime));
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
    // Keep CPU dispatch boundaries, but allocate one exclusively owned stream
    // per serial region or weighted parallel range, not one per pass.
    for (const auto& dispatch_group : dispatches) {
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
            const auto  queue  = ToRHIQueue(unit.target_queue.role);
            if (!pass.record || queue == EQueueType::Ignore) {
                compile_error = "compiled recording pass has an invalid callback or queue: " + pass.name;
                return false;
            }

            RecordingJob job{
                .command_list = MakeShared<CommandList>(queue),
                .completion   = RHIRecordingGate::Create(),
                .gpu_profile_queue_binding =
                    ToRHIQueueBinding(unit.target_queue),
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
            Array<ExecutedPassInfo> source_passes;
            if (configure_recording_source) { source_passes.reserve(range.unit_count); }
            for (uint32 offset = 0; offset < range.unit_count; ++offset) {
                const auto& member_unit = units[range.first_unit + offset];
                auto& member = passes[member_unit.pass.pass_id];
                if (!member.record || ToRHIQueue(member_unit.target_queue.role) == EQueueType::Ignore) {
                    compile_error = "compiled recording pass has an invalid callback or queue: " + member.name;
                    return false;
                }
                RecordingPass recording_pass{
                    .pass = member_unit.pass,
                    .pass_name = member.name,
                    .record = member.record,
                    .sample = samples.empty() ? nullptr : &samples[offset],
                };
                if (active_recording.enabled) {
                    auto& pass_state = active_pass_states[member_unit.pass.pass_id];
                    recording_pass.before = std::move(pass_state.before);
                    recording_pass.after = std::move(pass_state.after);
                    recording_pass.keepalive = std::move(pass_state.keepalive);
                    recording_pass.accesses  = std::move(pass_state.accesses);
                }
                job.passes.emplace_back(std::move(recording_pass));
                if (configure_recording_source) {
                    source_passes.emplace_back(MakeExecutedPassInfo(member_unit.pass));
                }
            }
            RHIRecordingSource source{
                .command_list = job.command_list,
                .completion   = job.completion,
                .commit       = active_recording_commit,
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
                    active_recording_owners.emplace_back(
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
                    source.commit != active_recording_commit) {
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
                if (active_recording_commit &&
                    active_recording_commit->Status() !=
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
                    source.command_list->HasExplicitResourceStateOwnership() ||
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
        }

        PendingGateGuard pending_gate_guard{.gates = &producer_gates};

        const auto error = std::make_shared<RecordingError>();
        auto run_job =
            [error, store_error, attach_recording_lifetime,
             owns_explicit_state = active_recording.enabled,
             state_ownership = active_recording.state_ownership](RecordingJob job) mutable {
            RHIThreadRoleScope record_owner(ERHIThreadRole::RecordWorker);
            ProducerGateGuard producer_gate_guard{.gate = job.completion};
            std::string_view pass_name = job.passes.front().pass_name;
            bool lifetime_attached = false;
            auto attach_lifetime = [&] {
                if (lifetime_attached) {
                    return;
                }
                attach_recording_lifetime(job);
                lifetime_attached = true;
            };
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
                    try {
                        attach_lifetime();
                    } catch (...) {
                        try {
                            store_error(
                                error,
                                "record pass '" + std::string(pass_name) +
                                    "' failed while retaining its recording "
                                    "lifetime"
                            );
                        } catch (...) {
                        }
                    }
                    job.completion->Fail();
                    producer_gate_guard.Disarm();
                };
            try {
                if (owns_explicit_state) {
                    job.command_list->SetResourceStateOwnership(
                        state_ownership
                    );
                }
                for (auto& pass : job.passes) {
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
                        pass.record(*job.command_list);
                    } else {
                        pass.record(*job.command_list);
                    }
                    if (job.command_list->GetSealGeneration() != seal_generation) {
                        throw std::logic_error("record callback sealed its managed CommandList");
                    }
                    if (owns_explicit_state &&
                        job.command_list->GetResourceStateOwnership() != state_ownership) {
                        throw std::logic_error("record callback changed explicit state ownership");
                    }
                    if (job.command_list->GetTranslateExecutionClass() != job.translate_execution_class) {
                        throw std::logic_error("record callback changed its managed translation class");
                    }
                    if (owns_explicit_state) {
                        job.command_list->EndResourceAccesses();
                    }
                    if (!pass.after.empty()) { job.command_list->Barriers(pass.after); }
                }
                attach_lifetime();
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

        // Register the unfinished sources before dispatch. RHI owns stable
        // source order; worker completion order is irrelevant.
        Array<uint64> publication_generations{};
        publication_generations.reserve(jobs.size());
        for (const auto& job : jobs) {
            publication_generations.emplace_back(
                job.command_list->GetSealGeneration()
            );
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
            } else {
                RHIExecutor::Get().SubmitRecording(
                    std::move(frontend_sources),
                    ERHIExecSubmitFlags::None
                );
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
        for (size_t index = 0; index < jobs.size(); ++index) {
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
                job.command_list->HasExplicitResourceStateOwnership() ||
                job.command_list->GetTranslateExecutionClass() !=
                    job.translate_execution_class ||
                (active_recording_commit &&
                 active_recording_commit->Status() !=
                     ERHIRecordingStatus::Pending)) {
                compile_error =
                    "frontend source publisher mutated pending source state for pass '" +
                    job.passes.front().pass_name + "'";
                return false;
            }
        }

        // Dispatch only inside the compiler-approved group; serial modes use
        // the same recording body inline.
        const bool can_dispatch_parallel =
            dispatch_group.parallel && jobs.size() > 1;
        std::exception_ptr dispatch_error;
        if (!can_dispatch_parallel) {
            for (size_t index = 0; index < jobs.size(); ++index) {
                run_job(std::move(jobs[index]));
                if (producer_gates[index]->Status() != ERHIRecordingStatus::Succeeded) {
                    for (size_t pending = index + 1; pending < jobs.size(); ++pending) {
                        producer_gates[pending]->Fail();
                    }
                    break;
                }
            }
        } else {
            GraphEventArray record_task_events{};
            record_task_events.reserve(jobs.size());
            size_t dispatched_count = 0;
            try {
                for (; dispatched_count < jobs.size(); ++dispatched_count) {
                    record_task_events.emplace_back(LambdaTask::Dispatch(
                        [job = std::move(jobs[dispatched_count]), run_job]() mutable {
                            run_job(std::move(job));
                        }
                    ));
                }
            } catch (...) {
                // Allocation failure must not bypass the join or release leases
                // while already dispatched producers are still writing.
                dispatch_error = std::current_exception();
                for (size_t index = dispatched_count; index < jobs.size(); ++index) {
                    producer_gates[index]->Fail();
                }
            }
            if (!record_task_events.empty()) {
                // Do not use TaskGraph::WaitUntilTasksComplete here. On a named Render Thread that
                // wait is allowed to pump the same named queue, which can execute the next
                // RenderFrame re-entrantly while this frame still owns mutable renderer state.
                // The producer gate is the handoff contract: Signal/Fail happens only after the
                // worker has stopped mutating its CommandList, and its condition variable gives the
                // caller the required happens-before edge without processing unrelated RT work.
                // Keep record_task_events alive until every producer is terminal so the task/event
                // ownership also remains explicit across the blocking join.
                for (const auto& gate : producer_gates) {
                    (void)gate->Wait();
                }
            }
        }

        bool group_succeeded = true;
        for (const auto& gate : producer_gates) {
            group_succeeded =
                gate->Wait() == ERHIRecordingStatus::Succeeded && group_succeeded;
        }
        if (dispatch_error) {
            try {
                std::rethrow_exception(dispatch_error);
            } catch (const std::exception& exception) {
                compile_error = std::string("failed to dispatch recording task: ") + exception.what();
            } catch (...) {
                compile_error = "failed to dispatch recording task";
            }
            return false;
        }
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
        pending_gate_guard.Disarm();
    }
    // Make the already-published active graph consumable only after every
    // producer has succeeded.
    if (!active_transaction_guard.Commit()) {
        compile_error =
            "active recording transaction gate completed before graph commit";
        return false;
    }
    timings.Commit(*this);
    return true;
}

} // namespace Moer::Render
