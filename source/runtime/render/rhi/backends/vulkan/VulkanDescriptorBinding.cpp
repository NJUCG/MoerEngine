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
#include <type_traits>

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

namespace {
struct DescriptorWrite {
    VkWriteDescriptorSet                         write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    VkDescriptorBufferInfo                       buffer{};
    VkDescriptorImageInfo                        image{};
    VkBufferView                                 view                   = VK_NULL_HANDLE;
    VkAccelerationStructureKHR                   acceleration_structure = VK_NULL_HANDLE;
    VkWriteDescriptorSetAccelerationStructureKHR acceleration{
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR
    };
};

// Build pointer-bearing native writes only after the backing array stops growing.
Array<VkWriteDescriptorSet> ResolveWrites(Array<DescriptorWrite>& records) {
    Array<VkWriteDescriptorSet> writes;
    writes.reserve(records.size());
    for (auto& record : records) {
        auto write = record.write;
        switch (write.descriptorType) {
            case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
            case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
                write.pBufferInfo = &record.buffer;
                break;
            case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
            case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
                write.pTexelBufferView = &record.view;
                break;
            case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR:
                record.acceleration.accelerationStructureCount = 1;
                record.acceleration.pAccelerationStructures    = &record.acceleration_structure;
                write.pNext                                    = &record.acceleration;
                break;
            default:
                write.pImageInfo = &record.image;
                break;
        }
        writes.push_back(write);
    }
    return writes;
}

template<class View, class Fn>
void ForDescriptorViews(const TArg& argument, uint32 count, Fn&& fn) {
    if (count == 1) {
        fn(std::get<View>(argument), 0);
        return;
    }
    const auto& views = std::get<Array<View>>(argument);
    if (views.empty() || views.size() > count)
        throw std::invalid_argument("Invalid descriptor array length");
    for (uint32 i = 0; i < count; ++i)
        fn(views[std::min<size_t>(i, views.size() - 1)], i);
}

// Both backends consume the same reflected argument, including a repeated
// last element when a bounded resource array is only partially populated.
template<class Fn>
void ForEachDescriptor(const VulkanBindingInfo& binding, const VulkanShaderArguments& args, Fn&& write) {
    if (!binding.argument) {
        write(args.parameters, 0u);
        return;
    }
    const auto& value = args.original.args.at(*binding.argument);
    const auto count = binding.reflection.descriptorCount;
    switch (binding.reflection.descriptorType) {
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
            return ForDescriptorViews<BufferView>(value, count, write);
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
            return ForDescriptorViews<TextureView>(value, count, write);
        case VK_DESCRIPTOR_TYPE_SAMPLER:
            write(std::get<Sampler>(value), 0u);
            return;
        case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR:
            write(std::get<RaytracingTlasRef>(value), 0u);
            return;
        default:
            throw std::invalid_argument("Unsupported ordinary Vulkan descriptor");
    }
}

VkImageLayout DescriptorImageLayout(VkDescriptorType type) {
    return type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
}

EPixelFormat TexelFormat(const VulkanPipelineState& pipeline, const VulkanBindingInfo& binding) {
    return binding.argument ? pipeline.GetArgumentInfo(*binding.argument).texel_format : PF_UNDEFINED;
}

void AppendDescriptorWrites(
    VulkanDevice& device, const VulkanPipelineState& pipeline, const VulkanBindingInfo& binding,
    const VulkanShaderArguments& args, Array<DescriptorWrite>& records, Array<VkBufferView>& views
) {
    const auto type = binding.reflection.descriptorType;
    ForEachDescriptor(binding, args, [&]<class T>(const T& value, uint32 element) {
        auto& record = records.emplace_back();
        record.write.dstBinding      = binding.reflection.binding;
        record.write.dstArrayElement = element;
        record.write.descriptorType  = type;
        record.write.descriptorCount = 1;
        if constexpr (std::is_same_v<T, BufferView>) {
            if (type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER)
                record.view = CreateTexelView(device.GetDevice(), value, TexelFormat(pipeline, binding), views);
            else
                record.buffer = {ResourceCast(value.buffer)->GetHandle(), value.byte_offset, value.GetByteSize()};
        } else if constexpr (std::is_same_v<T, TextureView>) {
            record.image.imageView = ResourceCast(value.texture)->GetView(
                value.mip_level, value.num_mips, value.array_layer, value.num_array ? value.num_array : 1
            );
            record.image.imageLayout = DescriptorImageLayout(type);
        } else if constexpr (std::is_same_v<T, Sampler>) {
            record.image.sampler = device.GetSampler(value);
        } else {
            record.acceleration_structure = ResourceCast(value.Get())->handle;
        }
    });
}

void WriteHeapDescriptors(
    VulkanDescriptorHeap& heap, const VulkanPipelineState& pipeline, const VulkanBindingInfo& binding,
    const VulkanShaderArguments& args, uint64 allocation_offset
) {
    const auto type = binding.reflection.descriptorType;
    const auto base = allocation_offset + *binding.descriptor_offset;
    ForEachDescriptor(binding, args, [&]<class T>(const T& value, uint32 element) {
        const auto destination = base + uint64(element) * heap.GetDescriptorSize(type);
        if constexpr (std::is_same_v<T, BufferView>) {
            const auto format = VulkanEnumTranslator::METoVKFormat(TexelFormat(pipeline, binding));
            heap.CopyDescriptorToBuffer(heap.GetOrCreateBufferDescriptor(value, type, format), destination);
        } else if constexpr (std::is_same_v<T, TextureView>) {
            heap.CopyDescriptorToBuffer(heap.GetOrCreateImageDescriptor(&value, DescriptorImageLayout(type), type), destination);
        } else if constexpr (std::is_same_v<T, RaytracingTlasRef>) {
            heap.CopyDescriptorToBuffer(heap.GetOrCreateAccelerationStructureDescriptor(ResourceCast(value.Get())), destination);
        } else {
            throw std::logic_error("Ordinary samplers require a heap index");
        }
    });
}
} // namespace

void VulkanCommandList::ResetTransientDescriptors() {
    const auto device = command_pool.GetDevice().GetDevice();
    for (const auto& page : descriptor_pools)
        vkDestroyDescriptorPool(device, page.pool, nullptr);
    descriptor_pools.clear();
    for (auto view : descriptor_buffer_views)
        vkDestroyBufferView(device, view, nullptr);
    descriptor_buffer_views.clear();
}

VkDescriptorSet VulkanCommandList::AllocateDescriptorSet(
    VkDescriptorSetLayout                 layout,
    std::span<const VkDescriptorPoolSize> counts
) {
    const auto device = command_pool.GetDevice().GetDevice();
    VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocate.descriptorSetCount = 1;
    allocate.pSetLayouts        = &layout;
    const auto consume = [&](DescriptorPoolPage& page) {
        --page.remaining_sets;
        for (const auto& count : counts) {
            auto found = std::ranges::find(page.remaining_descriptors, count.type, &VkDescriptorPoolSize::type);
            found->descriptorCount -= count.descriptorCount;
        }
    };
    VkDescriptorSet set = VK_NULL_HANDLE;
    for (auto& page : descriptor_pools) {
        if (!page.remaining_sets)
            continue;
        const bool fits = std::all_of(counts.begin(), counts.end(), [&](const auto& required) {
            return std::any_of(
                page.remaining_descriptors.begin(),
                page.remaining_descriptors.end(),
                [&](const auto& remaining) {
                    return remaining.type == required.type && remaining.descriptorCount >= required.descriptorCount;
                }
            );
        });
        if (!fits)
            continue;
        allocate.descriptorPool = page.pool;
        const VkResult result   = vkAllocateDescriptorSets(device, &allocate, &set);
        if (result == VK_SUCCESS) {
            consume(page);
            return set;
        }
        if (result != VK_ERROR_OUT_OF_POOL_MEMORY && result != VK_ERROR_FRAGMENTED_POOL)
            VK_CHECK_RESULT(result);
        // No individual frees occur, so a failed page is not retried this recording.
        page.remaining_sets = 0;
    }
    Array<VkDescriptorPoolSize> sizes;
    for (const auto& [type, count] : counts)
        sizes.push_back({type, count * 64});
    VkDescriptorPoolCreateInfo create{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    create.maxSets       = 64;
    create.poolSizeCount = static_cast<uint32>(sizes.size());
    create.pPoolSizes    = sizes.data();
    VkDescriptorPool pool;
    VK_CHECK_RESULT(vkCreateDescriptorPool(device, &create, nullptr, &pool));
    try {
        descriptor_pools.push_back({pool, 64, std::move(sizes)});
    } catch (...) {
        vkDestroyDescriptorPool(device, pool, nullptr);
        throw;
    }
    allocate.descriptorPool = pool;
    VK_CHECK_RESULT(vkAllocateDescriptorSets(device, &allocate, &set));
    consume(descriptor_pools.back());
    return set;
}

void VulkanCommandList::BindPipelineDescriptorSets(
    const VulkanPipelineState&   pipeline,
    const VulkanShaderArguments& arguments
) {
    auto& device = command_pool.GetDevice();
    // Bind lower sets first so a layout change cannot disturb the resource tables.
    for (const auto& [set_index, set] : pipeline.GetSetLayouts()) {
        const auto bind = [&](VkDescriptorSet native_set) {
            vkCmdBindDescriptorSets(command_buffer, pipeline.GetPipelineBindPoint(), pipeline.GetPipelineLayout(),
                                    set_index, 1, &native_set, 0, nullptr);
        };
        if (IsBindlessSet(set_index)) {
            bind(arguments.GetTable(set_index).set);
            continue;
        }

        const bool push = set_index == 0 && pipeline.UsesPushDescriptor();
        const auto native_set = push ? VK_NULL_HANDLE :
            AllocateDescriptorSet(pipeline.GetDescriptorSetLayout(set_index), set.pool_sizes);
        if (set.bindings.size() == 1 && !set.bindings.front().argument) {
            // The shared UBO is the common case. No temporary write arrays are needed.
            const auto& view = arguments.parameters;
            const VkDescriptorBufferInfo buffer{
                ResourceCast(view.buffer)->GetHandle(), view.byte_offset, view.GetByteSize()
            };
            VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            write.dstSet          = native_set;
            write.dstBinding      = set.bindings.front().reflection.binding;
            write.descriptorCount = 1;
            write.descriptorType  = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            write.pBufferInfo     = &buffer;
            if (push) {
                vkCmdPushDescriptorSetKHR(command_buffer, pipeline.GetPipelineBindPoint(),
                                          pipeline.GetPipelineLayout(), set_index, 1, &write);
                continue;
            }
            vkUpdateDescriptorSets(device.GetDevice(), 1, &write, 0, nullptr);
        } else {
            Array<DescriptorWrite> records;
            for (const auto& binding : set.bindings)
                AppendDescriptorWrites(device, pipeline, binding, arguments, records, descriptor_buffer_views);
            auto writes = ResolveWrites(records);
            for (auto& write : writes)
                write.dstSet = native_set;
            vkUpdateDescriptorSets(device.GetDevice(), static_cast<uint32>(writes.size()), writes.data(), 0, nullptr);
        }
        bind(native_set);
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
        if (IsBindlessSet(set_index)) {
            if (set_index != VulkanBindlessTables::samplers)
                store(set.bindings.front().push_data_offset, static_cast<uint32>(arguments.GetTable(set_index).byte_offset));
            continue;
        }
        for (const auto& binding : set.bindings) {
            if (binding.descriptor_offset) {
                WriteHeapDescriptors(heap, pipeline, binding, arguments, allocation_offset);
                store(binding.push_data_offset, static_cast<uint32>(allocation_offset));
            } else if (binding.reflection.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER) {
                const auto& sampler = std::get<Sampler>(arguments.original.args.at(*binding.argument));
                store(binding.push_data_offset, device.GetSamplerIndex(sampler));
            } else {
                const auto& buffer = arguments.parameters;
                store(binding.push_data_offset, ResourceCast(buffer.buffer)->DeviceAddress() + buffer.byte_offset);
            }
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
