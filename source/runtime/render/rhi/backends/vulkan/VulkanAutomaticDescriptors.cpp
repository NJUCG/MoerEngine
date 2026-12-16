#include "VulkanAutomaticDescriptors.h"
#include "VulkanDevice.h"
#include "VulkanEnumTranslator.h"
#include "VulkanMacroUtils.h"
#include "misc/Alignment.h"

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
    return (mode == VulkanDescriptorMode::Sets ? sets : buffered).at(set - first_resource_table);
}

bool VulkanAutomaticDescriptors::Reserve(
    const VulkanPipelineState&         pipeline,
    const VulkanDescriptorBufferLease& lease
) {
    const auto mode = pipeline.GetDescriptorMode();
    for (const auto& [set, binding] : pipeline.binding_template->set_bindings) {
        if (!binding.IsAutomatic())
            continue;
        auto& table = GetTable(mode, set);
        if (binding.automatic_type == VK_DESCRIPTOR_TYPE_SAMPLER) {
            // The device sampler index is stable. Heap mode already owns all samplers.
            if (mode == VulkanDescriptorMode::Heap || !table.pages.empty())
                continue;
        } else {
            // Prepare and replay visit the commands in submission order. Count every
            // argument as a new slot. Reusing a view can only delay a page change.
            if (binding.indexed_argument_count > automatic_table_capacity)
                return false;
            if (binding.indexed_argument_count <= table.remaining) {
                table.remaining -= binding.indexed_argument_count;
                continue;
            }
            table.remaining = automatic_table_capacity - binding.indexed_argument_count;
        }
        auto& page = table.pages.emplace_back();
        if (mode != VulkanDescriptorMode::Sets) {
            const auto offset = device.GetGlobalDescriptorHeap().ReserveDescriptorRange(lease, binding.table_size);
            if (!offset)
                return false;
            page.byte_offset = *offset;
            continue;
        }
        VkDescriptorPoolSize       size{binding.automatic_type, automatic_table_capacity};
        VkDescriptorPoolCreateInfo create{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        create.flags         = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
        create.maxSets       = 1;
        create.poolSizeCount = 1;
        create.pPoolSizes    = &size;
        auto& pool           = pools.emplace_back();
        if (vkCreateDescriptorPool(device.GetDevice(), &create, nullptr, &pool) != VK_SUCCESS)
            return false;
        auto                        layout = pipeline.GetDescriptorSetLayout(set);
        VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocate.descriptorPool     = pool;
        allocate.descriptorSetCount = 1;
        allocate.pSetLayouts        = &layout;
        if (vkAllocateDescriptorSets(device.GetDevice(), &allocate, &page.set) != VK_SUCCESS)
            return false;
    }
    return true;
}

uint32 VulkanAutomaticDescriptors::Insert(
    const VulkanDescriptorSetBinding& binding,
    Table&                            table,
    const IndexedShaderArgument&      index,
    const TArg&                       argument
) {
    const auto type = binding.automatic_type;
    uint32     slot;
    if (type == VK_DESCRIPTOR_TYPE_SAMPLER) {
        slot = device.GetSamplerIndex(std::get<Sampler>(argument));
        if (table.pages.empty() || std::exchange(table.samplers.at(slot), true))
            return slot;
    } else {
        const auto arg_type = ResourceInfo(index.kind).argument;
        const auto key = arg_type == SDA_Buffer  ? IndexedView(index, std::get<BufferView>(argument)) :
                         arg_type == SDA_Texture ? IndexedView(index, std::get<TextureView>(argument)) :
                                                   IndexedView(index, std::get<RaytracingTlasRef>(argument));
        if (!key.resource)
            throw std::invalid_argument("Null indexed Vulkan view");
        auto [it, inserted] = table.views.try_emplace(key, static_cast<uint32>(table.views.size()));
        slot                = it->second;
        if (!inserted)
            return slot;
    }

    const auto& page = table.pages.at(table.current_page);
    const auto image_layout = type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ?
        VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    if (!page.set) {
        auto&      heap       = device.GetGlobalDescriptorHeap();
        const auto descriptor = [&] {
            switch (type) {
                case VK_DESCRIPTOR_TYPE_SAMPLER:
                    return heap.GetSamplerDescriptor(std::get<Sampler>(argument));
                case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
                case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
                    return heap.GetOrCreateImageDescriptor(&std::get<TextureView>(argument), image_layout);
                case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
                case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
                case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
                case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
                    return heap.GetOrCreateBufferDescriptor(std::get<BufferView>(argument), type,
                                                            VulkanEnumTranslator::METoVKFormat(index.layout.format));
                case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR:
                    return heap.GetOrCreateAccelerationStructureDescriptor(ResourceCast(std::get<RaytracingTlasRef>(argument).Get()));
                default:
                    throw std::invalid_argument("Invalid automatic Vulkan descriptor");
            }
        }();
        heap.CopyDescriptorToBuffer(descriptor, page.byte_offset + binding.table_binding_offset + uint64(slot) * heap.GetDescriptorSize(type));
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
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: {
            const auto& view  = std::get<BufferView>(argument);
            buffer            = {ResourceCast(view.buffer)->GetHandle(), view.byte_offset, view.GetByteSize()};
            write.pBufferInfo = &buffer;
            break;
        }
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE: {
            const auto& view  = std::get<TextureView>(argument);
            image.imageView   = ResourceCast(view.texture)->GetView(view.mip_level, view.num_mips, view.array_layer, view.num_array ? view.num_array : 1);
            image.imageLayout = image_layout;
            write.pImageInfo  = &image;
            break;
        }
        case VK_DESCRIPTOR_TYPE_SAMPLER:
            image.sampler    = device.GetSampler(std::get<Sampler>(argument));
            write.pImageInfo = &image;
            break;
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
    const auto& bindings = *pipeline.binding_template;
    for (const auto& [set, binding] : bindings.set_bindings) {
        if (!binding.IsAutomatic())
            continue;
        auto& table = GetTable(mode, set);
        if (table.views.size() + binding.indexed_argument_count > automatic_table_capacity) {
            ++table.current_page;
            table.views.clear();
        }
        if (!table.pages.empty())
            arguments.GetTable(set) = table.pages.at(table.current_page);
    }

    for (const auto& block : bindings.index_blocks) {
        Array<uint32> data;
        for (const auto& index : block) {
            const auto   set  = ResourceInfo(index.kind).set;
            const uint32 word = index.byte_offset / sizeof(uint32);
            if (data.size() <= word)
                data.resize(word + 1);
            data[word] = Insert(bindings.set_bindings.at(set), GetTable(mode, set), index, arguments.original.args.at(index.argument));
        }
        const auto bytes = Moer::AlignUp<uint64>(data.size() * sizeof(uint32), 16);
        auto       view  = uploads.AllocateUniformBuffer(bytes);
        device.CopyData(view, data.data(), data.size() * sizeof(uint32));
        arguments.index_blocks.emplace_back(view);
    }
}

} // namespace Moer::Render
