#include "rendergraph/RenderGraphLoweringInternal.h"

#include <algorithm>
#include <utility>

namespace Moer::Render {

using namespace RenderGraphLoweringDetail;

bool RenderGraphLowering::Lowerer::ValidateExecutionAndQueuePlan() {
    if (!graph.compiled) {
        return Fail("graph must be compiled before lowering");
    }
    if (!compiled.state_plan_complete) {
        return Fail("compiled state plan is incomplete");
    }
    if (compiled.resources.size() != graph.resources.size()) {
        return Fail("compiled resource table is incomplete");
    }

    pass_queue_batch.assign(graph.passes.size(), RenderGraph::InvalidIndex);
    execution_member.assign(graph.passes.size(), false);
    if (compiled.execution_order.size() != graph.passes.size()) {
        return Fail("execution order does not cover every declared pass");
    }
    for (const auto pass : compiled.execution_order) {
        if (!graph.IsValidPass(pass) || execution_member[pass.pass_id]) {
            return Fail("execution order contains an invalid or duplicate pass");
        }
        execution_member[pass.pass_id] = true;
    }
    if (compiled.frontend_record_units.size() != compiled.execution_order.size()) {
        return Fail("recording schedule does not cover the execution order");
    }
    for (uint32 unit_index = 0;
         unit_index < compiled.frontend_record_units.size();
         ++unit_index) {
        const auto& unit = compiled.frontend_record_units[unit_index];
        const auto  pass = compiled.execution_order[unit_index];
        const auto& declaration = graph.passes[pass.pass_id];
        if (unit.source_index != unit_index || unit.pass != pass ||
            unit.target_queue !=
                graph.queue_topology.Resolve(declaration.domain.queue) ||
            unit.record_policy != declaration.record_policy) {
            return Fail(
                "recording schedule disagrees with stable execution order"
            );
        }
    }
    for (uint32 batch_index = 0; batch_index < compiled.queue_batches.size();
         ++batch_index) {
        const auto& batch = compiled.queue_batches[batch_index];
        if (batch.id != batch_index || !batch.queue.available ||
            !SupportedQueue(batch.queue.queue)) {
            return Fail(
                "queue batch has an unsupported role or unstable identifier"
            );
        }
        if (batch.queue != graph.queue_topology.Resolve(batch.queue.queue)) {
            return Fail("queue batch binding disagrees with the graph topology");
        }
        if (batch.passes.empty()) {
            return Fail("queue batch contains no GPU pass");
        }
        for (const auto pass : batch.passes) {
            if (!graph.IsValidPass(pass) || !execution_member[pass.pass_id]) {
                return Fail("queue batch references a pass outside execution order");
            }
            if (pass_queue_batch[pass.pass_id] != RenderGraph::InvalidIndex) {
                return Fail("GPU pass belongs to more than one queue batch");
            }
            pass_queue_batch[pass.pass_id] = batch_index;
            if (graph.passes[pass.pass_id].domain.queue != batch.queue.queue) {
                return Fail("GPU pass '" + graph.passes[pass.pass_id].name +
                            "' disagrees with its queue batch role");
            }
        }
    }
    for (const auto pass : compiled.execution_order) {
        if (pass_queue_batch[pass.pass_id] == RenderGraph::InvalidIndex) {
            return Fail("execution-order GPU pass has no queue batch");
        }
    }
    for (uint32 batch_index = 0; batch_index < compiled.queue_batches.size();
         ++batch_index) {
        const auto& batch = compiled.queue_batches[batch_index];
        std::vector<bool> seen_signals(compiled.queue_syncs.size(), false);
        for (const uint32 sync_index : batch.signal_syncs) {
            if (sync_index >= compiled.queue_syncs.size() ||
                seen_signals[sync_index] ||
                compiled.queue_syncs[sync_index].signal_batch != batch_index) {
                return Fail("queue batch has an invalid or duplicate signal sync");
            }
            seen_signals[sync_index] = true;
        }
        std::vector<bool> seen_waits(compiled.queue_syncs.size(), false);
        for (const uint32 sync_index : batch.wait_syncs) {
            if (sync_index >= compiled.queue_syncs.size() ||
                seen_waits[sync_index] ||
                compiled.queue_syncs[sync_index].wait_batch != batch_index) {
                return Fail("queue batch has an invalid or duplicate wait sync");
            }
            seen_waits[sync_index] = true;
        }
    }
    lowered_queue_syncs.clear();
    lowered_queue_syncs.reserve(compiled.queue_syncs.size());
    for (uint32 sync_index = 0; sync_index < compiled.queue_syncs.size();
         ++sync_index) {
        const auto& sync = compiled.queue_syncs[sync_index];
        if (sync.id != sync_index ||
            sync.signal_batch >= compiled.queue_batches.size() ||
            sync.wait_batch >= compiled.queue_batches.size() ||
            !graph.IsValidPass(sync.signal_pass) ||
            !graph.IsValidPass(sync.wait_pass) ||
            !SupportedQueue(sync.signal_queue.queue) ||
            !SupportedQueue(sync.wait_queue.queue)) {
            return Fail("queue synchronization record is malformed");
        }
        const bool duplicate_pair = std::any_of(
            compiled.queue_syncs.begin(),
            compiled.queue_syncs.begin() + sync_index,
            [&](const RenderGraph::CompiledQueueSync& candidate) {
                return candidate.signal_batch == sync.signal_batch &&
                       candidate.wait_batch == sync.wait_batch;
            }
        );
        if (duplicate_pair || sync.signal_batch >= sync.wait_batch) {
            return Fail(
                duplicate_pair ?
                    "queue synchronization batch pair is duplicated" :
                    "queue synchronization is not forward ordered"
            );
        }
        const auto& signal_batch = compiled.queue_batches[sync.signal_batch];
        const auto& wait_batch   = compiled.queue_batches[sync.wait_batch];
        if (signal_batch.passes.empty() || wait_batch.passes.empty() ||
            sync.signal_pass != signal_batch.passes.back() ||
            sync.wait_pass != wait_batch.passes.front() ||
            sync.signal_queue != signal_batch.queue ||
            sync.wait_queue != wait_batch.queue ||
            pass_queue_batch[sync.signal_pass.pass_id] != sync.signal_batch ||
            pass_queue_batch[sync.wait_pass.pass_id] != sync.wait_batch) {
            return Fail("queue synchronization endpoints disagree with their batches");
        }
        if (std::count(
                signal_batch.signal_syncs.begin(),
                signal_batch.signal_syncs.end(),
                sync_index
            ) != 1 ||
            std::count(
                wait_batch.wait_syncs.begin(),
                wait_batch.wait_syncs.end(),
                sync_index
            ) != 1) {
            return Fail("queue synchronization is not owned by both endpoint batches");
        }
        const bool crosses_native =
            sync.signal_queue.native_queue_id != sync.wait_queue.native_queue_id;
        if (sync.gpu_wait_required != crosses_native) {
            return Fail("queue synchronization GPU-wait policy disagrees with topology");
        }
        if (sync.gpu_wait_required && sync.dependency_edges.empty()) {
            return Fail(
                "cross-native queue synchronization has no dependency edge"
            );
        }
        std::vector<bool> seen_edges(compiled.edges.size(), false);
        for (const uint32 edge_index : sync.dependency_edges) {
            if (edge_index >= compiled.edges.size() || seen_edges[edge_index]) {
                return Fail(
                    "queue synchronization has an invalid or duplicate dependency edge"
                );
            }
            seen_edges[edge_index] = true;
            const auto& edge = compiled.edges[edge_index];
            if (!graph.IsValidPass(edge.src) || !graph.IsValidPass(edge.dst) ||
                pass_queue_batch[edge.src.pass_id] != sync.signal_batch ||
                pass_queue_batch[edge.dst.pass_id] != sync.wait_batch) {
                return Fail(
                    "queue synchronization dependency edge disagrees with its batches"
                );
            }
        }
        std::vector<bool> seen_barriers(compiled.barriers.size(), false);
        for (const uint32 barrier_index : sync.barriers) {
            if (barrier_index >= compiled.barriers.size() ||
                seen_barriers[barrier_index]) {
                return Fail(
                    "queue synchronization has an invalid or duplicate barrier"
                );
            }
            seen_barriers[barrier_index] = true;
            const auto& barrier = compiled.barriers[barrier_index];
            const bool matching_destination =
                graph.IsValidPass(barrier.dst_pass) &&
                pass_queue_batch[barrier.dst_pass.pass_id] == sync.wait_batch;
            const bool matching_source = std::any_of(
                barrier.sources.begin(),
                barrier.sources.end(),
                [&](const RenderGraph::CompiledBarrierSource& source) {
                    return graph.IsValidPass(source.pass) &&
                           pass_queue_batch[source.pass.pass_id] ==
                               sync.signal_batch;
                }
            );
            if (!matching_destination || !matching_source) {
                return Fail(
                    "queue synchronization barrier disagrees with its batches"
                );
            }
        }
        if (sync.gpu_wait_required) {
            lowered_queue_syncs.push_back(QueueSyncInstruction{
                .correlation_id = sync.id,
                .signal_pass    = sync.signal_pass,
                .wait_pass      = sync.wait_pass,
                .signal_queue   = sync.signal_queue,
                .wait_queue     = sync.wait_queue,
                .signal_batch   = sync.signal_batch,
                .wait_batch     = sync.wait_batch,
            });
        }
    }
    for (uint32 edge_index = 0; edge_index < compiled.edges.size();
         ++edge_index) {
        const auto& edge = compiled.edges[edge_index];
        if (!graph.IsValidPass(edge.src) || !graph.IsValidPass(edge.dst)) {
            return Fail("compiled dependency edge references an invalid pass");
        }
        const uint32 signal_batch = pass_queue_batch[edge.src.pass_id];
        const uint32 wait_batch   = pass_queue_batch[edge.dst.pass_id];
        if (signal_batch == RenderGraph::InvalidIndex ||
            wait_batch == RenderGraph::InvalidIndex ||
            signal_batch == wait_batch) {
            continue;
        }
        const auto& signal_queue = compiled.queue_batches[signal_batch].queue;
        const auto& wait_queue   = compiled.queue_batches[wait_batch].queue;
        if (signal_queue.native_queue_id == wait_queue.native_queue_id) {
            continue;
        }
        const auto sync = std::find_if(
            compiled.queue_syncs.begin(),
            compiled.queue_syncs.end(),
            [&](const RenderGraph::CompiledQueueSync& candidate) {
                return candidate.signal_batch == signal_batch &&
                       candidate.wait_batch == wait_batch &&
                       candidate.gpu_wait_required &&
                       std::find(
                           candidate.dependency_edges.begin(),
                           candidate.dependency_edges.end(),
                           edge_index
                       ) != candidate.dependency_edges.end();
            }
        );
        if (sync == compiled.queue_syncs.end()) {
            return Fail(
                "cross-native dependency edge is not correlated with an "
                "executable GPU sync"
            );
        }
    }
    return true;
}

bool RenderGraphLowering::Lowerer::ValidateResourcesAndBoundaries() {
    resource_has_access.assign(graph.resources.size(), false);
    for (const auto& access : compiled.accesses) {
        if (!graph.IsValidResource(access.resource) || !graph.IsValidPass(access.pass)) {
            return Fail("compiled access references an invalid handle");
        }
        if (access.resource.resource_id >= graph.resources.size()) {
            return Fail("compiled access resource index is out of range");
        }
        const auto& resource = graph.resources[access.resource.resource_id];
        if (resource.kind == ResourceKind::Token) {
            continue;
        }
        resource_has_access[access.resource.resource_id] = true;
        if (RenderGraph::IsUnspecified(access.state)) {
            return Fail("physical access uses Unspecified state on resource '" + resource.name + "'");
        }
        if (!IsKnownAccess(access.mode)) {
            return Fail("physical access uses Unknown access on resource '" + resource.name + "'");
        }
        if (!SupportedQueue(access.domain.queue)) {
            return Fail("physical access uses an unsupported logical queue on resource '" +
                        resource.name + "'");
        }
    }

    auto validate_boundary = [&](const RenderGraph::ResourceDeclaration& resource,
                                 const RenderGraph::StateDeclaration&    state,
                                 bool                                    initial) {
        if (RenderGraph::IsUnspecified(state.state)) {
            error = "Unspecified boundary state on resource '" + resource.name + "'";
            return false;
        }
        if (!IsKnownAccess(state.boundary_access)) {
            error = "Unknown boundary access on resource '" + resource.name + "'";
            return false;
        }
        if (!initial && RenderGraph::IsUndefined(state.state)) {
            error = "Undefined state cannot be an export destination on resource '" +
                    resource.name + "'";
            return false;
        }
        if (initial && RenderGraph::IsUndefined(state.state)) {
            if (state.queue != RenderGraph::QueueRole::Ignore ||
                state.boundary_access != AccessMode::None) {
                error = "Undefined import boundary must use queue None and access None on resource '" +
                        resource.name + "'";
                return false;
            }
            return true;
        }
        if (!SupportedQueue(state.queue)) {
            error = "boundary uses an unsupported queue on resource '" +
                    resource.name + "'";
            return false;
        }
        return true;
    };

    for (uint32 resource_index = 0; resource_index < graph.resources.size(); ++resource_index) {
        const auto& resource = graph.resources[resource_index];
        if (resource.kind == ResourceKind::Token) {
            continue;
        }
        if (!resource_has_access[resource_index] &&
            compiled.resources[resource_index].first_use == RenderGraph::InvalidIndex) {
            continue;
        }
        if (!resource.typed_desc) {
            return Fail("physical resource requires a typed descriptor: '" + resource.name + "'");
        }
        if (!resource.imported) {
            const bool has_allocation_desc =
                resource.kind == ResourceKind::Texture ?
                    resource.transient_texture_desc.has_value() :
                    resource.transient_buffer_desc.has_value();
            if (!has_allocation_desc) {
                return Fail(
                    "transient physical resource lacks an allocation descriptor: '" +
                    resource.name + "'"
                );
            }
        }
        if (resource.kind == ResourceKind::Texture) {
            if (!resource.physical_texture.IsValid() ||
                resource.physical_identity != resource.physical_texture.Get()) {
                return Fail("texture lacks a strong physical binding: '" + resource.name + "'");
            }
            const auto actual_aspects = RenderGraphDetail::RaiseTextureAspects(resource.physical_texture->GetAspectFlags());
            if (resource.texture_desc.mip_count != resource.physical_texture->GetNumMips() ||
                resource.texture_desc.layer_count != resource.physical_texture->GetNumArray() ||
                resource.texture_desc.aspects != actual_aspects) {
                return Fail("texture descriptor does not match its physical binding: '" +
                            resource.name + "'");
            }
        } else {
            if (!resource.physical_buffer.IsValid() ||
                resource.physical_identity != resource.physical_buffer.Get()) {
                return Fail("buffer lacks a strong physical binding: '" + resource.name + "'");
            }
            if (resource.buffer_desc.byte_size != resource.physical_buffer->GetByteSize()) {
                return Fail("buffer descriptor does not match its physical binding: '" +
                            resource.name + "'");
            }
        }

        if (!resource_has_access[resource_index]) {
            continue;
        }
        if (resource.imported) {
            if (resource.initial_states.empty()) {
                return Fail(
                    "physical resource lacks an explicit initial state: '" +
                    resource.name + "'"
                );
            }
            if (!resource.exported || resource.final_states.empty()) {
                return Fail(
                    "physical resource lacks an explicit final state: '" +
                    resource.name + "'"
                );
            }
            for (const auto& state : resource.initial_states) {
                if (!validate_boundary(resource, state, true)) {
                    return Fail(std::move(error));
                }
            }
        } else if (!resource.initial_states.empty()) {
            return Fail(
                "allocation-backed transient resource must begin in its implicit "
                "Undefined state: '" +
                resource.name + "'"
            );
        }
        if (resource.exported && resource.final_states.empty()) {
            return Fail(
                "exported transient resource lacks an explicit final state: '" +
                resource.name + "'"
            );
        }
        for (const auto& state : resource.final_states) {
            if (!validate_boundary(resource, state, false)) {
                return Fail(std::move(error));
            }
        }
    }
    return true;
}

bool RenderGraphLowering::Lowerer::ValidateAliasAndBarrierPlacements() {
    std::pmr::vector<uint32> alias_barrier_owners(compiled.barriers.size(), 0, &scratch);
    for (const auto& alias : compiled.alias_boundaries) {
        if (!graph.IsValidResource(alias.predecessor_resource) ||
            !graph.IsValidResource(alias.successor_resource) ||
            !graph.IsValidPass(alias.primary_src_pass) ||
            !graph.IsValidPass(alias.dst_pass) ||
            alias.source_frontier.empty() ||
            alias.barrier_index >= compiled.barriers.size()) {
            return Fail("transient alias boundary contains an invalid handle or index");
        }
        const auto& predecessor =
            graph.resources[alias.predecessor_resource.resource_id];
        const auto& successor =
            graph.resources[alias.successor_resource.resource_id];
        const auto& predecessor_plan =
            compiled.resources[alias.predecessor_resource.resource_id];
        const auto& successor_plan =
            compiled.resources[alias.successor_resource.resource_id];
        if (predecessor.imported || successor.imported ||
            predecessor.exported || successor.exported ||
            predecessor.physical_identity == nullptr ||
            predecessor.physical_identity != successor.physical_identity ||
            predecessor_plan.transient_slot != alias.transient_slot ||
            successor_plan.transient_slot != alias.transient_slot ||
            predecessor_plan.last_use >= successor_plan.first_use) {
            return Fail(
                "transient alias boundary does not bind one compatible non-overlapping "
                "physical allocation"
            );
        }

        const auto& barrier = compiled.barriers[alias.barrier_index];
        ++alias_barrier_owners[alias.barrier_index];
        if (!barrier.transient_alias ||
            barrier.resource != alias.successor_resource ||
            barrier.src_pass != alias.primary_src_pass ||
            barrier.dst_pass != alias.dst_pass ||
            barrier.sources.size() != alias.source_frontier.size() ||
            !barrier.memory_dependency || !barrier.execution_dependency ||
            barrier.queue_dependency || barrier.queue_ownership ||
            barrier.discard_previous_contents || barrier.import_boundary ||
            barrier.export_boundary || barrier.source_state_unknown) {
            return Fail("transient alias boundary disagrees with its compiled barrier");
        }
        for (uint32 source_index = 0;
             source_index < alias.source_frontier.size();
             ++source_index) {
            if (barrier.sources[source_index].pass !=
                alias.source_frontier[source_index]) {
                return Fail(
                    "transient alias barrier dropped or reordered a source frontier"
                );
            }
        }
        if (alias.source_frontier.back() != alias.primary_src_pass) {
            return Fail(
                "transient alias primary source is not its latest frontier source"
            );
        }
    }
    for (uint32 barrier_index = 0;
         barrier_index < compiled.barriers.size();
         ++barrier_index) {
        const uint32 owner_count = alias_barrier_owners[barrier_index];
        if ((compiled.barriers[barrier_index].transient_alias &&
             owner_count != 1) ||
            (!compiled.barriers[barrier_index].transient_alias &&
             owner_count != 0)) {
            return Fail(
                "transient alias barrier does not have exactly one boundary owner"
            );
        }
    }

    prologue.assign(compiled.barriers.size(), false);
    epilogue.assign(compiled.barriers.size(), false);
    before_occurrences.assign(compiled.barriers.size(), 0);
    for (const uint32 barrier_index : compiled.prologue_barriers) {
        if (barrier_index >= compiled.barriers.size() || prologue[barrier_index]) {
            return Fail("prologue contains an invalid or duplicate barrier index");
        }
        prologue[barrier_index] = true;
    }
    for (const uint32 barrier_index : compiled.epilogue_barriers) {
        if (barrier_index >= compiled.barriers.size() || epilogue[barrier_index]) {
            return Fail("epilogue contains an invalid or duplicate barrier index");
        }
        epilogue[barrier_index] = true;
    }
    for (const auto& pass_barriers : compiled.pass_barriers) {
        if (!graph.IsValidPass(pass_barriers.pass)) {
            return Fail("pass barrier list references an invalid pass");
        }
        for (const uint32 barrier_index : pass_barriers.before) {
            if (barrier_index >= compiled.barriers.size()) {
                return Fail("pass barrier list contains an invalid barrier index");
            }
            ++before_occurrences[barrier_index];
        }
    }
    return true;
}

bool RenderGraphLowering::Lowerer::ValidateBoundariesAndTransfers() {
    std::pmr::vector<std::pmr::vector<uint32>> boundaries_by_resource(
        graph.resources.size(), &scratch
    );
    for (const auto barrier_index : compiled.prologue_barriers) {
        const auto& barrier = compiled.barriers[barrier_index];
        boundaries_by_resource[barrier.resource.resource_id].push_back(barrier_index);
    }
    for (const auto barrier_index : compiled.epilogue_barriers) {
        const auto& barrier = compiled.barriers[barrier_index];
        boundaries_by_resource[barrier.resource.resource_id].push_back(barrier_index);
    }
    auto has_boundary = [&](const RenderGraph::CompiledAccess& access, bool initial) {
        const auto& indices = boundaries_by_resource[access.resource.resource_id];
        return std::any_of(indices.begin(), indices.end(), [&](uint32 barrier_index) {
            MOER_RDG_COUNT(BoundaryTests, 1);
            const auto& barrier = compiled.barriers[barrier_index];
            return (initial ? prologue[barrier_index] : epilogue[barrier_index]) &&
                   barrier.resource == access.resource && barrier.range == access.range &&
                   (initial ? barrier.import_boundary : barrier.export_boundary);
        });
    };
    for (const auto& access : compiled.accesses) {
        if (graph.resources[access.resource.resource_id].kind == ResourceKind::Token) {
            continue;
        }
        const auto& declaration = graph.resources[access.resource.resource_id];
        if (declaration.imported && !has_boundary(access, true)) {
            return Fail(
                "physical access lacks a matching explicit import boundary on resource '" +
                declaration.name + "'"
            );
        }
        if ((declaration.imported || declaration.exported) &&
            !has_boundary(access, false)) {
            return Fail(
                "physical access lacks a matching explicit export boundary on resource '" +
                declaration.name + "'"
            );
        }
    }

    for (uint32 barrier_index = 0;
         barrier_index < compiled.barriers.size();
         ++barrier_index) {
        if (!compiled.barriers[barrier_index].queue_ownership) {
            continue;
        }
        const LoweredInstruction* release = nullptr;
        const LoweredInstruction* acquire = nullptr;
        uint32                    release_count = 0;
        uint32                    acquire_count = 0;
        for (const auto& pass : candidate.passes) {
            for (const auto& instruction : pass.after) {
                if (instruction.barrier_index == barrier_index &&
                    instruction.instruction_kind ==
                        InstructionKind::QueueRelease) {
                    release = &instruction;
                    ++release_count;
                }
            }
            for (const auto& instruction : pass.before) {
                if (instruction.barrier_index == barrier_index &&
                    instruction.instruction_kind ==
                        InstructionKind::QueueAcquire) {
                    acquire = &instruction;
                    ++acquire_count;
                }
            }
        }
        if (release_count != 1 || acquire_count != 1 ||
            release == nullptr || acquire == nullptr) {
            return Fail(
                "ownership barrier does not have exactly one release/acquire pair"
            );
        }
        if (release->correlation_id != acquire->correlation_id ||
            release->resource != acquire->resource ||
            release->resource_kind != acquire->resource_kind ||
            !(release->range == acquire->range) ||
            release->texture_aspects != acquire->texture_aspects ||
            release->physical.Identity() != acquire->physical.Identity() ||
            release->before_state != acquire->before_state ||
            release->after_state != acquire->after_state ||
            release->before_access != acquire->before_access ||
            release->after_access != acquire->after_access ||
            release->source != acquire->source ||
            release->destination != acquire->destination ||
            release->transfer_source != acquire->transfer_source ||
            release->transfer_destination !=
                acquire->transfer_destination ||
            release->transfer_source.family_id ==
                release->transfer_destination.family_id) {
            return Fail(
                "ownership release/acquire pair lost canonical state, range, "
                "resource, or endpoints"
            );
        }
        const uint32 transfer_sync_count = static_cast<uint32>(
            std::count_if(
                candidate.queue_syncs.begin(),
                candidate.queue_syncs.end(),
                [&](const QueueSyncInstruction& sync) {
                    return std::find(
                               sync.ownership_transfer_barriers.begin(),
                               sync.ownership_transfer_barriers.end(),
                               barrier_index
                           ) != sync.ownership_transfer_barriers.end();
                }
            )
        );
        if (transfer_sync_count != 1) {
            return Fail(
                "ownership release/acquire pair does not own exactly one "
                "transfer sync"
            );
        }
    }
    return true;
}

} // namespace Moer::Render
