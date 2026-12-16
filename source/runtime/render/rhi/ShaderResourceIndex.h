#pragma once

#include "rhi/RHIResource.h"

#include <algorithm>
#include <compare>
#include <span>

namespace Moer::Render {

// The Vulkan set identifies the descriptor class, not the access rights.
// Both read-only and writable byte/structured views use storage buffers.
struct IndexedResourceInfo {
    uint32                   set;
    EVulkanDescriptorType    descriptor;
    EShaderArgType           argument;
    EShaderResourceType      access;
    ED3D12ShaderVariableType dx_type;
};

inline constexpr uint32 first_resource_table = 5;
inline constexpr uint32 last_resource_table  = 12;

constexpr IndexedResourceInfo ResourceInfo(IndexedResourceKind kind) {
    using enum IndexedResourceKind;
    using Dx = ED3D12ShaderVariableType;
    switch (kind) {
        case ByteAddressBuffer:      return {5, VDT_STORAGE_BUFFER, SDA_Buffer, SRT_SRV, Dx::ByteAddressBuffer};
        case StructuredBuffer:       return {5, VDT_STORAGE_BUFFER, SDA_Buffer, SRT_SRV, Dx::StructuredBuffer};
        case RWByteAddressBuffer:    return {5, VDT_STORAGE_BUFFER, SDA_Buffer, SRT_UAV, Dx::RWByteAddressBuffer};
        case RWStructuredBuffer:     return {5, VDT_STORAGE_BUFFER, SDA_Buffer, SRT_UAV, Dx::RWStructuredBuffer};
        case Texture2D:              return {6, VDT_SAMPLED_IMAGE, SDA_Texture, SRT_SRV, Dx::Texture2D};
        case Texture2DArray:         return {6, VDT_SAMPLED_IMAGE, SDA_Texture, SRT_SRV, Dx::Texture2DArray};
        case Texture3D:              return {6, VDT_SAMPLED_IMAGE, SDA_Texture, SRT_SRV, Dx::Texture3D};
        case TextureCube:            return {6, VDT_SAMPLED_IMAGE, SDA_Texture, SRT_SRV, Dx::TextureCube};
        case TextureCubeArray:       return {6, VDT_SAMPLED_IMAGE, SDA_Texture, SRT_SRV, Dx::TextureCubeArray};
        case Sampler:                return {7, VDT_SAMPLER, SDA_Sampler, SRT_SAMPLER, Dx::Sampler};
        case AccelerationStructure:  return {8, VDT_ACCELERATION_STRUCTURE, SDA_TLAS, SRT_SRV, Dx::RaytracingAccelerationStructure};
        case RWTexture2D:            return {9, VDT_STORAGE_IMAGE, SDA_Texture, SRT_UAV, Dx::RWTexture2D};
        case RWTexture2DArray:       return {9, VDT_STORAGE_IMAGE, SDA_Texture, SRT_UAV, Dx::RWTexture2DArray};
        case RWTexture3D:            return {9, VDT_STORAGE_IMAGE, SDA_Texture, SRT_UAV, Dx::RWTexture3D};
        case TypedBuffer:            return {10, VDT_UNIFORM_TEXEL_BUFFER, SDA_Buffer, SRT_SRV, Dx::TypedBuffer};
        case RWTypedBuffer:          return {11, VDT_STORAGE_TEXEL_BUFFER, SDA_Buffer, SRT_UAV, Dx::RWTypedBuffer};
        case ConstantBuffer:         return {12, VDT_UNIFORM_BUFFER, SDA_Buffer, SRT_CBV, Dx::ConstantBuffer};
    }
    throw std::invalid_argument("Unknown indexed resource kind");
}

struct IndexedShaderArgument {
    uint32              argument;
    uint32              byte_offset;
    IndexedResourceKind kind;
    ShaderBufferLayout  layout;
};

inline Array<IndexedShaderArgument> ResolveResourceIndices(
    const ShaderParametersInfoMap&        parameters,
    std::span<const PipelineArgumentInfo> arguments
) {
    Array<IndexedShaderArgument> result;
    for (const auto& index : parameters.resource_indices) {
        const auto it = std::ranges::find(arguments, index.name, &PipelineArgumentInfo::name);
        if (it == arguments.end() || it->cpp_info.type != ResourceInfo(index.kind).argument ||
            it->cpp_info.array_size != 1 || it - arguments.begin() >= 64)
            throw std::invalid_argument("Missing or incompatible indexed shader argument: " + index.name);
        if (index.byte_offset % sizeof(uint32) || index.byte_offset >= 65536)
            throw std::invalid_argument("Invalid shader resource index offset: " + index.name);
        result.push_back({static_cast<uint32>(it - arguments.begin()), index.byte_offset, index.kind, index.layout});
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
    return {index.kind, buffer.buffer, buffer.byte_offset, buffer.GetByteSize(), index.layout.structure_stride, buffer.format == PF_UNDEFINED ? index.layout.format : buffer.format};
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
