#ifndef MOER_RHI_BARRIER_H
#define MOER_RHI_BARRIER_H

#include "rhi/RHICommon.h"
#include "rhi/RHIResource.h"

#include <compare>
#include <variant>

namespace Moer::Render {

struct ReadTexture {
    TextureView   texture;
    ETextureState state;
    // BackendTracked analogue of an explicit export boundary. The Vulkan
    // backend may publish the restored external state only after the native
    // submit containing this terminal read has been accepted.
    bool publish_external_state{false};
};

struct WriteTexture {
    TextureView   texture;
    ETextureState state;
};

struct ReadBuffer {
    BufferView   buffer;
    EBufferState state;
};

struct WriteBuffer {
    BufferView   buffer;
    EBufferState state;
};

// Fully specified barrier state used by graph-owned command streams. Texture
// layouts are explicit instead of being inferred from access bits so present,
// depth-read and transfer-src/dst transitions remain distinguishable.
struct BarrierState {
    ERHIPipelineStageFlags stage{ERHIPipelineStageFlags::PS_NONE};
    ERHIAccessFlags        access{ERHIAccessFlags::UNDEFINED};
    ETextureLayout         texture_layout{ETextureLayout::TEXTURE_LAYOUT_UNDEFINED};

    auto operator<=>(const BarrierState&) const = default;

    static BarrierState Buffer(ERHIPipelineStageFlags _stage, ERHIAccessFlags _access) {
        return {.stage = _stage, .access = _access};
    }

    static BarrierState
    Texture(ERHIPipelineStageFlags _stage, ERHIAccessFlags _access, ETextureLayout _layout) {
        return {.stage = _stage, .access = _access, .texture_layout = _layout};
    }
};

// One declared GPU access. The views borrow resources retained by CommandList;
// the same declaration describes direct, bindless and external consumers.
struct RHIResourceAccess {
    std::variant<TextureView, BufferView> resource;
    BarrierState                          state{};
    ETextureAspectFlags                   texture_aspects{ETextureAspectFlags::NONE};
};

inline constexpr bool BarrierStateWrites(const BarrierState& state) {
    constexpr auto writes =
        ERHIAccessFlags::SHADER_WRITE | ERHIAccessFlags::COLOR_ATTACHMENT_WRITE |
        ERHIAccessFlags::DEPTH_STENCIL_WRITE | ERHIAccessFlags::TRANSFER_WRITE |
        ERHIAccessFlags::MEMORY_WRITE | ERHIAccessFlags::CPU_WRITE_BIT |
        ERHIAccessFlags::UNORDERED_ACCESS_VIEW | ERHIAccessFlags::TRANSFORM_FEEDBACK_WRITE_BIT_EXT |
        ERHIAccessFlags::TRANSFORM_FEEDBACK_COUNTER_WRITE_BIT_EXT |
        ERHIAccessFlags::COMMAND_PREPROCESS_WRITE_BIT_NV |
        ERHIAccessFlags::ACCELERATION_STRUCTURE_WRITE_BIT;
    return (state.access & writes) != ERHIAccessFlags::UNDEFINED;
}

enum class EBarrierQueueTransferPhase : uint8 {
    None,
    Release,
    Acquire,
};

/**
 * Logical endpoints for one half of an exclusive queue-family ownership
 * transfer. Backends resolve the logical queues through their authoritative
 * topology; family indices are deliberately not cached in the command stream.
 */
struct BarrierQueueTransfer {
    EBarrierQueueTransferPhase phase{EBarrierQueueTransferPhase::None};
    EQueueType                 src_queue{EQueueType::Ignore};
    EQueueType                 dst_queue{EQueueType::Ignore};
    // The unrecorded endpoint is an external API on the same physical device.
    // Its resource allocation and semaphore protocol belong to the interop
    // owner; Ignore alone never denotes an external endpoint.
    bool external{false};

    [[nodiscard]] static constexpr BarrierQueueTransfer
    Release(EQueueType _src_queue, EQueueType _dst_queue) {
        return {
            .phase     = EBarrierQueueTransferPhase::Release,
            .src_queue = _src_queue,
            .dst_queue = _dst_queue,
        };
    }

    [[nodiscard]] static constexpr BarrierQueueTransfer
    Acquire(EQueueType _src_queue, EQueueType _dst_queue) {
        return {
            .phase     = EBarrierQueueTransferPhase::Acquire,
            .src_queue = _src_queue,
            .dst_queue = _dst_queue,
        };
    }

    [[nodiscard]] static constexpr BarrierQueueTransfer ReleaseToExternal(EQueueType queue) {
        return {EBarrierQueueTransferPhase::Release, queue, EQueueType::Ignore, true};
    }

    [[nodiscard]] static constexpr BarrierQueueTransfer AcquireFromExternal(EQueueType queue) {
        return {EBarrierQueueTransferPhase::Acquire, EQueueType::Ignore, queue, true};
    }

    friend bool operator==(const BarrierQueueTransfer&, const BarrierQueueTransfer&) = default;
};

struct BarrierCreateInfo {
    std::variant<TextureView, BufferView> resource;
    BarrierState                          src_state{};
    BarrierState                          dst_state{};
    // Required for texture barriers. NONE is intentionally invalid at
    // materialization time; callers must state whether color, depth, stencil,
    // or a plane subset is transitioned.
    ETextureAspectFlags  texture_aspects{ETextureAspectFlags::NONE};
    BarrierQueueTransfer queue_transfer{};
    // Marks an upper-level export boundary whose accepted destination state
    // may be consumed outside this command stream. Backends publish it only
    // after the native submit has been accepted.
    bool publish_external_state{false};

    static BarrierCreateInfo Transition(
        TextureView         _texture,
        BarrierState        _src_state,
        BarrierState        _dst_state,
        ETextureAspectFlags _texture_aspects
    ) {
        return {
            .resource        = _texture,
            .src_state       = _src_state,
            .dst_state       = _dst_state,
            .texture_aspects = _texture_aspects,
        };
    }

    static BarrierCreateInfo
    Transition(BufferView _buffer, BarrierState _src_state, BarrierState _dst_state) {
        return {
            .resource  = _buffer,
            .src_state = _src_state,
            .dst_state = _dst_state,
        };
    }
};

} // namespace Moer::Render

#endif // MOER_RHI_BARRIER_H
