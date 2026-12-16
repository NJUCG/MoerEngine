#include "VulkanTemporaryBufferAllocator.h"
#include "VulkanDevice.h"
#include "VulkanRHIResource.h"
#include "misc/Alignment.h"
#include "misc/MMemory.h"
#include "misc/Types.h"

#include <algorithm>
#include <format>
#include <stdexcept>
#include <string_view>

namespace Moer::Render {

namespace {

VulkanBufferAllocationInfo BuildTemporaryBufferAllocationInfo(EVulkanInternalBufferUsage _usage) {
    VkBufferUsageFlags       usage{};
    VmaAllocationCreateFlags flags{};
    VmaMemoryUsage           mem_usage      = VMA_MEMORY_USAGE_AUTO;
    switch (_usage) {

        case EVulkanInternalBufferUsage::Upload: {
            usage     = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            flags     = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
            mem_usage = VMA_MEMORY_USAGE_AUTO;
            break;
        }
        case EVulkanInternalBufferUsage::Readback: {
            usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
            break;
        }
        case EVulkanInternalBufferUsage::Scratch: {
            usage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
            flags          = VMA_ALLOCATION_CREATE_STRATEGY_BEST_FIT_BIT;
            mem_usage      = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
            break;
        }
        case EVulkanInternalBufferUsage::ShaderBuffer: {
            usage          = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                             VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
            flags          = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
            mem_usage      = VMA_MEMORY_USAGE_AUTO;
            break;
        }
        default:
            throw std::invalid_argument("unsupported temporary Vulkan buffer usage");
    }
    return VulkanBufferAllocationInfo{
        .vk_usage             = usage,
        .allocation_flags     = flags,
        .memory_usage         = mem_usage,
    };
}

} // namespace

// Keep these functions addressable and out of line for the optional profiler's
// PDB hooks. Their implementation stays local to this translation unit.
#if defined(_MSC_VER)
#define MOER_TEMP_BUFFER_NOINLINE __declspec(noinline)
#else
#define MOER_TEMP_BUFFER_NOINLINE __attribute__((noinline))
#endif

MOER_TEMP_BUFFER_NOINLINE VulkanBuffer* CreateTemporaryBuffer(
    VulkanDevice&          device,
    uint64                 size,
    std::string_view       name,
    EVulkanInternalBufferUsage usage
) {
    const EBufferUsageFlags info_usage =
        usage == EVulkanInternalBufferUsage::Upload || usage == EVulkanInternalBufferUsage::Readback ?
            EBufferUsageFlags::CPU_VISIBLE :
            EBufferUsageFlags::NONE;
    const BufferInfo info(size, 1, info_usage);
    // MoerNew's placement delete does not free storage if construction throws.
    void* storage = Memory::Malloc(sizeof(VulkanBuffer));
    if (!storage) {
        throw std::bad_alloc();
    }
    try {
        return MoerPlacementNew(storage)
            VulkanBuffer(name, info, device, BuildTemporaryBufferAllocationInfo(usage));
    } catch (...) {
        Memory::Free(storage);
        throw;
    }
}

MOER_TEMP_BUFFER_NOINLINE void DestroyTemporaryBuffer(VulkanBuffer* buffer) {
    MoerDelete(buffer);
}

#undef MOER_TEMP_BUFFER_NOINLINE

void VulkanTemporaryBufferAllocator::TemporaryBufferDeleter::operator()(VulkanBuffer* buffer) const noexcept {
    DestroyTemporaryBuffer(buffer);
}

VulkanTemporaryBufferAllocator::LinearBufferAllocator::LinearBufferAllocator(
    VulkanDevice&          _device,
    EVulkanInternalBufferUsage _buffer_usage,
    uint64                 _initial_capacity,
    double                 _growth_factor
) :
    device(_device),
    buffer_usage(_buffer_usage),
    next_block_capacity(std::clamp<uint64>(_initial_capacity, 1, max_block_size)),
    growth_factor(_growth_factor) {
    allocated_buffers.push_back({CreateBufferBlock(next_block_capacity), next_block_capacity, 0});
}

VulkanTemporaryBufferAllocator::LinearBufferAllocator::BufferSlice
VulkanTemporaryBufferAllocator::LinearBufferAllocator::Allocate(uint64 size, uint32 alignment) {

    const uint64 align_size        = std::max(alignment, 16u);
    const uint64 required_capacity = std::max(align_size, size);
    if (required_capacity > max_block_size) {
        throw std::invalid_argument("linear Vulkan buffer allocation exceeds the maximum block size");
    }
    for (auto& block : allocated_buffers) {
        auto offset = Moer::AlignUp(block.used_bytes, align_size);
        if (offset <= block.size_bytes && block.size_bytes - offset >= size) {
            block.used_bytes = offset + size;
            return {block.buffer.get(), offset};
        }
    }

    const uint64 grown_capacity =
        static_cast<uint64>(std::min<double>(next_block_capacity * growth_factor, max_block_size));
    const uint64 block_capacity = std::max(grown_capacity, required_capacity);
    allocated_buffers.push_back({CreateBufferBlock(block_capacity), block_capacity, required_capacity});
    next_block_capacity = block_capacity;
    return {allocated_buffers.back().buffer.get(), 0};
}

void VulkanTemporaryBufferAllocator::LinearBufferAllocator::Reset() {
    if (allocated_buffers.size() == 1) {
        allocated_buffers.back().used_bytes = 0;
    }
    if (allocated_buffers.size() > 1) {
        // Keep a bounded staging cache for the next recording.
        uint64 total_size_bytes = 0;
        for (const auto& block : allocated_buffers) {
            total_size_bytes = std::min(total_size_bytes + block.size_bytes, max_block_size);
        }
        // Preserve the retained blocks if replacement allocation fails.
        auto replacement = CreateBufferBlock(total_size_bytes);
        allocated_buffers.clear();
        allocated_buffers.push_back({std::move(replacement), total_size_bytes, 0});
    }
    next_block_capacity = allocated_buffers.empty() ?
                              small_block_size :
                              std::min(allocated_buffers.front().size_bytes, max_block_size);
}

VulkanTemporaryBufferAllocator::TemporaryBufferPtr
VulkanTemporaryBufferAllocator::LinearBufferAllocator::CreateBufferBlock(uint64 size) {
    return TemporaryBufferPtr{CreateTemporaryBuffer(device, size, MakeBufferName(), buffer_usage)};
}

std::string VulkanTemporaryBufferAllocator::LinearBufferAllocator::MakeBufferName() {
    return std::format("VkBackend::LinearAllocBuffer_{}", next_buffer_name_id++);
}

VulkanTemporaryBufferAllocator::VulkanTemporaryBufferAllocator(VulkanDevice& _device) :
    device(_device),
    upload_allocator(_device, EVulkanInternalBufferUsage::Upload, small_block_size, 1.5),
    readback_allocator(_device, EVulkanInternalBufferUsage::Readback, small_block_size, 1.5) {}

VulkanTemporaryBufferAllocator::~VulkanTemporaryBufferAllocator() = default;

BufferView VulkanTemporaryBufferAllocator::AllocateUploadBuffer(uint64 size, uint32 alignment) {
    size = std::max<uint64>(size, alignment);
    if (size < small_block_size) {
        const LinearBufferAllocator::BufferSlice slice = upload_allocator.Allocate(size, alignment);
        return {slice.buffer, slice.byte_offset, size, 1u};
    }
    TemporaryBufferPtr buffer{CreateTemporaryBuffer(
        device, size, std::format("VkBackend::LargeUploadBuffer_{}", size), EVulkanInternalBufferUsage::Upload
    )};
    temporary_buffers.push_back(std::move(buffer));
    return {temporary_buffers.back().get(), 0, size, 1u};
}

BufferView VulkanTemporaryBufferAllocator::AllocateReadbackBuffer(uint64 size, uint32 alignment) {
    size = std::max<uint64>(size, alignment);
    if (size < small_block_size) {
        const LinearBufferAllocator::BufferSlice slice = readback_allocator.Allocate(size, alignment);
        return {slice.buffer, slice.byte_offset, size, 1u};
    }
    TemporaryBufferPtr buffer{CreateTemporaryBuffer(
        device,
        size,
        std::format("VkBackend::LargeReadbackBuffer_{}", size),
        EVulkanInternalBufferUsage::Readback
    )};
    temporary_buffers.push_back(std::move(buffer));
    return {temporary_buffers.back().get(), 0, size, 1u};
}

BufferView VulkanTemporaryBufferAllocator::AllocateScratch(uint64 size) {
    TemporaryBufferPtr buffer{
        CreateTemporaryBuffer(device, size, "VkBackend::Scratch", EVulkanInternalBufferUsage::Scratch)
    };
    temporary_buffers.push_back(std::move(buffer));
    return {temporary_buffers.back().get(), 0, size, 1u};
}

BufferView VulkanTemporaryBufferAllocator::AllocateShaderBuffer(uint64 size) {
    TemporaryBufferPtr buffer{
        CreateTemporaryBuffer(device, size, "VkBackend::ShaderBuffer", EVulkanInternalBufferUsage::ShaderBuffer)
    };
    temporary_buffers.push_back(std::move(buffer));
    return {temporary_buffers.back().get(), 0, size, 1u};
}

BufferView VulkanTemporaryBufferAllocator::AllocateUniformBuffer(uint64 size) {
    const auto alignment = device.GetCoreProperties().core_1_0.limits.minUniformBufferOffsetAlignment;
    if (!uniform_allocator)
        uniform_allocator = std::make_unique<LinearBufferAllocator>(
            device, EVulkanInternalBufferUsage::ShaderBuffer, small_block_size, 1.5
        );
    const auto slice = uniform_allocator->Allocate(size, static_cast<uint32>(alignment));
    return {slice.buffer, slice.byte_offset, size, 1u};
}

void VulkanTemporaryBufferAllocator::Reset() {
    if (uniform_allocator)
        uniform_allocator->Reset();
    upload_allocator.Reset();
    readback_allocator.Reset();
    temporary_buffers.clear();
}

} // namespace Moer::Render
