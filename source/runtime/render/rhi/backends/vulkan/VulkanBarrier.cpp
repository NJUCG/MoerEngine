#include "VulkanBarrier.h"
#include "VulkanCommandList.h"
#include "VulkanEnumTranslator.h"
#include "VulkanRHIResource.h"
#include "misc/Types.h"
#include <stdexcept>

namespace Moer::Render {
void VulkanBarrierBatch::Record(VulkanCommandList& cmd_list) const {
    if (!Empty()) {
        VkDependencyInfoKHR dependency_info{};
        dependency_info.sType                    = VK_STRUCTURE_TYPE_DEPENDENCY_INFO_KHR;
        dependency_info.pNext                    = nullptr;
        dependency_info.bufferMemoryBarrierCount = static_cast<uint32>(buffer_barriers.size());
        dependency_info.pBufferMemoryBarriers    = buffer_barriers.data();
        dependency_info.imageMemoryBarrierCount  = static_cast<uint32>(texture_barriers.size());
        dependency_info.pImageMemoryBarriers     = texture_barriers.data();
        dependency_info.memoryBarrierCount       = static_cast<uint32>(memory_barriers.size());
        dependency_info.pMemoryBarriers          = memory_barriers.data();
        vkCmdPipelineBarrier2(cmd_list.GetHandle(), &dependency_info);
    }
}

void VulkanBarrierRecorder::Append(
    VulkanBuffer*              buffer,
    uint64                     offset,
    uint64                     byte_size,
    EBarrierQueueTransferPhase phase,
    uint32                     src_queue_family,
    uint32                     dst_queue_family,
    VkPipelineStageFlags2      src_stage,
    VkAccessFlags2             src_access,
    VkPipelineStageFlags2      dst_stage,
    VkAccessFlags2             dst_access
) {
    if (buffer == nullptr || byte_size == 0 || offset > buffer->GetByteSize() ||
        byte_size > buffer->GetByteSize() - offset) {
        LOG_CRITICAL("Invalid explicit buffer barrier range: offset={} size={}", offset, byte_size);
        throw std::out_of_range("invalid explicit buffer barrier range");
    }
    const BufferByteRangeT<VulkanBuffer> transfer_range{
        .buffer    = buffer,
        .offset    = offset,
        .byte_size = byte_size,
    };
    for (const auto& released_range : explicit_released_buffer_ranges) {
        if (BufferByteRangesOverlap(released_range, transfer_range)) {
            throw std::logic_error(
                "a queue-release buffer barrier must be the final overlapping "
                "access in its submit"
            );
        }
    }
    if (phase != EBarrierQueueTransferPhase::None && phase != EBarrierQueueTransferPhase::Release &&
        phase != EBarrierQueueTransferPhase::Acquire) {
        throw std::invalid_argument("explicit buffer barrier carries an unknown transfer phase");
    }
    const bool ownership = phase != EBarrierQueueTransferPhase::None;
    if ((ownership &&
         (src_queue_family == VK_QUEUE_FAMILY_IGNORED || dst_queue_family == VK_QUEUE_FAMILY_IGNORED ||
          src_queue_family == dst_queue_family)) ||
        (!ownership &&
         (src_queue_family != VK_QUEUE_FAMILY_IGNORED || dst_queue_family != VK_QUEUE_FAMILY_IGNORED))) {
        throw std::invalid_argument("explicit buffer barrier carries an invalid queue-family pair");
    }

    const VkPipelineStageFlags2 native_src_stage =
        phase == EBarrierQueueTransferPhase::Acquire ? VK_PIPELINE_STAGE_2_NONE : src_stage;
    const VkAccessFlags2 native_src_access =
        phase == EBarrierQueueTransferPhase::Acquire ? VK_ACCESS_2_NONE : src_access;
    const VkPipelineStageFlags2 native_dst_stage =
        phase == EBarrierQueueTransferPhase::Release ? VK_PIPELINE_STAGE_2_NONE : dst_stage;
    const VkAccessFlags2 native_dst_access =
        phase == EBarrierQueueTransferPhase::Release ? VK_ACCESS_2_NONE : dst_access;

    pending.buffer_barriers.emplace_back(
        VkBufferMemoryBarrier2{
            .sType               = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
            .pNext               = nullptr,
            .srcStageMask        = native_src_stage,
            .srcAccessMask       = native_src_access,
            .dstStageMask        = native_dst_stage,
            .dstAccessMask       = native_dst_access,
            .srcQueueFamilyIndex = src_queue_family,
            .dstQueueFamilyIndex = dst_queue_family,
            .buffer              = buffer->GetHandle(),
            .offset              = offset,
            .size                = byte_size,
        }
    );

    if (phase == EBarrierQueueTransferPhase::Release) {
        explicit_released_buffer_ranges.emplace_back(transfer_range);
        return;
    }
}

void VulkanBarrierRecorder::Append(
    VulkanTexture*             texture,
    VkImageAspectFlags         aspects,
    uint8                      mip_level,
    uint8                      mip_count,
    uint8                      array_layer,
    uint8                      array_count,
    EBarrierQueueTransferPhase phase,
    uint32                     src_queue_family,
    uint32                     dst_queue_family,
    VkPipelineStageFlags2      src_stage,
    VkAccessFlags2             src_access,
    VkImageLayout              src_layout,
    VkPipelineStageFlags2      dst_stage,
    VkAccessFlags2             dst_access,
    VkImageLayout              dst_layout
) {
    if (texture == nullptr) {
        throw std::invalid_argument("explicit texture barrier requires a texture");
    }
    ValidateSubresourceRange(texture, mip_level, mip_count, array_layer, array_count);
    const VkImageAspectFlags available_aspects =
        VulkanEnumTranslator::METoVKImageAspectFlags(texture->GetAspectFlags());
    if (aspects == 0 || (aspects & ~available_aspects) != 0) {
        LOG_CRITICAL(
            "Invalid explicit texture aspect mask: requested={:#x} available={:#x}",
            static_cast<uint32>(aspects),
            static_cast<uint32>(available_aspects)
        );
        throw std::invalid_argument("explicit texture barrier aspect is unavailable");
    }
    if (phase != EBarrierQueueTransferPhase::None && phase != EBarrierQueueTransferPhase::Release &&
        phase != EBarrierQueueTransferPhase::Acquire) {
        throw std::invalid_argument("explicit texture barrier carries an unknown transfer phase");
    }
    const bool ownership = phase != EBarrierQueueTransferPhase::None;
    if ((ownership &&
         (src_queue_family == VK_QUEUE_FAMILY_IGNORED || dst_queue_family == VK_QUEUE_FAMILY_IGNORED ||
          src_queue_family == dst_queue_family)) ||
        (!ownership &&
         (src_queue_family != VK_QUEUE_FAMILY_IGNORED || dst_queue_family != VK_QUEUE_FAMILY_IGNORED))) {
        throw std::invalid_argument("explicit texture barrier carries an invalid queue-family pair");
    }

    const uint8 resolved_mip_count =
        mip_count == kRemainingSubresource ? uint8(texture->GetNumMips() - mip_level) : mip_count;
    const uint8 resolved_array_count =
        array_count == kRemainingSubresource ? uint8(texture->GetNumArray() - array_layer) : array_count;
    const TextureAspectSubresourceRangeT<VulkanTexture> transfer_range{
        .subresource =
            TextureSubresourceKeyT<VulkanTexture>{texture, mip_level, resolved_mip_count, array_layer, resolved_array_count},
        .aspects = aspects,
    };
    for (const auto& released_range : explicit_released_texture_ranges) {
        if (TextureAspectSubresourceRangesOverlap(released_range, transfer_range)) {
            throw std::logic_error(
                "a queue-release texture barrier must be the final overlapping "
                "access in its submit"
            );
        }
    }
    const VkPipelineStageFlags2 native_src_stage =
        phase == EBarrierQueueTransferPhase::Acquire ? VK_PIPELINE_STAGE_2_NONE : src_stage;
    const VkAccessFlags2 native_src_access =
        phase == EBarrierQueueTransferPhase::Acquire ? VK_ACCESS_2_NONE : src_access;
    const VkPipelineStageFlags2 native_dst_stage =
        phase == EBarrierQueueTransferPhase::Release ? VK_PIPELINE_STAGE_2_NONE : dst_stage;
    const VkAccessFlags2 native_dst_access =
        phase == EBarrierQueueTransferPhase::Release ? VK_ACCESS_2_NONE : dst_access;

    pending.texture_barriers.emplace_back(
        VkImageMemoryBarrier2{
            .sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .pNext               = nullptr,
            .srcStageMask        = native_src_stage,
            .srcAccessMask       = native_src_access,
            .dstStageMask        = native_dst_stage,
            .dstAccessMask       = native_dst_access,
            .oldLayout           = src_layout,
            .newLayout           = dst_layout,
            .srcQueueFamilyIndex = src_queue_family,
            .dstQueueFamilyIndex = dst_queue_family,
            .image               = texture->GetHandle(),
            .subresourceRange    = VkImageSubresourceRange{
                .aspectMask     = aspects,
                .baseMipLevel   = mip_level,
                .levelCount     = resolved_mip_count,
                .baseArrayLayer = array_layer,
                .layerCount     = resolved_array_count,
            },
        }
    );

    if (phase == EBarrierQueueTransferPhase::Release) {
        explicit_released_texture_ranges.emplace_back(transfer_range);
        return;
    }
}

void VulkanBarrierRecorder::Flush(VulkanCommandList& commands) {
    pending.Record(commands);
    pending.buffer_barriers.clear();
    pending.texture_barriers.clear();
    pending.memory_barriers.clear();
}
} // namespace Moer::Render
