#include "rendergraph/RenderGraphCompilerInternal.h"

#include <algorithm>
#include <functional>
#include <queue>
#include <utility>

namespace Moer::Render {

using namespace RenderGraphCompilerDetail;

void RenderGraphCompiler::SortEdges() {
    MOER_RDG_PHASE("RenderGraph.Compiler.SortEdges");
    std::sort(
        graph.compiled_plan.edges.begin(),
        graph.compiled_plan.edges.end(),
        [](const RenderGraph::CompiledEdge& lhs, const RenderGraph::CompiledEdge& rhs) {
            return lhs.src.pass_id < rhs.src.pass_id ||
                   (lhs.src.pass_id == rhs.src.pass_id && lhs.dst.pass_id < rhs.dst.pass_id);
        }
    );
    if (auto& reasons = graph.compiled_plan.dependency_reasons) {
        std::sort(reasons->begin(), reasons->end(), [](const auto& lhs, const auto& rhs) {
            const auto lhs_endpoints = std::pair{lhs.edge.src.pass_id, lhs.edge.dst.pass_id};
            const auto rhs_endpoints = std::pair{rhs.edge.src.pass_id, rhs.edge.dst.pass_id};
            return lhs_endpoints < rhs_endpoints ||
                   (lhs_endpoints == rhs_endpoints && ReasonLess(lhs.reason, rhs.reason));
        });
        reasons->erase(std::unique(reasons->begin(), reasons->end()), reasons->end());
    }
}

bool RenderGraphCompiler::BuildExecutionOrder() {
    MOER_PROFILE_SCOPE("RenderGraph.Compiler.BuildExecutionOrder");
    MOER_RDG_PHASE("RenderGraph.Compiler.BuildExecutionOrder");
    SortEdges();
    std::pmr::vector<uint32> indegree(graph.passes.size(), 0, &scratch_memory);
    for (const auto& edge : graph.compiled_plan.edges) {
        ++indegree[edge.dst.pass_id];
    }

    // Preserve the lowest declaration index tie-break without rescanning all passes.
    std::priority_queue<uint32, std::pmr::vector<uint32>, std::greater<>> ready{
        std::greater<>{}, std::pmr::vector<uint32>{&scratch_memory}
    };
    for (uint32 pass_index = 0; pass_index < graph.passes.size(); ++pass_index) {
        if (indegree[pass_index] == 0) {
            ready.push(pass_index);
        }
    }
    execution_position.assign(graph.passes.size(), RenderGraph::InvalidIndex);
    graph.compiled_plan.execution_order.reserve(graph.passes.size());
    while (!ready.empty()) {
        const uint32 next = ready.top();
        ready.pop();
        execution_position[next] = static_cast<uint32>(graph.compiled_plan.execution_order.size());
        graph.compiled_plan.execution_order.push_back(RenderGraph::PassHandle{next, graph.graph_id});
        for (const auto& edge : OutgoingEdges(graph.compiled_plan.edges, next)) {
            assert(indegree[edge.dst.pass_id] > 0);
            if (--indegree[edge.dst.pass_id] == 0) {
                ready.push(edge.dst.pass_id);
            }
        }
    }
    if (graph.compiled_plan.execution_order.size() != graph.passes.size()) {
        return Fail("pass dependency cycle detected");
    }
    return true;
}

void RenderGraphCompiler::BuildQueuePlan() {
    MOER_PROFILE_SCOPE("RenderGraph.Compiler.BuildQueuePlan");
    MOER_RDG_PHASE("RenderGraph.Compiler.BuildQueuePlan");
    std::pmr::vector<uint32> pass_to_batch(
        graph.passes.size(), RenderGraph::InvalidIndex, &scratch_memory
    );
    for (const auto pass_handle : graph.compiled_plan.execution_order) {
        const auto& pass    = graph.passes[pass_handle.pass_id];
        const auto  binding = graph.queue_topology.Resolve(pass.domain.queue);
        if (graph.compiled_plan.queue_batches.empty() ||
            graph.compiled_plan.queue_batches.back().queue.queue != binding.queue) {
            const uint32 batch_id =
                static_cast<uint32>(graph.compiled_plan.queue_batches.size());
            graph.compiled_plan.queue_batches.push_back(RenderGraph::CompiledQueueBatch{
                .id = batch_id,
                .queue = binding,
            });
        }
        auto& batch = graph.compiled_plan.queue_batches.back();
        batch.passes.push_back(pass_handle);
        pass_to_batch[pass_handle.pass_id] = batch.id;
    }

    graph.compiled_plan.pass_barriers.reserve(graph.passes.size());
    for (uint32 pass_index = 0; pass_index < graph.passes.size(); ++pass_index) {
        graph.compiled_plan.pass_barriers.push_back(RenderGraph::CompiledPassBarriers{
            .pass = RenderGraph::PassHandle{pass_index, graph.graph_id},
        });
    }

    auto add_batch_dependency = [&](
                                    uint32 signal_batch,
                                    uint32 wait_batch,
                                    bool   gpu_wait_required,
                                    uint32 edge_index
                                ) -> RenderGraph::CompiledQueueSync& {
        auto existing = std::find_if(
            graph.compiled_plan.queue_syncs.begin(),
            graph.compiled_plan.queue_syncs.end(),
            [&](const RenderGraph::CompiledQueueSync& sync) {
                return sync.signal_batch == signal_batch && sync.wait_batch == wait_batch;
            }
        );
        if (existing != graph.compiled_plan.queue_syncs.end()) {
            existing->gpu_wait_required |= gpu_wait_required;
            if (edge_index != RenderGraph::InvalidIndex &&
                std::find(
                    existing->dependency_edges.begin(),
                    existing->dependency_edges.end(),
                    edge_index
                ) == existing->dependency_edges.end()) {
                existing->dependency_edges.push_back(edge_index);
            }
            return *existing;
        }

        auto& producer = graph.compiled_plan.queue_batches[signal_batch];
        auto& consumer = graph.compiled_plan.queue_batches[wait_batch];
        const uint32 sync_id  = static_cast<uint32>(graph.compiled_plan.queue_syncs.size());
        graph.compiled_plan.queue_syncs.push_back(RenderGraph::CompiledQueueSync{
            .id                = sync_id,
            .signal_pass       = producer.passes.back(),
            .wait_pass         = consumer.passes.front(),
            .signal_queue      = producer.queue,
            .wait_queue        = consumer.queue,
            .signal_batch      = signal_batch,
            .wait_batch        = wait_batch,
            .gpu_wait_required = gpu_wait_required,
            .dependency_edges  = edge_index == RenderGraph::InvalidIndex ? std::vector<uint32>{} : std::vector<uint32>{edge_index},
        });
        producer.signal_syncs.push_back(sync_id);
        consumer.wait_syncs.push_back(sync_id);
        return graph.compiled_plan.queue_syncs.back();
    };

    for (uint32 edge_index = 0; edge_index < graph.compiled_plan.edges.size(); ++edge_index) {
        const auto& edge = graph.compiled_plan.edges[edge_index];
        const uint32 signal_batch = pass_to_batch[edge.src.pass_id];
        const uint32 wait_batch   = pass_to_batch[edge.dst.pass_id];
        if (signal_batch == RenderGraph::InvalidIndex ||
            wait_batch == RenderGraph::InvalidIndex) {
            continue;
        }
        if (signal_batch == wait_batch) {
            continue;
        }
        const auto& producer = graph.compiled_plan.queue_batches[signal_batch];
        const auto& consumer = graph.compiled_plan.queue_batches[wait_batch];
        add_batch_dependency(
            signal_batch,
            wait_batch,
            producer.queue.native_queue_id != consumer.queue.native_queue_id,
            edge_index
        );
    }

    for (uint32 wait_batch = 0; wait_batch < graph.compiled_plan.queue_batches.size(); ++wait_batch) {
        const auto native_queue_id =
            graph.compiled_plan.queue_batches[wait_batch].queue.native_queue_id;
        for (uint32 candidate = wait_batch; candidate > 0; --candidate) {
            const uint32 signal_batch = candidate - 1;
            if (graph.compiled_plan.queue_batches[signal_batch].queue.native_queue_id ==
                native_queue_id) {
                add_batch_dependency(
                    signal_batch,
                    wait_batch,
                    false,
                    RenderGraph::InvalidIndex
                );
                break;
            }
        }
    }

    for (uint32 barrier_index = 0; barrier_index < graph.compiled_plan.barriers.size();
         ++barrier_index) {
        const auto& barrier = graph.compiled_plan.barriers[barrier_index];
        if (barrier.import_boundary && !barrier.src_pass.IsValid()) {
            graph.compiled_plan.prologue_barriers.push_back(barrier_index);
        }
        if (barrier.export_boundary && !barrier.dst_pass.IsValid()) {
            graph.compiled_plan.epilogue_barriers.push_back(barrier_index);
        }
        if (barrier.dst_pass.IsValid()) {
            graph.compiled_plan.pass_barriers[barrier.dst_pass.pass_id].before.push_back(barrier_index);
        }
        auto add_post_barrier = [&](RenderGraph::PassHandle source_pass) {
            if (!source_pass.IsValid() || !barrier.dst_pass.IsValid()) {
                return;
            }
            const uint32 src_batch = pass_to_batch[source_pass.pass_id];
            const uint32 dst_batch = pass_to_batch[barrier.dst_pass.pass_id];
            if (graph.compiled_plan.queue_batches[src_batch].queue.native_queue_id ==
                graph.compiled_plan.queue_batches[dst_batch].queue.native_queue_id) {
                return;
            }
            auto& post = graph.compiled_plan.queue_batches[src_batch].post_barriers;
            if (std::find(post.begin(), post.end(), barrier_index) == post.end()) {
                post.push_back(barrier_index);
            }
        };
        for (const auto& source : barrier.sources) {
            add_post_barrier(source.pass);
        }
        if (!barrier.dst_pass.IsValid() || !barrier.queue_dependency) {
            continue;
        }
        const uint32 dst_batch      = pass_to_batch[barrier.dst_pass.pass_id];
        auto attach_to_sync = [&](RenderGraph::PassHandle source_pass) {
            if (!source_pass.IsValid()) {
                return;
            }
            const uint32 src_batch = pass_to_batch[source_pass.pass_id];
            if (graph.compiled_plan.queue_batches[src_batch].queue.native_queue_id ==
                graph.compiled_plan.queue_batches[dst_batch].queue.native_queue_id) {
                return;
            }
            auto sync = std::find_if(
                graph.compiled_plan.queue_syncs.begin(),
                graph.compiled_plan.queue_syncs.end(),
                [&](const RenderGraph::CompiledQueueSync& candidate) {
                    return candidate.signal_batch == src_batch && candidate.wait_batch == dst_batch;
                }
            );
            if (sync != graph.compiled_plan.queue_syncs.end() &&
                std::find(sync->barriers.begin(), sync->barriers.end(), barrier_index) ==
                    sync->barriers.end()) {
                sync->barriers.push_back(barrier_index);
            }
        };
        for (const auto& source : barrier.sources) {
            attach_to_sync(source.pass);
        }
    }
}

void RenderGraphCompiler::BuildFrontendRecordUnits() {
    MOER_PROFILE_SCOPE("RenderGraph.Compiler.BuildFrontendRecordUnits");
    MOER_RDG_PHASE("RenderGraph.Compiler.BuildFrontendRecordUnits");
    // Preserve one stable frontend source identity per pass in execution order.
    graph.compiled_plan.frontend_record_units.reserve(
        graph.compiled_plan.execution_order.size()
    );
    for (const auto pass_handle : graph.compiled_plan.execution_order) {
        const auto& pass = graph.passes[pass_handle.pass_id];
        const auto  source_index = static_cast<uint32>(
            graph.compiled_plan.frontend_record_units.size()
        );
        graph.compiled_plan.frontend_record_units.push_back(
            RenderGraph::CompiledFrontendRecordUnit{
                .source_index = source_index,
                .target_queue = graph.queue_topology.Resolve(pass.domain.queue),
                .pass         = pass_handle,
                .record_policy = pass.record_policy,
                .recording_workload = pass.recording_workload,
                .native_translate_class = pass.translate_execution_class,
                .external = bool(pass.external),
            }
        );
    }
}

void RenderGraphCompiler::BuildFrontendDispatchGroups() {
    MOER_PROFILE_SCOPE("RenderGraph.Compiler.BuildFrontendDispatchGroups");
    MOER_RDG_PHASE("RenderGraph.Compiler.BuildFrontendDispatchGroups");
    // Graph edges describe GPU execution, state, and ownership. They do not
    // order frontend Record callbacks: every callback consumes immutable
    // prepared data and writes a private command stream. Only the declared CPU
    // recording policy creates a frontend dispatch boundary.
    uint32 unit_index = 0;
    while (unit_index < graph.compiled_plan.frontend_record_units.size()) {
        const auto& first =
            graph.compiled_plan.frontend_record_units[unit_index];
        uint32 group_end = unit_index + 1;
        if (first.record_policy ==
            RenderGraph::PassRecordPolicy::ParallelAllowed) {
            while (group_end <
                   graph.compiled_plan.frontend_record_units.size()) {
                const auto& candidate =
                    graph.compiled_plan.frontend_record_units[group_end];
                if (candidate.record_policy !=
                    RenderGraph::PassRecordPolicy::ParallelAllowed) {
                    break;
                }
                ++group_end;
            }
        }

        graph.compiled_plan.frontend_dispatch_groups.push_back(
            RenderGraph::CompiledFrontendDispatchGroup{
                .first_unit = unit_index,
                .unit_count = group_end - unit_index,
                .record_policy = first.record_policy,
            }
        );
        unit_index = group_end;
    }
}


void RenderGraphCompiler::BuildLifetimes() {
    MOER_PROFILE_SCOPE("RenderGraph.Compiler.BuildLifetimes");
    MOER_RDG_PHASE("RenderGraph.Compiler.BuildLifetimes");
    graph.compiled_plan.resources.reserve(graph.resources.size());
    for (uint32 resource_index = 0; resource_index < graph.resources.size(); ++resource_index) {
        const auto& resource = graph.resources[resource_index];
        graph.compiled_plan.resources.push_back(RenderGraph::CompiledResource{
            .resource       = RenderGraph::ResourceHandle{resource_index, graph.graph_id},
            .first_use      = RenderGraph::InvalidIndex,
            .last_use       = RenderGraph::InvalidIndex,
            .version_count  = resource_version_counts[resource_index],
            .transient_slot = RenderGraph::InvalidIndex,
            .imported       = resource.imported,
            .exported       = resource.exported
        });
    }

    const auto record_use = [&](uint32 resource_index, uint32 position) {
        auto& compiled_resource    = graph.compiled_plan.resources[resource_index];
        compiled_resource.first_use = std::min(compiled_resource.first_use, position);
        compiled_resource.last_use  = compiled_resource.last_use == RenderGraph::InvalidIndex ?
                                          position :
                                          std::max(compiled_resource.last_use, position);
    };

    for (const auto& access : graph.compiled_plan.accesses) {
        record_use(access.resource.resource_id, execution_position[access.pass.pass_id]);
    }
    for (uint32 pass_index = 0; pass_index < graph.passes.size(); ++pass_index) {
        const uint32 position = execution_position[pass_index];
        for (const auto reference : graph.passes[pass_index].references) {
            record_use(reference.resource_id, position);
        }
    }
}

} // namespace Moer::Render
