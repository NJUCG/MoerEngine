#pragma once

#include "rhi/RHIResource.h"

#include <algorithm>
#include <compare>
#include <span>

namespace Moer::Render {

constexpr uint32 ResourceTableSet(IndexedResourceKind kind) {
    switch (kind) {
        case IndexedResourceKind::ByteAddressBuffer:
        case IndexedResourceKind::StructuredBuffer:
            return 5;
        case IndexedResourceKind::Sampler:
            return 7;
        case IndexedResourceKind::AccelerationStructure:
            return 8;
        default:
            return 6;
    }
}

struct IndexedShaderArgument {
    uint32              argument;
    uint32              byte_offset;
    IndexedResourceKind kind;
    uint32              structure_stride;
};

inline EShaderArgType ResourceArgumentType(IndexedResourceKind kind) {
    switch (kind) {
        case IndexedResourceKind::ByteAddressBuffer:
        case IndexedResourceKind::StructuredBuffer:
            return SDA_Buffer;
        case IndexedResourceKind::Sampler:
            return SDA_Sampler;
        case IndexedResourceKind::AccelerationStructure:
            return SDA_TLAS;
        default:
            return SDA_Texture;
    }
}

inline Array<IndexedShaderArgument> ResolveResourceIndices(
    const ShaderParametersInfoMap&        parameters,
    std::span<const PipelineArgumentInfo> arguments
) {
    Array<IndexedShaderArgument> result;
    for (const auto& index : parameters.resource_indices) {
        const auto it = std::ranges::find(arguments, index.name, &PipelineArgumentInfo::name);
        if (it == arguments.end() || it->cpp_info.type != ResourceArgumentType(index.kind) ||
            it->cpp_info.array_size != 1 || it - arguments.begin() >= 64)
            throw std::invalid_argument("Missing or incompatible indexed shader argument: " + index.name);
        if (index.byte_offset % sizeof(uint32) || index.byte_offset >= 65536)
            throw std::invalid_argument("Invalid shader resource index offset: " + index.name);
        result.push_back({static_cast<uint32>(it - arguments.begin()), index.byte_offset, index.kind, index.structure_stride});
    }
    return result;
}

// Keys are borrowed only for the recording. A new TLAS backing allocation,
// another subresource or another interpretation of the same bytes needs a distinct view.
struct IndexedViewKey {
    IndexedResourceKind kind;
    const RHIResource*  resource;
    uint64              byte_offset = 0;
    uint64              byte_size   = 0;
    uint32              stride      = 0;
    EPixelFormat        format      = PF_UNDEFINED;
    uint8               mip = 0, mip_count = 0, layer = 0, layer_count = 0;

    auto operator<=>(const IndexedViewKey&) const = default;
};

inline IndexedViewKey IndexedView(const IndexedShaderArgument& index, const BufferView& buffer) {
    return {index.kind, buffer.buffer, buffer.byte_offset, buffer.GetByteSize(), index.structure_stride};
}

inline IndexedViewKey IndexedView(const IndexedShaderArgument& index, const TextureView& texture) {
    return {.kind = index.kind, .resource = texture.texture, .format = texture.format, .mip = texture.mip_level, .mip_count = texture.num_mips, .layer = texture.array_layer, .layer_count = texture.num_array};
}

inline IndexedViewKey IndexedView(const IndexedShaderArgument& index, const RaytracingTlasRef& tlas) {
    if (!tlas || !tlas->GetUnderlyingBuffer())
        throw std::invalid_argument("Indexed TLAS has not been built");
    return {index.kind, tlas->GetUnderlyingBuffer()};
}

} // namespace Moer::Render
