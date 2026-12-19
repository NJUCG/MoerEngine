#pragma once

#include "misc/STL.h"
#include "misc/Types.h"
#include "rhi/RHIResource.h"

#include <memory>
#include <string>

namespace Moer::Render {

class VulkanDevice;
class VulkanBuffer;

enum class EVulkanInternalBufferUsage {
    Upload,
    Readback,
    Scratch,
    ShaderBuffer
};

// Buffers used by one command recording. The owner decides when GPU use has ended.
class VulkanTemporaryBufferAllocator {
public:
    explicit VulkanTemporaryBufferAllocator(VulkanDevice& device);
    ~VulkanTemporaryBufferAllocator();
    VulkanTemporaryBufferAllocator(const VulkanTemporaryBufferAllocator&)            = delete;
    VulkanTemporaryBufferAllocator& operator=(const VulkanTemporaryBufferAllocator&) = delete;
    VulkanTemporaryBufferAllocator(VulkanTemporaryBufferAllocator&&)                 = delete;
    VulkanTemporaryBufferAllocator& operator=(VulkanTemporaryBufferAllocator&&)      = delete;

    BufferView AllocateUploadBuffer(uint64 size, uint32 alignment);
    BufferView AllocateReadbackBuffer(uint64 size, uint32 alignment);
    BufferView AllocateScratch(uint64 size);
    BufferView AllocateShaderBuffer(uint64 size);
    BufferView AllocateUniformBuffer(uint64 size, uint32 alignment);

    // Call only after GPU completion or abandonment of an unsubmitted recording.
    void Reset();

private:
    static constexpr uint64 small_block_size = 64 * 1024;
    static constexpr uint64 max_block_size   = 1024 * 1024;

    struct TemporaryBufferDeleter {
        void operator()(VulkanBuffer* buffer) const noexcept;
    };
    using TemporaryBufferPtr = std::unique_ptr<VulkanBuffer, TemporaryBufferDeleter>;

    struct LinearBufferAllocator {
        struct BufferSlice {
            VulkanBuffer* buffer;
            uint64        byte_offset;
        };

        LinearBufferAllocator(
            VulkanDevice&          device,
            EVulkanInternalBufferUsage buffer_usage,
            uint64                 initial_capacity,
            double                 growth_factor
        );
        BufferSlice Allocate(uint64 size, uint32 alignment);
        void        Reset();

    private:
        struct BufferBlock {
            TemporaryBufferPtr buffer;
            uint64             size_bytes;
            uint64             used_bytes;
        };

        TemporaryBufferPtr CreateBufferBlock(uint64 size);
        std::string        MakeBufferName();

        VulkanDevice&          device;
        EVulkanInternalBufferUsage buffer_usage;
        Array<BufferBlock>     allocated_buffers;
        uint64                 next_block_capacity;
        uint64                 next_buffer_name_id{0};
        double                 growth_factor;
    };

    VulkanDevice& device;

    // Linear blocks are retained for reuse across safe recording resets.
    LinearBufferAllocator upload_allocator;
    LinearBufferAllocator readback_allocator;
    std::unique_ptr<LinearBufferAllocator> uniform_allocator;

    // Independent buffers are released together when this recording retires.
    Array<TemporaryBufferPtr> temporary_buffers;
    // Bindless descriptors retain shader views through the same intrusive count.
    Array<BufferRef> shader_buffers;
};

} // namespace Moer::Render
