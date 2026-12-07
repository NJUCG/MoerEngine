#ifndef MOER_VULKAN_DYNAMIC_RENDERING_H
#define MOER_VULKAN_DYNAMIC_RENDERING_H

#include "VulkanCommon.h"
#include "VulkanEnumTranslator.h"
#include "VulkanRHIResource.h"
#include "rhi/RHICommand.h"
#include "rhi/RHIMultiview.h"
#include "rhi/RHIResource.h"

#include <optional>
#include <stdexcept>

namespace Moer::Render {

VkRenderingAttachmentInfo FromColorAttachmentInfo(const ColorAttachment& _attachment);
VkRenderingAttachmentInfo FromDepthAttachmentInfo(const DepthAttachment& _attachment);
bool                      FormatHasStencil(EPixelFormat format);
bool                      PipelineUsesStencilAttachment(const PipelineHandle& pipeline);
bool                      DrawBatchUsesStencilAttachment(const DrawBatch& draw_batch);
void                      ValidateRenderPassMultiview(const RenderPassInfo& pass_info);
void                      ValidatePipelineViewMask(const PipelineHandle& pipeline, const RenderPassInfo& pass_info);

// Owns every array/address referenced by the Vulkan rendering structure.
class VulkanDynamicRenderingEnvelope {
public:
    VulkanDynamicRenderingEnvelope(const RenderPassInfo& _pass_info, bool _uses_stencil_attachment);
    VkRenderingInfo RenderingInfo(VkRenderingFlags _flags = 0) const;

private:
    const RenderPassInfo*                    pass_info{};
    bool                                     uses_stencil_attachment{false};
    Array<VkRenderingAttachmentInfo>         color_attachments;
    std::optional<VkRenderingAttachmentInfo> depth_stencil_attachment;
};

} // namespace Moer::Render

#endif // MOER_VULKAN_DYNAMIC_RENDERING_H
