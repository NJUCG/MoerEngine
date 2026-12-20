#pragma once

#include "misc/Types.h"
#include "profile/ProfileScope.h"
#include "profile/RdgDiagnostics.h"
#include "rendergraph/RenderGraphCompiler.h"

#include <algorithm>
#include <cassert>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

namespace Moer::Render {

namespace RenderGraphCompilerDetail {

using ResourceKind  = RenderGraph::ResourceKind;
using TextureAspect = RenderGraph::TextureAspect;
using ResourceRange = RenderGraph::ResourceRange;

[[nodiscard]] constexpr uint8 AspectMask(TextureAspect aspect) noexcept {
    return static_cast<uint8>(aspect);
}

[[nodiscard]] inline bool HasAspect(TextureAspect mask, TextureAspect aspect) noexcept {
    return (AspectMask(mask) & AspectMask(aspect)) != 0;
}

template<typename T, typename Allocator>
void SortUnique(std::vector<T, Allocator>& values) {
    std::sort(values.begin(), values.end());
    values.erase(std::unique(values.begin(), values.end()), values.end());
}

[[nodiscard]] inline auto
OutgoingEdges(const std::vector<RenderGraph::CompiledEdge>& edges, uint32 pass_index) {
    const auto begin = std::lower_bound(
        edges.begin(), edges.end(), pass_index,
        [](const RenderGraph::CompiledEdge& edge, uint32 src) { return edge.src.pass_id < src; }
    );
    const auto end = std::upper_bound(
        begin, edges.end(), pass_index,
        [](uint32 src, const RenderGraph::CompiledEdge& edge) { return src < edge.src.pass_id; }
    );
    return std::span<const RenderGraph::CompiledEdge>{begin, end};
}

[[nodiscard]] inline auto RangeSortKey(const ResourceRange& range) {
    if (const auto* texture = std::get_if<RenderGraph::TextureRange>(&range)) {
        return std::tuple{1u, static_cast<uint64>(texture->aspects), uint64{texture->mip_first},
                          uint64{texture->mip_count}, uint64{texture->layer_first},
                          uint64{texture->layer_count}};
    }
    if (const auto* buffer = std::get_if<RenderGraph::BufferRange>(&range)) {
        return std::tuple{2u, buffer->offset, buffer->size, 0ull, 0ull, 0ull};
    }
    return std::tuple{0u, 0ull, 0ull, 0ull, 0ull, 0ull};
}

[[nodiscard]] inline bool
ReasonLess(const RenderGraph::CompiledEdgeReason& lhs, const RenderGraph::CompiledEdgeReason& rhs) {
    const auto lhs_key = std::tuple{
        static_cast<uint8>(lhs.kind),
        lhs.resource.resource_id,
        lhs.input_version,
        lhs.output_version,
        RangeSortKey(lhs.range)
    };
    const auto rhs_key = std::tuple{
        static_cast<uint8>(rhs.kind),
        rhs.resource.resource_id,
        rhs.input_version,
        rhs.output_version,
        RangeSortKey(rhs.range)
    };
    return lhs_key < rhs_key;
}

[[nodiscard]] constexpr RenderGraph::AccessMode ToAccessMode(bool read, bool write) noexcept {
    if (read && write) {
        return RenderGraph::AccessMode::ReadWrite;
    }
    return write ? RenderGraph::AccessMode::Write : RenderGraph::AccessMode::Read;
}

[[nodiscard]] constexpr bool HasRead(RenderGraph::AccessMode mode) noexcept {
    return mode == RenderGraph::AccessMode::Read || mode == RenderGraph::AccessMode::ReadWrite;
}

[[nodiscard]] constexpr bool HasWrite(RenderGraph::AccessMode mode) noexcept {
    return mode == RenderGraph::AccessMode::Write || mode == RenderGraph::AccessMode::ReadWrite;
}

[[nodiscard]] inline bool StatesCompatible(
    const RenderGraph::ResourceState& previous,
    const RenderGraph::ResourceState& next
) {
    return previous == next && !RenderGraph::IsUnspecified(previous);
}

template<typename ResourceDeclaration>
[[nodiscard]] bool IsExclusive(const ResourceDeclaration& resource) noexcept {
    return resource.kind == ResourceKind::Texture ?
               resource.texture_desc.sharing_mode == RenderGraph::SharingMode::Exclusive :
           resource.kind == ResourceKind::Buffer ?
               resource.buffer_desc.sharing_mode == RenderGraph::SharingMode::Exclusive :
               false;
}

template<typename ResourceDeclaration>
[[nodiscard]] bool TransientDescriptorsMatch(
    const ResourceDeclaration& lhs,
    const ResourceDeclaration& rhs
) noexcept {
    if (lhs.kind != rhs.kind) {
        return false;
    }
    if (lhs.kind == ResourceKind::Texture) {
        return lhs.transient_texture_desc.has_value() &&
               rhs.transient_texture_desc.has_value() &&
               *lhs.transient_texture_desc == *rhs.transient_texture_desc;
    }
    if (lhs.kind == ResourceKind::Buffer) {
        return lhs.transient_buffer_desc.has_value() &&
               rhs.transient_buffer_desc.has_value() &&
               *lhs.transient_buffer_desc == *rhs.transient_buffer_desc;
    }
    return false;
}

template<typename PassList>
[[nodiscard]] bool HasOpaqueReference(const PassList& passes, uint32 resource_index) {
    return std::any_of(
        passes.begin(),
        passes.end(),
        [&](const auto& pass) {
            return std::any_of(
                pass.references.begin(),
                pass.references.end(),
                [&](RenderGraph::ResourceHandle reference) {
                    return reference.resource_id == resource_index;
                }
            );
        }
    );
}

inline void RetainCurrentOwnerFamilySources(
    std::vector<RenderGraph::CompiledBarrierSource>& sources,
    const RenderGraph::QueueTopology&                topology,
    RenderGraph::QueueRole                           owner_queue
) {
    assert(owner_queue != RenderGraph::QueueRole::Ignore);
    const uint32 owner_family = topology.Resolve(owner_queue).family_id;
    std::erase_if(sources, [&](const RenderGraph::CompiledBarrierSource& source) {
        return source.domain.queue == RenderGraph::QueueRole::Ignore ||
               topology.Resolve(source.domain.queue).family_id != owner_family;
    });
}

} // namespace RenderGraphCompilerDetail

template<typename MakeReason>
void RenderGraphCompiler::AddEdge(uint32 src, uint32 dst, MakeReason&& make_reason) {
    MOER_RDG_COUNT(AddEdgeCalls, 1);
    if (src == dst || src == RenderGraph::InvalidIndex ||
        dst == RenderGraph::InvalidIndex) {
        return;
    }
    const RenderGraph::CompiledEdge edge{
        {src, graph.graph_id}, {dst, graph.graph_id}
    };
    const uint64 key = (uint64{src} << 32) | dst;
    if (edge_keys.insert(key).second) {
        graph.compiled_plan.edges.push_back(edge);
    }
    if (auto& reasons = graph.compiled_plan.dependency_reasons) {
        MOER_RDG_COUNT(ReasonAppends, 1);
        MOER_RDG_COUNT(ReasonGrowths, reasons->size() == reasons->capacity());
        reasons->push_back({edge, make_reason()});
    }
}

} // namespace Moer::Render
