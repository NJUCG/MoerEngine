#include "VulkanAutomaticDescriptors.h"
#include "VulkanBindlessTables.h"
#include "VulkanCommandList.h"
#include "VulkanDevice.h"
#include "VulkanEnumTranslator.h"
#include "VulkanMacroUtils.h"
#include "VulkanPipeline.h"
#include "misc/Types.h"
#include "shader/ShaderPipeline.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace Moer::Render {

VkBufferView CreateTexelView(VkDevice device, const BufferView& view, EPixelFormat format, Array<VkBufferView>& owner) {
    VkBufferViewCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
    info.buffer = ResourceCast(view.GetBuffer())->GetHandle();
    info.offset = view.byte_offset;
    info.range  = view.GetByteSize();
    info.format = VulkanEnumTranslator::METoVKFormat(view.format == PF_UNDEFINED ? format : view.format);
    VkBufferView handle = VK_NULL_HANDLE;
    VK_CHECK_RESULT(vkCreateBufferView(device, &info, nullptr, &handle));
    try {
        owner.push_back(handle);
    } catch (...) {
        vkDestroyBufferView(device, handle, nullptr);
        throw;
    }
    return handle;
}

void VulkanCommandList::ResetTransientDescriptors() {
    const auto device = command_pool.GetDevice().GetDevice();
    for (const auto& page : descriptor_pools)
        vkDestroyDescriptorPool(device, page.pool, nullptr);
    descriptor_pools.clear();
}

VkDescriptorSet VulkanCommandList::AllocateParameterSet(VkDescriptorSetLayout layout) {
    const auto device = command_pool.GetDevice().GetDevice();
    if (descriptor_pools.empty() || !descriptor_pools.back().remaining_sets) {
        auto& page = descriptor_pools.emplace_back();
        const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, page.remaining_sets};
        VkDescriptorPoolCreateInfo create{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        create.maxSets       = page.remaining_sets;
        create.poolSizeCount = 1;
        create.pPoolSizes    = &size;
        VK_CHECK_RESULT(vkCreateDescriptorPool(device, &create, nullptr, &page.pool));
    }
    auto& page = descriptor_pools.back();
    VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocate.descriptorPool     = page.pool;
    allocate.descriptorSetCount = 1;
    allocate.pSetLayouts        = &layout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VK_CHECK_RESULT(vkAllocateDescriptorSets(device, &allocate, &set));
    --page.remaining_sets;
    return set;
}

void VulkanCommandList::BindPipelineDescriptorSets(
    const VulkanPipelineState&   pipeline,
    const VulkanShaderArguments& arguments
) {
    auto& device = command_pool.GetDevice();
    // Bind set 0 first so a layout change cannot disturb the resource tables.
    for (const auto& [set_index, set] : pipeline.GetSetLayouts()) {
        VkDescriptorSet native_set;
        if (IsBindlessSet(set_index)) {
            native_set = arguments.GetTable(set_index).set;
        } else {
            const auto& view = arguments.parameters;
            const VkDescriptorBufferInfo buffer{
                ResourceCast(view.buffer)->GetHandle(), view.byte_offset, view.GetByteSize()
            };
            VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            write.descriptorCount = 1;
            write.descriptorType  = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            write.pBufferInfo     = &buffer;
            if (pipeline.UsesPushDescriptor()) {
                vkCmdPushDescriptorSetKHR(command_buffer, pipeline.GetPipelineBindPoint(),
                                          pipeline.GetPipelineLayout(), set_index, 1, &write);
                continue;
            }
            native_set = AllocateParameterSet(pipeline.GetDescriptorSetLayout(set_index));
            write.dstSet = native_set;
            vkUpdateDescriptorSets(device.GetDevice(), 1, &write, 0, nullptr);
        }
        vkCmdBindDescriptorSets(command_buffer, pipeline.GetPipelineBindPoint(), pipeline.GetPipelineLayout(),
                                set_index, 1, &native_set, 0, nullptr);
    }
}

void VulkanCommandList::BindHeapDescriptors(
    const VulkanPipelineState&   pipeline,
    const VulkanShaderArguments& arguments,
    uint64                       allocation_offset
) {
    auto&       device  = command_pool.GetDevice();
    auto&       heap    = device.GetGlobalDescriptorHeap();
    Array<byte> push(pipeline.GetHeapPushSize(), byte{});
    const auto  store = [&](uint32 offset, const auto& value) {
        if (offset + sizeof(value) > push.size())
            throw std::out_of_range("Heap push data overflow");
        memcpy(push.data() + offset, &value, sizeof(value));
    };
    for (const auto& [set_index, set] : pipeline.GetSetLayouts()) {
        if (set.reflection.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER)
            continue; // Immutable heap base at offset zero.
        if (IsBindlessSet(set_index)) {
            store(set.heap_push_offset, static_cast<uint32>(arguments.GetTable(set_index).byte_offset));
        } else if (pipeline.GetResourceDescriptorSize()) {
            const auto descriptor = heap.GetOrCreateBufferDescriptor(
                arguments.parameters, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_FORMAT_UNDEFINED
            );
            heap.CopyDescriptorToBuffer(descriptor, allocation_offset);
            store(set.heap_push_offset, static_cast<uint32>(allocation_offset));
        } else {
            const auto& buffer = arguments.parameters;
            store(set.heap_push_offset, ResourceCast(buffer.GetBuffer())->DeviceAddress() + buffer.byte_offset);
        }
    }
    const auto& functions = device.GetDescriptorHeapFunctions();
    functions.bind_resources(command_buffer, &heap.GetResourceHeapBinding());
    functions.bind_samplers(command_buffer, &heap.GetSamplerHeapBinding());
    if (!push.empty()) {
        VkPushDataInfoEXT info{VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT};
        info.data = {push.data(), push.size()};
        functions.push_data(command_buffer, &info);
    }
}
} // namespace Moer::Render
