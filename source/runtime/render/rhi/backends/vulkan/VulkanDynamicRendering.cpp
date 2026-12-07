#include "VulkanDynamicRendering.h"
#include "VulkanDevice.h"
#include "VulkanPipeline.h"
#include "log/LogSystem.h"

namespace Moer::Render {

VkRenderingAttachmentInfo FromColorAttachmentInfo(const ColorAttachment& _attachment) {
    VkRenderingAttachmentInfo attachment_info{};
    attachment_info.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    attachment_info.pNext = nullptr;

    VulkanTexture* vk_texture = static_cast<VulkanTexture*>(_attachment.target);
    attachment_info.imageView = vk_texture->GetAttachmentView(
        static_cast<uint8>(_attachment.mip_level),
        1,
        static_cast<uint8>(_attachment.array_layer),
        static_cast<uint8>(_attachment.array_count)
    );

    attachment_info.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment_info.loadOp      = VulkanEnumTranslator::METoVKAttachmentLoadOp(GetLoadOp(_attachment.action));
    attachment_info.storeOp     = VulkanEnumTranslator::METoVKAttachmentStoreOp(GetStoreOp(_attachment.action));

    attachment_info.clearValue.color = {
        _attachment.clear_color.x, _attachment.clear_color.y, _attachment.clear_color.z, _attachment.clear_color.w
    };

    return attachment_info;
}

bool FormatHasStencil(EPixelFormat format) {
    return format == PF_D32_SFLOAT_S8_UINT || format == PF_D24_UNORM_S8_UINT || format == PF_D16_UNORM_S8_UINT ||
           format == PF_S8_UINT;
}

bool PipelineUsesStencilAttachment(const PipelineHandle& pipeline) {
    if (!pipeline.IsValid()) {
        return false;
    }

    auto* vk_pso = static_cast<VulkanPipelineState*>(pipeline.GetState());
    return vk_pso->UsesStencilAttachment();
}

static uint32 PipelineViewMask(const PipelineHandle& pipeline) {
    if (!pipeline.IsValid()) {
        return 0;
    }

    auto* vk_pso = static_cast<VulkanPipelineState*>(pipeline.GetState());
    return vk_pso->GetViewMask();
}

void ValidateRenderPassMultiview(const RenderPassInfo& pass_info) {
    const uint32 required_view_count = Multiview::RequiredViewCount(pass_info.view_mask);
    auto         validate_attachment = [required_view_count, view_mask = pass_info.view_mask](
                                           Texture*         texture,
                                           uint32           mip_level,
                                           uint32           base_layer,
                                           uint32           layer_count,
                                           std::string_view attachment_name
                                       ) {
        if (texture == nullptr || mip_level >= texture->GetNumMips() ||
            !Multiview::IsAttachmentRangeValid(base_layer, layer_count, texture->GetNumArray())) {
            LOG_ERROR(
                "Invalid {} attachment subresource range: mip={}, base_layer={}, "
                "layer_count={}, texture_mips={}, texture_layers={}.",
                attachment_name,
                mip_level,
                base_layer,
                layer_count,
                texture ? texture->GetNumMips() : 0,
                texture ? texture->GetNumArray() : 0
            );
            throw std::invalid_argument("render attachment subresource range is invalid");
        }
        if (!Multiview::AttachmentCoversViewMask(layer_count, view_mask)) {
            LOG_ERROR(
                "Multiview {} attachment exposes {} layers, but view_mask=0x{:x} requires at least {}.",
                attachment_name,
                layer_count,
                view_mask,
                required_view_count
            );
            throw std::invalid_argument("multiview attachment does not cover the view mask");
        }
    };

    for (const ColorAttachment& attachment : pass_info.color_attachments) {
        validate_attachment(
            attachment.target, attachment.mip_level, attachment.array_layer, attachment.array_count, "color"
        );
    }
    if (pass_info.depth_attachment.Valid()) {
        validate_attachment(
            pass_info.depth_attachment.target,
            pass_info.depth_attachment.mip_level,
            pass_info.depth_attachment.array_layer,
            pass_info.depth_attachment.array_count,
            "depth"
        );
    }
}

void ValidatePipelineViewMask(const PipelineHandle& pipeline, const RenderPassInfo& pass_info) {
    const uint32 pipeline_view_mask = PipelineViewMask(pipeline);
    if (!Multiview::PipelineMatchesRenderPass(pipeline_view_mask, pass_info.view_mask)) {
        LOG_ERROR(
            "Graphics pipeline view mask 0x{:x} does not match rendering view mask 0x{:x}.",
            pipeline_view_mask,
            pass_info.view_mask
        );
        throw std::logic_error("graphics pipeline and rendering view masks do not match");
    }
}

bool DrawBatchUsesStencilAttachment(const DrawBatch& draw_batch) {
    for (const DrawBatchElement& draw_cmd : draw_batch.draw_cmds) {
        if (PipelineUsesStencilAttachment(draw_cmd.handle)) {
            return true;
        }
    }

    return false;
}

VkRenderingAttachmentInfo FromDepthAttachmentInfo(const DepthAttachment& _attachment) {
    VkRenderingAttachmentInfo attachment_info{};
    attachment_info.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    attachment_info.pNext = nullptr;

    VulkanTexture* vk_texture = static_cast<VulkanTexture*>(_attachment.target);
    attachment_info.imageView = vk_texture->GetAttachmentView(
        static_cast<uint8>(_attachment.mip_level),
        1,
        static_cast<uint8>(_attachment.array_layer),
        static_cast<uint8>(_attachment.array_count)
    );

    bool has_stencil = FormatHasStencil(_attachment.target->GetFormat());
    attachment_info.imageLayout =
        has_stencil ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    attachment_info.loadOp =
        VulkanEnumTranslator::METoVKAttachmentLoadOp(GetLoadOp(GetDepthAction(_attachment.action)));
    attachment_info.storeOp =
        VulkanEnumTranslator::METoVKAttachmentStoreOp(GetStoreOp(GetDepthAction(_attachment.action)));
    attachment_info.clearValue.depthStencil = {_attachment.clear_depth, _attachment.clear_stencil};

    return attachment_info;
}

static std::optional<uint32> UniformRenderPassSampleCount(const RenderPassInfo& _pass_info) {
    std::optional<uint32>   sample_count;
    auto                    merge_samples = [&](const Texture* _texture) {
        if (_texture == nullptr) {
            return false;
        }
        const uint32 attachment_samples = _texture->GetNumSamples();
        if (sample_count.has_value() && sample_count.value() != attachment_samples) {
            return false;
        }
        sample_count = attachment_samples;
        return true;
    };

    for (const ColorAttachment& attachment : _pass_info.color_attachments) {
        if (!merge_samples(attachment.target)) {
            return std::nullopt;
        }
    }
    if (_pass_info.depth_attachment.Valid() && !merge_samples(_pass_info.depth_attachment.target)) {
        return std::nullopt;
    }
    return sample_count.value_or(1u);
}

// Owns every array/address referenced by the Vulkan rendering and inheritance
// structures. Build it on the coordinator before worker dispatch, then use the
// same immutable signature for vkBeginCommandBuffer and vkCmdBeginRendering.
VulkanDynamicRenderingEnvelope::VulkanDynamicRenderingEnvelope(
    const RenderPassInfo& _pass_info,
    bool                  _uses_stencil_attachment
) :
    pass_info(&_pass_info),
    uses_stencil_attachment(_uses_stencil_attachment) {
    if (!UniformRenderPassSampleCount(_pass_info).has_value()) {
        throw std::logic_error("dynamic rendering attachments use incompatible sample counts");
    }

    color_attachments.reserve(_pass_info.color_attachments.size());
    for (const ColorAttachment& attachment : _pass_info.color_attachments) {
        color_attachments.push_back(FromColorAttachmentInfo(attachment));
    }
    if (_pass_info.depth_attachment.Valid()) {
        depth_stencil_attachment.emplace(FromDepthAttachmentInfo(_pass_info.depth_attachment));
    }
}

VkRenderingInfo VulkanDynamicRenderingEnvelope::RenderingInfo(VkRenderingFlags _flags) const {
    return {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .pNext = nullptr,
        .flags = _flags,
        .renderArea =
            {.offset = {pass_info->render_area.offset.x, pass_info->render_area.offset.y},
             .extent = {pass_info->render_area.extent.width, pass_info->render_area.extent.height}},
        .layerCount           = 1,
        .viewMask             = pass_info->view_mask,
        .colorAttachmentCount = static_cast<uint32>(color_attachments.size()),
        .pColorAttachments    = color_attachments.data(),
        .pDepthAttachment     = depth_stencil_attachment.has_value() ? &depth_stencil_attachment.value() : nullptr,
        .pStencilAttachment   = depth_stencil_attachment.has_value() && uses_stencil_attachment ?
                                    &depth_stencil_attachment.value() :
                                    nullptr,
    };
}

} // namespace Moer::Render
