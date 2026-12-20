#include "rendergraph/RenderGraphLoweringInternal.h"

#include <algorithm>
#include <utility>

namespace Moer::Render {

namespace RenderGraphLoweringDetail {

[[nodiscard]] bool IsShaderReadState(const ResourceState& state) noexcept {
    if (const auto* texture = std::get_if<TextureAccessType>(&state)) {
        return *texture == TextureAccessType::Sampled || *texture == TextureAccessType::Storage;
    }
    if (const auto* buffer = std::get_if<BufferAccessType>(&state)) {
        return *buffer == BufferAccessType::ShaderRead || *buffer == BufferAccessType::Storage ||
               *buffer == BufferAccessType::AccelerationStructureRead;
    }
    return false;
}

[[nodiscard]] bool ShaderStages(
    GpuWorkType             work,
    ERHIPipelineStageFlags& stages,
    std::string&            error
) {
    switch (work) {
        case GpuWorkType::None:
            stages = ERHIPipelineStageFlags::PS_ALL_COMMANDS;
            return true;
        case GpuWorkType::Graphics:
            stages = ERHIPipelineStageFlags::PS_ALL_GRAPHICS;
            return true;
        case GpuWorkType::Compute:
            stages = ERHIPipelineStageFlags::PS_COMPUTE_SHADER;
            return true;
        case GpuWorkType::RayTracing:
            stages = ERHIPipelineStageFlags::PS_RAY_TRACING_SHADER;
            return true;
        case GpuWorkType::Transfer:
            error = "shader resource access is incompatible with Transfer work";
            return false;
    }
    error = "unrecognized GPU work type";
    return false;
}

[[nodiscard]] bool TextureLayoutFor(TextureAccessType type, ETextureLayout& layout, std::string& error) {
    switch (type) {
        case TextureAccessType::TransferSource:
            layout = ETextureLayout::TEXTURE_LAYOUT_TRANSFER_SRC;
            return true;
        case TextureAccessType::TransferDestination:
            layout = ETextureLayout::TEXTURE_LAYOUT_TRANSFER_DST;
            return true;
        case TextureAccessType::Sampled:
            layout = ETextureLayout::TEXTURE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            return true;
        case TextureAccessType::ColorAttachment:
            layout = ETextureLayout::TEXTURE_LAYOUT_COLOR_ATTACHMENT;
            return true;
        case TextureAccessType::DepthStencilAttachment:
            // Match the native attachment recording layout. AccessMode still
            // distinguishes read-only tests from depth/stencil writes.
            layout = ETextureLayout::TEXTURE_LAYOUT_DEPTH_STENCIL_WRITE;
            return true;
        case TextureAccessType::Storage:
            layout = ETextureLayout::TEXTURE_LAYOUT_COMMON;
            return true;
        case TextureAccessType::Unspecified:
            error = "Unspecified texture access has no physical layout";
            return false;
    }
    error = "unrecognized texture access type";
    return false;
}

[[nodiscard]] bool MapScope(
    const ResourceState&             state,
    AccessMode                       access,
    const ExecutionDomain&           domain,
    RenderGraphLowering::Scope&      scope,
    std::string&                     error
) {
    if (!IsKnownAccess(access)) {
        error = "Unknown access cannot be lowered";
        return false;
    }
    MOER_RDG_COUNT(MapScopeCalls, 1);
    if (RenderGraph::GetStateKind(state) == ResourceKind::Token) {
        error = "token state cannot produce a physical barrier";
        return false;
    }
    if (RenderGraph::IsUnspecified(state)) {
        error = "Unspecified state cannot be lowered";
        return false;
    }

    scope = {};
    if (RenderGraph::IsUndefined(state)) {
        if (access != AccessMode::None) {
            error = "Undefined boundary must use None access";
            return false;
        }
        scope.has_texture_layout = RenderGraph::GetStateKind(state) == ResourceKind::Texture;
        scope.layout             = ETextureLayout::TEXTURE_LAYOUT_UNDEFINED;
        scope.stages             = ERHIPipelineStageFlags::PS_NONE;
        scope.access             = ERHIAccessFlags::UNDEFINED;
        return true;
    }
    if (const auto* texture = std::get_if<TextureAccessType>(&state)) {
        scope.has_texture_layout = true;
        if (!TextureLayoutFor(*texture, scope.layout, error)) {
            return false;
        }
        switch (*texture) {
            case TextureAccessType::TransferSource:
                scope.stages = ERHIPipelineStageFlags::PS_TRANSFER;
                scope.access = ERHIAccessFlags::TRANSFER_READ;
                return true;
            case TextureAccessType::TransferDestination:
                scope.stages = ERHIPipelineStageFlags::PS_TRANSFER;
                scope.access = ERHIAccessFlags::TRANSFER_WRITE;
                return true;
            case TextureAccessType::Sampled:
                if (!ShaderStages(domain.work, scope.stages, error)) {
                    return false;
                }
                scope.access = ERHIAccessFlags::SHADER_READ;
                return true;
            case TextureAccessType::ColorAttachment:
                scope.stages = ERHIPipelineStageFlags::PS_COLOR_ATTACHMENT_OUTPUT;
                if (HasRead(access)) {
                    scope.access = Or(scope.access, ERHIAccessFlags::COLOR_ATTACHMENT_READ);
                }
                if (HasWrite(access)) {
                    scope.access = Or(scope.access, ERHIAccessFlags::COLOR_ATTACHMENT_WRITE);
                }
                return true;
            case TextureAccessType::DepthStencilAttachment:
                scope.stages = Or(
                    ERHIPipelineStageFlags::PS_EARLY_FRAGMENT_TESTS,
                    ERHIPipelineStageFlags::PS_LATE_FRAGMENT_TESTS
                );
                // Depth testing reads the attachment even for a logical Write
                // declaration (which describes the graph's content version).
                if (HasRead(access) || HasWrite(access)) {
                    scope.access = Or(scope.access, ERHIAccessFlags::DEPTH_STENCIL_READ);
                }
                if (HasWrite(access)) {
                    scope.access = Or(scope.access, ERHIAccessFlags::DEPTH_STENCIL_WRITE);
                }
                return true;
            case TextureAccessType::Storage:
                if (!ShaderStages(domain.work, scope.stages, error)) {
                    return false;
                }
                if (HasRead(access)) {
                    scope.access = Or(scope.access, ERHIAccessFlags::SHADER_READ);
                }
                if (HasWrite(access)) {
                    scope.access = Or(scope.access, ERHIAccessFlags::SHADER_WRITE);
                }
                return true;
            case TextureAccessType::Unspecified:
                break;
        }
    } else {
        scope.has_texture_layout = false;
        switch (std::get<BufferAccessType>(state)) {
            case BufferAccessType::TransferSource:
                scope.stages = ERHIPipelineStageFlags::PS_TRANSFER;
                scope.access = ERHIAccessFlags::TRANSFER_READ;
                return true;
            case BufferAccessType::TransferDestination:
                scope.stages = ERHIPipelineStageFlags::PS_TRANSFER;
                scope.access = ERHIAccessFlags::TRANSFER_WRITE;
                return true;
            case BufferAccessType::VertexBuffer:
                scope.stages = ERHIPipelineStageFlags::PS_VERTEX_INPUT;
                scope.access = ERHIAccessFlags::VERTEX_ATTRIBUTE_READ;
                return true;
            case BufferAccessType::IndexBuffer:
                scope.stages = ERHIPipelineStageFlags::PS_VERTEX_INPUT;
                scope.access = ERHIAccessFlags::INDEX_READ;
                return true;
            case BufferAccessType::IndirectArgument:
                scope.stages = ERHIPipelineStageFlags::PS_DRAW_INDIRECT;
                scope.access = ERHIAccessFlags::INDIRECT_COMMAND_READ;
                return true;
            case BufferAccessType::ShaderRead:
                if (!ShaderStages(domain.work, scope.stages, error)) {
                    return false;
                }
                // ShaderRead covers both uniform and storage-buffer reads.
                // Vulkan's SHADER_READ does not include UNIFORM_READ.
                scope.access = Or(ERHIAccessFlags::SHADER_READ, ERHIAccessFlags::UNIFORM_READ);
                return true;
            case BufferAccessType::Storage:
                if (!ShaderStages(domain.work, scope.stages, error)) {
                    return false;
                }
                if (HasRead(access)) {
                    scope.access = Or(scope.access, ERHIAccessFlags::SHADER_READ);
                }
                if (HasWrite(access)) {
                    scope.access = Or(scope.access, ERHIAccessFlags::SHADER_WRITE);
                }
                return true;
            case BufferAccessType::AccelerationStructureBuildInput:
                scope.stages = ERHIPipelineStageFlags::PS_ACCELERATION_STRUCTURE_BUILD;
                // Builds read raw geometry/instance data as shader reads and
                // referenced acceleration structures as AS reads.
                scope.access =
                    Or(ERHIAccessFlags::ACCELERATION_STRUCTURE_READ_BIT, ERHIAccessFlags::SHADER_READ);
                return true;
            case BufferAccessType::AccelerationStructureRead:
                if (!ShaderStages(domain.work, scope.stages, error)) {
                    return false;
                }
                scope.access = ERHIAccessFlags::ACCELERATION_STRUCTURE_READ_BIT;
                return true;
            case BufferAccessType::AccelerationStructureWrite:
                scope.stages = ERHIPipelineStageFlags::PS_ACCELERATION_STRUCTURE_BUILD;
                scope.access = ERHIAccessFlags::ACCELERATION_STRUCTURE_WRITE_BIT;
                return true;
            case BufferAccessType::Unspecified:
                break;
        }
    }
    error = "unsupported resource state";
    return false;
}

[[nodiscard]] ETextureAspectFlags LowerAspects(TextureAspect aspects) noexcept {
    ETextureAspectFlags result = ETextureAspectFlags::NONE;
    const auto          mask   = static_cast<uint8>(aspects);
    if ((mask & static_cast<uint8>(TextureAspect::Color)) != 0) {
        result = Or(result, ETextureAspectFlags::COLOR);
    }
    if ((mask & static_cast<uint8>(TextureAspect::Depth)) != 0) {
        result = Or(result, ETextureAspectFlags::DEPTH_SLICE);
    }
    if ((mask & static_cast<uint8>(TextureAspect::Stencil)) != 0) {
        result = Or(result, ETextureAspectFlags::STENCIL_SLICE);
    }
    return result;
}

} // namespace RenderGraphLoweringDetail

using namespace RenderGraphLoweringDetail;

void RenderGraphLowering::Lowerer::WidenReadScope(
    RenderGraph::ResourceHandle resource,
    const ResourceState&        state,
    const ExecutionDomain&      domain,
    AccessMode                  access,
    Scope&                      scope
) const {
    if (!HasRead(access) || HasWrite(access) || !IsShaderReadState(state)) {
        return;
    }
    const auto native_queue = graph.queue_topology.Resolve(domain.queue).native_queue_id;
    const auto stages       = shader_read_stages.find({resource.resource_id, native_queue, state});
    if (stages != shader_read_stages.end()) {
        scope.stages |= stages->second;
    }
    if ((scope.stages & ERHIPipelineStageFlags::PS_ALL_COMMANDS) != ERHIPipelineStageFlags::PS_NONE) {
        scope.stages = ERHIPipelineStageFlags::PS_ALL_COMMANDS;
    }
}

bool RenderGraphLowering::Lowerer::BuildPassesAndKeepalive() {
    candidate.Clear();
    candidate.queue_syncs = std::move(lowered_queue_syncs);
    candidate.prologue.reserve(compiled.prologue_barriers.size());
    candidate.passes.reserve(compiled.execution_order.size());
    pass_instruction_indices.assign(graph.passes.size(), RenderGraph::InvalidIndex);
    for (const auto pass : compiled.execution_order) {
        if (!graph.IsValidPass(pass)) {
            return Fail("execution order references an invalid pass");
        }
        if (pass_queue_batch[pass.pass_id] != RenderGraph::InvalidIndex) {
            pass_instruction_indices[pass.pass_id] = static_cast<uint32>(candidate.passes.size());
            candidate.passes.push_back(PassInstructions{.pass = pass});
        }
    }

    std::pmr::vector<std::pmr::vector<RenderGraph::ResourceHandle>> resources_by_pass(
        graph.passes.size(), &scratch
    );
    shader_read_stages.clear();
    for (const auto& access : compiled.accesses) {
        if (graph.resources[access.resource.resource_id].kind != ResourceKind::Token) {
            const auto binding = BindingFor(access.resource);
            Scope      scope;
            if (!MapScope(access.state, access.mode, access.domain, scope, error)) {
                return false;
            }
            if (HasRead(access.mode) && !HasWrite(access.mode) &&
                IsShaderReadState(access.state)) {
                const auto native_queue = graph.queue_topology.Resolve(access.domain.queue).native_queue_id;
                shader_read_stages[{access.resource.resource_id, native_queue, access.state}] |= scope.stages;
            }
            RHIResourceAccess declaration;
            declaration.state = {scope.stages, scope.access, scope.layout};
            if (binding.kind == ResourceKind::Texture && binding.texture) {
                const auto& range = std::get<RenderGraph::TextureRange>(access.range);
                TextureView view(binding.texture);
                if (range.mip_first > 255 || range.mip_count > 255 || range.layer_first > 255 || range.layer_count > 255) {
                    return Fail("resource access range cannot be represented by an RHI view");
                }
                view.mip_level              = static_cast<uint8>(range.mip_first);
                view.num_mips               = static_cast<uint8>(range.mip_count);
                view.array_layer            = static_cast<uint8>(range.layer_first);
                view.num_array              = static_cast<uint8>(range.layer_count);
                declaration.resource        = view;
                declaration.texture_aspects = static_cast<ETextureAspectFlags>(range.aspects);
                FindMutablePass(access.pass)->accesses.push_back(declaration);
            } else if (binding.kind == ResourceKind::Buffer && binding.buffer) {
                const auto& range    = std::get<RenderGraph::BufferRange>(access.range);
                declaration.resource = BufferView(binding.buffer.Get(), range.offset, range.size, 1);
                FindMutablePass(access.pass)->accesses.push_back(declaration);
            }
            auto& resources = resources_by_pass[access.pass.pass_id];
            // Compiler emits each pass in resource/cell order; retain one binding per resource.
            if (resources.empty() || resources.back() != access.resource) {
                resources.push_back(access.resource);
            }
        }
    }
    for (const auto& barrier : compiled.barriers) {
        if (!barrier.export_boundary || !HasRead(barrier.after_access) || HasWrite(barrier.after_access)) {
            continue;
        }
        Scope scope;
        if (!MapScope(barrier.after_state, barrier.after_access, barrier.dst_domain, scope, error)) {
            return false;
        }
        if (IsShaderReadState(barrier.after_state)) {
            const auto native_queue = graph.queue_topology.Resolve(barrier.dst_domain.queue).native_queue_id;
            shader_read_stages[{barrier.resource.resource_id, native_queue, barrier.after_state}] |= scope.stages;
        }
    }
    for (auto& pass_entry : candidate.passes) {
        auto& resources = resources_by_pass[pass_entry.pass.pass_id];
        for (const auto resource : graph.passes[pass_entry.pass.pass_id].references) {
            if (graph.resources[resource.resource_id].kind != ResourceKind::Token) {
                resources.push_back(resource);
            }
        }
        if (!graph.passes[pass_entry.pass.pass_id].references.empty()) {
            std::sort(
                resources.begin(),
                resources.end(),
                [](RenderGraph::ResourceHandle lhs, RenderGraph::ResourceHandle rhs) {
                    return lhs.resource_id < rhs.resource_id;
                }
            );
            resources.erase(
                std::unique(
                    resources.begin(),
                    resources.end(),
                    [](RenderGraph::ResourceHandle lhs, RenderGraph::ResourceHandle rhs) {
                        return lhs.resource_id == rhs.resource_id;
                    }
                ),
                resources.end()
            );
        }
        pass_entry.keepalive.reserve(resources.size());
        for (const auto resource : resources) {
            MOER_RDG_COUNT(KeepaliveBindings, 1);
            pass_entry.keepalive.push_back(BindingFor(resource));
        }
    }
    return true;
}

bool RenderGraphLowering::Lowerer::ConvertAndPlaceBarriers() {
    std::pmr::vector<uint32> execution_position(
        graph.passes.size(),
        RenderGraph::InvalidIndex,
        &scratch
    );
    for (uint32 position = 0; position < compiled.execution_order.size(); ++position) {
        execution_position[compiled.execution_order[position].pass_id] = position;
    }

    auto lower_instruction = [&](uint32 barrier_index, LoweredInstruction& instruction,
                                 RenderGraph::PassHandle& epilogue_source) {
        const auto& barrier = compiled.barriers[barrier_index];
        bool queue_acquire = false;
        if (!graph.IsValidResource(barrier.resource)) {
            error = "barrier references an invalid resource";
            return false;
        }
        const auto& resource = graph.resources[barrier.resource.resource_id];
        if (resource.kind == ResourceKind::Token) {
            error = "token barrier cannot be physically lowered";
            return false;
        }
        if (barrier.queue_dependency &&
            (!barrier.src_pass.IsValid() || !barrier.dst_pass.IsValid())) {
            error =
                "cross-queue external boundary lacks a managed synchronization endpoint";
            return false;
        }
        if (barrier.queue_ownership &&
            (!barrier.queue_dependency || barrier.import_boundary ||
             barrier.export_boundary || barrier.transient_alias ||
             barrier.sources.empty() || !barrier.src_pass.IsValid() ||
             !barrier.dst_pass.IsValid())) {
            error =
                "queue-family ownership requires one internal managed source "
                "frontier and destination";
            return false;
        }
        if (barrier.queue_dependency) {
            for (const auto& source : barrier.sources) {
                if (!graph.IsValidPass(source.pass)) {
                    error = "queue barrier contains an invalid source pass";
                    return false;
                }
                const uint32 signal_batch =
                    pass_queue_batch[source.pass.pass_id];
                const uint32 wait_batch =
                    pass_queue_batch[barrier.dst_pass.pass_id];
                if (signal_batch == RenderGraph::InvalidIndex ||
                    wait_batch == RenderGraph::InvalidIndex) {
                    error = "queue barrier source or destination has no queue batch";
                    return false;
                }
                if (compiled.queue_batches[signal_batch].queue.native_queue_id ==
                    compiled.queue_batches[wait_batch].queue.native_queue_id) {
                    continue;
                }
                queue_acquire = true;
                const auto sync = std::find_if(
                    compiled.queue_syncs.begin(),
                    compiled.queue_syncs.end(),
                    [&](const RenderGraph::CompiledQueueSync& candidate) {
                        return candidate.signal_batch == signal_batch &&
                               candidate.wait_batch == wait_batch &&
                               candidate.gpu_wait_required &&
                               std::find(
                                   candidate.barriers.begin(),
                                   candidate.barriers.end(),
                                   barrier_index
                               ) != candidate.barriers.end();
                    }
                );
                if (sync == compiled.queue_syncs.end()) {
                    error =
                        "queue barrier is not correlated with an executable GPU sync";
                    return false;
                }
            }
        }
        if (barrier.source_state_unknown) {
            error = "barrier source state is unknown";
            return false;
        }
        if (RenderGraph::IsUnspecified(barrier.before_state) || RenderGraph::IsUnspecified(barrier.after_state)) {
            error = "barrier contains Unspecified state";
            return false;
        }
        if (!IsKnownAccess(barrier.before_access) || !IsKnownAccess(barrier.after_access)) {
            error = "barrier contains Unknown access";
            return false;
        }
        if (barrier.dst_pass.IsValid()) {
            if (!graph.IsValidPass(barrier.dst_pass) ||
                !SupportedQueue(barrier.dst_domain.queue)) {
                error = "barrier destination is not a supported GPU pass";
                return false;
            }
        } else if (!barrier.export_boundary ||
                   !SupportedQueue(barrier.dst_domain.queue)) {
            error = "barrier has no managed supported destination";
            return false;
        }

        instruction = LoweredInstruction{
            .instruction_kind        = InstructionKind::Barrier,
            .correlation_id          = barrier_index,
            .barrier_index           = barrier_index,
            .resource                = barrier.resource,
            .resource_kind           = resource.kind,
            .range                   = barrier.range,
            .texture_aspects         = resource.kind == ResourceKind::Texture ?
                                           LowerAspects(std::get<RenderGraph::TextureRange>(barrier.range).aspects) :
                                           ETextureAspectFlags::NONE,
            .physical                = BindingFor(barrier.resource),
            .src_pass                = barrier.src_pass,
            .dst_pass                = barrier.dst_pass,
            .before_state            = barrier.before_state,
            .after_state             = barrier.after_state,
            .before_access           = barrier.before_access,
            .after_access            = barrier.after_access,
            .state_transition        = barrier.state_transition,
            .memory_dependency       = barrier.memory_dependency,
            .execution_dependency    = barrier.execution_dependency,
            .discard_previous_contents = barrier.discard_previous_contents,
            .import_boundary         = barrier.import_boundary,
            .export_boundary         = barrier.export_boundary,
            .transient_alias         = barrier.transient_alias,
            .queue_acquire           = queue_acquire,
        };

        if (resource.kind == ResourceKind::Texture) {
            const auto& texture = std::get<RenderGraph::TextureRange>(barrier.range);
            if (texture.aspects == TextureAspect::None ||
                texture.mip_count == RenderGraph::RemainingTextureRange ||
                texture.layer_count == RenderGraph::RemainingTextureRange) {
                error = "texture barrier range is not fully normalized";
                return false;
            }
        } else if (std::get<RenderGraph::BufferRange>(barrier.range).size == RenderGraph::RemainingBufferRange) {
            error = "buffer barrier range is not fully normalized";
            return false;
        }

        // Only exports need a placement frontier. Consume it while mapping source
        // scopes; the executable instruction needs neither a copy nor a borrowed span.
        const auto track_epilogue_source = [&](RenderGraph::PassHandle source) {
            if (!epilogue[barrier_index]) {
                return true;
            }
            if (!graph.IsValidPass(source) ||
                execution_position[source.pass_id] == RenderGraph::InvalidIndex) {
                error = "epilogue barrier source is not in execution order";
                return false;
            }
            if (!epilogue_source.IsValid() ||
                execution_position[source.pass_id] > execution_position[epilogue_source.pass_id]) {
                epilogue_source = source;
            }
            return true;
        };
        if (!barrier.sources.empty()) {
            bool first_source = true;
            for (const auto& source : barrier.sources) {
                if (!graph.IsValidPass(source.pass) ||
                    !SupportedQueue(source.domain.queue) ||
                    !IsKnownAccess(source.access) || RenderGraph::IsUnspecified(source.state)) {
                    error = "barrier fan-in contains an unsupported source";
                    return false;
                }
                Scope source_scope{};
                if (!MapScope(source.state, source.access, source.domain, source_scope, error)) {
                    return false;
                }
                if (!track_epilogue_source(source.pass)) {
                    return false;
                }
                const uint32 source_batch =
                    pass_queue_batch[source.pass.pass_id];
                const uint32 destination_batch =
                    barrier.dst_pass.IsValid() ?
                        pass_queue_batch[barrier.dst_pass.pass_id] :
                        RenderGraph::InvalidIndex;
                const bool contributes_local_scope =
                    barrier.queue_ownership || !instruction.queue_acquire ||
                    (source_batch != RenderGraph::InvalidIndex &&
                     destination_batch != RenderGraph::InvalidIndex &&
                     compiled.queue_batches[source_batch]
                             .queue.native_queue_id ==
                         compiled.queue_batches[destination_batch]
                             .queue.native_queue_id);
                if (!contributes_local_scope) {
                    continue;
                }
                if (first_source) {
                    instruction.source = source_scope;
                    first_source = false;
                } else {
                    instruction.source.stages =
                        Or(instruction.source.stages, source_scope.stages);
                    instruction.source.access =
                        Or(instruction.source.access, source_scope.access);
                }
            }
            if (resource.kind == ResourceKind::Texture) {
                if (!TextureLayoutFor(
                        std::get<TextureAccessType>(barrier.before_state),
                        instruction.source.layout,
                        error
                    )) {
                    return false;
                }
            }
            instruction.source.has_texture_layout = resource.kind == ResourceKind::Texture;
        } else {
            if (!MapScope(
                    barrier.before_state,
                    barrier.before_access,
                    barrier.src_domain,
                    instruction.source,
                    error
                )) {
                return false;
            }
            if (barrier.src_pass.IsValid() && !track_epilogue_source(barrier.src_pass)) {
                return false;
            }
        }
        if (!MapScope(
                barrier.after_state,
                barrier.after_access,
                barrier.dst_domain,
                instruction.destination,
                error
            )) {
            return false;
        }
        // A compatible read sequence does not receive a new barrier at each
        // shader-stage change. Establish visibility for every declared shader
        // reader on this native queue at the first read transition instead.
        // Other queues keep their own semaphore/acquire visibility scopes.
        WidenReadScope(barrier.resource, barrier.after_state, barrier.dst_domain, barrier.after_access, instruction.destination);
        if (instruction.queue_acquire && barrier.sources.empty()) {
            // The semaphore wait supplies the cross-queue memory dependency.
            // This destination-local barrier performs visibility/layout
            // adoption without pretending its source scope executes on the
            // consumer queue.
            instruction.source.stages = ERHIPipelineStageFlags::PS_NONE;
            instruction.source.access = ERHIAccessFlags::UNDEFINED;
        }
        if (instruction.discard_previous_contents && !RenderGraph::IsUndefined(barrier.before_state)) {
            error = "discard flag requires an Undefined source state";
            return false;
        }
        return true;
    };

    uint32 next_synthetic_sync_id =
        static_cast<uint32>(compiled.queue_syncs.size());
    auto find_lowered_sync =
        [&](uint32 signal_batch,
            uint32 wait_batch) -> QueueSyncInstruction* {
        const auto found = std::find_if(
            candidate.queue_syncs.begin(),
            candidate.queue_syncs.end(),
            [&](const QueueSyncInstruction& sync) {
                return sync.signal_batch == signal_batch &&
                       sync.wait_batch == wait_batch;
            }
        );
        return found == candidate.queue_syncs.end() ? nullptr : &*found;
    };
    auto append_unique_barrier =
        [](std::vector<uint32>& barriers, uint32 barrier_index) {
            if (std::find(barriers.begin(), barriers.end(), barrier_index) ==
                barriers.end()) {
                barriers.push_back(barrier_index);
            }
        };
    auto ensure_ownership_join =
        [&](uint32 signal_batch,
            uint32 wait_batch,
            uint32 barrier_index) {
            if (signal_batch >= compiled.queue_batches.size() ||
                wait_batch >= compiled.queue_batches.size() ||
                signal_batch >= wait_batch) {
                error =
                    "ownership fan-in join is not a forward queue-batch edge";
                return false;
            }
            const auto& signal = compiled.queue_batches[signal_batch];
            const auto& wait   = compiled.queue_batches[wait_batch];
            if (signal.queue.native_queue_id ==
                wait.queue.native_queue_id) {
                error =
                    "ownership fan-in join redundantly targets one native queue";
                return false;
            }
            if (auto* existing =
                    find_lowered_sync(signal_batch, wait_batch);
                existing != nullptr) {
                append_unique_barrier(
                    existing->ownership_join_barriers,
                    barrier_index
                );
                return true;
            }
            candidate.queue_syncs.push_back(QueueSyncInstruction{
                .correlation_id = next_synthetic_sync_id++,
                .signal_pass    = signal.passes.back(),
                .wait_pass      = wait.passes.front(),
                .signal_queue   = signal.queue,
                .wait_queue     = wait.queue,
                .signal_batch   = signal_batch,
                .wait_batch     = wait_batch,
                .synthetic_ownership_join = true,
                .ownership_join_barriers = {barrier_index},
            });
            return true;
        };

    for (uint32 barrier_index = 0; barrier_index < compiled.barriers.size(); ++barrier_index) {
        const auto& barrier = compiled.barriers[barrier_index];
        if (prologue[barrier_index] && epilogue[barrier_index]) {
            return Fail("one barrier cannot be both prologue and epilogue");
        }
        if (prologue[barrier_index]) {
            if (!barrier.import_boundary || barrier.src_pass.IsValid() ||
                !barrier.dst_pass.IsValid() || before_occurrences[barrier_index] != 1) {
                return Fail("prologue barrier has inconsistent placement metadata");
            }
        } else if (epilogue[barrier_index]) {
            if (!barrier.export_boundary || barrier.dst_pass.IsValid() ||
                before_occurrences[barrier_index] != 0) {
                return Fail("epilogue barrier has inconsistent placement metadata");
            }
        } else if (!barrier.dst_pass.IsValid() || before_occurrences[barrier_index] != 1) {
            return Fail("internal barrier does not have exactly one before-pass placement");
        }

        LoweredInstruction instruction{};
        RenderGraph::PassHandle epilogue_source{};
        if (!lower_instruction(barrier_index, instruction, epilogue_source)) {
            return Fail("barrier " + std::to_string(barrier_index) + ": " + std::move(error));
        }
        if (barrier.queue_ownership) {
            const uint32 destination_batch =
                pass_queue_batch[barrier.dst_pass.pass_id];
            if (destination_batch == RenderGraph::InvalidIndex ||
                destination_batch >= compiled.queue_batches.size()) {
                return Fail(
                    "ownership destination has no managed queue batch"
                );
            }
            const auto& destination_binding =
                compiled.queue_batches[destination_batch].queue;

            struct SourceNativeTail {
                uint32 native_queue_id = 0;
                uint32 batch           = RenderGraph::InvalidIndex;
            };
            std::vector<SourceNativeTail> source_tails{};
            uint32                        source_family = RenderGraph::InvalidIndex;
            for (const auto& source : barrier.sources) {
                if (!graph.IsValidPass(source.pass)) {
                    return Fail(
                        "ownership source frontier contains an invalid pass"
                    );
                }
                const uint32 source_batch =
                    pass_queue_batch[source.pass.pass_id];
                if (source_batch == RenderGraph::InvalidIndex ||
                    source_batch >= compiled.queue_batches.size() ||
                    source_batch >= destination_batch) {
                    return Fail(
                        "ownership source is not a forward managed queue batch"
                    );
                }
                const auto& source_binding =
                    compiled.queue_batches[source_batch].queue;
                if (source_binding.queue != source.domain.queue) {
                    return Fail(
                        "ownership source domain disagrees with its queue batch"
                    );
                }
                if (source_family == RenderGraph::InvalidIndex) {
                    source_family = source_binding.family_id;
                } else if (source_family != source_binding.family_id) {
                    return Fail(
                        "ownership source frontier spans multiple queue families"
                    );
                }
                auto tail = std::find_if(
                    source_tails.begin(),
                    source_tails.end(),
                    [&](const SourceNativeTail& candidate_tail) {
                        return candidate_tail.native_queue_id ==
                               source_binding.native_queue_id;
                    }
                );
                if (tail == source_tails.end()) {
                    source_tails.push_back(SourceNativeTail{
                        .native_queue_id = source_binding.native_queue_id,
                        .batch           = source_batch,
                    });
                } else {
                    tail->batch = std::max(tail->batch, source_batch);
                }
            }
            if (source_tails.empty() ||
                source_family == RenderGraph::InvalidIndex ||
                source_family == destination_binding.family_id) {
                return Fail(
                    "ownership transfer does not cross two distinct queue families"
                );
            }

            const auto release_tail = std::max_element(
                source_tails.begin(),
                source_tails.end(),
                [](const SourceNativeTail& lhs,
                   const SourceNativeTail& rhs) {
                    return lhs.batch < rhs.batch;
                }
            );
            const uint32 release_batch = release_tail->batch;
            const auto& release_binding =
                compiled.queue_batches[release_batch].queue;
            if (release_binding.family_id != source_family ||
                release_binding.native_queue_id ==
                    destination_binding.native_queue_id) {
                return Fail(
                    "ownership release owner disagrees with the source family "
                    "or destination native queue"
                );
            }

            for (const SourceNativeTail& tail : source_tails) {
                if (tail.native_queue_id ==
                    release_binding.native_queue_id) {
                    continue;
                }
                if (!ensure_ownership_join(
                        tail.batch,
                        release_batch,
                        barrier_index
                    )) {
                    return Fail(
                        "barrier " + std::to_string(barrier_index) +
                        ": " + std::move(error)
                    );
                }
            }

            QueueSyncInstruction* transfer_sync =
                find_lowered_sync(release_batch, destination_batch);
            if (transfer_sync == nullptr ||
                transfer_sync->signal_queue != release_binding ||
                transfer_sync->wait_queue != destination_binding) {
                return Fail(
                    "ownership release is not correlated with its "
                    "release-to-acquire GPU sync"
                );
            }
            append_unique_barrier(
                transfer_sync->ownership_transfer_barriers,
                barrier_index
            );

            auto* release_pass = FindMutablePass(
                compiled.queue_batches[release_batch].passes.back()
            );
            auto* acquire_pass = FindMutablePass(barrier.dst_pass);
            if (release_pass == nullptr || acquire_pass == nullptr) {
                return Fail(
                    "ownership release/acquire endpoint is not a GPU pass"
                );
            }

            LoweredInstruction release = instruction;
            release.instruction_kind = InstructionKind::QueueRelease;
            release.queue_acquire = false;
            release.transfer_source = release_binding;
            release.transfer_destination = destination_binding;

            LoweredInstruction acquire = instruction;
            acquire.instruction_kind = InstructionKind::QueueAcquire;
            acquire.queue_acquire = true;
            acquire.transfer_source = release_binding;
            acquire.transfer_destination = destination_binding;

            const auto keepalive = std::find_if(
                release_pass->keepalive.begin(),
                release_pass->keepalive.end(),
                [&](const PhysicalBinding& binding) {
                    return binding.resource == instruction.physical.resource &&
                           binding.Identity() == instruction.physical.Identity();
                }
            );
            if (keepalive == release_pass->keepalive.end()) {
                release_pass->keepalive.push_back(instruction.physical);
            }
            MOER_RDG_COUNT(InstructionGrowths, release_pass->after.size() == release_pass->after.capacity());
            release_pass->after.push_back(std::move(release));
            MOER_RDG_COUNT(InstructionGrowths, acquire_pass->before.size() == acquire_pass->before.capacity());
            acquire_pass->before.push_back(std::move(acquire));
            continue;
        }
        if (prologue[barrier_index]) {
            MOER_RDG_COUNT(InstructionGrowths, candidate.prologue.size() == candidate.prologue.capacity());
            candidate.prologue.push_back(std::move(instruction));
            continue;
        }
        if (epilogue[barrier_index]) {
            if (!epilogue_source.IsValid()) {
                // An imported range that no surviving pass touches already
                // satisfies an unchanged read boundary. It needs no command.
                if (instruction.before_state == instruction.after_state &&
                    instruction.before_access == RenderGraph::AccessMode::Read &&
                    instruction.after_access == RenderGraph::AccessMode::Read && !barrier.queue_ownership &&
                    !barrier.queue_dependency && !instruction.state_transition &&
                    !instruction.memory_dependency && !instruction.execution_dependency) {
                    continue;
                }
                return Fail(
                    "epilogue barrier has no managed source pass on resource '" +
                    graph.resources[instruction.resource.resource_id].name + "'"
                );
            }
            auto* pass = FindMutablePass(epilogue_source);
            if (pass == nullptr) {
                return Fail("epilogue barrier source is not a GPU pass");
            }
            MOER_RDG_COUNT(InstructionGrowths, pass->after.size() == pass->after.capacity());
            pass->after.push_back(std::move(instruction));
            continue;
        }
        auto* pass = FindMutablePass(barrier.dst_pass);
        if (pass == nullptr) {
            return Fail("barrier destination is not a GPU pass");
        }
        MOER_RDG_COUNT(InstructionGrowths, pass->before.size() == pass->before.capacity());
        pass->before.push_back(std::move(instruction));
    }
    return true;
}

bool RenderGraphLowering::Lowerer::Run() {
    ProfileDump::ScopedCpuProfile profile_scope("RenderGraph.Lower", graph.name);
    MOER_RDG_PHASE_SEQUENCE("RenderGraph.Lower.ValidatePlan");
    output.Clear();
    error.clear();

    if (!ValidateExecutionAndQueuePlan() ||
        !ValidateResourcesAndBoundaries() ||
        !ValidateAliasAndBarrierPlacements()) {
        return false;
    }

    MOER_RDG_PHASE_NEXT("RenderGraph.Lower.BuildPassesAndKeepalive");
    if (!BuildPassesAndKeepalive()) {
        return false;
    }

    MOER_RDG_PHASE_NEXT("RenderGraph.Lower.ConvertAndPlaceBarriers");
    if (!ConvertAndPlaceBarriers()) {
        return false;
    }

    MOER_RDG_PHASE_NEXT("RenderGraph.Lower.ValidateBoundariesAndTransfers");
    if (!ValidateBoundariesAndTransfers()) {
        return false;
    }

    MOER_RDG_PHASE_NEXT("RenderGraph.Lower.CommitAndDestroyScratch");
    output = std::move(candidate);
    error.clear();
    return true;
}

bool RenderGraphLowering::Lower(
    const RenderGraph& graph,
    LoweredPlan&       output,
    std::string&       error
) {
    return Lowerer(graph, output, error).Run();
}

} // namespace Moer::Render
