#pragma once

#include "VulkanCommon.h"
#include "misc/Types.h"
#include "rhi/RHICommand.h"

namespace Moer::Render {
class VulkanBuffer;
class VulkanTexture;
class VulkanCommandList;

struct VulkanBarrierBatch {
    Array<VkBufferMemoryBarrier2> buffer_barriers;
    Array<VkImageMemoryBarrier2>  texture_barriers;
    Array<VkMemoryBarrier2>       memory_barriers;

    [[nodiscard]] bool Empty() const noexcept {
        return buffer_barriers.empty() && texture_barriers.empty() && memory_barriers.empty();
    }

    void Record(VulkanCommandList& cmd_list) const;
};

template<typename TTexture>
[[nodiscard]] constexpr bool TextureSubresourceRangesOverlap(
    const TextureSubresourceKeyT<TTexture>& lhs,
    const TextureSubresourceKeyT<TTexture>& rhs
) {
    const auto overlaps = [](uint8 first_a, uint8 count_a, uint8 first_b, uint8 count_b) {
        const uint16 end_a = static_cast<uint16>(first_a) + static_cast<uint16>(count_a);
        const uint16 end_b = static_cast<uint16>(first_b) + static_cast<uint16>(count_b);
        return static_cast<uint16>(first_a) < end_b && static_cast<uint16>(first_b) < end_a;
    };
    return lhs.texture == rhs.texture &&
           overlaps(lhs.mip_level, lhs.mip_count, rhs.mip_level, rhs.mip_count) &&
           overlaps(lhs.array_layer, lhs.array_count, rhs.array_layer, rhs.array_count);
}

template<typename TBuffer>
struct BufferByteRangeT {
    TBuffer* buffer{nullptr};
    uint64   offset{0};
    uint64   byte_size{0};
};

template<typename TBuffer>
[[nodiscard]] constexpr bool
BufferByteRangesOverlap(const BufferByteRangeT<TBuffer>& lhs, const BufferByteRangeT<TBuffer>& rhs) {
    if (lhs.buffer != rhs.buffer || lhs.byte_size == 0 || rhs.byte_size == 0) {
        return false;
    }
    return lhs.offset <= rhs.offset ? lhs.byte_size > rhs.offset - lhs.offset :
                                      rhs.byte_size > lhs.offset - rhs.offset;
}

template<typename TTexture>
struct TextureAspectSubresourceRangeT {
    TextureSubresourceKeyT<TTexture> subresource{};
    VkImageAspectFlags               aspects{0};
};

template<typename TTexture>
[[nodiscard]] constexpr bool TextureAspectSubresourceRangesOverlap(
    const TextureAspectSubresourceRangeT<TTexture>& lhs,
    const TextureAspectSubresourceRangeT<TTexture>& rhs
) {
    return (lhs.aspects & rhs.aspects) != 0 &&
           TextureSubresourceRangesOverlap(lhs.subresource, rhs.subresource);
}

// Materializes declared dependencies without inferring application resource state.
// Only release ranges survive Flush: they validate terminal ownership handoffs
// within this recording. Resource lifetime belongs to the command submission.
class VulkanBarrierRecorder {
public:
    void Append(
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
    );
    void Append(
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
    );

    void Flush(VulkanCommandList& commands);

private:
    VulkanBarrierBatch pending;
    Array<BufferByteRangeT<VulkanBuffer>> explicit_released_buffer_ranges;
    Array<TextureAspectSubresourceRangeT<VulkanTexture>> explicit_released_texture_ranges;
};
} // namespace Moer::Render
