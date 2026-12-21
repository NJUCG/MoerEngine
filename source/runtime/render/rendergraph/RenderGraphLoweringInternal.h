#pragma once

#include "misc/Types.h"
#include "profile/ProfileScope.h"
#include "profile/RdgDiagnostics.h"
#include "rendergraph/RenderGraphInternal.h"
#include "rendergraph/RenderGraphLowering.h"

#include <map>
#include <memory_resource>
#include <string>
#include <tuple>
#include <vector>

namespace Moer::Render {

namespace RenderGraphLoweringDetail {

using AccessMode        = RenderGraph::AccessMode;
using BufferAccessType  = RenderGraph::BufferAccessType;
using ExecutionDomain   = RenderGraph::ExecutionDomain;
using GpuWorkType       = RenderGraph::GpuWorkType;
using ResourceKind      = RenderGraph::ResourceKind;
using ResourceState     = RenderGraph::ResourceState;
using TextureAspect     = RenderGraph::TextureAspect;
using TextureAccessType = RenderGraph::TextureAccessType;
using TextureBoundary   = RenderGraph::TextureBoundary;

[[nodiscard]] constexpr bool HasRead(AccessMode access) noexcept {
    return access == AccessMode::Read || access == AccessMode::ReadWrite;
}

[[nodiscard]] constexpr bool HasWrite(AccessMode access) noexcept {
    return access == AccessMode::Write || access == AccessMode::ReadWrite;
}

[[nodiscard]] constexpr bool IsKnownAccess(AccessMode access) noexcept {
    return access != AccessMode::Unknown;
}

[[nodiscard]] constexpr bool SupportedQueue(RenderGraph::QueueRole role) noexcept {
    return role == RenderGraph::QueueRole::Graphics ||
           role == RenderGraph::QueueRole::Compute ||
           role == RenderGraph::QueueRole::Copy;
}

template<typename Enum>
[[nodiscard]] constexpr Enum Or(Enum lhs, Enum rhs) noexcept {
    using Underlying = std::underlying_type_t<Enum>;
    return static_cast<Enum>(static_cast<Underlying>(lhs) | static_cast<Underlying>(rhs));
}

[[nodiscard]] bool IsShaderReadState(const ResourceState& state) noexcept;

[[nodiscard]] bool MapScope(
    const ResourceState&        state,
    AccessMode                  access,
    const ExecutionDomain&      domain,
    RenderGraphLowering::Scope& scope,
    std::string&                error
);

[[nodiscard]] ETextureAspectFlags LowerAspects(TextureAspect aspects) noexcept;

} // namespace RenderGraphLoweringDetail

class RenderGraphLowering::Lowerer {
public:
    Lowerer(const RenderGraph& graph, LoweredPlan& output, std::string& error) :
        graph(graph),
        compiled(graph.compiled_plan),
        output(output),
        error(error) {}

    [[nodiscard]] bool Run();

private:
    using AccessMode      = RenderGraph::AccessMode;
    using ExecutionDomain = RenderGraph::ExecutionDomain;
    using ResourceKind    = RenderGraph::ResourceKind;
    using ResourceState   = RenderGraph::ResourceState;

    [[nodiscard]] bool Fail(std::string message) {
        output.Clear();
        error = "RenderGraph lowering: " + std::move(message);
        return false;
    }

    [[nodiscard]] PassInstructions* FindMutablePass(RenderGraph::PassHandle pass) {
        if (!graph.IsValidPass(pass)) {
            return nullptr;
        }
        const auto index = pass_instruction_indices[pass.pass_id];
        return index == RenderGraph::InvalidIndex ? nullptr : &candidate.passes[index];
    }

    [[nodiscard]] const PhysicalBinding& BindingFor(RenderGraph::ResourceHandle handle) {
        auto& binding = candidate.bindings[handle.resource_id];
        if (binding.kind == ResourceKind::Token) {
            const auto& resource = graph.resources[handle.resource_id];
            binding.resource     = handle;
            binding.kind         = resource.kind;
            binding.texture      = resource.physical_texture;
            binding.buffer       = resource.physical_buffer;
            MOER_RDG_COUNT(KeepaliveBindings, 1);
        }
        return binding;
    }

    void WidenReadScope(
        RenderGraph::ResourceHandle resource,
        const ResourceState&        state,
        const ExecutionDomain&      domain,
        AccessMode                  access,
        Scope&                      scope
    ) const;

    [[nodiscard]] bool ValidateExecutionAndQueuePlan();
    [[nodiscard]] bool ValidateResourcesAndBoundaries();
    [[nodiscard]] bool ValidateAliasAndBarrierPlacements();
    [[nodiscard]] bool BuildPassAccesses();
    [[nodiscard]] bool ConvertAndPlaceBarriers();
    [[nodiscard]] bool ValidateBoundariesAndTransfers();

    const RenderGraph&               graph;
    const RenderGraph::CompiledPlan& compiled;
    LoweredPlan&                     output;
    std::string&                     error;

    // Scratch memory is declared before all PMR containers so containers destroy first.
    std::pmr::monotonic_buffer_resource scratch{};
    std::pmr::vector<uint32>            pass_queue_batch{&scratch};
    std::pmr::vector<bool>              execution_member{std::pmr::polymorphic_allocator<bool>{&scratch}};
    std::pmr::vector<bool>              resource_has_access{std::pmr::polymorphic_allocator<bool>{&scratch}};
    std::pmr::vector<bool>              prologue{std::pmr::polymorphic_allocator<bool>{&scratch}};
    std::pmr::vector<bool>              epilogue{std::pmr::polymorphic_allocator<bool>{&scratch}};
    std::pmr::vector<uint32>            before_occurrences{&scratch};
    std::pmr::vector<uint32>            pass_instruction_indices{&scratch};
    std::pmr::map<std::tuple<uint32, uint32, ResourceState>, ERHIPipelineStageFlags>
                                      shader_read_stages{&scratch};
    std::vector<QueueSyncInstruction> lowered_queue_syncs{};
    LoweredPlan                       candidate{};
};

} // namespace Moer::Render
