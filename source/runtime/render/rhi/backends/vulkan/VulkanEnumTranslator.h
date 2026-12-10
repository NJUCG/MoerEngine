#pragma once

#include "VulkanCommon.h"
#include "misc/Types.h"
#include "rhi/RHICommon.h"
#include "rhi/RHIResource.h"

namespace Moer::Render {

struct VulkanPixelFormatInfo {
    uint32   stride; // Bytes per texel for linear formats, per block for compressed formats.
    VkFormat format;
};

class VulkanEnumTranslator final {
public:
    static const VulkanPixelFormatInfo& GetPixelFormatInfo(EPixelFormat format);
    static VkIndexType                  METoVKIndexType(EIndexElementType type);
    static VkFormat                     METoVKFormat(EPixelFormat format);
    static VkImageCreateFlags           METoVKImageCreateFlags(ETextureDimension dim);
    static VkImageType                  METoVKImageType(ETextureDimension dim);
    static VkImageUsageFlags            METoVKImageUsageFlags(ETextureUsageFlags me_flags);
    static EPixelFormat                 VKToMEFormat(VkFormat format);
    static VkBufferUsageFlags           METoVKBufferUsageFlags(EBufferUsageFlags me_flags);
    static VkSampleCountFlagBits        METoVKSampleCountFlagBits(uint32 me_count);
    static VkImageAspectFlags           METoVKImageAspectFlags(ETextureAspectFlags flags);
    static VkImageViewType              METoVKImageViewType(ETextureDimension dim);
    static VkImageLayout                METoVKImageLayout(ETextureLayout layout);
    static VkAttachmentLoadOp           METoVKAttachmentLoadOp(EAttachmentLoadOp load_op);
    static VkAttachmentStoreOp          METoVKAttachmentStoreOp(EAttachmentStoreOp store_op);
    static VkFilter                     METoVKImageFilter(ESamplerFilter filter);

    static VkPipelineStageFlags2 METoVkPipelineStageFlags2(ERHIPipelineStageFlags flags);
    static VkAccessFlags2        METoVkAccessFlags2(ERHIAccessFlags flags);

    static VkCullModeFlags     METoVKCullModeFlags(ERasterizerCullMode cull_mode);
    static VkPrimitiveTopology METoVKPrimitiveTopology(EPrimitiveTopology primitive_type);
    static VkPolygonMode       METoVKPolygonMode(ERasterizerFillMode fill_mode);

    static VkShaderStageFlags METoVKShaderStageFlags(EShaderType type);

    static VkFilter             METoVKMinMagFilterMode(ESamplerFilter filter);
    static VkSamplerAddressMode METoVKWrapMode(ESamplerAddressMode address_mode);

    static VkCompareOp METoVKCompareOp(ECompareOption compare_op);
    static VkStencilOp METoVKStencilOp(EStencilOp stencil_op);

    static VkBlendOp     METoVKBlendOp(EBlendOperation blend_op);
    static VkBlendFactor METoVKBlendFactor(EBlendFactor blend_factor);

    static VkVertexInputRate METoVKVertexInputRate(EVertexInputRate me_rate);

    //Raytracing
    static VkGeometryTypeKHR  METoVKGeometryType(ERayTracingGeometryType type);
    static VkGeometryFlagsKHR METoVKGeometryFlags(ERayTracingGeometryFlags flags);
    static VkBuildAccelerationStructureFlagsKHR
    METoVKAccelerationStructureBuildType(ERayTracingAccelerationStructureBuildFlags type);
    static VkBuildAccelerationStructureModeKHR
    METoVKBuildAccelerationStructureMode(ERaytracingBuildMode mode);
};

} // namespace Moer::Render
