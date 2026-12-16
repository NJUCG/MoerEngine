#include "VulkanBindlessTables.h"
#include "VulkanDevice.h"
#include "VulkanMacroUtils.h"
#include "VulkanRHIResource.h"

namespace Moer::Render {

VkDescriptorSetLayout VulkanBindlessTables::CreateLayout(
    VkDevice             device,
    VulkanDescriptorMode mode,
    VkDescriptorType     type,
    uint32               count
) {
    VkDescriptorSetLayoutBinding binding{0, type, count, VK_SHADER_STAGE_ALL};
    VkDescriptorBindingFlags     flags = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
                                     VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;
    VkDescriptorSetLayoutBindingFlagsCreateInfo options{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
    options.bindingCount  = 1;
    options.pBindingFlags = &flags;
    VkDescriptorSetLayoutCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    info.pNext        = &options;
    info.bindingCount = 1;
    info.pBindings    = &binding;
    if (mode == VulkanDescriptorMode::Sets) {
        flags |= VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
        info.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
    } else {
        info.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;
    }
    VkDescriptorSetLayout layout{};
    VK_CHECK_RESULT(vkCreateDescriptorSetLayout(device, &info, nullptr, &layout));
    return layout;
}

VulkanBindlessTables::VulkanBindlessTables(VulkanDevice& device) :
    device(device) {
    const VkDescriptorPoolSize sizes[] = {
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, capacity},
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, capacity},
        {VK_DESCRIPTOR_TYPE_SAMPLER, VulkanDevice::bindless_sampler_count},
    };
    auto&      heap      = device.GetGlobalDescriptorHeap();
    const auto mode      = device.GetDescriptorMode();
    const auto vk_device = device.GetDevice();
    try {
        // A pipeline may fall back to conventional sets on a heap/buffer device.
        VkDescriptorPoolCreateInfo create{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        create.flags   = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
        create.maxSets = create.poolSizeCount = std::size(sizes);
        create.pPoolSizes                     = sizes;
        VK_CHECK_RESULT(vkCreateDescriptorPool(vk_device, &create, nullptr, &pool));
        if (mode != VulkanDescriptorMode::Sets)
            lease = heap.CreateDescriptorBufferLease();

        for (uint32 i = 0; i < tables.size(); ++i) {
            auto& table              = tables[i];
            const auto [type, count] = sizes[i];
            if (type != VK_DESCRIPTOR_TYPE_SAMPLER)
                table.free_slots.reserve(capacity);

            table.layout = CreateLayout(vk_device, VulkanDescriptorMode::Sets, type, count);
            VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            allocate.descriptorPool     = pool;
            allocate.descriptorSetCount = 1;
            allocate.pSetLayouts        = &table.layout;
            VK_CHECK_RESULT(vkAllocateDescriptorSets(vk_device, &allocate, &table.set));

            if (!lease || (type == VK_DESCRIPTOR_TYPE_SAMPLER && mode == VulkanDescriptorMode::Heap))
                continue;
            uint64 size = uint64(count) * heap.GetDescriptorSize(type);
            if (mode == VulkanDescriptorMode::Buffer) {
                auto buffer_layout = CreateLayout(vk_device, mode, type, count);
                vkGetDescriptorSetLayoutSizeEXT(vk_device, buffer_layout, &size);
                vkGetDescriptorSetLayoutBindingOffsetEXT(vk_device, buffer_layout, 0, &table.binding_offset);
                vkDestroyDescriptorSetLayout(vk_device, buffer_layout, nullptr);
            }
            const auto offset = heap.ReserveDescriptorRange(lease, size);
            if (!offset)
                throw std::runtime_error("Unable to reserve Vulkan bindless tables");
            table.byte_offset = *offset;
        }
        const auto&                                                             table = tables[samplers - buffers];
        std::array<VkDescriptorImageInfo, VulkanDevice::bindless_sampler_count> sampler_infos{};
        for (uint32 i = 0; i < device.ImmutableSamplerCount(); ++i) {
            sampler_infos[i].sampler = device.GetImmutableSamplers()[i];
            if (mode == VulkanDescriptorMode::Buffer) {
                const auto base = table.byte_offset + table.binding_offset;
                heap.CopyDescriptorToBuffer({VK_DESCRIPTOR_TYPE_SAMPLER, i}, base + uint64(i) * heap.GetDescriptorSize(VK_DESCRIPTOR_TYPE_SAMPLER));
            }
        }
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet          = table.set;
        write.descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLER;
        write.descriptorCount = device.ImmutableSamplerCount();
        write.pImageInfo      = sampler_infos.data();
        vkUpdateDescriptorSets(vk_device, 1, &write, 0, nullptr);
    } catch (...) {
        Destroy();
        throw;
    }
}

VulkanBindlessTables::~VulkanBindlessTables() {
    Destroy();
}

void VulkanBindlessTables::Destroy() {
    vkDestroyDescriptorPool(device.GetDevice(), pool, nullptr);
    for (const auto& table : tables)
        vkDestroyDescriptorSetLayout(device.GetDevice(), table.layout, nullptr);
    if (lease)
        device.GetGlobalDescriptorHeap().RecycleDescriptorBufferLease(std::move(lease));
}

uint32 VulkanBindlessTables::Publish(uint32 set, VkWriteDescriptorSet write, VulkanCachedDescriptor descriptor) {
    auto&      table = tables.at(set - buffers);
    const auto slot  = table.free_slots.empty() ? table.next : table.free_slots.back();
    if (slot >= capacity)
        throw std::runtime_error("Vulkan bindless descriptor capacity exhausted");
    if (lease) {
        auto& heap = device.GetGlobalDescriptorHeap();
        heap.CopyDescriptorToBuffer(descriptor, table.byte_offset + table.binding_offset + uint64(slot) * heap.GetDescriptorSize(write.descriptorType));
    }
    write.dstSet          = table.set;
    write.dstArrayElement = slot;
    write.descriptorCount = 1;
    vkUpdateDescriptorSets(device.GetDevice(), 1, &write, 0, nullptr);
    if (table.free_slots.empty())
        ++table.next;
    else
        table.free_slots.pop_back();
    return slot;
}

uint32 VulkanBindlessTables::Create(const TextureView& view, IndexedResourceKind) {
    VkDescriptorImageInfo info{};
    info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    info.imageView   = ResourceCast(view.texture)->GetView(view.mip_level, view.num_mips, view.array_layer, view.num_array ? view.num_array : 1);
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    write.pImageInfo     = &info;
    VulkanCachedDescriptor descriptor{};
    if (lease)
        descriptor = device.GetGlobalDescriptorHeap().GetOrCreateImageDescriptor(&view, info.imageLayout);
    return Publish(images, write, descriptor);
}

uint32 VulkanBindlessTables::Create(const BufferView& view) {
    VkDescriptorBufferInfo info{ResourceCast(view.buffer)->GetHandle(), view.byte_offset, view.GetByteSize()};
    VkWriteDescriptorSet   write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write.pBufferInfo    = &info;
    VulkanCachedDescriptor descriptor{};
    if (lease)
        descriptor = device.GetGlobalDescriptorHeap().GetOrCreateBufferDescriptor(view, write.descriptorType);
    return Publish(buffers, write, descriptor);
}

void VulkanBindlessTables::Free(IndexedResourceKind kind, uint32 slot) {
    tables[ResourceInfo(kind).set - buffers].free_slots.push_back(slot);
}

} // namespace Moer::Render
