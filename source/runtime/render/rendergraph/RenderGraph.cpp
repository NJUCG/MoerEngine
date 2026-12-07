#include "rendergraph/RenderGraph.h"
#include "misc/Types.h"
#include "profile/ProfileScope.h"
#include "rendergraph/RenderGraphCompiler.h"
#include "rendergraph/RenderGraphInternal.h"
#include "rhi/RHI.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <string>
#include <utility>

namespace Moer::Render {

namespace {

std::atomic<uint64> s_next_graph_id{1};

[[nodiscard]] bool IsValidTextureDesc(const RenderGraph::TextureDesc& desc) {
    const auto aspect_mask = static_cast<uint8>(desc.aspects);
    const auto known_mask  = static_cast<uint8>(RenderGraph::TextureAspect::All);
    return desc.mip_count != 0 && desc.layer_count != 0 && aspect_mask != 0 &&
           (aspect_mask & known_mask) == aspect_mask;
}

template<typename BoundaryState>
[[nodiscard]] RenderGraph::ResourceState ToResourceState(const BoundaryState& state) {
    return std::visit([](auto value) -> RenderGraph::ResourceState { return value; }, state);
}

} // namespace

RenderGraph::RenderGraph(std::string_view graph_name) :
    RenderGraph(graph_name, QueueTopology::SingleQueue()) {}

RenderGraph::QueueTopology RenderGraph::QueueTopology::FromRHI() {
    const RHIQueueTopology topology = RenderDevice::Get().GetQueueTopology();
    auto convert = [](QueueRole role, const RHIQueueBinding& binding) {
        return QueueBinding{
            .role            = role,
            .native_queue_id = binding.native_queue_id,
            .family_id       = binding.family_id,
            .available       = binding.available,
        };
    };
    return QueueTopology{
        .graphics = convert(QueueRole::Graphics, topology.graphics),
        .compute  = convert(QueueRole::Compute, topology.compute),
        .copy     = convert(QueueRole::Copy, topology.copy),
    };
}

RenderGraph::RenderGraph(std::string_view graph_name, QueueTopology topology) :
    name(graph_name),
    queue_topology(topology),
    graph_id(s_next_graph_id.fetch_add(1, std::memory_order_relaxed)) {
    assert(graph_id != InvalidGraphId && "RenderGraph id counter wrapped.");
}

RenderGraph::PassBuilder& RenderGraph::PassBuilder::Read(ResourceHandle resource, std::string_view) {
    const ResourceRange typed_range =
        graph.IsValidResource(resource) ?
            RenderGraph::WholeResourceRange(graph.resources[resource.resource_id].kind) :
            ResourceRange{std::monostate{}};
    graph.AddAccess(
        pass_index,
        resource,
        AccessMode::Read,
        typed_range,
        RenderGraph::UnspecifiedResourceState(RenderGraph::GetRangeKind(typed_range)),
        false,
        false
    );
    return *this;
}

RenderGraph::PassBuilder& RenderGraph::PassBuilder::Write(ResourceHandle resource, std::string_view) {
    const ResourceRange typed_range =
        graph.IsValidResource(resource) ?
            RenderGraph::WholeResourceRange(graph.resources[resource.resource_id].kind) :
            ResourceRange{std::monostate{}};
    graph.AddAccess(
        pass_index,
        resource,
        AccessMode::Write,
        typed_range,
        RenderGraph::UnspecifiedResourceState(RenderGraph::GetRangeKind(typed_range)),
        false,
        false
    );
    return *this;
}

RenderGraph::PassBuilder& RenderGraph::PassBuilder::Read(TextureHandle resource, TextureRange range) {
    graph.AddAccess(pass_index, resource.Untyped(), AccessMode::Read, range, ResourceState{TextureAccessType::Unspecified}, true, false);
    return *this;
}

RenderGraph::PassBuilder& RenderGraph::PassBuilder::Write(TextureHandle resource, TextureRange range) {
    graph.AddAccess(pass_index, resource.Untyped(), AccessMode::Write, range, ResourceState{TextureAccessType::Unspecified}, true, false);
    return *this;
}

RenderGraph::PassBuilder& RenderGraph::PassBuilder::ReadWrite(TextureHandle resource, TextureRange range) {
    graph.AddAccess(pass_index, resource.Untyped(), AccessMode::ReadWrite, range, ResourceState{TextureAccessType::Unspecified}, true, false);
    return *this;
}

RenderGraph::PassBuilder&
RenderGraph::PassBuilder::Read(TextureHandle resource, TextureAccessType type, TextureRange range) {
    graph.AddAccess(pass_index, resource.Untyped(), AccessMode::Read, range, ResourceState{type}, true, true);
    return *this;
}

RenderGraph::PassBuilder&
RenderGraph::PassBuilder::Write(TextureHandle resource, TextureAccessType type, TextureRange range) {
    graph.AddAccess(pass_index, resource.Untyped(), AccessMode::Write, range, ResourceState{type}, true, true);
    return *this;
}

RenderGraph::PassBuilder&
RenderGraph::PassBuilder::ReadWrite(TextureHandle resource, TextureAccessType type, TextureRange range) {
    graph.AddAccess(pass_index, resource.Untyped(), AccessMode::ReadWrite, range, ResourceState{type}, true, true);
    return *this;
}

RenderGraph::PassBuilder& RenderGraph::PassBuilder::Read(BufferHandle resource, BufferRange range) {
    graph.AddAccess(pass_index, resource.Untyped(), AccessMode::Read, range, ResourceState{BufferAccessType::Unspecified}, true, false);
    return *this;
}

RenderGraph::PassBuilder& RenderGraph::PassBuilder::Write(BufferHandle resource, BufferRange range) {
    graph.AddAccess(pass_index, resource.Untyped(), AccessMode::Write, range, ResourceState{BufferAccessType::Unspecified}, true, false);
    return *this;
}

RenderGraph::PassBuilder& RenderGraph::PassBuilder::ReadWrite(BufferHandle resource, BufferRange range) {
    graph.AddAccess(pass_index, resource.Untyped(), AccessMode::ReadWrite, range, ResourceState{BufferAccessType::Unspecified}, true, false);
    return *this;
}

RenderGraph::PassBuilder&
RenderGraph::PassBuilder::Read(BufferHandle resource, BufferAccessType type, BufferRange range) {
    graph.AddAccess(pass_index, resource.Untyped(), AccessMode::Read, range, ResourceState{type}, true, true);
    return *this;
}

RenderGraph::PassBuilder&
RenderGraph::PassBuilder::Write(BufferHandle resource, BufferAccessType type, BufferRange range) {
    graph.AddAccess(pass_index, resource.Untyped(), AccessMode::Write, range, ResourceState{type}, true, true);
    return *this;
}

RenderGraph::PassBuilder&
RenderGraph::PassBuilder::ReadWrite(BufferHandle resource, BufferAccessType type, BufferRange range) {
    graph.AddAccess(pass_index, resource.Untyped(), AccessMode::ReadWrite, range, ResourceState{type}, true, true);
    return *this;
}

RenderGraph::PassBuilder& RenderGraph::PassBuilder::Read(TokenHandle resource) {
    graph.AddAccess(pass_index, resource.Untyped(), AccessMode::Read, std::monostate{}, ResourceState{}, true, false);
    return *this;
}

RenderGraph::PassBuilder& RenderGraph::PassBuilder::Write(TokenHandle resource) {
    graph.AddAccess(pass_index, resource.Untyped(), AccessMode::Write, std::monostate{}, ResourceState{}, true, false);
    return *this;
}

RenderGraph::PassBuilder& RenderGraph::PassBuilder::ReadWrite(TokenHandle resource) {
    graph.AddAccess(pass_index, resource.Untyped(), AccessMode::ReadWrite, std::monostate{}, ResourceState{}, true, false);
    return *this;
}

RenderGraph::PassBuilder& RenderGraph::PassBuilder::Reference(ResourceHandle resource) {
    graph.AddReference(pass_index, resource);
    return *this;
}

RenderGraph::PassBuilder& RenderGraph::PassBuilder::DependsOn(PassHandle dependency) {
    graph.AddDependency(pass_index, dependency);
    return *this;
}

RenderGraph::PassBuilder& RenderGraph::PassBuilder::SideEffect() {
    graph.MarkSideEffect(pass_index);
    return *this;
}

RenderGraph::PassBuilder&
RenderGraph::PassBuilder::ExecuteOn(QueueRole queue, GpuWorkType work) {
    graph.SetExecutionDomain(pass_index, queue, work);
    return *this;
}

RenderGraph::PassBuilder& RenderGraph::PassBuilder::RecordWorkload(uint32 units) {
    if (!graph.InvalidateCompile()) { return *this; }
    if (pass_index >= graph.passes.size() || units == 0) {
        graph.declaration_errors.emplace_back("recording workload requires a valid pass and positive units");
        return *this;
    }
    graph.passes[pass_index].recording_workload = units;
    return *this;
}

RenderGraph::PassBuilder& RenderGraph::PassBuilder::TranslateSerialControl() {
    graph.SetPassTranslateExecutionClass(
        pass_index,
        ERHITranslateExecutionClass::SerialControl
    );
    return *this;
}

RenderGraph::ResourceHandle
RenderGraph::Import(std::string_view resource_name, ResourceKind kind, const void* physical_identity) {
    return ImportInternal(resource_name, kind, physical_identity, nullptr, nullptr);
}

RenderGraph::TextureHandle
RenderGraph::ImportTexture(std::string_view resource_name, const void* physical_identity, TextureDesc desc) {
    return TextureHandle{
        ImportInternal(resource_name, ResourceKind::Texture, physical_identity, &desc, nullptr)
    };
}

RenderGraph::TextureHandle
RenderGraph::ImportTexture(std::string_view resource_name, TextureRef texture, TextureDesc desc) {
    if (!texture.IsValid()) {
        InvalidateCompile();
        declaration_errors.emplace_back(
            "strong texture import requires a valid resource: " + std::string(resource_name)
        );
        return {};
    }
    const auto handle =
        ImportInternal(resource_name, ResourceKind::Texture, texture.Get(), &desc, nullptr);
    if (handle.IsValid()) {
        auto& resource = resources[handle.resource_id];
        if (resource.physical_texture.IsValid() &&
            resource.physical_texture.Get() != texture.Get()) {
            declaration_errors.emplace_back(
                "strong texture import conflicts with the canonical physical resource: " +
                std::string(resource_name)
            );
            return {};
        }
        resource.physical_texture = std::move(texture);
    }
    return TextureHandle{handle};
}

RenderGraph::BufferHandle
RenderGraph::ImportBuffer(std::string_view resource_name, const void* physical_identity, BufferDesc desc) {
    return BufferHandle{ImportInternal(resource_name, ResourceKind::Buffer, physical_identity, nullptr, &desc)
    };
}

RenderGraph::BufferHandle
RenderGraph::ImportBuffer(std::string_view resource_name, BufferRef buffer, BufferDesc desc) {
    if (!buffer.IsValid()) {
        InvalidateCompile();
        declaration_errors.emplace_back(
            "strong buffer import requires a valid resource: " + std::string(resource_name)
        );
        return {};
    }
    const auto handle =
        ImportInternal(resource_name, ResourceKind::Buffer, buffer.Get(), nullptr, &desc);
    if (handle.IsValid()) {
        auto& resource = resources[handle.resource_id];
        if (resource.physical_buffer.IsValid() &&
            resource.physical_buffer.Get() != buffer.Get()) {
            declaration_errors.emplace_back(
                "strong buffer import conflicts with the canonical physical resource: " +
                std::string(resource_name)
            );
            return {};
        }
        resource.physical_buffer = std::move(buffer);
    }
    return BufferHandle{handle};
}

RenderGraph::TokenHandle
RenderGraph::ImportToken(std::string_view resource_name, const void* physical_identity) {
    return TokenHandle{ImportInternal(resource_name, ResourceKind::Token, physical_identity, nullptr, nullptr)
    };
}

RenderGraph::ResourceHandle RenderGraph::ImportInternal(
    std::string_view   resource_name,
    ResourceKind       kind,
    const void*        physical_identity,
    const TextureDesc* texture_desc,
    const BufferDesc*  buffer_desc
) {
    if (!InvalidateCompile()) {
        return {};
    }
    if (resource_name.empty()) {
        declaration_errors.emplace_back("resource name cannot be empty");
        return {};
    }
    if (texture_desc != nullptr && !IsValidTextureDesc(*texture_desc)) {
        declaration_errors.emplace_back("typed texture descriptor is invalid: " + std::string(resource_name));
        return {};
    }
    if (buffer_desc != nullptr && buffer_desc->byte_size == 0) {
        declaration_errors.emplace_back(
            "typed buffer descriptor has zero byte size: " + std::string(resource_name)
        );
        return {};
    }

    // Names and physical identities are independent: an existing physical
    // resource must not hide a name already owned by another resource.
    const auto named = resource_names.find(resource_name);
    if (named != resource_names.end() &&
        (!physical_identity || resources[named->second].physical_identity != physical_identity)) {
        declaration_errors.emplace_back(
            "duplicate resource or alias name: " + std::string(resource_name)
        );
        return {};
    }
    const auto physical = imported_resource_ids.find(physical_identity);
    const uint32 index    = named != resource_names.end()           ? named->second :
                            physical != imported_resource_ids.end() ? physical->second :
                                                                      InvalidIndex;
    if (index != InvalidIndex) {
        auto& resource = resources[index];
        if (!resource.imported) {
            declaration_errors.emplace_back(
                "physical identity aliases transient resource: " + std::string(resource_name)
            );
            return {};
        }
        if (resource.kind != kind) {
            declaration_errors.emplace_back(
                "physical identity imported with different resource kinds: " + std::string(resource_name)
            );
            return {};
        }
        if (texture_desc != nullptr) {
            if (resource.typed_desc && resource.texture_desc != *texture_desc) {
                declaration_errors.emplace_back(
                    "physical texture alias imported with a different descriptor: " +
                    std::string(resource_name)
                );
                return {};
            }
            resource.texture_desc = *texture_desc;
            resource.typed_desc   = true;
        }
        if (buffer_desc != nullptr) {
            if (resource.typed_desc && resource.buffer_desc != *buffer_desc) {
                declaration_errors.emplace_back(
                    "physical buffer alias imported with a different descriptor: " +
                    std::string(resource_name)
                );
                return {};
            }
            resource.buffer_desc = *buffer_desc;
            resource.typed_desc  = true;
        }
        if (named == resource_names.end()) {
            resource.aliases.emplace_back(resource_name);
            resource_names.emplace(resource.aliases.back(), index);
        }
        return ResourceHandle{index, graph_id};
    }

    ResourceDeclaration resource{};
    resource.name              = resource_name;
    resource.kind              = kind;
    resource.physical_identity = physical_identity;
    resource.imported          = true;
    if (texture_desc != nullptr) {
        resource.texture_desc = *texture_desc;
        resource.typed_desc   = true;
    }
    if (buffer_desc != nullptr) {
        resource.buffer_desc = *buffer_desc;
        resource.typed_desc  = true;
    }
    resources.emplace_back(std::move(resource));
    const auto resource_id = static_cast<uint32>(resources.size() - 1);
    resource_names.emplace(resources.back().name, resource_id);
    if (physical_identity != nullptr) {
        imported_resource_ids.emplace(physical_identity, resource_id);
    }
    return ResourceHandle{resource_id, graph_id};
}

RenderGraph::ResourceHandle RenderGraph::CreateTransient(std::string_view resource_name, ResourceKind kind) {
    return CreateTransientInternal(resource_name, kind, nullptr, nullptr);
}

RenderGraph::TextureHandle
RenderGraph::CreateTransientTexture(std::string_view resource_name, TextureDesc desc) {
    return TextureHandle{CreateTransientInternal(resource_name, ResourceKind::Texture, &desc, nullptr)};
}

RenderGraph::BufferHandle
RenderGraph::CreateTransientBuffer(std::string_view resource_name, BufferDesc desc) {
    return BufferHandle{CreateTransientInternal(resource_name, ResourceKind::Buffer, nullptr, &desc)};
}

RenderGraph::TextureHandle RenderGraph::CreateTransientTexture(
    std::string_view               resource_name,
    const RGTransientTextureDesc& allocation_desc
) {
    if (!allocation_desc.IsValid()) {
        if (InvalidateCompile()) {
            declaration_errors.emplace_back(
                "transient texture allocation descriptor is invalid: " +
                std::string(resource_name)
            );
        }
        return {};
    }
    const TextureDesc logical_desc{
        .mip_count   = allocation_desc.mip_count,
        .layer_count = allocation_desc.PhysicalLayerCount(),
        .aspects     = RenderGraphDetail::RaiseTextureAspects(allocation_desc.aspect_flags),
    };
    const auto handle =
        TextureHandle{CreateTransientInternal(
            resource_name,
            ResourceKind::Texture,
            &logical_desc,
            nullptr
        )};
    if (handle.IsValid()) {
        resources[handle.handle.resource_id].transient_texture_desc =
            allocation_desc;
    }
    return handle;
}

RenderGraph::BufferHandle RenderGraph::CreateTransientBuffer(
    std::string_view              resource_name,
    const RGTransientBufferDesc& allocation_desc
) {
    if (!allocation_desc.IsValid()) {
        if (InvalidateCompile()) {
            declaration_errors.emplace_back(
                "transient buffer allocation descriptor is invalid: " +
                std::string(resource_name)
            );
        }
        return {};
    }
    const BufferDesc logical_desc{.byte_size = allocation_desc.ByteSize()};
    const auto handle =
        BufferHandle{CreateTransientInternal(
            resource_name,
            ResourceKind::Buffer,
            nullptr,
            &logical_desc
        )};
    if (handle.IsValid()) {
        resources[handle.handle.resource_id].transient_buffer_desc =
            allocation_desc;
    }
    return handle;
}

RenderGraph::TokenHandle RenderGraph::CreateTransientToken(std::string_view resource_name) {
    return TokenHandle{CreateTransientInternal(resource_name, ResourceKind::Token, nullptr, nullptr)};
}

TextureRef RenderGraph::GetPhysicalTexture(TextureHandle resource) const {
    if (!IsValidResource(resource.Untyped())) {
        return {};
    }
    const auto& declaration = resources[resource.handle.resource_id];
    return declaration.kind == ResourceKind::Texture ?
               declaration.physical_texture :
               TextureRef{};
}

BufferRef RenderGraph::GetPhysicalBuffer(BufferHandle resource) const {
    if (!IsValidResource(resource.Untyped())) {
        return {};
    }
    const auto& declaration = resources[resource.handle.resource_id];
    return declaration.kind == ResourceKind::Buffer ?
               declaration.physical_buffer :
               BufferRef{};
}

RenderGraph::ResourceHandle RenderGraph::CreateTransientInternal(
    std::string_view   resource_name,
    ResourceKind       kind,
    const TextureDesc* texture_desc,
    const BufferDesc*  buffer_desc
) {
    if (!InvalidateCompile()) {
        return {};
    }
    if (resource_name.empty()) {
        declaration_errors.emplace_back("resource name cannot be empty");
        return {};
    }
    if (texture_desc != nullptr && !IsValidTextureDesc(*texture_desc)) {
        declaration_errors.emplace_back("typed texture descriptor is invalid: " + std::string(resource_name));
        return {};
    }
    if (buffer_desc != nullptr && buffer_desc->byte_size == 0) {
        declaration_errors.emplace_back(
            "typed buffer descriptor has zero byte size: " + std::string(resource_name)
        );
        return {};
    }
    if (resource_names.contains(resource_name)) {
        declaration_errors.emplace_back("duplicate resource name: " + std::string(resource_name));
        return {};
    }

    ResourceDeclaration resource{};
    resource.name     = resource_name;
    resource.kind     = kind;
    resource.imported = false;
    if (texture_desc != nullptr) {
        resource.texture_desc = *texture_desc;
        resource.typed_desc   = true;
    }
    if (buffer_desc != nullptr) {
        resource.buffer_desc = *buffer_desc;
        resource.typed_desc  = true;
    }
    resources.emplace_back(std::move(resource));
    const auto resource_id = static_cast<uint32>(resources.size() - 1);
    resource_names.emplace(resources.back().name, resource_id);
    return ResourceHandle{resource_id, graph_id};
}

void RenderGraph::Export(ResourceHandle resource) {
    MarkExported(resource, true);
}

bool RenderGraph::MarkExported(ResourceHandle resource, bool whole_resource) {
    if (!InvalidateCompile()) {
        return false;
    }
    if (!IsValidResource(resource)) {
        declaration_errors.emplace_back("Export received an invalid resource handle");
        return false;
    }
    auto& declaration                    = resources[resource.resource_id];
    declaration.exported                = true;
    declaration.whole_resource_exported |= whole_resource;
    return true;
}


void RenderGraph::SetInitialState(
    TextureHandle        resource,
    TextureBoundaryState state,
    QueueRole            owner_queue,
    AccessMode           last_access,
    TextureRange         range
) {
    AddStateDeclaration(resource.Untyped(), range, ToResourceState(state), owner_queue, last_access, true);
}

void RenderGraph::SetInitialState(
    BufferHandle        resource,
    BufferBoundaryState state,
    QueueRole           owner_queue,
    AccessMode          last_access,
    BufferRange         range
) {
    AddStateDeclaration(resource.Untyped(), range, ToResourceState(state), owner_queue, last_access, true);
}

void RenderGraph::Export(
    TextureHandle        resource,
    TextureBoundaryState final_state,
    QueueRole            owner_queue,
    AccessMode           next_access,
    TextureRange         range
) {
    if (!MarkExported(resource.Untyped(), false)) {
        return;
    }
    AddStateDeclaration(resource.Untyped(), range, ToResourceState(final_state), owner_queue, next_access, false);
}

void RenderGraph::Export(
    BufferHandle        resource,
    BufferBoundaryState final_state,
    QueueRole           owner_queue,
    AccessMode          next_access,
    BufferRange         range
) {
    if (!MarkExported(resource.Untyped(), false)) {
        return;
    }
    AddStateDeclaration(resource.Untyped(), range, ToResourceState(final_state), owner_queue, next_access, false);
}

RenderGraph::PassHandle RenderGraph::AddRecordPass(
    std::string_view     pass_name,
    const SetupCallback& setup,
    RecordCallback       record,
    PassRecordPolicy     policy
) {
    if (!InvalidateCompile()) {
        return {};
    }
    if (pass_name.empty()) {
        declaration_errors.emplace_back("pass name cannot be empty");
        return {};
    }
    if (!record) {
        declaration_errors.emplace_back("pass has no record callback: " + std::string(pass_name));
        return {};
    }
    if (std::any_of(passes.begin(), passes.end(), [&](const PassDeclaration& pass) {
            return pass.name == pass_name;
        })) {
        declaration_errors.emplace_back("duplicate pass name: " + std::string(pass_name));
        return {};
    }

    PassDeclaration pass{};
    pass.name            = pass_name;
    pass.record          = std::move(record);
    pass.record_policy   = policy;
    passes.emplace_back(std::move(pass));
    const uint32   pass_index = static_cast<uint32>(passes.size() - 1);
    PassBuilder    builder(*this, pass_index);
    if (setup) {
        setup(builder);
    }
    return PassHandle{pass_index, graph_id};
}

std::vector<RenderGraph::CompiledDependencyLevel> RenderGraph::CompiledPlan::BuildDependencyLevels() const {
    if (execution_order.empty()) {
        return {};
    }
    std::vector<uint32> levels(execution_order.size(), 0);
    uint32 max_level = 0;
    for (const auto pass : execution_order) {
        auto edge = std::lower_bound(edges.begin(), edges.end(), pass.pass_id,
            [](const CompiledEdge& candidate, uint32 source) { return candidate.src.pass_id < source; });
        for (; edge != edges.end() && edge->src.pass_id == pass.pass_id; ++edge) {
            auto& destination_level = levels[edge->dst.pass_id];
            destination_level = std::max(destination_level, levels[pass.pass_id] + 1);
            max_level = std::max(max_level, destination_level);
        }
    }
    std::vector<CompiledDependencyLevel> result(max_level + 1);
    // Diagnostic output keeps declaration order within each wave.
    for (uint32 pass_index = 0; pass_index < levels.size(); ++pass_index) {
        result[levels[pass_index]].passes.push_back({pass_index, execution_order.front().graph_id});
    }
    return result;
}

std::span<const RenderGraph::CompiledDependencyReason>
RenderGraph::CompiledPlan::GetDependencyReasons(PassHandle src, PassHandle dst) const {
    if (!dependency_reasons) {
        return {};
    }
    const auto endpoints = std::pair{src.pass_id, dst.pass_id};
    const auto first = std::lower_bound(
        dependency_reasons->begin(), dependency_reasons->end(), endpoints,
        [](const auto& entry, const auto& key) {
            return std::pair{entry.edge.src.pass_id, entry.edge.dst.pass_id} < key;
        }
    );
    auto last = first;
    while (last != dependency_reasons->end() && last->edge.src == src && last->edge.dst == dst) {
        ++last;
    }
    return {first, last};
}

bool RenderGraph::Compile(DependencyDiagnostics diagnostics) {
    if (executed) {
        compile_error = "graph has already executed and cannot be compiled again";
        return false;
    }
    MOER_PROFILE_SCOPE("RenderGraph.Compile");
    ProfileDump::ScopedCpuProfile graph_profile("RenderGraph.CompileGraph", name);
    // Never expose explanations from a previous compile attempt after setup fails.
    compiled_plan.dependency_reasons.reset();
    DispatchSetupPassesAsync();

    std::string setup_error{};
    const bool  setup_succeeded = WaitSetupPasses(setup_error);
    if (!setup_succeeded) {
        compiled = false;
        compile_error = setup_error.empty() ?
                            "asynchronous RenderGraph setup failed before compilation" :
                            std::move(setup_error);
        return false;
    }

    return RenderGraphCompiler(*this, diagnostics).Compile();
}


void RenderGraph::AddAccess(
    uint32           pass_index,
    ResourceHandle   resource,
    AccessMode       mode,
    ResourceRange    range,
    ResourceState    state,
    bool             typed,
    bool             explicit_state
) {
    if (!InvalidateCompile()) {
        return;
    }
    if (pass_index >= passes.size()) {
        declaration_errors.emplace_back("access declaration has invalid pass index");
        return;
    }
    if (!IsValidResource(resource)) {
        declaration_errors.emplace_back(
            "pass '" + passes[pass_index].name + "' declared an invalid resource"
        );
        return;
    }
    if (RenderGraph::GetRangeKind(range) != resources[resource.resource_id].kind) {
        declaration_errors.emplace_back(
            "pass '" + passes[pass_index].name + "' used a typed handle with the wrong resource kind"
        );
        return;
    }
    if (RenderGraph::GetStateKind(state) != resources[resource.resource_id].kind) {
        declaration_errors.emplace_back(
            "pass '" + passes[pass_index].name + "' used a state with the wrong resource kind"
        );
        return;
    }
    if (mode == AccessMode::None || mode == AccessMode::Unknown) {
        declaration_errors.emplace_back(
            "pass '" + passes[pass_index].name + "' declared an invalid access mode"
        );
        return;
    }
    passes[pass_index].accesses.push_back(
        AccessDeclaration{
            resource,
            mode,
            range,
            state,
            typed,
            explicit_state
        }
    );
}

void RenderGraph::AddStateDeclaration(
    ResourceHandle resource,
    ResourceRange  range,
    ResourceState  state,
    QueueRole      queue,
    AccessMode     boundary_access,
    bool           initial
) {
    if (!InvalidateCompile()) {
        return;
    }
    if (!IsValidResource(resource)) {
        declaration_errors.emplace_back("state declaration received an invalid resource handle");
        return;
    }
    auto& declaration = resources[resource.resource_id];
    if (declaration.kind == ResourceKind::Token || RenderGraph::GetRangeKind(range) != declaration.kind ||
        RenderGraph::GetStateKind(state) != declaration.kind) {
        declaration_errors.emplace_back(
            "state declaration has the wrong resource kind for '" + declaration.name + "'"
        );
        return;
    }
    if (initial && !declaration.imported) {
        declaration_errors.emplace_back(
            "only imported resources may declare an initial state: " + declaration.name
        );
        return;
    }
    StateDeclaration state_declaration{range, state, queue, boundary_access};
    auto&            target = initial ? declaration.initial_states : declaration.final_states;
    if (std::find(target.begin(), target.end(), state_declaration) == target.end()) {
        target.push_back(std::move(state_declaration));
    }
}

void RenderGraph::AddDependency(uint32 pass_index, PassHandle dependency) {
    if (!InvalidateCompile()) {
        return;
    }
    if (pass_index >= passes.size() || !IsValidPass(dependency)) {
        declaration_errors.emplace_back("explicit dependency contains an invalid pass handle");
        return;
    }
    if (dependency.pass_id == pass_index) {
        declaration_errors.emplace_back("pass cannot depend on itself: " + passes[pass_index].name);
        return;
    }
    auto& dependencies = passes[pass_index].explicit_dependencies;
    if (std::find(dependencies.begin(), dependencies.end(), dependency) == dependencies.end()) {
        dependencies.push_back(dependency);
    }
}

void RenderGraph::MarkSideEffect(uint32 pass_index) {
    if (!InvalidateCompile()) {
        return;
    }
    if (pass_index >= passes.size()) {
        declaration_errors.emplace_back("side-effect declaration has invalid pass index");
        return;
    }
    passes[pass_index].side_effect = true;
}

void RenderGraph::SetExecutionDomain(
    uint32      pass_index,
    QueueRole   queue,
    GpuWorkType work
) {
    if (!InvalidateCompile()) {
        return;
    }
    if (pass_index >= passes.size()) {
        declaration_errors.emplace_back("execution-domain declaration has invalid pass index");
        return;
    }
    passes[pass_index].domain = ExecutionDomain{queue, work};
}

void RenderGraph::AddReference(uint32 pass_index, ResourceHandle resource) {
    if (!InvalidateCompile()) {
        return;
    }
    if (pass_index >= passes.size()) {
        declaration_errors.emplace_back("resource reference has invalid pass index");
        return;
    }
    if (!IsValidResource(resource)) {
        declaration_errors.emplace_back(
            "pass '" + passes[pass_index].name + "' references an invalid resource identity"
        );
        return;
    }
    auto& references = passes[pass_index].references;
    if (std::find(references.begin(), references.end(), resource) == references.end()) {
        references.emplace_back(resource);
    }
}

void RenderGraph::SetPassTranslateExecutionClass(
    uint32                      pass_index,
    ERHITranslateExecutionClass execution_class
) {
    if (!InvalidateCompile()) {
        return;
    }
    if (pass_index >= passes.size()) {
        declaration_errors.emplace_back(
            "translation-class declaration has invalid pass index"
        );
        return;
    }
    if (execution_class != ERHITranslateExecutionClass::Parallel &&
        execution_class != ERHITranslateExecutionClass::SerialControl) {
        declaration_errors.emplace_back(
            "pass '" + passes[pass_index].name +
            "' has an invalid translation execution class"
        );
        return;
    }
    passes[pass_index].translate_execution_class = execution_class;
}


bool RenderGraph::InvalidateCompile() {
    if (executed) {
        declaration_errors.emplace_back("graph declarations cannot be mutated after execution");
        return false;
    }
    // Declarations only invalidate an existing compile result once. A graph
    // being built has no compiled lifetimes or transient bindings to discard.
    if (compiled || !compile_error.empty()) {
        compiled = false;
        compile_error.clear();
        compiled_plan.Clear();
        ReleaseNonExportedTransientBindings();
    }
    if (setup_dispatched) {
        declaration_errors.emplace_back(
            "graph declarations cannot be mutated after asynchronous setup dispatch"
        );
        return false;
    }
    return true;
}

void RenderGraph::ReleaseNonExportedTransientBindings() noexcept {
    for (auto& resource : resources) {
        if (resource.imported || resource.exported) {
            continue;
        }
        resource.physical_identity = nullptr;
        resource.physical_texture  = {};
        resource.physical_buffer   = {};
    }
}

bool RenderGraph::FailCompile(std::string message) {
    compile_error = std::move(message);
    compiled      = false;
    compiled_plan.dependency_reasons.reset();
    return false;
}

bool RenderGraph::IsValidResource(ResourceHandle resource) const {
    return resource.IsValid() && resource.graph_id == graph_id && resource.resource_id < resources.size();
}

bool RenderGraph::IsValidPass(PassHandle pass) const {
    return pass.IsValid() && pass.graph_id == graph_id && pass.pass_id < passes.size();
}

} // namespace Moer::Render
