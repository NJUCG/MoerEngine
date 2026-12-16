#pragma once

#include "misc/Types.h"
#include "rhi/RHICommandBase.h"
#include "rhi/RHIResource.h"
#include "rhi/backends/metal/MetalResource.h"

#include <mutex>
#include <vector>

namespace Moer::Render {
// The table layout mirrors the SPIRV-Cross MSL argument-buffer sets: set 1
// contains the indirect uint table and buffer addresses, set 2 texture IDs,
// and set 3 sampler IDs. Index zero stays unbound, as on Vulkan.
class MetalBindlessArray final : public BindlessArray {
public:
    static constexpr uint32 kSamplerCount = uint32(SF_Num) * uint32(SAM_Num) * uint32(SCF_Num);
    static_assert(kSamplerCount <= 256);
    static_assert(sizeof(MTLResourceID) == sizeof(uint64));
    static_assert(sizeof(MTLGPUAddress) == sizeof(uint64));

    MetalBindlessArray(id<MTLDevice> device, uint32 capacity);

    uint32 AllocateTexture(const TextureView& view) override {
        return AllocateSampledTexture(view, Sampler(SF_LINEAR, SAM_REPEAT));
    }
    uint32 AllocateSampledTexture(const TextureView& view, Sampler sampler) override;

    uint32 AllocateBuffer(BufferView view) override;

    void UnbindTexture(uint32 index) override;
    void UnbindBuffer(uint32 index) override;

    struct TextureUpdateInfo {
        TextureRef   texture;
        Sampler      sampler;
        EPixelFormat format;
        uint32       array_idx;
        uint8        mip_level;
        uint8        num_mips;
        uint8        array_layer;
        uint8        array_count;
        uint64       array_generation;
        bool         free;
    };
    struct BufferUpdateInfo {
        BufferRef buffer;
        uint32    array_idx;
        uint64    array_generation;
        bool      free;
        uint64    byte_offset;
    };
    using UpdateCmd = std::variant<TextureUpdateInfo, BufferUpdateInfo>;

    // Apply membership only when its ordered update command executes.
    void Apply(const Array<UpdateCmd>& updates);

    // Borrowed GPU tables and explicit resource residency for argument buffers.
    id<MTLBuffer> NativeIndices() const noexcept;
    id<MTLBuffer> NativeArguments(uint32 set) const noexcept;

    void UseRenderResources(id<MTLRenderCommandEncoder> encoder);

    void UseComputeResources(id<MTLComputeCommandEncoder> encoder);

protected:
    UniquePtr<Command> CreateUpdateCommand() override;

    friend struct MetalBindlessUpdate;
    void DiscardUpdateCommand(const Array<UpdateCmd>& updates);

private:
    // Desired slots and applied references have different retirement boundaries.
    enum class Kind { Empty, Texture, Buffer };
    struct AppliedSlot {
        TextureRef texture{};
        id<MTLTexture> texture_view{nil};
        BufferRef buffer{};
        uint64 generation{0};
    };
    struct Slot {
        TextureRef texture{};
        id<MTLTexture> texture_view{nil};
        BufferRef buffer{};
        uint64 generation{0};
        uint64 buffer_offset{0};
        uint32         sampler_index{0};
        Kind kind{Kind::Empty};
        bool active{false};
    };

    // Slot allocation, generations and sampler population.
    uint32 NextSlot();

    static uint64 NextGeneration(Slot& slot);

    static uint32 SamplerIndex(Sampler sampler);

    void EnsureSampler(Sampler sampler, uint32 index);

    void Unbind(uint32 index, Kind kind);

    // Owned native argument tables and immutable samplers.
    id<MTLDevice> device_;
    id<MTLBuffer> indices_;
    id<MTLBuffer> buffer_arguments_;
    id<MTLBuffer> texture_arguments_;
    id<MTLBuffer> sampler_arguments_;
    id<MTLSamplerState> samplers_[kSamplerCount]{};

    // Frontend membership, committed references and pending update commands.
    std::vector<Slot> slots_;
    std::vector<AppliedSlot> applied_slots_;
    std::vector<uint32>      free_slots_;
    Array<UpdateCmd> pending_;

    // Allocation frontier; mutex_ protects slot state and updates.
    const uint32             capacity_;
    uint32                   next_slot_{1};
    std::mutex               mutex_;
};

struct MetalBindlessUpdate : public Command {
private:
    BindlessArrayRef                     array;
    mutable std::atomic_bool             updates_handed_off{false};
    Array<MetalBindlessArray::UpdateCmd> update_cmds;

public:
    MetalBindlessUpdate(BindlessArrayRef owner, Array<MetalBindlessArray::UpdateCmd>&& updates) :
        Command(EType::UpdateBindlessArray),
        array(std::move(owner)),
        update_cmds(std::move(updates)) {}

    ~MetalBindlessUpdate() override {
        if (array && !updates_handed_off.load(std::memory_order_acquire)) {
            try {
                static_cast<MetalBindlessArray*>(array.Get())->DiscardUpdateCommand(update_cmds);
            } catch (...) {
                // Destructors must not turn a dropped command list into a
                // process termination. Backends keep membership ownership
                // alive independently, so a failed rollback remains safe.
            }
        }
    }

    auto* Handle() const {
        return array.Get();
    }
    EQueueType GetQueueType() const override {
        return EQueueType::Graphics;
    }
    const auto& UpdateCommands() const {
        return update_cmds;
    }
    bool HandOffUpdates() const {
        bool expected = false;
        return updates_handed_off.compare_exchange_strong(
            expected, true, std::memory_order_acq_rel, std::memory_order_acquire
        );
    }
};

} // namespace Moer::Render
