#include "VulkanAutomaticDescriptors.h"
#include "VulkanDevice.h"
#include "VulkanEnumTranslator.h"
#include "VulkanMacroUtils.h"
#include <algorithm>
#include <cstring>

namespace Moer::Render {

VulkanAutomaticDescriptors::VulkanAutomaticDescriptors(VulkanDevice& device) :
    device(device) {}

VulkanAutomaticDescriptors::~VulkanAutomaticDescriptors() {
    for (auto view : texel_views)
        vkDestroyBufferView(device.GetDevice(), view, nullptr);
    for (auto pool : pools)
        vkDestroyDescriptorPool(device.GetDevice(), pool, nullptr);
}

VulkanAutomaticDescriptors::Table& VulkanAutomaticDescriptors::GetTable(VulkanDescriptorMode mode, uint32 set) {
    return (mode == VulkanDescriptorMode::Sets ? sets : heap_tables).at(set - first_resource_table);
}

bool VulkanAutomaticDescriptors::Reserve(
    const VulkanPipelineState&         pipeline,
    const VulkanDescriptorBufferLease& lease
) {
    const auto mode = pipeline.GetDescriptorMode();
    for (const auto& [set, layout] : pipeline.GetSetLayouts()) {
        if (!IsPagedBindlessSet(set))
            continue;
        auto& table = GetTable(mode, set);
        // Prepare and replay visit the commands in submission order. Count every
        // argument as a new slot. Reusing a view can only delay a page change.
        if (layout.bindless_argument_count > descriptor_page_capacity)
            return false;
        if (layout.bindless_argument_count <= table.remaining) {
            table.remaining -= layout.bindless_argument_count;
            continue;
        }
        table.remaining = descriptor_page_capacity - layout.bindless_argument_count;
        auto& page = table.pages.emplace_back();
        if (mode == VulkanDescriptorMode::Heap) {
            const auto offset = device.GetGlobalDescriptorHeap().ReserveDescriptorRange(lease, layout.table_page_bytes);
            if (!offset)
                return false;
            page.byte_offset = *offset;
            continue;
        }
        VkDescriptorPoolSize       size{layout.reflection.descriptorType, descriptor_page_capacity};
        VkDescriptorPoolCreateInfo create{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        create.flags         = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
        create.maxSets       = 1;
        create.poolSizeCount = 1;
        create.pPoolSizes    = &size;
        auto& pool           = pools.emplace_back();
        if (vkCreateDescriptorPool(device.GetDevice(), &create, nullptr, &pool) != VK_SUCCESS)
            return false;
        const auto                  native_layout = pipeline.GetDescriptorSetLayout(set);
        VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocate.descriptorPool     = pool;
        allocate.descriptorSetCount = 1;
        allocate.pSetLayouts        = &native_layout;
        if (vkAllocateDescriptorSets(device.GetDevice(), &allocate, &page.set) != VK_SUCCESS)
            return false;
    }
    return true;
}

uint32 VulkanAutomaticDescriptors::Insert(
    VkDescriptorType             type,
    Table&                       table,
    const IndexedShaderArgument& index,
    const TArg&                  argument
) {
    if (type == VK_DESCRIPTOR_TYPE_SAMPLER)
        return device.GetSamplerIndex(std::get<Sampler>(argument));
    const auto arg_type = ResourceInfo(index.kind).argument;
    const auto key = arg_type == SDA_Buffer  ? IndexedView(index, std::get<BufferView>(argument)) :
                     arg_type == SDA_Texture ? IndexedView(index, std::get<TextureView>(argument)) :
                                               IndexedView(index, std::get<RaytracingTlasRef>(argument));
    if (!key.resource)
        throw std::invalid_argument("Null indexed Vulkan view");
    auto [it, inserted] = table.views.try_emplace(key, static_cast<uint32>(table.views.size()));
    if (!inserted)
        return it->second;

    if (type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) {
        auto& tables = device.GetBindlessTables();
        auto view = type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ?
            tables.Acquire(std::get<BufferView>(argument)) :
            tables.Acquire(std::get<TextureView>(argument), index.kind);
        it->second = view->slot;
        shared_descriptors.push_back(std::move(view));
        return it->second;
    }
    const auto slot = it->second;

    const auto& page = table.pages.at(table.current_page);
    if (!page.set) {
        auto&      heap       = device.GetGlobalDescriptorHeap();
        const auto descriptor = [&] {
            switch (type) {
                case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
                    return heap.GetOrCreateImageDescriptor(&std::get<TextureView>(argument), VK_IMAGE_LAYOUT_GENERAL);
                case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
                case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
                case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
                    return heap.GetOrCreateBufferDescriptor(std::get<BufferView>(argument), type,
                                                            VulkanEnumTranslator::METoVKFormat(index.layout.format));
                case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR:
                    return heap.GetOrCreateAccelerationStructureDescriptor(ResourceCast(std::get<RaytracingTlasRef>(argument).Get()));
                default:
                    throw std::invalid_argument("Invalid automatic Vulkan descriptor");
            }
        }();
        heap.CopyDescriptorToBuffer(descriptor, page.byte_offset + uint64(slot) * heap.GetDescriptorSize(type));
        return slot;
    }

    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet          = page.set;
    write.dstArrayElement = slot;
    write.descriptorCount = 1;
    write.descriptorType  = type;
    VkDescriptorBufferInfo                       buffer{};
    VkDescriptorImageInfo                        image{};
    VkWriteDescriptorSetAccelerationStructureKHR acceleration{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
    switch (type) {
        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
            CreateTexelView(device.GetDevice(), std::get<BufferView>(argument), index.layout.format, texel_views);
            write.pTexelBufferView = &texel_views.back();
            break;
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: {
            const auto& view  = std::get<BufferView>(argument);
            buffer            = {ResourceCast(view.buffer)->GetHandle(), view.byte_offset, view.GetByteSize()};
            write.pBufferInfo = &buffer;
            break;
        }
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: {
            const auto& view  = std::get<TextureView>(argument);
            image.imageView   = ResourceCast(view.texture)->GetView(view.mip_level, view.num_mips, view.array_layer, view.num_array ? view.num_array : 1);
            image.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            write.pImageInfo  = &image;
            break;
        }
        case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR:
            acceleration.accelerationStructureCount = 1;
            acceleration.pAccelerationStructures    = &ResourceCast(std::get<RaytracingTlasRef>(argument).Get())->handle;
            write.pNext                             = &acceleration;
            break;
        default:
            throw std::invalid_argument("Invalid automatic Vulkan descriptor");
    }
    vkUpdateDescriptorSets(device.GetDevice(), 1, &write, 0, nullptr);
    return slot;
}

void VulkanAutomaticDescriptors::Bind(
    const VulkanPipelineState&      pipeline,
    VulkanShaderArguments&          arguments,
    VulkanTemporaryBufferAllocator& uploads
) {
    const auto  mode     = pipeline.GetDescriptorMode();
    for (const auto& [set, layout] : pipeline.GetSetLayouts()) {
        if (!IsPagedBindlessSet(set))
            continue;
        auto& table = GetTable(mode, set);
        if (table.views.size() + layout.bindless_argument_count > descriptor_page_capacity) {
            ++table.current_page;
            table.views.clear();
        }
        if (!table.pages.empty())
            arguments.GetTable(set) = table.pages.at(table.current_page);
    }

    Array<uint32> data(pipeline.GetParameterSize() / sizeof(uint32), 0u);
    const auto constant_size = pipeline.GetConstantSize();
    if (constant_size > arguments.original.constants.size() * sizeof(uint32))
        throw std::invalid_argument("Vulkan parameter constants are incomplete");
    if (constant_size)
        memcpy(data.data(), arguments.original.constants.data(), constant_size);

    for (const auto& index : pipeline.GetResourceIndices()) {
        const auto set = ResourceInfo(index.kind).set;
        const auto type = pipeline.GetSetLayouts().at(set).reflection.descriptorType;
        auto& table = GetTable(mode, set);
        const auto& arg = arguments.original.args.at(index.argument);
        auto* words = data.data() + index.byte_offset / sizeof(uint32);
        const auto write_array = [&](const auto& views) {
            if (views.empty() || views.size() > index.count)
                throw std::invalid_argument("Invalid bindless resource array length");
            for (size_t i = 0; i < views.size(); ++i)
                words[i] = Insert(type, table, index, TArg{views[i]});
            std::fill(words + views.size(), words + index.count, words[views.size() - 1]);
        };
        if (index.count == 1)
            *words = Insert(type, table, index, arg);
        else if (ResourceInfo(index.kind).argument == SDA_Buffer)
            write_array(std::get<BufferViewArray>(arg));
        else
            write_array(std::get<TextureViewArray>(arg));
    }

    const auto alignment = device.GetCoreProperties().core_1_0.limits.minUniformBufferOffsetAlignment;
    arguments.parameters = uploads.AllocateUniformBuffer(pipeline.GetParameterSize(), static_cast<uint32>(alignment));
    device.CopyData(arguments.parameters, data.data(), pipeline.GetParameterSize());
}

} // namespace Moer::Render
