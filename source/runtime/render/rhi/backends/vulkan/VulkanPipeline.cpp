#include "VulkanBindlessTables.h"
#include "VulkanPipeline.h"
#include "VulkanDescriptor.h"
#include "VulkanDevice.h"
#include "VulkanMacroUtils.h"
#include "log/LogSystem.h"
#include "misc/Alignment.h"
#include "misc/Types.h"

#include <algorithm>
#include <ranges>
#include <stdexcept>
#include <string>

namespace Moer::Render {

void VulkanPipelineState::Destroy() {
    device->EnqueueDeferredRelease(this);
}

VulkanPipelineState::~VulkanPipelineState() {
    if (pipeline_layout) {
        vkDestroyPipelineLayout(device->GetDevice(), pipeline_layout, nullptr);
        pipeline_layout = VK_NULL_HANDLE;
    }
    if (pipeline) {
        vkDestroyPipeline(device->GetDevice(), pipeline, nullptr);
        pipeline = VK_NULL_HANDLE;
    }
    for (auto& layout : descriptor_set_layouts) {
        if (layout) {
            vkDestroyDescriptorSetLayout(device->GetDevice(), layout, nullptr);
            layout = VK_NULL_HANDLE;
        }
    }
}

void VulkanPipelineState::CreatePipelineLayout(
    const std::optional<VkPushConstantRange>& push_constant_range
) {
    const bool has_push_constants = push_constant_range && push_constant_range->size != 0;

    VkPipelineLayoutCreateInfo pipeline_layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pipeline_layout_info.setLayoutCount         = descriptor_set_layouts.size();
    pipeline_layout_info.pSetLayouts            = descriptor_set_layouts.data();
    pipeline_layout_info.pushConstantRangeCount = has_push_constants ? 1 : 0;
    pipeline_layout_info.pPushConstantRanges    = has_push_constants ? &*push_constant_range : nullptr;
    VK_CHECK_RESULT(
        vkCreatePipelineLayout(device->GetDevice(), &pipeline_layout_info, nullptr, &pipeline_layout)
    );
}

namespace {

void InitializeNonBindlessSetBindings(
    const VulkanDescriptorSetLayoutCreateInfo& layout_info,
    VulkanResourceSetBindings&                ordinary_bindings
) {
    ordinary_bindings.bindings.resize(layout_info.bindings.size());
    for (const auto& [binding_index, binding_info] : layout_info.bindings) {
        const auto& vk_binding            = binding_info.vk_binding;
        auto&       resource_binding      = ordinary_bindings.bindings[vk_binding.binding];
        resource_binding.binding_index    = vk_binding.binding;
        resource_binding.argument_index   = binding_info.argument_index;
        resource_binding.descriptor_type  = vk_binding.descriptorType;
        resource_binding.descriptor_count = vk_binding.descriptorCount;
        if (vk_binding.descriptorCount == 0) {
            continue;
        }

        switch (vk_binding.descriptorType) {
            case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
            case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
            case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
            case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
            case VK_DESCRIPTOR_TYPE_SAMPLER:
            case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
            case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
            case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
            case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR:
                break;
            default:
                LOG_CRITICAL("Unsupported descriptor type: {}", uint32(vk_binding.descriptorType));
                assert(false);
        }
    }
}

void InitializePipelineSetBindings(
    const UnorderedMap<uint32, VulkanDescriptorSetLayoutCreateInfo>& set_layout_infos,
    VulkanPipelineBindingTemplate&                                   binding_template
) {
    for (const auto& [set_index, layout_info] : set_layout_infos) {
        auto& set = binding_template.set_bindings[set_index];
        if (layout_info.is_bindless)
            set.indexed_type = layout_info.bindings.at(0).vk_binding.descriptorType;
        else
            InitializeNonBindlessSetBindings(layout_info, set.resource_bindings);
    }
}

void CacheDescriptorSetStorageLayout(
    const VulkanDevice&                        device,
    VkDescriptorSetLayout                      set_layout,
    const VulkanDescriptorSetLayoutCreateInfo& layout_info,
    VulkanResourceSetBindings&                 resource_bindings
) {
    for (const auto& [binding_index, binding_info] : layout_info.bindings) {
        const auto& vk_binding       = binding_info.vk_binding;
        auto&       resource_binding = resource_bindings.bindings[vk_binding.binding];
        vkGetDescriptorSetLayoutBindingOffsetEXT(
            device.GetDevice(), set_layout, vk_binding.binding, &resource_binding.byte_offset
        );
    }
    vkGetDescriptorSetLayoutSizeEXT(device.GetDevice(), set_layout, &resource_bindings.allocation_size);

    // Preserve the aligned size and extra padding used for AMD GPU compatibility.
    const uint64 alignment =
        device.GetOptionalProperties().descriptor_buffer_properties.descriptorBufferOffsetAlignment;
    resource_bindings.allocation_size =
        Moer::AlignUp(resource_bindings.allocation_size, alignment) + alignment;
}

Array<VkDescriptorSetLayout> CreateDescriptorSetLayouts(
    VulkanDevice&                                                    device,
    const UnorderedMap<uint32, VulkanDescriptorSetLayoutCreateInfo>& set_layout_infos,
    VulkanPipelineBindingTemplate&                                   binding_template
) {
    if (set_layout_infos.empty())
        return {};
    const uint32 last_set = std::ranges::max(set_layout_infos | std::views::keys);
    const uint32 limit    = device.GetCoreProperties().core_1_0.limits.maxBoundDescriptorSets;
    if (last_set >= limit) {
        throw std::invalid_argument(
            "Vulkan descriptor set " + std::to_string(last_set) +
            " exceeds maxBoundDescriptorSets=" + std::to_string(limit)
        );
    }
    // Vulkan addresses sets by array index; gaps need layouts with this backend's flags.
    Array<VkDescriptorSetLayout> set_layouts(last_set + 1, VK_NULL_HANDLE);

    try {
        for (const auto& [set_index, layout_info] : set_layout_infos) {
            // FillMissingDescriptorBindings has made the binding indices contiguous.
            auto& set_binding = binding_template.set_bindings.at(set_index);
            if (layout_info.is_bindless) {
                set_layouts[set_index] = VulkanBindlessTables::CreateLayout(
                    device.GetDevice(), binding_template.mode, set_binding.indexed_type,
                    layout_info.bindings.at(0).vk_binding.descriptorCount
                );
                if (binding_template.mode == VulkanDescriptorMode::Buffer) {
                    vkGetDescriptorSetLayoutSizeEXT(device.GetDevice(), set_layouts[set_index], &set_binding.table_size);
                    vkGetDescriptorSetLayoutBindingOffsetEXT(device.GetDevice(), set_layouts[set_index], 0,
                                                             &set_binding.table_binding_offset);
                }
                continue;
            }
            Array<VkDescriptorSetLayoutBinding> vk_bindings(layout_info.bindings.size());
            for (const auto& [binding_index, binding_info] : layout_info.bindings) {
                vk_bindings[binding_info.vk_binding.binding] = binding_info.vk_binding;
            }

            VkDescriptorSetLayoutCreateInfo layout_create_info{
                VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO
            };
            layout_create_info.flags = binding_template.mode == VulkanDescriptorMode::Buffer ?
                                           VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT :
                                           0;
            if (binding_template.set_bindings.at(set_index).push)
                layout_create_info.flags |= VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
            layout_create_info.bindingCount = vk_bindings.size();
            layout_create_info.pBindings    = vk_bindings.data();


            VK_CHECK_RESULT(vkCreateDescriptorSetLayout(
                device.GetDevice(), &layout_create_info, nullptr, &set_layouts[set_index]
            ));
            if (binding_template.mode == VulkanDescriptorMode::Buffer && !set_binding.push)
                CacheDescriptorSetStorageLayout(device, set_layouts[set_index], layout_info, set_binding.resource_bindings);
        }
        for (auto& layout : set_layouts) {
            if (layout)
                continue;
            VkDescriptorSetLayoutCreateInfo empty{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            empty.flags = binding_template.mode == VulkanDescriptorMode::Buffer ?
                              VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT :
                              0;
            VK_CHECK_RESULT(vkCreateDescriptorSetLayout(device.GetDevice(), &empty, nullptr, &layout));
        }
    } catch (...) {
        for (VkDescriptorSetLayout layout : set_layouts) {
            if (layout) {
                vkDestroyDescriptorSetLayout(device.GetDevice(), layout, nullptr);
            }
        }
        throw;
    }
    return set_layouts;
}

void InitializeDescriptorBufferBindingTemplate(
    VulkanDevice&                  device,
    VulkanPipelineBindingTemplate& binding_template
) {
    for (auto& [set_index, set] : binding_template.set_bindings) {
        if (set.push)
            continue;
        if (!binding_template.descriptor_buffer) {
            binding_template.descriptor_buffer = VkDescriptorBufferBindingInfoEXT{
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT,
                .address = device.GetGlobalDescriptorHeap().GetDescriptorBufferAddress(),
                .usage = VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT | VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT,
            };
        }
        if (!set.IsIndexed()) {
            set.byte_offset = binding_template.resource_descriptor_allocation_size;
            binding_template.resource_descriptor_allocation_size += set.resource_bindings.allocation_size;
        }
    }
}

void InitializePushConstantBindingTemplate(
    VkPipelineLayout                          layout,
    const std::optional<VkPushConstantRange>& push_constant_range,
    VulkanPipelineBindingTemplate&            binding_template
) {
    if (!push_constant_range || push_constant_range->size == 0) {
        return;
    }

    VkPushConstantsInfoKHR& constants_info = binding_template.push_constants_info;

    constants_info.sType      = VK_STRUCTURE_TYPE_PUSH_CONSTANTS_INFO_KHR;
    constants_info.layout     = layout;
    constants_info.stageFlags = push_constant_range->stageFlags;
    constants_info.offset     = push_constant_range->offset;
    constants_info.size       = push_constant_range->size;
}

bool IsHeapPushAddress(const VulkanResourceBinding& binding) {
    return binding.descriptor_count == 1 && (binding.descriptor_type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
                                             binding.descriptor_type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
}

void InitializeHeapBindings(VulkanDevice& device, VulkanPipelineBindingTemplate& result, uint32 push_size) {
    auto& storage       = device.GetGlobalDescriptorHeap();
    auto  allocate_push = [&](uint32 size) {
        push_size   = Moer::AlignUp(push_size, size);
        uint32 offset = push_size;
        push_size += size;
        return offset;
    };
    for (auto& [set, info] : result.set_bindings) {
        info.heap_push_offset = allocate_push(4);
        if (info.IsIndexed() && set > VulkanBindlessTables::samplers)
            info.table_size = uint64(descriptor_page_capacity) * storage.GetDescriptorSize(info.indexed_type);
        auto make_mapping     = [&](uint32 binding) -> VkDescriptorSetAndBindingMappingEXT& {
            auto& map                           = result.heap_mappings.emplace_back();
            map.sType                           = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_AND_BINDING_MAPPING_EXT;
            map.descriptorSet                   = set;
            map.firstBinding                    = binding;
            map.bindingCount                    = 1;
            map.resourceMask                    = VK_SPIRV_RESOURCE_TYPE_ALL_EXT;
            map.source                          = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT;
            map.sourceData.pushIndex.pushOffset = info.heap_push_offset;
            map.sourceData.pushIndex.heapIndexStride = 1; // The pushed value is a byte offset.
            return map;
        };
        const auto map_table = [&](VkDescriptorType type) {
            auto& map = make_mapping(0);
            if (type == VK_DESCRIPTOR_TYPE_SAMPLER) {
                map.source = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_CONSTANT_OFFSET_EXT;
                map.sourceData.constantOffset = {};
                map.sourceData.constantOffset.heapArrayStride = storage.GetDescriptorSize(type);
            } else {
                map.sourceData.pushIndex.heapArrayStride = storage.GetDescriptorSize(type);
            }
        };
        if (info.IsIndexed()) {
            map_table(info.indexed_type);
            continue;
        }
        auto& resources = info.resource_bindings;
        info.byte_offset = result.resource_descriptor_allocation_size;
        for (auto& binding : resources.bindings) {
            if (!binding.descriptor_count)
                continue;
            auto& map = make_mapping(binding.binding_index);
            if (IsHeapPushAddress(binding) &&
                !device.GetCoreFeatures().GetCore10Features().robustBufferAccess) {
                binding.heap_push_offset         = allocate_push(8);
                map.source                       = VK_DESCRIPTOR_MAPPING_SOURCE_PUSH_ADDRESS_EXT;
                map.sourceData.pushAddressOffset = binding.heap_push_offset;
            } else if (binding.descriptor_type == VK_DESCRIPTOR_TYPE_SAMPLER) {
                binding.heap_push_offset            = allocate_push(4);
                map.sourceData.pushIndex.pushOffset = binding.heap_push_offset;
                map.sourceData.pushIndex.heapIndexStride =
                    storage.GetDescriptorSize(VK_DESCRIPTOR_TYPE_SAMPLER);
                map.sourceData.pushIndex.heapArrayStride =
                    storage.GetDescriptorSize(VK_DESCRIPTOR_TYPE_SAMPLER);
            } else {
                resources.allocation_size =
                    Moer::AlignUp(resources.allocation_size, storage.GetStorageAlignment());
                binding.byte_offset = resources.allocation_size;
                const uint32 size                        = storage.GetDescriptorSize(binding.descriptor_type);
                map.sourceData.pushIndex.heapOffset      = static_cast<uint32>(binding.byte_offset);
                map.sourceData.pushIndex.heapArrayStride = size;
                resources.allocation_size += uint64(size) * binding.descriptor_count;
            }
        }
        resources.allocation_size =
            Moer::AlignUp(resources.allocation_size, storage.GetStorageAlignment());
        result.resource_descriptor_allocation_size += resources.allocation_size;
    }
    result.heap_push_size                 = push_size;
    result.heap_mapping_info.mappingCount = static_cast<uint32>(result.heap_mappings.size());
    result.heap_mapping_info.pMappings    = result.heap_mappings.data();
}

std::optional<uint32> SelectPushUniformBufferSet(
    const UnorderedMap<uint32, VulkanDescriptorSetLayoutCreateInfo>& set_layout_infos,
    VulkanDescriptorMode                                             mode,
    const VulkanDescriptorCapabilities&                              caps
) {
    if (!caps.push || mode == VulkanDescriptorMode::Heap ||
        (mode == VulkanDescriptorMode::Buffer && !caps.buffer_push)) {
        return std::nullopt;
    }

    // Push descriptors own transient storage only for explicit uniform-buffer
    // bindings. Mixed sets keep the backend's ordinary storage path. Vulkan allows
    // one push set; prefer the most UBs, then the lower set index.
    std::optional<uint32> candidate;
    uint32                largest = 0;
    for (const auto& [set, layout] : set_layout_infos) {
        if (layout.is_bindless)
            continue;
        uint32 count = 0;
        for (const auto& [binding, info] : layout.bindings) {
            const auto& vk_binding = info.vk_binding;
            // Reflection fills binding-number gaps with zero-count placeholders.
            if (vk_binding.descriptorCount == 0)
                continue;
            if (vk_binding.descriptorType != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
                count = 0;
                break;
            }
            count += vk_binding.descriptorCount;
        }
        if (count && count <= caps.max_push_descriptors &&
            (!candidate || count > largest || (count == largest && set < *candidate))) {
            candidate = set;
            largest   = count;
        }
    }
    return candidate;
}

} // namespace

UniquePtr<VulkanPipelineBindingTemplate> VulkanPipelineState::BuildPipelineBindingTemplate(
    const UnorderedMap<uint32, VulkanDescriptorSetLayoutCreateInfo>& set_layout_infos,
    const std::optional<VkPushConstantRange>&                        push_constant_range
) {
    auto&       owner_device  = *device;
    const auto& caps          = owner_device.GetDescriptorCapabilities();
    bool        requires_sets = false;

    for (const auto& [set, layout] : set_layout_infos) {
        for (const auto& [binding, info] : layout.bindings)
            requires_sets |= info.vk_binding.descriptorType == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
    }

    auto result  = MakeUnique<VulkanPipelineBindingTemplate>();
    result->mode = SelectVulkanPipelineDescriptorMode(owner_device.GetDescriptorMode(), requires_sets);
    if (result->mode == VulkanDescriptorMode::Heap) {
        InitializePipelineSetBindings(set_layout_infos, *result);
        InitializeHeapBindings(
            owner_device,
            *result,
            push_constant_range ? push_constant_range->offset + push_constant_range->size : 0
        );
        // Eligibility depends on the complete mapping, including appended push
        // data and alignment. Keep that mapping on success; reset it on fallback.
        if (result->heap_push_size <= caps.max_push_data)
            return result;
        *result = VulkanPipelineBindingTemplate{};
    }

    if (const auto push_set = SelectPushUniformBufferSet(set_layout_infos, result->mode, caps))
        result->set_bindings[*push_set].push = true;
    InitializePipelineSetBindings(set_layout_infos, *result);

    // Sets and Buffer share native layouts. Buffer storage offsets are queried
    // during set-layout creation, then used to complete its binding template.
    descriptor_set_layouts = CreateDescriptorSetLayouts(owner_device, set_layout_infos, *result);
    CreatePipelineLayout(push_constant_range);
    if (result->mode == VulkanDescriptorMode::Buffer)
        InitializeDescriptorBufferBindingTemplate(owner_device, *result);
    return result;
}

void VulkanPipelineState::InitPipelineLayout(
    UnorderedMap<uint32, VulkanDescriptorSetLayoutCreateInfo>&& set_layout_infos,
    std::optional<VkPushConstantRange>                          push_constant_range,
    uint32 user_constant_byte_size
) {
    binding_template = BuildPipelineBindingTemplate(set_layout_infos, push_constant_range);

    auto& result = *binding_template;
    InitializePushConstantBindingTemplate(pipeline_layout, push_constant_range, result);
    result.push_constants_info.size = user_constant_byte_size;
}

} // namespace Moer::Render
