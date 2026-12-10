#include "rendergraph/RenderGraphCompilerInternal.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <sstream>
#include <utility>

namespace Moer::Render {

using namespace RenderGraphCompilerDetail;

namespace {

[[nodiscard]] bool TextureAccessSupports(RenderGraph::TextureAccessType type, RenderGraph::AccessMode mode) {
    using Type = RenderGraph::TextureAccessType;
    using Mode = RenderGraph::AccessMode;
    if (mode == Mode::Unknown || type == Type::Unspecified) {
        return true;
    }
    switch (type) {
        case Type::TransferSource:
        case Type::Sampled:
            return mode == Mode::Read;
        case Type::TransferDestination:
            return mode == Mode::Write;
        case Type::ColorAttachment:
            return mode == Mode::Write || mode == Mode::ReadWrite;
        case Type::Storage:
        case Type::DepthStencilAttachment:
            return mode == Mode::Read || mode == Mode::Write || mode == Mode::ReadWrite;
        case Type::Unspecified:
            return true;
    }
    return false;
}

[[nodiscard]] bool TextureAccessSupportsAspects(RenderGraph::TextureAccessType type, TextureAspect aspects) {
    using Type             = RenderGraph::TextureAccessType;
    const uint8 selected   = AspectMask(aspects);
    switch (type) {
        case Type::ColorAttachment:
        case Type::Storage:
            return selected == AspectMask(TextureAspect::Color);
        case Type::DepthStencilAttachment: {
            const uint8 depth_stencil = AspectMask(TextureAspect::Depth) | AspectMask(TextureAspect::Stencil);
            return selected != 0 && (selected & depth_stencil) == selected;
        }
        default:
            return true;
    }
}

[[nodiscard]] bool BufferAccessSupports(RenderGraph::BufferAccessType type, RenderGraph::AccessMode mode) {
    using Type = RenderGraph::BufferAccessType;
    using Mode = RenderGraph::AccessMode;
    if (mode == Mode::Unknown || type == Type::Unspecified) {
        return true;
    }
    switch (type) {
        case Type::TransferSource:
        case Type::VertexBuffer:
        case Type::IndexBuffer:
        case Type::IndirectArgument:
        case Type::ShaderRead:
        case Type::AccelerationStructureBuildInput:
        case Type::AccelerationStructureRead:
            return mode == Mode::Read;
        case Type::TransferDestination:
        case Type::AccelerationStructureWrite:
            return mode == Mode::Write;
        case Type::Storage:
            return mode == Mode::Read || mode == Mode::Write || mode == Mode::ReadWrite;
        case Type::Unspecified:
            return true;
    }
    return false;
}

[[nodiscard]] bool BoundarySupportsAccess(const RenderGraph::ResourceState& state, RenderGraph::AccessMode mode) {
    if (const auto* texture = std::get_if<RenderGraph::TextureAccessType>(&state)) {
        return TextureAccessSupports(*texture, mode);
    }
    if (const auto* buffer = std::get_if<RenderGraph::BufferAccessType>(&state)) {
        return BufferAccessSupports(*buffer, mode);
    }
    if (RenderGraph::IsUndefined(state)) {
        return mode == RenderGraph::AccessMode::None;
    }
    return false;
}

[[nodiscard]] bool TextureBoundarySupportsAspects(const RenderGraph::ResourceState& state, TextureAspect aspects) {
    if (const auto* type = std::get_if<RenderGraph::TextureAccessType>(&state)) {
        return TextureAccessSupportsAspects(*type, aspects);
    }
    return RenderGraph::IsUndefined(state);
}

} // namespace

bool RenderGraphCompiler::Compile() {
    MOER_PROFILE_SCOPE("RenderGraph.Compiler.Compile");
    MOER_RDG_PHASE("RenderGraph.Compiler.Compile");
    graph.compiled = false;
    graph.compile_error.clear();
    graph.compiled_plan.Clear();
    if (diagnostics == RenderGraph::DependencyDiagnostics::Enabled) {
        graph.compiled_plan.dependency_reasons.emplace();
    }
    edge_keys.clear();

    if (!graph.declaration_errors.empty()) {
        return Fail(graph.declaration_errors.front());
    }
    if (graph.passes.empty()) {
        return Fail("graph contains no passes");
    }

    normalized_accesses.clear();
    normalized_accesses.resize(graph.passes.size());
    normalized_initial_states.clear();
    normalized_initial_states.resize(graph.resources.size());
    normalized_final_states.clear();
    normalized_final_states.resize(graph.resources.size());
    resource_cells.clear();
    resource_cells.resize(graph.resources.size());
    resource_version_counts.assign(graph.resources.size(), 0);
    resource_ever_written.assign(graph.resources.size(), false);

    if (!ValidateQueueTopology() || !NormalizeDeclarations() || !BuildAtomicCells() ||
        !BuildSemanticDependencies() || !BuildFinalBarriers() || !BuildExecutionOrder()) {
        return false;
    }

    AuditStatePlanCompleteness();
    BuildLifetimes();
    BuildTransientAliasPlan();
    if (!ValidateTransientAliasPlan()) {
        return false;
    }
    BuildQueuePlan();
    BuildFrontendRecordUnits();
    BuildFrontendDispatchGroups();
    graph.compiled = true;
    return true;
}

bool RenderGraphCompiler::ValidateQueueTopology() {
    MOER_PROFILE_SCOPE("RenderGraph.Compiler.ValidateQueueTopology");
    MOER_RDG_PHASE("RenderGraph.Compiler.ValidateQueueTopology");
    const std::array expected_roles{
        RenderGraph::QueueRole::Graphics,
        RenderGraph::QueueRole::Compute,
        RenderGraph::QueueRole::Copy,
    };
    std::array<RenderGraph::QueueBinding, 3> bindings{};
    for (uint32 index = 0; index < expected_roles.size(); ++index) {
        bindings[index] = graph.queue_topology.Resolve(expected_roles[index]);
        if (bindings[index].role != expected_roles[index]) {
            return Fail("queue topology contains a binding with the wrong logical role");
        }
    }
    for (uint32 lhs = 0; lhs < bindings.size(); ++lhs) {
        for (uint32 rhs = lhs + 1; rhs < bindings.size(); ++rhs) {
            if (bindings[lhs].native_queue_id == bindings[rhs].native_queue_id &&
                bindings[lhs].family_id != bindings[rhs].family_id) {
                return Fail("one native queue id cannot belong to multiple queue families");
            }
        }
    }
    return true;
}

bool RenderGraphCompiler::NormalizeDeclarations() {
    MOER_PROFILE_SCOPE("RenderGraph.Compiler.NormalizeDeclarations");
    MOER_RDG_PHASE("RenderGraph.Compiler.NormalizeDeclarations");
    for (uint32 pass_index = 0; pass_index < graph.passes.size(); ++pass_index) {
        if (!ValidateExecutionDomain(pass_index)) {
            return false;
        }
        const auto& pass = graph.passes[pass_index];
        normalized_accesses[pass_index].reserve(pass.accesses.size());
        if (!pass.record) {
            return Fail("pass '" + pass.name + "' has no record callback");
        }
        if (pass.record_policy != RenderGraph::PassRecordPolicy::Serial &&
            pass.record_policy != RenderGraph::PassRecordPolicy::ParallelAllowed) {
            return Fail("pass '" + pass.name + "' has an invalid recording policy");
        }
        for (const auto reference : pass.references) {
            if (!graph.IsValidResource(reference)) {
                return Fail("pass '" + pass.name + "' has an invalid resource identity reference");
            }
        }
        for (const auto& access : pass.accesses) {
            if (!graph.IsValidResource(access.resource)) {
                return Fail("pass '" + pass.name + "' references an invalid resource");
            }
            const auto&   resource = graph.resources[access.resource.resource_id];
            ResourceRange normalized{};
            if (!NormalizeRange(resource, access.range, normalized) ||
                !ValidateAccessState(
                    pass_index,
                    resource,
                    normalized,
                    access.mode,
                    access.state,
                    access.explicit_state
                )) {
                return false;
            }
            normalized_accesses[pass_index].push_back(
                NormalizedAccess{
                    access.resource,
                    access.mode,
                    normalized,
                    access.state,
                    access.explicit_state
                }
            );
        }
    }

    for (uint32 resource_index = 0; resource_index < graph.resources.size(); ++resource_index) {
        const auto& resource = graph.resources[resource_index];
        auto normalize_states = [&](
                                    const std::vector<RenderGraph::StateDeclaration>& declarations,
                                    std::pmr::vector<NormalizedStateDeclaration>&     normalized_states,
                                    bool                                              initial
                                ) -> bool {
            normalized_states.reserve(declarations.size());
            for (const auto& declaration : declarations) {
                if (RenderGraph::IsUnspecified(declaration.state)) {
                    return Fail("boundary state cannot be unspecified on resource '" + resource.name + "'");
                }
                if (declaration.queue == RenderGraph::QueueRole::None &&
                    !RenderGraph::IsUndefined(declaration.state)) {
                    return Fail("a known boundary state requires an owner queue on resource '" + resource.name + "'");
                }
                if (!initial && RenderGraph::IsUndefined(declaration.state)) {
                    return Fail("an exported resource cannot require the undefined state: " + resource.name);
                }
                if (initial && !RenderGraph::IsUndefined(declaration.state) &&
                    declaration.boundary_access == RenderGraph::AccessMode::None) {
                    return Fail("a known imported state must describe its previous access on resource '" +
                                resource.name + "'");
                }
                if (initial && RenderGraph::IsUndefined(declaration.state) &&
                    declaration.boundary_access != RenderGraph::AccessMode::None) {
                    return Fail("an undefined imported state must have no previous access on resource '" +
                                resource.name + "'");
                }
                if (declaration.boundary_access != RenderGraph::AccessMode::None) {
                    const bool supported = BoundarySupportsAccess(declaration.state, declaration.boundary_access);
                    if (!supported) {
                        return Fail("boundary access is incompatible with the state on resource '" +
                                    resource.name + "'");
                    }
                }
                ResourceRange normalized{};
                if (!NormalizeRange(resource, declaration.range, normalized)) {
                    return false;
                }
                if (resource.kind == ResourceKind::Texture &&
                    !TextureBoundarySupportsAspects(
                        declaration.state, std::get<RenderGraph::TextureRange>(normalized).aspects
                    )) {
                    return Fail(
                        "boundary texture state is incompatible with the selected aspects on resource '" +
                        resource.name + "'"
                    );
                }
                normalized_states.push_back(
                    NormalizedStateDeclaration{
                        normalized,
                        declaration.state,
                        declaration.queue,
                        declaration.boundary_access
                    }
                );
            }
            return true;
        };
        if (!normalize_states(
                resource.initial_states, normalized_initial_states[resource_index], true
            ) ||
            !normalize_states(resource.final_states, normalized_final_states[resource_index], false)) {
            return false;
        }
    }
    return true;
}

bool RenderGraphCompiler::NormalizeRange(
    const RenderGraph::ResourceDeclaration& resource,
    const ResourceRange&                    requested,
    ResourceRange&                          normalized
) {
    if (RenderGraph::GetRangeKind(requested) != resource.kind) {
        return Fail("resource range kind does not match resource '" + resource.name + "'");
    }

    normalized = requested;
    switch (resource.kind) {
        case ResourceKind::Texture: {
            const auto&   desc          = resource.texture_desc;
            const uint8   desc_aspects  = AspectMask(desc.aspects);
            const uint8   known_aspects = AspectMask(TextureAspect::All);
            if (desc.mip_count == 0 || desc.layer_count == 0 || desc_aspects == 0 ||
                (desc_aspects & known_aspects) != desc_aspects) {
                return Fail("texture resource has an invalid descriptor: " + resource.name);
            }

            auto& range = std::get<RenderGraph::TextureRange>(normalized);
            if (range.aspects == TextureAspect::All) {
                range.aspects = desc.aspects;
            }
            const uint8 requested_aspects = AspectMask(range.aspects);
            const uint8 available_aspects = AspectMask(desc.aspects);
            if (requested_aspects == 0 || (requested_aspects & available_aspects) != requested_aspects) {
                return Fail("texture range requests unavailable aspects on resource '" + resource.name + "'");
            }
            if (range.mip_first >= desc.mip_count) {
                return Fail("texture range starts beyond the mip count on resource '" + resource.name + "'");
            }
            if (range.mip_count == RenderGraph::RemainingTextureRange) {
                range.mip_count = desc.mip_count - range.mip_first;
            }
            if (range.mip_count == 0 || range.mip_count > desc.mip_count - range.mip_first) {
                return Fail("texture range exceeds the mip count on resource '" + resource.name + "'");
            }
            if (range.layer_first >= desc.layer_count) {
                return Fail(
                    "texture range starts beyond the layer count on resource '" + resource.name + "'"
                );
            }
            if (range.layer_count == RenderGraph::RemainingTextureRange) {
                range.layer_count = desc.layer_count - range.layer_first;
            }
            if (range.layer_count == 0 || range.layer_count > desc.layer_count - range.layer_first) {
                return Fail("texture range exceeds the layer count on resource '" + resource.name + "'");
            }
            break;
        }
        case ResourceKind::Buffer: {
            auto& range = std::get<RenderGraph::BufferRange>(normalized);
            if (resource.buffer_desc.byte_size == 0) {
                if (range.offset != 0 || range.size != RenderGraph::RemainingBufferRange) {
                    return Fail("an explicitly ranged buffer requires a known byte size: " + resource.name);
                }
                break;
            }
            if (range.offset >= resource.buffer_desc.byte_size) {
                return Fail("buffer range starts beyond the resource size on '" + resource.name + "'");
            }
            if (range.size == RenderGraph::RemainingBufferRange) {
                range.size = resource.buffer_desc.byte_size - range.offset;
            }
            if (range.size == 0 || range.size > resource.buffer_desc.byte_size - range.offset) {
                return Fail("buffer range exceeds the resource size on '" + resource.name + "'");
            }
            break;
        }
        case ResourceKind::Token:
            normalized = std::monostate{};
            break;
    }
    return true;
}

bool RenderGraphCompiler::ValidateExecutionDomain(uint32 pass_index) {
    const auto& pass   = graph.passes[pass_index];
    const auto  queue  = pass.domain.queue;
    const auto  work   = pass.domain.work;
    if (queue == RenderGraph::QueueRole::None || work == RenderGraph::GpuWorkType::None) {
        return Fail("pass '" + pass.name + "' has an incomplete execution domain");
    }
    if (!graph.queue_topology.Resolve(queue).available) {
        return Fail(
            "pass '" + pass.name + "' targets an unavailable logical queue"
        );
    }
    if (queue == RenderGraph::QueueRole::Copy && work != RenderGraph::GpuWorkType::Transfer) {
        return Fail("copy queue pass '" + pass.name + "' must declare Transfer work");
    }
    if (work == RenderGraph::GpuWorkType::Graphics &&
        queue != RenderGraph::QueueRole::Graphics) {
        return Fail("graphics pass '" + pass.name + "' must use the graphics queue");
    }
    if (work == RenderGraph::GpuWorkType::RayTracing &&
        queue == RenderGraph::QueueRole::Copy) {
        return Fail("ray tracing pass '" + pass.name + "' cannot use the copy queue");
    }
    return true;
}

bool RenderGraphCompiler::ValidateAccessState(
    uint32                                  pass_index,
    const RenderGraph::ResourceDeclaration& resource,
    const RenderGraph::ResourceRange&       range,
    RenderGraph::AccessMode                 mode,
    const RenderGraph::ResourceState&       state,
    bool                                    explicit_state
) {
    if (resource.kind == ResourceKind::Token) {
        return true;
    }
    if (!explicit_state || RenderGraph::IsUnspecified(state)) {
        if (explicit_state) {
            return Fail("pass '" + graph.passes[pass_index].name + "' explicitly requested the unspecified state");
        }
        return true;
    }

    const auto& pass = graph.passes[pass_index];
    bool        supported = false;
    bool        transfer_state = false;
    if (resource.kind == ResourceKind::Texture) {
        const auto texture = std::get<RenderGraph::TextureAccessType>(state);
        supported          = TextureAccessSupports(texture, mode);
        transfer_state     = texture == RenderGraph::TextureAccessType::TransferSource ||
                         texture == RenderGraph::TextureAccessType::TransferDestination;
        const bool attachment_state = texture == RenderGraph::TextureAccessType::ColorAttachment ||
                                      texture == RenderGraph::TextureAccessType::DepthStencilAttachment;
        if (attachment_state && pass.domain.work != RenderGraph::GpuWorkType::Graphics) {
            return Fail("attachment state requires Graphics work in pass '" + pass.name + "'");
        }
        if (!TextureAccessSupportsAspects(texture, std::get<RenderGraph::TextureRange>(range).aspects)) {
            return Fail(
                "texture state is incompatible with the selected aspects in pass '" + pass.name + "'"
            );
        }
    } else {
        const auto buffer = std::get<RenderGraph::BufferAccessType>(state);
        supported         = BufferAccessSupports(buffer, mode);
        transfer_state    = buffer == RenderGraph::BufferAccessType::TransferSource ||
                         buffer == RenderGraph::BufferAccessType::TransferDestination;
        const bool graphics_input = buffer == RenderGraph::BufferAccessType::VertexBuffer ||
                                    buffer == RenderGraph::BufferAccessType::IndexBuffer;
        if (graphics_input && pass.domain.work != RenderGraph::GpuWorkType::Graphics) {
            return Fail("vertex/index state requires Graphics work in pass '" + pass.name + "'");
        }
    }
    if (!supported) {
        return Fail("access mode is incompatible with the explicit resource state in pass '" +
                    pass.name + "'");
    }
    if ((pass.domain.queue == RenderGraph::QueueRole::Copy ||
         pass.domain.work == RenderGraph::GpuWorkType::Transfer) &&
        !transfer_state) {
        return Fail("Transfer work or a copy queue requires a transfer state in pass '" + pass.name + "'");
    }
    return true;
}

bool RenderGraphCompiler::BuildAtomicCells() {
    MOER_PROFILE_SCOPE("RenderGraph.Compiler.BuildAtomicCells");
    MOER_RDG_PHASE("RenderGraph.Compiler.BuildAtomicCells");
    static constexpr std::array<TextureAspect, 3> texture_aspects{
        TextureAspect::Color, TextureAspect::Depth, TextureAspect::Stencil
    };

    std::pmr::vector<std::pmr::vector<const ResourceRange*>> ranges_by_resource{&scratch_memory};
    ranges_by_resource.resize(graph.resources.size());
    for (const auto& accesses : normalized_accesses) {
        for (const auto& access : accesses) {
            ranges_by_resource[access.resource.resource_id].push_back(&access.range);
        }
    }

    // Endpoints are temporary; reuse their capacity across resources.
    std::pmr::vector<uint32> mip_boundaries{&scratch_memory};
    std::pmr::vector<uint32> layer_boundaries{&scratch_memory};
    std::pmr::vector<uint64> boundaries{&scratch_memory};
    for (uint32 resource_index = 0; resource_index < graph.resources.size(); ++resource_index) {
        const auto& resource = graph.resources[resource_index];
        auto&       cells    = resource_cells[resource_index];

        if (resource.kind == ResourceKind::Texture) {
            mip_boundaries.assign({0, resource.texture_desc.mip_count});
            layer_boundaries.assign({0, resource.texture_desc.layer_count});
            auto add_texture_boundaries = [&](const ResourceRange& range) {
                const auto& texture = std::get<RenderGraph::TextureRange>(range);
                if (texture.mip_first != 0) {
                    mip_boundaries.push_back(texture.mip_first);
                }
                if (texture.mip_first + texture.mip_count != resource.texture_desc.mip_count) {
                    mip_boundaries.push_back(texture.mip_first + texture.mip_count);
                }
                if (texture.layer_first != 0) {
                    layer_boundaries.push_back(texture.layer_first);
                }
                if (texture.layer_first + texture.layer_count != resource.texture_desc.layer_count) {
                    layer_boundaries.push_back(texture.layer_first + texture.layer_count);
                }
            };
            for (const auto* range : ranges_by_resource[resource_index]) {
                add_texture_boundaries(*range);
            }
            for (const auto& state : normalized_initial_states[resource_index]) {
                add_texture_boundaries(state.range);
            }
            for (const auto& state : normalized_final_states[resource_index]) {
                add_texture_boundaries(state.range);
            }
            SortUnique(mip_boundaries);
            SortUnique(layer_boundaries);

            const size_t mip_intervals   = mip_boundaries.size() - 1;
            const size_t layer_intervals = layer_boundaries.size() - 1;
            const size_t aspect_count    = std::popcount(AspectMask(resource.texture_desc.aspects));
            // Valid descriptors and unique endpoints make every factor nonzero.
            // Reserve the exact grid once; arena storage from growth cannot be reclaimed early.
            if (mip_intervals > cells.max_size() / layer_intervals ||
                mip_intervals * layer_intervals > cells.max_size() / aspect_count) {
                return Fail("texture compiler interval count exceeds container capacity: " + resource.name);
            }
            cells.reserve(mip_intervals * layer_intervals * aspect_count);

            for (TextureAspect aspect : texture_aspects) {
                if (!HasAspect(resource.texture_desc.aspects, aspect)) {
                    continue;
                }
                for (uint32 mip_index = 0; mip_index + 1 < mip_boundaries.size(); ++mip_index) {
                    for (uint32 layer_index = 0; layer_index + 1 < layer_boundaries.size(); ++layer_index) {
                        const uint32 mip_first   = mip_boundaries[mip_index];
                        const uint32 mip_end     = mip_boundaries[mip_index + 1];
                        const uint32 layer_first = layer_boundaries[layer_index];
                        const uint32 layer_end   = layer_boundaries[layer_index + 1];
                        if (mip_first == mip_end || layer_first == layer_end) {
                            continue;
                        }
                        AtomicCell cell{&scratch_memory};
                        cell.range       = RenderGraph::TextureRange{
                            .aspects     = aspect,
                            .mip_first   = mip_first,
                            .mip_count   = mip_end - mip_first,
                            .layer_first = layer_first,
                            .layer_count = layer_end - layer_first
                        };
                        cell.initialized = resource.imported;
                        cell.version     = resource.imported ? 0 : RenderGraph::InvalidVersion;
                        cell.state       = resource.imported ? RenderGraph::ResourceState{RenderGraph::TextureAccessType::Unspecified} :
                                                               RenderGraph::ResourceState{RenderGraph::TextureBoundary::Undefined};
                        cell.state_known = !resource.imported;
                        cells.push_back(std::move(cell));
                    }
                }
            }
        } else if (resource.kind == ResourceKind::Buffer && resource.buffer_desc.byte_size != 0) {
            boundaries.assign({0, resource.buffer_desc.byte_size});
            auto add_buffer_boundaries = [&](const ResourceRange& range) {
                const auto& buffer = std::get<RenderGraph::BufferRange>(range);
                if (buffer.offset != 0) {
                    boundaries.push_back(buffer.offset);
                }
                if (buffer.offset + buffer.size != resource.buffer_desc.byte_size) {
                    boundaries.push_back(buffer.offset + buffer.size);
                }
            };
            for (const auto* range : ranges_by_resource[resource_index]) {
                add_buffer_boundaries(*range);
            }
            for (const auto& state : normalized_initial_states[resource_index]) {
                add_buffer_boundaries(state.range);
            }
            for (const auto& state : normalized_final_states[resource_index]) {
                add_buffer_boundaries(state.range);
            }
            SortUnique(boundaries);
            cells.reserve(boundaries.size() - 1);
            for (uint32 index = 0; index + 1 < boundaries.size(); ++index) {
                if (boundaries[index] == boundaries[index + 1]) {
                    continue;
                }
                AtomicCell cell{&scratch_memory};
                cell.range       = RenderGraph::BufferRange{
                    .offset = boundaries[index], .size = boundaries[index + 1] - boundaries[index]
                };
                cell.initialized = resource.imported;
                cell.version     = resource.imported ? 0 : RenderGraph::InvalidVersion;
                cell.state       = resource.imported ? RenderGraph::ResourceState{RenderGraph::BufferAccessType::Unspecified} :
                                                       RenderGraph::ResourceState{RenderGraph::BufferBoundary::Undefined};
                cell.state_known = !resource.imported;
                cells.push_back(std::move(cell));
            }
        } else {
            AtomicCell cell{&scratch_memory};
            cell.range       = RenderGraph::WholeResourceRange(resource.kind);
            cell.initialized = resource.imported;
            cell.version     = resource.imported ? 0 : RenderGraph::InvalidVersion;
            if (resource.kind == ResourceKind::Buffer) {
                cell.state = resource.imported ? RenderGraph::ResourceState{RenderGraph::BufferAccessType::Unspecified} :
                                                 RenderGraph::ResourceState{RenderGraph::BufferBoundary::Undefined};
            } else {
                cell.state = RenderGraph::ResourceState{};
            }
            cell.state_known = resource.kind == ResourceKind::Token || !resource.imported;
            cells.push_back(std::move(cell));
        }

        if (cells.empty()) {
            return Fail("resource produced no compiler intervals: " + resource.name);
        }

        for (const auto& initial : normalized_initial_states[resource_index]) {
            bool matched = false;
            for (auto& cell : cells) {
                if (!RangesOverlap(initial.range, cell.range)) {
                    continue;
                }
                matched = true;
                if (cell.has_explicit_initial_state &&
                    (cell.state != initial.state || cell.last_domain.queue != initial.queue ||
                     cell.last_mode != initial.boundary_access)) {
                    return Fail("overlapping initial states conflict on resource '" + resource.name + "'");
                }
                cell.state                       = initial.state;
                cell.state_known                 = true;
                cell.initialized                 = !RenderGraph::IsUndefined(initial.state);
                if (!cell.initialized) {
                    cell.version = RenderGraph::InvalidVersion;
                }
                cell.last_domain                 = RenderGraph::ExecutionDomain{
                    initial.queue, RenderGraph::GpuWorkType::None
                };
                cell.last_mode                    = initial.boundary_access;
                cell.has_explicit_initial_state  = true;
            }
            if (!matched) {
                return Fail("initial state did not map to a compiler interval on resource '" +
                            resource.name + "'");
            }
        }
    }
    return true;
}

bool RenderGraphCompiler::BuildSemanticDependencies() {
    MOER_PROFILE_SCOPE("RenderGraph.Compiler.BuildSemanticDependencies");
    MOER_RDG_PHASE("RenderGraph.Compiler.BuildSemanticDependencies");
    // Reuse cell storage across passes, and visit only resources that the
    // current pass accesses. Unused resources have no per-pass state to merge.
    std::pmr::vector<std::pmr::vector<CellUsage>> usages{&scratch_memory};
    usages.resize(graph.resources.size());
    std::pmr::vector<uint32> accessed_resources{&scratch_memory};
    for (uint32 pass_index = 0; pass_index < graph.passes.size(); ++pass_index) {
        const auto& pass = graph.passes[pass_index];
        for (const auto dependency : pass.explicit_dependencies) {
            if (!graph.IsValidPass(dependency)) {
                return Fail("pass '" + pass.name + "' has an invalid explicit dependency");
            }
            AddEdge(
                dependency.pass_id,
                pass_index,
                [&] { return RenderGraph::CompiledEdgeReason{.kind = RenderGraph::EdgeReasonKind::Explicit}; }
            );
        }

        accessed_resources.clear();
        for (const auto& access : normalized_accesses[pass_index]) {
            auto&       resource_usages = usages[access.resource.resource_id];
            const auto& cells           = resource_cells[access.resource.resource_id];
            if (resource_usages.empty()) {
                resource_usages.resize(cells.size());
                accessed_resources.push_back(access.resource.resource_id);
            }
            bool        matched         = false;
            for (uint32 cell_index = 0; cell_index < cells.size(); ++cell_index) {
                MOER_RDG_COUNT(CellTests, 1);
                if (!RangesOverlap(access.range, cells[cell_index].range)) {
                    continue;
                }
                matched     = true;
                MOER_RDG_COUNT(MergedAccesses, 1);
                auto& usage = resource_usages[cell_index];
                if (!MergeCellState(
                        pass_index, graph.resources[access.resource.resource_id], usage, access
                    )) {
                    return false;
                }
            }
            if (!matched) {
                return Fail("access range did not map to a compiler interval in pass '" + pass.name + "'");
            }
        }

        // Keep the compiler's deterministic resource order independent of the
        // order in which a pass declared its accesses.
        std::sort(accessed_resources.begin(), accessed_resources.end());
        for (const uint32 resource_index : accessed_resources) {
            auto&      resource_usages = usages[resource_index];
            const bool writes_resource =
                std::any_of(resource_usages.begin(), resource_usages.end(), [](const CellUsage& usage) {
                    return usage.write;
                });
            const uint32 output_version =
                writes_resource ? ++resource_version_counts[resource_index] : RenderGraph::InvalidVersion;

            for (uint32 cell_index = 0; cell_index < resource_usages.size(); ++cell_index) {
                const CellUsage usage = resource_usages[cell_index];
                if (!usage.read && !usage.write) {
                    continue;
                }

                auto&          cell            = resource_cells[resource_index][cell_index];
                const uint32   input_version   = cell.version;
                const auto     resource_handle = RenderGraph::ResourceHandle{resource_index, graph.graph_id};
                const auto&    resource        = graph.resources[resource_index];
                const auto     access_mode     = ToAccessMode(usage.read, usage.write);
                const auto     next_state      = usage.explicit_state ?
                                                     usage.state :
                                                     RenderGraph::UnspecifiedResourceState(resource.kind);

                const bool physical_resource = resource.kind != ResourceKind::Token;
                const bool source_state_unknown = physical_resource && !cell.state_known;
                const bool state_transition =
                    physical_resource && usage.explicit_state &&
                    (source_state_unknown || !StatesCompatible(cell.state, next_state));

                bool queue_ownership = false;
                if (physical_resource && cell.last_domain.queue != RenderGraph::QueueRole::None) {
                    const auto src_queue = graph.queue_topology.Resolve(cell.last_domain.queue);
                    const auto dst_queue = graph.queue_topology.Resolve(pass.domain.queue);
                    queue_ownership = IsExclusive(resource) &&
                                      src_queue.family_id != dst_queue.family_id;
                }

                std::vector<RenderGraph::CompiledBarrierSource> barrier_sources{};
                // Each pass/cell is merged once. Readers have distinct pass identities,
                // and the last writer is never also a reader. Tokens need only hazard
                // edges, so they do not build a physical barrier source frontier.
                if (physical_resource) {
                    const size_t source_count = (cell.last_writer != RenderGraph::InvalidIndex ? 1 : 0) +
                        ((usage.write || state_transition || queue_ownership) ? cell.readers.size() : 0);
                    barrier_sources.reserve(source_count);
                    if (cell.last_writer != RenderGraph::InvalidIndex) {
                        barrier_sources.push_back(cell.last_writer_source);
                    }
                    if (usage.write) {
                        barrier_sources.insert(barrier_sources.end(), cell.readers.begin(), cell.readers.end());
                    }
                }

                const bool boundary_memory_dependency =
                    cell.last_access == RenderGraph::InvalidIndex &&
                    cell.last_mode != RenderGraph::AccessMode::None &&
                    (HasWrite(cell.last_mode) || usage.write);
                const bool memory_dependency =
                    physical_resource && (!barrier_sources.empty() || boundary_memory_dependency);

                if (state_transition || queue_ownership) {
                    // Writes already included the readers for their memory dependency.
                    // Read-only transitions add them here, after that decision.
                    if (!usage.write) {
                        barrier_sources.insert(barrier_sources.end(), cell.readers.begin(), cell.readers.end());
                    }
                    if (queue_ownership) {
                        // Only accesses in the currently owning family can participate in the
                        // next release. Older-family readers are already ordered through the
                        // ownership chain and must not receive another release placement.
                        RetainCurrentOwnerFamilySources(
                            barrier_sources, graph.queue_topology, cell.last_domain.queue
                        );
                    }
                    if (cell.last_access != RenderGraph::InvalidIndex &&
                        barrier_sources.empty()) {
                        barrier_sources.push_back(RenderGraph::CompiledBarrierSource{
                            .pass   = RenderGraph::PassHandle{cell.last_access, graph.graph_id},
                            .state  = cell.state,
                            .access = cell.last_mode,
                            .domain = cell.last_domain,
                        });
                    }
                    for (const auto& source : barrier_sources) {
                        if (state_transition) {
                            AddEdge(
                                source.pass.pass_id,
                                pass_index,
                                [&] {
                                    return RenderGraph::CompiledEdgeReason{
                                        .kind           = RenderGraph::EdgeReasonKind::StateTransition,
                                        .resource       = resource_handle,
                                        .range          = cell.range,
                                        .input_version  = cell.version,
                                        .output_version = cell.version
                                    };
                                }
                            );
                        }
                        if (queue_ownership) {
                            AddEdge(
                                source.pass.pass_id,
                                pass_index,
                                [&] {
                                    return RenderGraph::CompiledEdgeReason{
                                        .kind           = RenderGraph::EdgeReasonKind::QueueOwnership,
                                        .resource       = resource_handle,
                                        .range          = cell.range,
                                        .input_version  = cell.version,
                                        .output_version = cell.version
                                    };
                                }
                            );
                        }
                    }
                }

                if (physical_resource && !state_transition && !queue_ownership &&
                    cell.availability_established_pass != RenderGraph::InvalidIndex &&
                    cell.availability_established_pass != pass_index) {
                    AddEdge(
                        cell.availability_established_pass,
                        pass_index,
                        [&] {
                            return RenderGraph::CompiledEdgeReason{
                                .kind           = RenderGraph::EdgeReasonKind::StateTransition,
                                .resource       = resource_handle,
                                .range          = cell.range,
                                .input_version  = cell.version,
                                .output_version = cell.version
                            };
                        }
                    );
                }
                if (!state_transition && !queue_ownership &&
                    cell.ownership_established_pass != RenderGraph::InvalidIndex &&
                    cell.ownership_established_pass != pass_index) {
                    const auto& established_pass = graph.passes[cell.ownership_established_pass];
                    if (graph.queue_topology.Resolve(established_pass.domain.queue).native_queue_id !=
                        graph.queue_topology.Resolve(pass.domain.queue).native_queue_id) {
                        AddEdge(
                            cell.ownership_established_pass,
                            pass_index,
                            [&] {
                                return RenderGraph::CompiledEdgeReason{
                                    .kind           = RenderGraph::EdgeReasonKind::QueueOwnership,
                                    .resource       = resource_handle,
                                    .range          = cell.range,
                                    .input_version  = cell.version,
                                    .output_version = cell.version
                                };
                            }
                        );
                    }
                }

                const bool import_boundary = resource.imported &&
                                             cell.last_access == RenderGraph::InvalidIndex;
                if (physical_resource &&
                    (state_transition || memory_dependency || queue_ownership ||
                     (import_boundary && cell.has_explicit_initial_state))) {
                    AddBarrier(BarrierDesc{
                        .resource_index       = resource_index,
                        .cell                 = &cell,
                        .dst_pass             = RenderGraph::PassHandle{pass_index, graph.graph_id},
                        .next_state           = next_state,
                        .next_domain          = pass.domain,
                        .next_mode            = access_mode,
                        .state_transition     = state_transition,
                        .memory_dependency    = memory_dependency,
                        .queue_ownership      = queue_ownership,
                        .import_boundary      = import_boundary,
                        .export_boundary      = false,
                        .source_state_unknown = source_state_unknown,
                        .sources              = std::move(barrier_sources),
                    });
                }
                if (source_state_unknown && usage.explicit_state) {
                    graph.compiled_plan.state_plan_complete = false;
                }

                if (usage.read) {
                    if (!cell.initialized) {
                        return Fail(
                            "transient resource '" + graph.resources[resource_index].name +
                            "' is read before its first producer in pass '" + pass.name + "'"
                        );
                    }
                    if (cell.last_writer != RenderGraph::InvalidIndex) {
                        AddEdge(
                            cell.last_writer,
                            pass_index,
                            [&] {
                                return RenderGraph::CompiledEdgeReason{
                                    .kind           = RenderGraph::EdgeReasonKind::ReadAfterWrite,
                                    .resource       = resource_handle,
                                    .range          = cell.range,
                                    .input_version  = cell.version,
                                    .output_version = cell.version
                                };
                            }
                        );
                    }
                }

                if (usage.write) {
                    if (cell.last_writer != RenderGraph::InvalidIndex) {
                        AddEdge(
                            cell.last_writer,
                            pass_index,
                            [&] {
                                return RenderGraph::CompiledEdgeReason{
                                    .kind           = RenderGraph::EdgeReasonKind::WriteAfterWrite,
                                    .resource       = resource_handle,
                                    .range          = cell.range,
                                    .input_version  = cell.version,
                                    .output_version = output_version
                                };
                            }
                        );
                    }
                    for (const auto& reader : cell.readers) {
                        AddEdge(
                            reader.pass.pass_id,
                            pass_index,
                            [&] {
                                return RenderGraph::CompiledEdgeReason{
                                    .kind           = RenderGraph::EdgeReasonKind::WriteAfterRead,
                                    .resource       = resource_handle,
                                    .range          = cell.range,
                                    .input_version  = cell.version,
                                    .output_version = output_version
                                };
                            }
                        );
                    }
                    cell.readers.clear();
                    cell.last_writer                      = pass_index;
                    cell.last_writer_source               = RenderGraph::CompiledBarrierSource{
                        .pass   = RenderGraph::PassHandle{pass_index, graph.graph_id},
                        .state  = next_state,
                        .access = access_mode,
                        .domain = pass.domain,
                    };
                    cell.version                          = output_version;
                    cell.initialized                      = true;
                    resource_ever_written[resource_index] = true;
                } else {
                    if (state_transition || queue_ownership) {
                        // The current read is ordered after the complete old frontier and becomes
                        // the only reader needed for later state/ownership transitions. Same-state
                        // concurrent reads keep accumulating above because neither flag is set.
                        cell.readers.clear();
                        // The previous writer's visibility and dependency are now carried
                        // transitively by this read. Preserve the logical version, but drop the
                        // old writer endpoint so queue planning cannot lower a stale direct sync.
                        cell.last_writer        = RenderGraph::InvalidIndex;
                        cell.last_writer_source = {};
                    }
                    // Earlier declarations for this pass were merged into usage above.
                    cell.readers.push_back(RenderGraph::CompiledBarrierSource{
                        .pass   = RenderGraph::PassHandle{pass_index, graph.graph_id},
                        .state  = next_state,
                        .access = access_mode,
                        .domain = pass.domain,
                    });
                }

                graph.compiled_plan.accesses.push_back(RenderGraph::CompiledAccess{
                    .pass           = RenderGraph::PassHandle{pass_index, graph.graph_id},
                    .resource       = resource_handle,
                    .mode           = access_mode,
                    .range          = cell.range,
                    .state          = next_state,
                    .domain         = pass.domain,
                    .input_version  = input_version,
                    .output_version = usage.write ? output_version : input_version
                });

                cell.last_access = pass_index;
                cell.last_domain = pass.domain;
                cell.last_mode   = access_mode;
                cell.state       = next_state;
                cell.state_known = usage.explicit_state;
                const bool import_availability = import_boundary && memory_dependency;
                if (physical_resource &&
                    (usage.write || import_availability || state_transition || queue_ownership)) {
                    // This pass has ordered the complete prior frontier and becomes the source of
                    // state/data availability for later accesses. Unspecified accesses still inherit
                    // this dependency even though they make the logical state unknown.
                    cell.availability_established_pass = pass_index;
                }
                if (((usage.write || import_availability) && IsExclusive(resource)) ||
                    queue_ownership ||
                    (state_transition && IsExclusive(resource))) {
                    // Writes and import-memory barriers similarly become the authoritative
                    // frontier inside the current owner family, so sibling native queues never
                    // bypass external availability or wait on an older acquire.
                    cell.ownership_established_pass = pass_index;
                }
            }
            resource_usages.clear();
        }
    }

    for (uint32 resource_index = 0; resource_index < graph.resources.size(); ++resource_index) {
        const auto& resource = graph.resources[resource_index];
        if (!resource.imported && !resource_ever_written[resource_index]) {
            const auto& cells = resource_cells[resource_index];
            const bool has_gpu_access = std::any_of(cells.begin(), cells.end(), [](const AtomicCell& cell) {
                return cell.last_access != RenderGraph::InvalidIndex;
            });
            const bool has_opaque_reference = HasOpaqueReference(graph.passes, resource_index);
            if (has_gpu_access || has_opaque_reference) {
                return Fail("transient resource has no producer: " + resource.name);
            }
        }
        if (resource.exported) {
            const auto& final_states = normalized_final_states[resource_index];
            const bool exported_ranges_initialized = std::all_of(
                resource_cells[resource_index].begin(),
                resource_cells[resource_index].end(),
                [&](const AtomicCell& cell) {
                    bool read_boundary = false;
                    bool typed_exported_cell = false;
                    for (const auto& final : final_states) {
                        if (RangesOverlap(final.range, cell.range)) {
                            typed_exported_cell = true;
                            read_boundary |= HasRead(final.boundary_access);
                        }
                    }
                    const bool exported_cell = resource.whole_resource_exported || typed_exported_cell;
                    const bool contents_required = !resource.imported || read_boundary;
                    return !exported_cell || !contents_required || cell.initialized;
                }
            );
            if (!exported_ranges_initialized) {
                return Fail(
                    std::string(
                        resource.imported ?
                            "exported imported resource has uninitialized subresources required by a read boundary: " :
                            "exported transient resource has uninitialized subresources: "
                    ) + resource.name
                );
            }
        }
    }
    return true;
}

bool RenderGraphCompiler::MergeCellState(
    uint32                                  pass_index,
    const RenderGraph::ResourceDeclaration& resource,
    CellUsage&                              usage,
    const NormalizedAccess&                 access
) {
    const bool had_access = usage.read || usage.write;
    usage.read |= HasRead(access.mode);
    usage.write |= HasWrite(access.mode);

    if (!had_access) {
        usage.state          = access.state;
        usage.explicit_state = access.explicit_state;
    } else if (access.explicit_state) {
        if (usage.explicit_state) {
            if (!StatesCompatible(usage.state, access.state)) {
                return Fail("pass '" + graph.passes[pass_index].name +
                            "' requests conflicting states for one atomic cell of resource '" +
                            resource.name + "'");
            }
        } else {
            usage.state          = access.state;
            usage.explicit_state = true;
        }
    }

    if (usage.explicit_state) {
        const auto combined_mode = ToAccessMode(usage.read, usage.write);
        const bool supported     = resource.kind == ResourceKind::Texture ?
                                       TextureAccessSupports(std::get<RenderGraph::TextureAccessType>(usage.state), combined_mode) :
                                   resource.kind == ResourceKind::Buffer ?
                                       BufferAccessSupports(std::get<RenderGraph::BufferAccessType>(usage.state), combined_mode) :
                                       true;
        if (!supported) {
            return Fail("combined accesses in pass '" + graph.passes[pass_index].name +
                        "' are incompatible with the explicit state of resource '" + resource.name +
                        "'");
        }
    }
    return true;
}


void RenderGraphCompiler::AddBarrier(BarrierDesc desc) {
    assert(desc.cell != nullptr);
    const AtomicCell& cell = *desc.cell;
    MOER_RDG_COUNT(BarrierSources, desc.sources.size());
    const auto primary_source = std::max_element(
        desc.sources.begin(),
        desc.sources.end(),
        [](const RenderGraph::CompiledBarrierSource& lhs,
           const RenderGraph::CompiledBarrierSource& rhs) {
            return lhs.pass.pass_id < rhs.pass.pass_id;
        }
    );
    const auto src_pass = primary_source == desc.sources.end() ? RenderGraph::PassHandle{} :
                                                                 primary_source->pass;
    const auto src_domain = primary_source == desc.sources.end() ? cell.last_domain :
                                                                   primary_source->domain;
    const auto src_access = primary_source == desc.sources.end() ? cell.last_mode :
                                                                   primary_source->access;
    const bool execution_dependency = desc.dst_pass.IsValid() && !desc.sources.empty();
    bool       queue_dependency     = false;
    if (desc.next_domain.queue != RenderGraph::QueueRole::None) {
        const auto dst_native = graph.queue_topology.Resolve(desc.next_domain.queue).native_queue_id;
        if (desc.sources.empty()) {
            queue_dependency = cell.last_domain.queue != RenderGraph::QueueRole::None &&
                               graph.queue_topology.Resolve(cell.last_domain.queue).native_queue_id !=
                                   dst_native;
        } else {
            for (const auto& source : desc.sources) {
                if (source.domain.queue != RenderGraph::QueueRole::None &&
                    graph.queue_topology.Resolve(source.domain.queue).native_queue_id != dst_native) {
                    queue_dependency = true;
                    break;
                }
            }
        }
    }
    graph.compiled_plan.barriers.push_back(RenderGraph::CompiledBarrier{
        .resource                  = RenderGraph::ResourceHandle{desc.resource_index, graph.graph_id},
        .range                     = cell.range,
        .src_pass                  = src_pass,
        .dst_pass                  = desc.dst_pass,
        .before_state              = cell.state,
        .after_state               = desc.next_state,
        .before_access             = src_access,
        .after_access              = desc.next_mode,
        .src_domain                = src_domain,
        .dst_domain                = desc.next_domain,
        .state_transition          = desc.state_transition,
        .memory_dependency         = desc.memory_dependency,
        .execution_dependency      = execution_dependency,
        .queue_dependency          = queue_dependency,
        .queue_ownership           = desc.queue_ownership,
        .discard_previous_contents = cell.state_known && RenderGraph::IsUndefined(cell.state),
        .import_boundary           = desc.import_boundary,
        .export_boundary           = desc.export_boundary,
        .source_state_unknown      = desc.source_state_unknown,
        .sources                   = std::move(desc.sources)
    });
}

bool RenderGraphCompiler::BuildFinalBarriers() {
    MOER_PROFILE_SCOPE("RenderGraph.Compiler.BuildFinalBarriers");
    MOER_RDG_PHASE("RenderGraph.Compiler.BuildFinalBarriers");
    for (uint32 resource_index = 0; resource_index < graph.resources.size(); ++resource_index) {
        const auto& resource = graph.resources[resource_index];
        const auto& finals   = normalized_final_states[resource_index];
        if (finals.empty()) {
            continue;
        }
        for (const auto& cell : resource_cells[resource_index]) {
            const NormalizedStateDeclaration* final = nullptr;
            for (const auto& candidate : finals) {
                if (!RangesOverlap(candidate.range, cell.range)) {
                    continue;
                }
                if (final != nullptr &&
                    (final->state != candidate.state || final->queue != candidate.queue ||
                     final->boundary_access != candidate.boundary_access)) {
                    return Fail("overlapping final states conflict on resource '" + resource.name + "'");
                }
                final = &candidate;
            }
            if (final == nullptr) {
                continue;
            }

            const bool source_state_unknown = !cell.state_known;
            const bool state_transition =
                source_state_unknown || !StatesCompatible(cell.state, final->state);
            std::vector<RenderGraph::CompiledBarrierSource> sources;
            sources.reserve(cell.readers.size() + (cell.last_writer_source.pass.IsValid() ? 1 : 0));
            sources.insert(sources.end(), cell.readers.begin(), cell.readers.end());
            if (cell.last_writer_source.pass.IsValid() &&
                std::find(sources.begin(), sources.end(), cell.last_writer_source) == sources.end()) {
                sources.push_back(cell.last_writer_source);
            }
            bool queue_ownership = false;
            if (cell.last_domain.queue != RenderGraph::QueueRole::None) {
                const auto src_queue = graph.queue_topology.Resolve(cell.last_domain.queue);
                const auto dst_queue = graph.queue_topology.Resolve(final->queue);
                queue_ownership = IsExclusive(resource) && src_queue.family_id != dst_queue.family_id;
            }
            if (queue_ownership) {
                RetainCurrentOwnerFamilySources(
                    sources, graph.queue_topology, cell.last_domain.queue
                );
                if (sources.empty() && cell.last_access != RenderGraph::InvalidIndex) {
                    sources.push_back(RenderGraph::CompiledBarrierSource{
                        .pass   = RenderGraph::PassHandle{cell.last_access, graph.graph_id},
                        .state  = cell.state,
                        .access = cell.last_mode,
                        .domain = cell.last_domain,
                    });
                }
            }
            const bool source_write = std::any_of(
                sources.begin(), sources.end(), [](const RenderGraph::CompiledBarrierSource& source) {
                    return HasWrite(source.access);
                }
            );
            const bool boundary_source_write = sources.empty() && HasWrite(cell.last_mode);
            const bool memory_dependency =
                final->boundary_access != RenderGraph::AccessMode::None &&
                (source_write || boundary_source_write || HasWrite(final->boundary_access));
            AddBarrier(BarrierDesc{
                .resource_index       = resource_index,
                .cell                 = &cell,
                .dst_pass             = RenderGraph::PassHandle{},
                .next_state           = final->state,
                .next_domain          = RenderGraph::ExecutionDomain{final->queue, RenderGraph::GpuWorkType::None},
                .next_mode            = final->boundary_access,
                .state_transition     = state_transition,
                .memory_dependency    = memory_dependency,
                .queue_ownership      = queue_ownership,
                .import_boundary      = false,
                .export_boundary      = true,
                .source_state_unknown = source_state_unknown,
                .sources              = std::move(sources),
            });
            if (source_state_unknown) {
                graph.compiled_plan.state_plan_complete = false;
            }
        }
    }
    return true;
}

void RenderGraphCompiler::AuditStatePlanCompleteness() {
    MOER_PROFILE_SCOPE("RenderGraph.Compiler.AuditStatePlanCompleteness");
    MOER_RDG_PHASE("RenderGraph.Compiler.AuditStatePlanCompleteness");
    for (uint32 resource_index = 0; resource_index < graph.resources.size(); ++resource_index) {
        const auto& resource = graph.resources[resource_index];
        if (resource.kind == ResourceKind::Token) {
            continue;
        }
        const auto& final_states = normalized_final_states[resource_index];
        for (const auto& cell : resource_cells[resource_index]) {
            const bool exported_cell = resource.whole_resource_exported ||
                                       std::any_of(
                                           final_states.begin(),
                                           final_states.end(),
                                           [&](const NormalizedStateDeclaration& final) {
                                               return RangesOverlap(final.range, cell.range);
                                           }
                                       );
            const bool participates_in_plan = exported_cell ||
                                              cell.last_access != RenderGraph::InvalidIndex;
            if (participates_in_plan && !cell.state_known) {
                graph.compiled_plan.state_plan_complete = false;
                return;
            }
        }
    }
}


bool RenderGraphCompiler::RangesOverlap(const ResourceRange& lhs, const ResourceRange& rhs) {
    if (lhs.index() != rhs.index()) {
        return false;
    }
    if (const auto* left = std::get_if<RenderGraph::TextureRange>(&lhs)) {
        const auto& right = std::get<RenderGraph::TextureRange>(rhs);
        if ((AspectMask(left->aspects) & AspectMask(right.aspects)) == 0) {
            return false;
        }
        const uint32 lhs_mip_end   = left->mip_first + left->mip_count;
        const uint32 rhs_mip_end   = right.mip_first + right.mip_count;
        const uint32 lhs_layer_end = left->layer_first + left->layer_count;
        const uint32 rhs_layer_end = right.layer_first + right.layer_count;
        return left->mip_first < rhs_mip_end && right.mip_first < lhs_mip_end &&
               left->layer_first < rhs_layer_end && right.layer_first < lhs_layer_end;
    }
    if (const auto* left = std::get_if<RenderGraph::BufferRange>(&lhs)) {
        const auto& right = std::get<RenderGraph::BufferRange>(rhs);
        if (left->size == RenderGraph::RemainingBufferRange ||
            right.size == RenderGraph::RemainingBufferRange) {
            return true;
        }
        return left->offset < right.offset + right.size && right.offset < left->offset + left->size;
    }
    return true;
}

bool RenderGraphCompiler::Fail(std::string message) {
    return graph.FailCompile(std::move(message));
}

} // namespace Moer::Render
