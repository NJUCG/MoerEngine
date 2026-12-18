#include "VulkanDescriptor.h"
#include "VulkanEnumTranslator.h"
#include "VulkanRaytracingResource.h"
#include "misc/Types.h"

#include "VulkanDevice.h"
#include "VulkanMacroUtils.h"
#include "VulkanRHIResource.h"

#include "misc/Alignment.h"
#include "misc/RAII.h"
#include "rhi/RHIResource.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>

namespace Moer::Render {

namespace {

static constexpr uint32           s_descriptor_cache_slot_capacity = 10086;
static constexpr uint64           s_heap_capacity                  = 64 * 1024 * 1024;
static constexpr uint64           s_descriptor_block_size          = 64 * 1024;

uint64 GetDescriptorBlockSize(const VulkanDevice& device) {
    const auto& props = device.GetOptionalProperties().descriptor_heap_properties;
    const uint64 alignment = std::max<uint64>(
        std::max(props.imageDescriptorAlignment, props.bufferDescriptorAlignment),
        device.GetCoreProperties().core_1_0.limits.nonCoherentAtomSize
    );
    return Moer::AlignUp(s_descriptor_block_size, alignment);
}

uint64 GetDescriptorCapacity(const VulkanDevice& device) {
    const auto& heap_properties = device.GetOptionalProperties().descriptor_heap_properties;
    if (heap_properties.maxResourceHeapSize <= heap_properties.minResourceHeapReservedRange)
        throw std::runtime_error("No usable resource heap memory");
    const uint64 block = GetDescriptorBlockSize(device);
    return std::min<uint64>(
               s_heap_capacity, heap_properties.maxResourceHeapSize - heap_properties.minResourceHeapReservedRange
           ) /
           block * block;
}

} // namespace

VulkanDescriptorHeap::DescriptorCache::DescriptorCache(uint32 _slot_stride) :
    slot_stride(_slot_stride),
    bytes(static_cast<size_t>(_slot_stride) * s_descriptor_cache_slot_capacity) {
    // Releasing a slot, including rollback after a failed native encode, must not allocate.
    if (_slot_stride)
        free_slots.reserve(s_descriptor_cache_slot_capacity);
}

uint32 VulkanDescriptorHeap::DescriptorCache::AllocateSlot() {
    if (!free_slots.empty()) {
        const uint32 slot = free_slots.back();
        if (slot >= next_slot) {
            throw std::runtime_error("descriptor free-list index is invalid");
        }
        free_slots.pop_back();
        return slot;
    }
    if (slot_stride == 0 || next_slot >= bytes.size() / slot_stride) {
        throw std::runtime_error("descriptor cache exhausted or descriptor type unavailable");
    }
    return next_slot++;
}

VulkanDescriptorHeap::VulkanDescriptorHeap(VulkanDevice& _device) :
    device(&_device),
    buffer_cache(std::max(
        {GetDescriptorSize(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),
         GetDescriptorSize(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
         GetDescriptorSize(VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER),
         GetDescriptorSize(VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER)}
    )),
    buffer_descriptor_types(s_descriptor_cache_slot_capacity, VK_DESCRIPTOR_TYPE_MAX_ENUM),
    image_cache(std::max(
        GetDescriptorSize(VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE),
        GetDescriptorSize(VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
    )),
    image_descriptor_types(s_descriptor_cache_slot_capacity, VK_DESCRIPTOR_TYPE_MAX_ENUM),
    acceleration_structure_cache(GetDescriptorSize(VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR)),
    descriptor_allocator(
        GetDescriptorCapacity(_device),
        GetDescriptorBlockSize(_device),
        GetStorageAlignment(),
        std::max<uint64>(GetStorageAlignment(), _device.GetCoreProperties().core_1_0.limits.nonCoherentAtomSize)
    ) {
    CreateNativeHeaps();
    // Map last so no later initialization can throw while the heap is mapped.
    MapResourceHeap();
}

uint64 VulkanDescriptorHeap::GetStorageAlignment() const {
    const auto& props = device->GetOptionalProperties().descriptor_heap_properties;
    return std::max(props.imageDescriptorAlignment, props.bufferDescriptorAlignment);
}

void VulkanDescriptorHeap::CreateNativeHeaps() {
    const auto&  heap_properties = device->GetOptionalProperties().descriptor_heap_properties;
    const uint32 families[]      = {
        device->GetQueueFamilyIndex(EQueueType::Graphics),
        device->GetQueueFamilyIndex(EQueueType::Compute)
    };
    auto create = [&](std::string_view name, uint64 bytes, uint64 alignment) {
        return std::make_unique<VulkanBuffer>(
            name,
            BufferInfo(bytes, 1, EBufferUsageFlags::UNORDERED_ACCESS),
            *device,
            VulkanBufferAllocationInfo{
                .vk_usage = VK_BUFFER_USAGE_DESCRIPTOR_HEAP_BIT_EXT |
                            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                            VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                .allocation_flags     = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT,
                .required_memory = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                .queue_family_indices = std::span(families, families[0] == families[1] ? 1 : 2),
                .min_alignment        = alignment,
            }
        );
    };
    // Persistent slots can share memory atoms with in-flight descriptors.
    // Coherent memory avoids flushing across unrelated, live slots.
    const uint64 resource_reserved = Moer::AlignUp(GetDescriptorCapacity(*device), GetStorageAlignment());
    const uint64 resource_size     = resource_reserved + heap_properties.minResourceHeapReservedRange;
    const uint32 sampler_stride = GetDescriptorSize(VK_DESCRIPTOR_TYPE_SAMPLER);
    const uint64 sampler_bytes  = uint64(VulkanDevice::bindless_sampler_count) * sampler_stride;
    const uint64 sampler_reserved = Moer::AlignUp<uint64>(sampler_bytes, heap_properties.samplerDescriptorAlignment);
    const uint64 sampler_size = sampler_reserved + heap_properties.minSamplerHeapReservedRange;
    if (resource_size > heap_properties.maxResourceHeapSize ||
        sampler_size > heap_properties.maxSamplerHeapSize) {
        throw std::runtime_error("Vulkan descriptor heap capacity exceeds device limits");
    }
    resource_heap               = create("Vulkan resource heap", resource_size, heap_properties.resourceHeapAlignment);
    sampler_heap                    = create("Vulkan sampler heap", sampler_size, heap_properties.samplerHeapAlignment);
    resource_heap_binding.heapRange = {resource_heap->DeviceAddress(), resource_size};
    resource_heap_binding.reservedRangeOffset = resource_reserved;
    resource_heap_binding.reservedRangeSize   = heap_properties.minResourceHeapReservedRange;
    sampler_heap_binding.heapRange            = {sampler_heap->DeviceAddress(), sampler_size};
    sampler_heap_binding.reservedRangeOffset  = sampler_reserved;
    sampler_heap_binding.reservedRangeSize    = heap_properties.minSamplerHeapReservedRange;

    // Heap samplers are immutable. Encode them directly into their permanent slots.
    void* mapped = nullptr;
    VK_CHECK_RESULT(vmaMapMemory(device->GetVmaAllocator(), sampler_heap->GetAllocation(), &mapped));
    auto unmap = OnScopeExit([&] { vmaUnmapMemory(device->GetVmaAllocator(), sampler_heap->GetAllocation()); });
    for (uint32 i = 0; i < VulkanDevice::bindless_sampler_count; ++i) {
        const uint32 source = i < device->ImmutableSamplerCount() ? i : 0;
        const auto&  info   = device->GetSamplerCreateInfo(source);
        VkHostAddressRangeEXT range{static_cast<byte*>(mapped) + i * sampler_stride, sampler_stride};
        VK_CHECK_RESULT(device->GetDescriptorHeapFunctions().write_samplers(device->GetDevice(), 1, &info, &range));
    }
    VK_CHECK_RESULT(vmaFlushAllocation(device->GetVmaAllocator(), sampler_heap->GetAllocation(), 0, sampler_bytes));
}

void VulkanDescriptorHeap::MapResourceHeap() {
    void*          mapped_data = nullptr;
    const VkResult result =
        vmaMapMemory(device->GetVmaAllocator(), resource_heap->GetAllocation(), &mapped_data);
    if (result != VK_SUCCESS) {
        throw std::runtime_error("failed to map resource heap: " + std::to_string(result));
    }
    mapped_descriptor_data = static_cast<uint8*>(mapped_data);
}

VulkanDescriptorHeap::~VulkanDescriptorHeap() {
    if (mapped_descriptor_data) {
        vmaUnmapMemory(device->GetVmaAllocator(), resource_heap->GetAllocation());
    }
}

uint32 VulkanDescriptorHeap::GetDescriptorSize(VkDescriptorType type) const {
    const auto& props = device->GetOptionalProperties().descriptor_heap_properties;
    switch (type) {
        case VK_DESCRIPTOR_TYPE_SAMPLER:
            return static_cast<uint32>(props.samplerDescriptorSize);
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
        case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
            return static_cast<uint32>(props.imageDescriptorSize);
        default:
            return static_cast<uint32>(props.bufferDescriptorSize);
    }
}

VulkanCachedDescriptor VulkanDescriptorHeap::GetOrCreateBufferDescriptor(
    const BufferView& buffer,
    VkDescriptorType  type,
    VkFormat          format
) {
    assert(buffer.GetBuffer() != nullptr && "buffer is nullptr");
    VulkanBuffer* vk_buffer     = ResourceCast(buffer.GetBuffer());
    VkFormat      buffer_format = VulkanEnumTranslator::METoVKFormat(buffer.format);
    format                     = buffer_format == VK_FORMAT_UNDEFINED ? format : buffer_format;
    if (type != VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER &&
        type != VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER) {
        format = VK_FORMAT_UNDEFINED;
    }

    const VulkanBufferDescriptorKey key{
        .byte_offset = buffer.byte_offset,
        .byte_size   = buffer.GetByteSize(),
        .format      = format,
    };

    std::lock_guard<std::mutex> lock(cache_mutex);
    auto&                       cache_slots = vk_buffer->GetDescriptorCacheSlots(type);

    auto cached = cache_slots.find(key);
    if (cached != cache_slots.end()) {
        return {type, cached->second};
    }
    const uint32 slot_index = buffer_cache.AllocateSlot();

    bool published = false;
    auto rollback  = OnScopeExit([&] {
        if (!published)
            buffer_cache.free_slots.push_back(slot_index);
    });

    void* destination = buffer_cache.bytes.data() + slot_index * buffer_cache.slot_stride;
    VkResourceDescriptorInfoEXT info{VK_STRUCTURE_TYPE_RESOURCE_DESCRIPTOR_INFO_EXT};
    info.type = type;
    VkDeviceAddressRangeEXT        address{vk_buffer->DeviceAddress() + buffer.byte_offset, buffer.GetByteSize()};
    VkTexelBufferDescriptorInfoEXT texel{VK_STRUCTURE_TYPE_TEXEL_BUFFER_DESCRIPTOR_INFO_EXT};
    texel.format       = format;
    texel.addressRange = address;
    if (type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER ||
        type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER)
        info.data.pTexelBuffer = &texel;
    else
        info.data.pAddressRange = &address;
    VkHostAddressRangeEXT range{destination, GetDescriptorSize(type)};
    VK_CHECK_RESULT(
        device->GetDescriptorHeapFunctions().write_resources(device->GetDevice(), 1, &info, &range)
    );
    cache_slots.emplace(key, slot_index);
    buffer_descriptor_types[slot_index] = type;
    published                           = true;
    return {type, slot_index};
}

VulkanCachedDescriptor VulkanDescriptorHeap::GetOrCreateImageDescriptor(
    const TextureView* _image,
    VkImageLayout      layout,
    VkDescriptorType   descriptor_type
) {
    auto* texture = ResourceCast(_image->texture);
    assert(texture != nullptr && "texture is nullptr");
    if (descriptor_type == VK_DESCRIPTOR_TYPE_MAX_ENUM) {
        descriptor_type = layout == VK_IMAGE_LAYOUT_GENERAL ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE :
                                                                VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    }
    assert(
        (descriptor_type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
         descriptor_type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) &&
        "unsupported image descriptor type"
    );

    const uint8                array_count = _image->num_array == 0 ? 1 : _image->num_array;
    VulkanTextureDescriptorKey key{
        descriptor_type,
        layout,
        _image->mip_level,
        _image->num_mips,
        _image->array_layer,
        array_count,
    };

    std::lock_guard<std::mutex> lock(cache_mutex);
    const auto                  cached = texture->descriptor_cache_slots.find(key);
    if (cached != texture->descriptor_cache_slots.end()) {
        return {descriptor_type, cached->second};
    }
    const uint32 slot_index  = image_cache.AllocateSlot();
    bool       published   = false;
    auto       rollback    = OnScopeExit([&] {
        if (!published)
            image_cache.free_slots.push_back(slot_index);
    });
    void*      destination = image_cache.bytes.data() + slot_index * image_cache.slot_stride;
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image            = texture->GetHandle();
    view.viewType         = texture->GetDimension() == ETextureDimension::TEX_CUBE && array_count == 1 ?
                                VK_IMAGE_VIEW_TYPE_2D :
                                VulkanEnumTranslator::METoVKImageViewType(texture->GetDimension());
    view.format           = VulkanEnumTranslator::METoVKFormat(texture->GetFormat());
    view.subresourceRange = {
        VulkanEnumTranslator::METoVKImageAspectFlags(texture->GetAspectFlags()),
        _image->mip_level,
        _image->num_mips,
        _image->array_layer,
        array_count
    };
    VkImageDescriptorInfoEXT image{VK_STRUCTURE_TYPE_IMAGE_DESCRIPTOR_INFO_EXT};
    image.pView  = &view;
    image.layout = layout;
    VkResourceDescriptorInfoEXT info{VK_STRUCTURE_TYPE_RESOURCE_DESCRIPTOR_INFO_EXT};
    info.type        = descriptor_type;
    info.data.pImage = &image;
    VkHostAddressRangeEXT range{destination, GetDescriptorSize(descriptor_type)};
    VK_CHECK_RESULT(
        device->GetDescriptorHeapFunctions().write_resources(device->GetDevice(), 1, &info, &range)
    );
    texture->descriptor_cache_slots.emplace(key, slot_index);
    image_descriptor_types[slot_index] = descriptor_type;
    published                          = true;
    return {descriptor_type, slot_index};
}

VulkanCachedDescriptor VulkanDescriptorHeap::GetOrCreateAccelerationStructureDescriptor(
    VulkanAccelerationStructure* acceleration_structure
) {
    assert(acceleration_structure != nullptr && "accel struct is nullptr");
    assert(acceleration_structure->handle != VK_NULL_HANDLE && "accel struct handle is null");
    std::lock_guard<std::mutex> lock(cache_mutex);
    if (acceleration_structure->descriptor_cache_slot >= 0) {
        return {
            VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
            static_cast<uint32>(acceleration_structure->descriptor_cache_slot)
        };
    }
    VkAccelerationStructureDeviceAddressInfoKHR address_info{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR
    };
    address_info.accelerationStructure = acceleration_structure->handle;
    const auto address_value = vkGetAccelerationStructureDeviceAddressKHR(device->GetDevice(), &address_info);
    const uint32 slot_index                            = acceleration_structure_cache.AllocateSlot();
    bool       published                             = false;
    auto       rollback                              = OnScopeExit([&] {
        if (!published)
            acceleration_structure_cache.free_slots.push_back(slot_index);
    });
    void*      destination =
        acceleration_structure_cache.bytes.data() + slot_index * acceleration_structure_cache.slot_stride;
    VkDeviceAddressRangeEXT     address{address_value, 0};
    VkResourceDescriptorInfoEXT info{VK_STRUCTURE_TYPE_RESOURCE_DESCRIPTOR_INFO_EXT};
    info.type               = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    info.data.pAddressRange = &address;
    VkHostAddressRangeEXT range{destination, acceleration_structure_cache.slot_stride};
    VK_CHECK_RESULT(
        device->GetDescriptorHeapFunctions().write_resources(device->GetDevice(), 1, &info, &range)
    );

    acceleration_structure->descriptor_cache_slot = slot_index;
    published                                        = true;
    return {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, slot_index};
}

void VulkanDescriptorHeap::FreeBufferDescriptorSlot(uint32 slot_index) {
    std::lock_guard<std::mutex> lock(cache_mutex);
    assert(slot_index < buffer_descriptor_types.size() && "buffer descriptor index is invalid");
    buffer_descriptor_types[slot_index] = VK_DESCRIPTOR_TYPE_MAX_ENUM;
    buffer_cache.free_slots.push_back(slot_index);
}

void VulkanDescriptorHeap::FreeImageDescriptorSlot(uint32 slot_index) {
    std::lock_guard<std::mutex> lock(cache_mutex);
    assert(slot_index < image_descriptor_types.size() && "image descriptor index is invalid");
    image_descriptor_types[slot_index] = VK_DESCRIPTOR_TYPE_MAX_ENUM;
    image_cache.free_slots.push_back(slot_index);
}

void VulkanDescriptorHeap::FreeAccelerationStructureDescriptorSlot(uint32 slot_index) {
    std::lock_guard<std::mutex> lock(cache_mutex);
    acceleration_structure_cache.free_slots.push_back(slot_index);
}

void VulkanDescriptorHeap::CopyDescriptorToBuffer(
    VulkanCachedDescriptor descriptor,
    uint64                 destination_byte_offset
) {
    std::lock_guard lock(cache_mutex);
    const auto      bytes    = GetCachedDescriptor(descriptor);
    const uint64    capacity = resource_heap_binding.reservedRangeOffset;
    if (destination_byte_offset > capacity || bytes.size() > capacity - destination_byte_offset) {
        throw std::out_of_range("descriptor copy exceeds resource heap capacity");
    }
    memcpy(mapped_descriptor_data + destination_byte_offset, bytes.data(), bytes.size());
}

VulkanDescriptorBufferLease VulkanDescriptorHeap::CreateDescriptorBufferLease() {
    return descriptor_allocator.CreateLease();
}

void VulkanDescriptorHeap::FlushDescriptorWrites(const VulkanDescriptorBufferLease& lease) {
    assert(lease != nullptr && "descriptor buffer lease is invalid");
    // Recorders have joined. Never flush across gaps owned by another batch:
    // a non-coherent flush counts as a write to every touched memory atom.
    for (const auto& range : descriptor_allocator.GetWrittenRanges(*lease)) {
        const VkResult result = vmaFlushAllocation(
            device->GetVmaAllocator(),
            resource_heap->GetAllocation(),
            range.byte_offset,
            range.byte_size
        );
        if (result != VK_SUCCESS) {
            throw std::runtime_error("failed to flush descriptor writes: " + std::to_string(result));
        }
    }
}

void VulkanDescriptorHeap::RecycleDescriptorBufferLease(VulkanDescriptorBufferLease lease) {
    if (lease != nullptr) {
        descriptor_allocator.Release(*lease);
    }
}

std::optional<uint64>
VulkanDescriptorHeap::ReserveDescriptorRange(const VulkanDescriptorBufferLease& lease, uint64 byte_size) {
    assert(lease != nullptr && "descriptor range reservation has no submission lease");
    if (!lease || device->IsFaulted()) {
        return std::nullopt;
    }
    return descriptor_allocator.ReserveRange(*lease, byte_size);
}

std::optional<std::vector<VulkanDescriptorBufferAllocator::Recording>>
VulkanDescriptorHeap::PrepareDescriptorRecordings(
    const VulkanDescriptorBufferLease&   lease,
    std::span<const std::vector<uint64>> requests
) {
    if (!lease || device->IsFaulted()) {
        return std::nullopt;
    }
    return descriptor_allocator.PrepareRecordings(*lease, requests);
}

std::span<const byte> VulkanDescriptorHeap::GetCachedDescriptor(VulkanCachedDescriptor descriptor) const {
    const uint32 descriptor_size = GetDescriptorSize(descriptor.type);
    const DescriptorCache*            cache = nullptr;
    std::span<const VkDescriptorType> types;
    switch (descriptor.type) {
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
            cache = &buffer_cache;
            types = buffer_descriptor_types;
            break;
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
            cache = &image_cache;
            types = image_descriptor_types;
            break;
        case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR:
            cache = &acceleration_structure_cache;
            break;
        default:
            throw std::invalid_argument("unsupported cached descriptor type");
    }
    if (descriptor.slot_index >= cache->next_slot || descriptor_size == 0 ||
        descriptor_size > cache->slot_stride) {
        throw std::out_of_range("descriptor cache slot is invalid");
    }
    if (!types.empty() && types[descriptor.slot_index] != descriptor.type) {
        throw std::invalid_argument("descriptor cache slot is empty or has a different type");
    }
    return {cache->bytes.data() + descriptor.slot_index * cache->slot_stride, descriptor_size};
}

} // namespace Moer::Render
