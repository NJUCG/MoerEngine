#include "rendergraph/RenderGraphCompilerInternal.h"

#include <algorithm>
#include <utility>

namespace Moer::Render {

using namespace RenderGraphCompilerDetail;

void RenderGraphCompiler::BuildTransientAliasPlan() {
    MOER_PROFILE_SCOPE("RenderGraph.Compiler.BuildTransientAliasPlan");
    MOER_RDG_PHASE("RenderGraph.Compiler.BuildTransientAliasPlan");
    using CompiledAccess = RenderGraph::CompiledAccess;

    struct Candidate {
        uint32                resource_index = RenderGraph::InvalidIndex;
        const CompiledAccess* first_access   = nullptr;
        const CompiledAccess* last_access    = nullptr;
        bool                  reusable       = false;
    };

    struct AliasSlot {
        uint32 id              = RenderGraph::InvalidIndex;
        uint32 tail_resource   = RenderGraph::InvalidIndex;
        uint32 available_after = RenderGraph::InvalidIndex;
    };

    const auto is_whole_range =
        [](const RenderGraph::ResourceDeclaration& resource,
           const RenderGraph::ResourceRange&       range) {
            if (RenderGraph::GetRangeKind(range) != resource.kind) {
                return false;
            }
            if (resource.kind == ResourceKind::Texture) {
                const auto& texture = std::get<RenderGraph::TextureRange>(range);
                return texture.aspects == resource.texture_desc.aspects && texture.mip_first == 0 &&
                       texture.mip_count == resource.texture_desc.mip_count && texture.layer_first == 0 &&
                       texture.layer_count == resource.texture_desc.layer_count;
            }
            if (resource.kind == ResourceKind::Buffer) {
                const auto& buffer = std::get<RenderGraph::BufferRange>(range);
                return buffer.offset == 0 && buffer.size == resource.buffer_desc.byte_size;
            }
            return false;
        };

    const auto descriptors_match = [&](uint32 lhs_index, uint32 rhs_index) {
        return TransientDescriptorsMatch(graph.resources[lhs_index], graph.resources[rhs_index]);
    };

    std::pmr::vector<Candidate> candidates{&scratch_memory};
    candidates.reserve(graph.resources.size());
    std::pmr::vector<const CompiledAccess*> accesses{&scratch_memory};
    for (uint32 resource_index = 0; resource_index < graph.resources.size();
         ++resource_index) {
        auto&       compiled_resource = graph.compiled_plan.resources[resource_index];
        const auto& resource          = graph.resources[resource_index];
        const bool  allocation_backed =
            !resource.imported &&
            (resource.transient_texture_desc.has_value() ||
             resource.transient_buffer_desc.has_value());
        if (!allocation_backed ||
            compiled_resource.first_use == RenderGraph::InvalidIndex) {
            continue;
        }

        Candidate candidate{.resource_index = resource_index};
        accesses.clear();
        for (const auto& access : graph.compiled_plan.accesses) {
            if (access.resource.resource_id == resource_index) {
                accesses.push_back(&access);
            }
        }

        const bool has_opaque_reference = HasOpaqueReference(graph.passes, resource_index);

        uint32   first_access_count = 0;
        uint32   last_access_count  = 0;
        bool     accesses_are_safe  = !accesses.empty();
        for (const auto* access : accesses) {
            const uint32 position = execution_position[access->pass.pass_id];
            if (position == compiled_resource.first_use) {
                candidate.first_access = access;
                ++first_access_count;
            }
            if (position == compiled_resource.last_use) {
                candidate.last_access = access;
                ++last_access_count;
            }
            accesses_are_safe &=
                position != RenderGraph::InvalidIndex &&
                access->domain.queue == RenderGraph::QueueRole::Graphics &&
                !RenderGraph::IsUnspecified(access->state) && !RenderGraph::IsUndefined(access->state) &&
                is_whole_range(resource, access->range);
        }

        candidate.reusable =
            !resource.exported && !has_opaque_reference && accesses_are_safe &&
            resource_cells[resource_index].size() == 1 &&
            first_access_count == 1 && last_access_count == 1 &&
            candidate.first_access != nullptr && candidate.last_access != nullptr &&
            candidate.first_access->mode == RenderGraph::AccessMode::Write;
        candidates.push_back(candidate);
    }

    std::sort(
        candidates.begin(),
        candidates.end(),
        [&](const Candidate& lhs, const Candidate& rhs) {
            const auto& lhs_resource =
                graph.compiled_plan.resources[lhs.resource_index];
            const auto& rhs_resource =
                graph.compiled_plan.resources[rhs.resource_index];
            return lhs_resource.first_use < rhs_resource.first_use ||
                   (lhs_resource.first_use == rhs_resource.first_use &&
                    lhs.resource_index < rhs.resource_index);
        }
    );

    uint32                      next_slot = 0;
    std::pmr::vector<AliasSlot> reusable_slots{&scratch_memory};
    for (const auto& candidate : candidates) {
        auto& compiled_resource =
            graph.compiled_plan.resources[candidate.resource_index];

        AliasSlot* selected_slot = nullptr;
        if (candidate.reusable) {
            for (auto& slot : reusable_slots) {
                if (slot.available_after >= compiled_resource.first_use ||
                    !descriptors_match(slot.tail_resource, candidate.resource_index)) {
                    continue;
                }
                if (selected_slot == nullptr ||
                    slot.available_after > selected_slot->available_after ||
                    (slot.available_after == selected_slot->available_after &&
                     slot.id < selected_slot->id)) {
                    selected_slot = &slot;
                }
            }
        }

        std::vector<RenderGraph::CompiledBarrierSource> alias_sources{};
        const AtomicCell* predecessor_cell = nullptr;
        const RenderGraph::CompiledBarrierSource* primary_source = nullptr;
        if (selected_slot != nullptr &&
            resource_cells[selected_slot->tail_resource].size() == 1) {
            predecessor_cell =
                &resource_cells[selected_slot->tail_resource].front();
            alias_sources.assign(predecessor_cell->readers.begin(), predecessor_cell->readers.end());
            if (predecessor_cell->last_writer_source.pass.IsValid() &&
                std::find(
                    alias_sources.begin(),
                    alias_sources.end(),
                    predecessor_cell->last_writer_source
                ) == alias_sources.end()) {
                alias_sources.push_back(
                    predecessor_cell->last_writer_source
                );
            }
            std::sort(
                alias_sources.begin(),
                alias_sources.end(),
                [&](const RenderGraph::CompiledBarrierSource& lhs,
                    const RenderGraph::CompiledBarrierSource& rhs) {
                    return execution_position[lhs.pass.pass_id] <
                           execution_position[rhs.pass.pass_id];
                }
            );
            alias_sources.erase(
                std::unique(alias_sources.begin(), alias_sources.end()),
                alias_sources.end()
            );
            if (!alias_sources.empty()) {
                primary_source = &alias_sources.back();
            }
        }

        RenderGraph::CompiledBarrier* alias_barrier       = nullptr;
        uint32                        alias_barrier_index =
            RenderGraph::InvalidIndex;
        if (selected_slot != nullptr && predecessor_cell != nullptr &&
            primary_source != nullptr &&
            execution_position[primary_source->pass.pass_id] <
                compiled_resource.first_use) {
            for (uint32 barrier_index = 0;
                 barrier_index < graph.compiled_plan.barriers.size();
                 ++barrier_index) {
                auto& barrier = graph.compiled_plan.barriers[barrier_index];
                if (barrier.resource.resource_id == candidate.resource_index &&
                    barrier.dst_pass == candidate.first_access->pass &&
                    barrier.range == candidate.first_access->range &&
                    !barrier.src_pass.IsValid() && barrier.sources.empty() &&
                    RenderGraph::IsUndefined(barrier.before_state) &&
                    barrier.after_state == candidate.first_access->state &&
                    barrier.after_access == candidate.first_access->mode &&
                    !barrier.import_boundary && !barrier.export_boundary) {
                    alias_barrier       = &barrier;
                    alias_barrier_index = barrier_index;
                    break;
                }
            }
        }

        if (selected_slot == nullptr || alias_barrier == nullptr ||
            predecessor_cell == nullptr || primary_source == nullptr) {
            compiled_resource.transient_slot = next_slot;
            if (candidate.reusable) {
                reusable_slots.push_back(AliasSlot{
                    .id              = next_slot,
                    .tail_resource   = candidate.resource_index,
                    .available_after = compiled_resource.last_use,
                });
            }
            ++next_slot;
            continue;
        }

        const auto predecessor_resource = selected_slot->tail_resource;
        alias_barrier->src_pass       = primary_source->pass;
        alias_barrier->before_state   = predecessor_cell->state;
        alias_barrier->before_access  = primary_source->access;
        alias_barrier->src_domain     = primary_source->domain;
        alias_barrier->state_transition =
            !StatesCompatible(predecessor_cell->state, candidate.first_access->state);
        alias_barrier->memory_dependency         = true;
        alias_barrier->execution_dependency      = true;
        alias_barrier->queue_dependency          = false;
        alias_barrier->queue_ownership           = false;
        alias_barrier->discard_previous_contents = false;
        alias_barrier->source_state_unknown      = false;
        alias_barrier->transient_alias           = true;
        alias_barrier->sources                    = alias_sources;

        compiled_resource.transient_slot = selected_slot->id;
        graph.compiled_plan.alias_boundaries.push_back(
            RenderGraph::CompiledAliasBoundary{
                .transient_slot       = selected_slot->id,
                .predecessor_resource = RenderGraph::ResourceHandle{
                    predecessor_resource, graph.graph_id
                },
                .successor_resource = RenderGraph::ResourceHandle{
                    candidate.resource_index, graph.graph_id
                },
                .primary_src_pass = primary_source->pass,
                .source_frontier = [&] {
                    std::vector<RenderGraph::PassHandle> result{};
                    result.reserve(alias_sources.size());
                    for (const auto& source : alias_sources) {
                        result.push_back(source.pass);
                    }
                    return result;
                }(),
                .dst_pass      = candidate.first_access->pass,
                .barrier_index = alias_barrier_index,
            }
        );
        for (const auto& source : alias_sources) {
            assert(
                execution_position[source.pass.pass_id] <
                compiled_resource.first_use
            );
            AddEdge(
                source.pass.pass_id,
                candidate.first_access->pass.pass_id,
                [&] {
                    return RenderGraph::CompiledEdgeReason{
                        .kind = RenderGraph::EdgeReasonKind::TransientAlias,
                        .resource = RenderGraph::ResourceHandle{
                            candidate.resource_index, graph.graph_id
                        },
                        .range          = candidate.first_access->range,
                        .input_version  = candidate.first_access->input_version,
                        .output_version = candidate.first_access->output_version,
                    };
                }
            );
        }

        selected_slot->tail_resource   = candidate.resource_index;
        selected_slot->available_after = compiled_resource.last_use;
    }

    // Alias edges are added after the semantic topological audit. They always
    // point forward in the immutable execution order, so the existing order
    // remains valid; restore canonical edge/reason order for all consumers.
    if (!graph.compiled_plan.alias_boundaries.empty()) {
        SortEdges();
    }
}

bool RenderGraphCompiler::ValidateTransientAliasPlan() {
    MOER_PROFILE_SCOPE("RenderGraph.Compiler.ValidateTransientAliasPlan");
    MOER_RDG_PHASE("RenderGraph.Compiler.ValidateTransientAliasPlan");
    const auto& plan = graph.compiled_plan;
    if (plan.resources.size() != graph.resources.size()) {
        return Fail("transient alias plan has an incomplete resource table");
    }

    const auto descriptors_match = [&](uint32 lhs_index, uint32 rhs_index) {
        return TransientDescriptorsMatch(graph.resources[lhs_index], graph.resources[rhs_index]);
    };

    const auto has_dependency_edge =
        [&](RenderGraph::PassHandle source,
            RenderGraph::PassHandle destination) {
            const auto outgoing = OutgoingEdges(plan.edges, source.pass_id);
            return std::any_of(
                outgoing.begin(),
                outgoing.end(),
                [&](const RenderGraph::CompiledEdge& edge) {
                    return edge.src == source && edge.dst == destination;
                }
            );
        };

    // Semantic edges were validated when selecting execution_order. Every new
    // alias edge is checked against that same rank through its frontier below.
    // With no alias boundaries every owner count is zero; do not allocate a
    // barrier-sized table to represent that constant. Still reject orphan barriers.
    std::pmr::vector<uint32> alias_barrier_owners(
        plan.alias_boundaries.empty() ? 0 : plan.barriers.size(), 0, &scratch_memory
    );
    for (const auto& alias : plan.alias_boundaries) {
        if (!graph.IsValidResource(alias.predecessor_resource) ||
            !graph.IsValidResource(alias.successor_resource) ||
            !graph.IsValidPass(alias.primary_src_pass) ||
            !graph.IsValidPass(alias.dst_pass) ||
            alias.barrier_index >= plan.barriers.size() ||
            alias.source_frontier.empty()) {
            return Fail("transient alias boundary contains an invalid handle or index");
        }

        const uint32 predecessor_index       = alias.predecessor_resource.resource_id;
        const uint32 successor_index         = alias.successor_resource.resource_id;
        const auto& predecessor = plan.resources[predecessor_index];
        const auto& successor   = plan.resources[successor_index];
        const auto& predecessor_declaration = graph.resources[predecessor_index];
        const auto& successor_declaration   = graph.resources[successor_index];
        if (predecessor.transient_slot == RenderGraph::InvalidIndex ||
            predecessor.transient_slot != alias.transient_slot ||
            successor.transient_slot != alias.transient_slot ||
            predecessor.first_use == RenderGraph::InvalidIndex ||
            predecessor.last_use == RenderGraph::InvalidIndex ||
            successor.first_use == RenderGraph::InvalidIndex ||
            successor.last_use == RenderGraph::InvalidIndex ||
            predecessor.last_use >= successor.first_use ||
            predecessor_declaration.imported ||
            successor_declaration.imported ||
            predecessor_declaration.exported ||
            successor_declaration.exported ||
            !descriptors_match(predecessor_index, successor_index)) {
            return Fail("transient alias boundary violates slot or lifetime compatibility");
        }

        const auto& barrier = plan.barriers[alias.barrier_index];
        ++alias_barrier_owners[alias.barrier_index];
        if (!barrier.transient_alias ||
            barrier.resource != alias.successor_resource ||
            barrier.src_pass != alias.primary_src_pass ||
            barrier.dst_pass != alias.dst_pass ||
            !barrier.memory_dependency || !barrier.execution_dependency ||
            barrier.queue_dependency || barrier.queue_ownership ||
            barrier.discard_previous_contents || barrier.import_boundary ||
            barrier.export_boundary || barrier.source_state_unknown ||
            barrier.sources.size() != alias.source_frontier.size()) {
            return Fail("transient alias boundary and barrier metadata disagree");
        }

        for (uint32 source_index = 0;
             source_index < alias.source_frontier.size();
             ++source_index) {
            const auto source = alias.source_frontier[source_index];
            if (!graph.IsValidPass(source) ||
                barrier.sources[source_index].pass != source ||
                execution_position[source.pass_id] ==
                    RenderGraph::InvalidIndex ||
                execution_position[alias.dst_pass.pass_id] ==
                    RenderGraph::InvalidIndex ||
                execution_position[source.pass_id] >=
                    execution_position[alias.dst_pass.pass_id] ||
                !has_dependency_edge(source, alias.dst_pass)) {
                return Fail(
                    "transient alias source frontier is not fully ordered before its successor"
                );
            }
        }
        if (alias.source_frontier.back() != alias.primary_src_pass) {
            return Fail("transient alias primary source is not the latest frontier source");
        }
    }

    for (uint32 barrier_index = 0; barrier_index < plan.barriers.size();
         ++barrier_index) {
        const uint32 owner_count = alias_barrier_owners.empty() ? 0 : alias_barrier_owners[barrier_index];
        if ((plan.barriers[barrier_index].transient_alias && owner_count != 1) ||
            (!plan.barriers[barrier_index].transient_alias && owner_count != 0)) {
            return Fail(
                "transient alias barrier does not have exactly one boundary owner"
            );
        }
    }

    uint32   max_slot = 0;
    bool     has_slot = false;
    for (const auto& resource : plan.resources) {
        if (resource.transient_slot != RenderGraph::InvalidIndex) {
            max_slot = std::max(max_slot, resource.transient_slot);
            has_slot = true;
        }
    }
    std::pmr::vector<uint32> occupants{&scratch_memory};
    for (uint32 slot = 0; has_slot && slot <= max_slot; ++slot) {
        occupants.clear();
        for (uint32 resource_index = 0; resource_index < plan.resources.size();
             ++resource_index) {
            if (plan.resources[resource_index].transient_slot == slot) {
                occupants.push_back(resource_index);
            }
        }
        if (occupants.empty()) {
            continue;
        }
        std::sort(
            occupants.begin(),
            occupants.end(),
            [&](uint32 lhs, uint32 rhs) {
                const auto& lhs_resource = plan.resources[lhs];
                const auto& rhs_resource = plan.resources[rhs];
                return lhs_resource.first_use < rhs_resource.first_use ||
                       (lhs_resource.first_use == rhs_resource.first_use &&
                        lhs < rhs);
            }
        );
        for (uint32 index = 0; index < occupants.size(); ++index) {
            const auto resource_index = occupants[index];
            const auto& resource      = plan.resources[resource_index];
            if (resource.first_use == RenderGraph::InvalidIndex ||
                resource.last_use == RenderGraph::InvalidIndex ||
                graph.resources[resource_index].imported) {
                return Fail("transient slot contains an inactive or imported resource");
            }
            if (index == 0) {
                continue;
            }
            const uint32 predecessor_index = occupants[index - 1];
            const auto& predecessor = plan.resources[predecessor_index];
            if (predecessor.last_use >= resource.first_use ||
                !descriptors_match(predecessor_index, resource_index)) {
                return Fail(
                    "transient slot occupants overlap or have incompatible descriptors"
                );
            }
            const bool has_boundary = std::any_of(
                plan.alias_boundaries.begin(),
                plan.alias_boundaries.end(),
                [&](const RenderGraph::CompiledAliasBoundary& alias) {
                    return alias.transient_slot == slot &&
                           alias.predecessor_resource.resource_id ==
                               predecessor_index &&
                           alias.successor_resource.resource_id == resource_index;
                }
            );
            if (!has_boundary) {
                return Fail(
                    "adjacent transient slot occupants lack an alias boundary"
                );
            }
        }
    }

    return true;
}


} // namespace Moer::Render
