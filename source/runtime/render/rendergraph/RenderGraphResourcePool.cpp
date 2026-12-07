#include "rendergraph/RenderGraphResourcePool.h"
#include "misc/Types.h"
#include "rendergraph/RenderGraph.h"
#include "rhi/RHI.h"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace Moer::Render {
namespace {

[[nodiscard]] bool HasAny(ETextureAspectFlags value, ETextureAspectFlags flags) {
    return (static_cast<uint32>(value) & static_cast<uint32>(flags)) != 0;
}

TextureRef CreateTexture(
    std::string_view               name,
    const RGTransientTextureDesc& desc
) {
    switch (desc.dimension) {
        case ETextureDimension::TEX_2D:
        case ETextureDimension::TEX_2D_ARRAY:
        case ETextureDimension::TEX_3D:
        case ETextureDimension::TEX_CUBE:
            break;
        case ETextureDimension::TEX_CUBE_ARRAY:
        case ETextureDimension::NumBits:
            throw std::invalid_argument(
                "the current RHI factory cannot allocate transient cube arrays"
            );
    }

    const bool depth_or_stencil = HasAny(
        desc.aspect_flags,
        ETextureAspectFlags::DEPTH_SLICE |
            ETextureAspectFlags::STENCIL_SLICE
    );
    TextureInfo info{
        desc.dimension,
        desc.usage,
        desc.format,
        depth_or_stencil ? EClearAttachment::DEPTH_STENCIL :
                           EClearAttachment::COLOR,
        desc.extent,
        static_cast<uint8>(desc.mip_count),
        static_cast<uint8>(desc.PhysicalLayerCount()),
        1
    };
    info.aspect_flags = desc.aspect_flags;
    info.debug_name   = std::string(name);
    return RenderDevice::Get().CreateTexture(name, info);
}

BufferRef CreateBuffer(
    std::string_view              name,
    const RGTransientBufferDesc& desc
) {
    return RenderDevice::Get().CreateBuffer(
        name,
        BufferInfo{desc.element_count, desc.stride, desc.usage, desc.format}
    );
}

void ValidateTextureResult(
    const RGTransientTextureDesc& desc,
    const TextureRef&             resource
) {
    if (!resource.IsValid()) {
        throw std::runtime_error("transient texture factory returned null");
    }
    const uint3 extent = resource->GetExtent();
    if (extent.x != desc.extent.x || extent.y != desc.extent.y ||
        extent.z != desc.extent.z ||
        resource->GetDimension() != desc.dimension ||
        resource->GetFormat() != desc.format ||
        resource->GetUsage() != desc.usage ||
        resource->GetNumMips() != desc.mip_count ||
        resource->GetNumArray() != desc.PhysicalLayerCount() ||
        resource->GetAspectFlags() != desc.aspect_flags) {
        throw std::runtime_error(
            "transient texture factory returned a resource that does not match its descriptor"
        );
    }
}

void ValidateBufferResult(
    const RGTransientBufferDesc& desc,
    const BufferRef&             resource
) {
    if (!resource.IsValid()) {
        throw std::runtime_error("transient buffer factory returned null");
    }
    if (resource->GetNumElement() != desc.element_count ||
        resource->GetStride() != desc.stride ||
        resource->GetByteSize() != desc.ByteSize() ||
        resource->GetUsage() != desc.usage ||
        resource->GetFormat() != desc.format) {
        throw std::runtime_error(
            "transient buffer factory returned a resource that does not match its descriptor"
        );
    }
}

} // namespace

uint32 RGTransientTextureDesc::PhysicalLayerCount() const {
    const uint64 multiplier =
        dimension == ETextureDimension::TEX_CUBE ||
                dimension == ETextureDimension::TEX_CUBE_ARRAY ?
            6u :
            1u;
    const uint64 layers = multiplier * array_size;
    return layers > std::numeric_limits<uint32>::max() ?
               0u :
               static_cast<uint32>(layers);
}

bool RGTransientTextureDesc::IsValid() const {
    constexpr uint32 supported_aspects =
        static_cast<uint32>(ETextureAspectFlags::COLOR) |
        static_cast<uint32>(ETextureAspectFlags::DEPTH_SLICE) |
        static_cast<uint32>(ETextureAspectFlags::STENCIL_SLICE);
    const uint32 aspect_mask     = static_cast<uint32>(aspect_flags);
    const uint32 physical_layers = PhysicalLayerCount();
    if (extent.x == 0 || extent.y == 0 || extent.z == 0 ||
        format == PF_UNDEFINED || usage == ETextureUsageFlags::UNDEFINED ||
        aspect_flags == ETextureAspectFlags::NONE || mip_count == 0 ||
        array_size == 0 || physical_layers == 0 ||
        extent.x > static_cast<uint32>(std::numeric_limits<int>::max()) ||
        extent.y > static_cast<uint32>(std::numeric_limits<int>::max()) ||
        extent.z > std::numeric_limits<uint16>::max() ||
        mip_count > std::numeric_limits<uint8>::max() ||
        physical_layers > std::numeric_limits<uint8>::max() ||
        (aspect_mask & ~supported_aspects) != 0) {
        return false;
    }

    const bool depth_or_stencil = HasAny(
        aspect_flags,
        ETextureAspectFlags::DEPTH_SLICE | ETextureAspectFlags::STENCIL_SLICE
    );
    const bool color = HasAny(aspect_flags, ETextureAspectFlags::COLOR);
    if (depth_or_stencil && color) {
        return false;
    }
    const uint32 format_aspects =
        static_cast<uint32>(GetPixelFormatAspectFlags(format));
    if ((aspect_mask & format_aspects) != aspect_mask) {
        return false;
    }

    switch (dimension) {
        case ETextureDimension::TEX_2D:
            return extent.z == 1 && array_size == 1;
        case ETextureDimension::TEX_2D_ARRAY:
            return extent.z == 1 && array_size > 1;
        case ETextureDimension::TEX_3D:
            return extent.z > 1 && array_size == 1;
        case ETextureDimension::TEX_CUBE:
            return extent.z == 1 && extent.x == extent.y && array_size == 1;
        case ETextureDimension::TEX_CUBE_ARRAY:
        case ETextureDimension::NumBits:
            return false;
    }
    return false;
}

uint64 RGTransientBufferDesc::ByteSize() const {
    if (stride != 0 &&
        element_count > std::numeric_limits<uint64>::max() / stride) {
        return 0;
    }
    return static_cast<uint64>(element_count) * stride;
}

bool RGTransientBufferDesc::IsValid() const {
    return element_count > 0 && stride > 0 &&
           usage != EBufferUsageFlags::NONE && ByteSize() > 0;
}

RenderGraphResourcePool::RenderGraphResourcePool(
    uint32         retire_after_idle_frames,
    TextureFactory texture_factory,
    BufferFactory  buffer_factory
) :
    retire_after_idle_frames(retire_after_idle_frames),
    texture_factory(
        texture_factory ? std::move(texture_factory) : TextureFactory{CreateTexture}
    ),
    buffer_factory(
        buffer_factory ? std::move(buffer_factory) : BufferFactory{CreateBuffer}
    ) {}

RenderGraphResourcePool& RenderGraphResourcePool::Global() {
    static RenderGraphResourcePool pool{};
    return pool;
}

TextureRef RenderGraphResourcePool::AcquireTexture(
    std::string_view              name,
    const RGTransientTextureDesc& desc
) {
    if (!desc.IsValid()) {
        throw std::invalid_argument("invalid transient texture descriptor");
    }
    std::lock_guard lock(mutex);
    return AcquireLocked(textures, texture_factory, ValidateTextureResult, name, desc);
}

BufferRef RenderGraphResourcePool::AcquireBuffer(
    std::string_view             name,
    const RGTransientBufferDesc& desc
) {
    if (!desc.IsValid()) {
        throw std::invalid_argument("invalid transient buffer descriptor");
    }
    std::lock_guard lock(mutex);
    return AcquireLocked(buffers, buffer_factory, ValidateBufferResult, name, desc);
}

template<typename Desc, typename Ref, typename Factory, typename Validator>
Ref RenderGraphResourcePool::AcquireLocked(
    std::vector<PoolEntry<Desc, Ref>>& entries,
    const Factory&                     factory,
    Validator&&                        validate,
    std::string_view                   name,
    const Desc&                        desc
) {
    for (auto& entry : entries) {
        if (entry.resource.IsValid() && entry.resource->IsUniquelyReferenced() &&
            entry.desc == desc) {
            entry.idle_frames = 0;
            entry.resource->SetName(name);
            return entry.resource;
        }
    }

    Ref resource = factory(name, desc);
    validate(desc, resource);
    entries.push_back(PoolEntry<Desc, Ref>{.desc = desc, .resource = resource});
    return resource;
}

template<typename Desc, typename Ref>
void RenderGraphResourcePool::TickEntries(std::vector<PoolEntry<Desc, Ref>>& entries) {
    std::erase_if(entries, [&](PoolEntry<Desc, Ref>& entry) {
        if (!entry.resource.IsValid() || !entry.resource->IsUniquelyReferenced()) {
            entry.idle_frames = 0;
            return false;
        }
        return ++entry.idle_frames > retire_after_idle_frames;
    });
}

template<typename Desc, typename Ref>
uint32 RenderGraphResourcePool::CountAvailable(const std::vector<PoolEntry<Desc, Ref>>& entries) {
    return static_cast<uint32>(std::count_if(
        entries.begin(),
        entries.end(),
        [](const PoolEntry<Desc, Ref>& entry) {
            return entry.resource.IsValid() && entry.resource->IsUniquelyReferenced();
        }
    ));
}

void RenderGraphResourcePool::Tick() {
    std::lock_guard lock(mutex);
    TickEntries(textures);
    TickEntries(buffers);
}

void RenderGraphResourcePool::Reset() {
    std::lock_guard lock(mutex);
    textures.clear();
    buffers.clear();
}

uint32 RenderGraphResourcePool::TextureCount() const {
    std::lock_guard lock(mutex);
    return static_cast<uint32>(textures.size());
}

uint32 RenderGraphResourcePool::BufferCount() const {
    std::lock_guard lock(mutex);
    return static_cast<uint32>(buffers.size());
}

uint32 RenderGraphResourcePool::AvailableTextureCount() const {
    std::lock_guard lock(mutex);
    return CountAvailable(textures);
}

uint32 RenderGraphResourcePool::AvailableBufferCount() const {
    std::lock_guard lock(mutex);
    return CountAvailable(buffers);
}

RenderGraphTransientAllocator& RenderGraphTransientAllocator::Global() {
    static RenderGraphTransientAllocator allocator{RenderGraphResourcePool::Global()};
    return allocator;
}

bool RenderGraphTransientAllocator::Prepare(
    RenderGraph& graph,
    std::string& error
) {
    error.clear();
    if (!graph.compiled) {
        error = "transient allocation requires a successfully compiled graph";
        return false;
    }
    if (graph.compiled_plan.resources.size() != graph.resources.size()) {
        error = "compiled transient resource table is incomplete";
        return false;
    }

    std::unordered_map<uint32, TextureRef>                texture_slots{};
    std::unordered_map<uint32, BufferRef>                 buffer_slots{};
    std::unordered_map<uint32, RGTransientTextureDesc>    texture_slot_descs{};
    std::unordered_map<uint32, RGTransientBufferDesc>     buffer_slot_descs{};
    std::unordered_map<uint32, RenderGraph::ResourceKind> slot_kinds{};
    std::vector<TextureRef> texture_bindings(graph.resources.size());
    std::vector<BufferRef>  buffer_bindings(graph.resources.size());

    auto bind_transient_slot =
        [&](uint32           resource_id,
            uint32           slot_id,
            std::string_view kind_name,
            std::string_view resource_name,
            const auto&      desc_opt,
            const auto&      existing_physical,
            auto&            slot_descs,
            auto&            slot_resources,
            auto&            bindings,
            auto&&           acquire) -> bool {
        if (!desc_opt.has_value()) {
            error = "transient " + std::string(kind_name) +
                    " lacks a physical allocation descriptor: '" + std::string(resource_name) + "'";
            return false;
        }
        const auto [slot_desc, inserted_desc] = slot_descs.emplace(slot_id, *desc_opt);
        if (!inserted_desc && slot_desc->second != *desc_opt) {
            error = "transient " + std::string(kind_name) +
                    " slot aliases incompatible descriptors: '" + std::string(resource_name) + "'";
            return false;
        }
        auto& slot = slot_resources[slot_id];
        if (!slot.IsValid()) {
            slot = existing_physical.IsValid() ? existing_physical : acquire(resource_name, *desc_opt);
        } else if (existing_physical.IsValid() && existing_physical.Get() != slot.Get()) {
            error = "transient " + std::string(kind_name) +
                    " slot has conflicting physical bindings: '" + std::string(resource_name) + "'";
            return false;
        }
        bindings[resource_id] = slot;
        return true;
    };

    try {
        for (const auto& compiled_resource : graph.compiled_plan.resources) {
            if (!graph.IsValidResource(compiled_resource.resource)) {
                error = "compiled transient resource references an invalid handle";
                return false;
            }
            auto& resource = graph.resources[compiled_resource.resource.resource_id];
            if (resource.imported || resource.kind == RenderGraph::ResourceKind::Token ||
                compiled_resource.first_use == RenderGraph::InvalidIndex) {
                continue;
            }
            if (compiled_resource.transient_slot == RenderGraph::InvalidIndex) {
                error = "active transient resource lacks a physical allocation descriptor: '" +
                        resource.name + "'";
                return false;
            }
            const auto [kind, inserted_kind] =
                slot_kinds.emplace(compiled_resource.transient_slot, resource.kind);
            if (!inserted_kind && kind->second != resource.kind) {
                error = "transient slot aliases different resource kinds: '" + resource.name + "'";
                return false;
            }

            const bool bound =
                resource.kind == RenderGraph::ResourceKind::Texture ?
                    bind_transient_slot(
                        compiled_resource.resource.resource_id,
                        compiled_resource.transient_slot,
                        "texture",
                        resource.name,
                        resource.transient_texture_desc,
                        resource.physical_texture,
                        texture_slot_descs,
                        texture_slots,
                        texture_bindings,
                        [&](std::string_view name, const RGTransientTextureDesc& desc) {
                            return pool.AcquireTexture(name, desc);
                        }
                    ) :
                    bind_transient_slot(
                        compiled_resource.resource.resource_id,
                        compiled_resource.transient_slot,
                        "buffer",
                        resource.name,
                        resource.transient_buffer_desc,
                        resource.physical_buffer,
                        buffer_slot_descs,
                        buffer_slots,
                        buffer_bindings,
                        [&](std::string_view name, const RGTransientBufferDesc& desc) {
                            return pool.AcquireBuffer(name, desc);
                        }
                    );
            if (!bound) {
                return false;
            }
        }
    } catch (const std::exception& exception) {
        error = std::string("transient physical allocation failed: ") +
                exception.what();
        return false;
    } catch (...) {
        error = "transient physical allocation failed";
        return false;
    }

    for (uint32 index = 0; index < graph.resources.size(); ++index) {
        auto& resource = graph.resources[index];
        if (texture_bindings[index].IsValid()) {
            resource.physical_texture  = std::move(texture_bindings[index]);
            resource.physical_identity = resource.physical_texture.Get();
        } else if (buffer_bindings[index].IsValid()) {
            resource.physical_buffer   = std::move(buffer_bindings[index]);
            resource.physical_identity = resource.physical_buffer.Get();
        }
    }
    return true;
}

void RenderGraphTransientAllocator::ReleaseNonExported(RenderGraph& graph) noexcept {
    graph.ReleaseNonExportedTransientBindings();
}

} // namespace Moer::Render
