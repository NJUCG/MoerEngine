#include "VulkanPipeline.h"
#include "VulkanBindlessTables.h"
#include "VulkanDescriptor.h"
#include "VulkanDevice.h"
#include "VulkanMacroUtils.h"
#include "misc/Alignment.h"
#include "misc/Types.h"

#include <algorithm>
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
    const VkPushConstantRange& push_constant_range
) {
    const bool has_push_constants = push_constant_range.size != 0;

    VkPipelineLayoutCreateInfo pipeline_layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pipeline_layout_info.setLayoutCount         = descriptor_set_layouts.size();
    pipeline_layout_info.pSetLayouts            = descriptor_set_layouts.data();
    pipeline_layout_info.pushConstantRangeCount = has_push_constants ? 1 : 0;
    pipeline_layout_info.pPushConstantRanges    = has_push_constants ? &push_constant_range : nullptr;
    VK_CHECK_RESULT(
        vkCreatePipelineLayout(device->GetDevice(), &pipeline_layout_info, nullptr, &pipeline_layout)
    );
}

namespace {

// The driver supplies offsets for descriptor buffers. Indexed pages use the
// native size directly; ordinary allocations retain the AMD alignment padding.
uint64 QueryDescriptorBufferLayout(
    const VulkanDevice&   device,
    VkDescriptorSetLayout handle,
    VulkanSetLayout&      layout
) {
    for (auto& binding : layout.bindings) {
        vkGetDescriptorSetLayoutBindingOffsetEXT(
            device.GetDevice(), handle, binding.reflection.binding, &binding.set_byte_offset
        );
    }
    uint64 size = 0;
    vkGetDescriptorSetLayoutSizeEXT(device.GetDevice(), handle, &size);
    if (layout.kind == VulkanSetKind::Indexed)
        return size;

    const uint64 alignment =
        device.GetOptionalProperties().descriptor_buffer_properties.descriptorBufferOffsetAlignment;
    return Moer::AlignUp(size, alignment) + alignment;
}

void SelectPushUniformBufferSet(
    Map<uint32, VulkanSetLayout>&       layouts,
    VulkanDescriptorMode                mode,
    const VulkanDescriptorCapabilities& caps
) {
    if (!caps.push || (mode == VulkanDescriptorMode::Buffer && !caps.buffer_push))
        return;

    // Only one set may use push descriptors. Keep the lowest index on a tie.
    VulkanSetLayout* candidate = nullptr;
    uint32           largest   = 0;
    for (auto& [set_index, layout] : layouts) {
        if (layout.kind != VulkanSetKind::Ordinary)
            continue;
        uint32 count = 0;
        for (const auto& binding : layout.bindings) {
            if (!binding.reflection.descriptorCount)
                continue;
            if (binding.reflection.descriptorType != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
                count = 0;
                break;
            }
            count += binding.reflection.descriptorCount;
        }
        if (count > largest && count <= caps.max_push_descriptors) {
            candidate = &layout;
            largest   = count;
        }
    }
    if (candidate)
        candidate->kind = VulkanSetKind::PushDescriptor;
}

enum class HeapPushPass { Measure, Assign };

// Both passes use the same traversal and alignment. A rejected heap layout
// never writes any offsets into the pipeline.
uint32 LayoutHeapPushData(
    Map<uint32, VulkanSetLayout>& layouts,
    uint32                        cursor,
    bool                          robust_buffer_access,
    HeapPushPass                  pass
) {
    const auto reserve = [&](auto& offset, uint32 bytes) {
        cursor = Moer::AlignUp(cursor, bytes);
        if (pass == HeapPushPass::Assign)
            offset = cursor;
        cursor += bytes;
    };

    for (auto& [set, layout] : layouts) {
        reserve(layout.heap_base_push_offset, sizeof(uint32));
        if (layout.kind == VulkanSetKind::Indexed)
            continue;

        for (auto& binding : layout.bindings) {
            const auto& reflection = binding.reflection;
            if (!reflection.descriptorCount)
                continue;
            const auto type = reflection.descriptorType;
            if (type == VK_DESCRIPTOR_TYPE_SAMPLER) {
                reserve(binding.heap_value_push_offset, sizeof(uint32));
            } else if (!robust_buffer_access && reflection.descriptorCount == 1 &&
                       (type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)) {
                reserve(binding.heap_value_push_offset, sizeof(uint64));
            }
        }
    }
    return cursor;
}

} // namespace

void VulkanPipelineState::CreateDescriptorSetLayouts() {
    if (set_layouts.empty())
        return;
    const uint32 last_set = set_layouts.rbegin()->first;
    const uint32 limit    = device->GetCoreProperties().core_1_0.limits.maxBoundDescriptorSets;
    if (last_set >= limit) {
        throw std::invalid_argument(
            "Vulkan descriptor set " + std::to_string(last_set) +
            " exceeds maxBoundDescriptorSets=" + std::to_string(limit)
        );
    }

    // Set numbers are positions in pSetLayouts. Gaps require empty native
    // layouts but do not participate in descriptor allocation or recording.
    const bool buffered = descriptor_mode == VulkanDescriptorMode::Buffer;
    // The pipeline owns each successful creation even if a later layout fails.
    descriptor_set_layouts.resize(last_set + 1, VK_NULL_HANDLE);
    Array<VkDescriptorSetLayoutBinding> native_bindings;
    for (uint32 set = 0; set <= last_set; ++set) {
        auto&      handle = descriptor_set_layouts[set];
        const auto it     = set_layouts.find(set);
        auto*      layout = it == set_layouts.end() ? nullptr : &it->second;
        if (layout && layout->kind == VulkanSetKind::Indexed) {
            const auto& table = layout->IndexedBinding().reflection;
            handle            = VulkanBindlessTables::CreateLayout(
                device->GetDevice(), descriptor_mode, table.descriptorType, table.descriptorCount
            );
        } else {
            VkDescriptorSetLayoutCreateInfo create{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            if (buffered)
                create.flags |= VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;
            if (layout) {
                if (layout->kind == VulkanSetKind::PushDescriptor)
                    create.flags |= VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
                native_bindings.clear();
                for (const auto& binding : layout->bindings)
                    native_bindings.push_back(binding.reflection);
                create.bindingCount = static_cast<uint32>(native_bindings.size());
                create.pBindings    = native_bindings.data();
            }
            VkDescriptorSetLayout native_layout = VK_NULL_HANDLE;
            VK_CHECK_RESULT(vkCreateDescriptorSetLayout(device->GetDevice(), &create, nullptr, &native_layout));
            handle = native_layout;
        }

        if (!buffered || !layout || layout->kind == VulkanSetKind::PushDescriptor)
            continue;
        const uint64 size = QueryDescriptorBufferLayout(*device, handle, *layout);
        if (layout->kind == VulkanSetKind::Indexed) {
            layout->table_page_bytes = size;
        } else {
            layout->draw_byte_offset = resource_descriptor_size;
            resource_descriptor_size += size;
        }
        if (!descriptor_buffer) {
            descriptor_buffer = VkDescriptorBufferBindingInfoEXT{
                .sType   = VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT,
                .address = device->GetGlobalDescriptorHeap().GetDescriptorBufferAddress(),
                .usage   = VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT | VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT,
            };
        }
    }
}

Array<VkDescriptorSetAndBindingMappingEXT> VulkanPipelineState::BuildHeapMappings() {
    auto&                                      storage = device->GetGlobalDescriptorHeap();
    Array<VkDescriptorSetAndBindingMappingEXT> mappings;
    for (auto& [set, layout] : set_layouts) {
        uint64 set_bytes = 0;
        if (layout.kind == VulkanSetKind::Ordinary)
            layout.draw_byte_offset = resource_descriptor_size;
        for (auto& binding : layout.bindings) {
            const auto& reflection = binding.reflection;
            if (!reflection.descriptorCount)
                continue;

            auto& map                                = mappings.emplace_back();
            map.sType                                = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_AND_BINDING_MAPPING_EXT;
            map.descriptorSet                        = set;
            map.firstBinding                         = reflection.binding;
            map.bindingCount                         = 1;
            map.resourceMask                         = VK_SPIRV_RESOURCE_TYPE_ALL_EXT;
            map.source                               = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT;
            map.sourceData.pushIndex.pushOffset      = layout.heap_base_push_offset;
            map.sourceData.pushIndex.heapIndexStride = 1; // The pushed value is a byte offset.

            const auto type = reflection.descriptorType;
            const auto size = storage.GetDescriptorSize(type);
            if (layout.kind == VulkanSetKind::Indexed) {
                if (set > VulkanBindlessTables::samplers)
                    layout.table_page_bytes = uint64(reflection.descriptorCount) * size;
                if (type == VK_DESCRIPTOR_TYPE_SAMPLER) {
                    map.source                                    = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_CONSTANT_OFFSET_EXT;
                    map.sourceData.constantOffset                 = {};
                    map.sourceData.constantOffset.heapArrayStride = size;
                } else {
                    map.sourceData.pushIndex.heapArrayStride = size;
                }
            } else if (binding.heap_value_push_offset) {
                if (type == VK_DESCRIPTOR_TYPE_SAMPLER) {
                    map.sourceData.pushIndex.pushOffset      = *binding.heap_value_push_offset;
                    map.sourceData.pushIndex.heapIndexStride = size;
                    map.sourceData.pushIndex.heapArrayStride = size;
                } else {
                    map.source                       = VK_DESCRIPTOR_MAPPING_SOURCE_PUSH_ADDRESS_EXT;
                    map.sourceData.pushAddressOffset = *binding.heap_value_push_offset;
                }
            } else {
                binding.set_byte_offset                  = Moer::AlignUp(set_bytes, storage.GetStorageAlignment());
                map.sourceData.pushIndex.heapOffset      = static_cast<uint32>(binding.set_byte_offset);
                map.sourceData.pushIndex.heapArrayStride = size;
                set_bytes = binding.set_byte_offset + uint64(size) * reflection.descriptorCount;
            }
        }
        if (layout.kind == VulkanSetKind::Ordinary)
            resource_descriptor_size += Moer::AlignUp(set_bytes, storage.GetStorageAlignment());
    }
    return mappings;
}

Array<VkDescriptorSetAndBindingMappingEXT> VulkanPipelineState::InitPipelineLayout(
    const VkPushConstantRange& push_constant_range,
    uint32                     user_constant_byte_size
) {
    const auto& caps          = device->GetDescriptorCapabilities();
    bool        requires_sets = false;
    for (const auto& [set, layout] : set_layouts) {
        for (const auto& binding : layout.bindings)
            requires_sets |= binding.reflection.descriptorType == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
    }
    descriptor_mode = SelectVulkanPipelineDescriptorMode(device->GetDescriptorMode(), requires_sets);

    push_constants_info.sType      = VK_STRUCTURE_TYPE_PUSH_CONSTANTS_INFO_KHR;
    push_constants_info.stageFlags = push_constant_range.stageFlags;
    push_constants_info.offset     = push_constant_range.offset;
    push_constants_info.size       = user_constant_byte_size;

    if (descriptor_mode == VulkanDescriptorMode::Heap) {
        const uint32 start    = push_constant_range.offset + push_constant_range.size;
        const bool   robust   = device->GetCoreFeatures().GetCore10Features().robustBufferAccess;
        const uint32 required = LayoutHeapPushData(set_layouts, start, robust, HeapPushPass::Measure);
        if (required <= caps.max_push_data) {
            heap_push_size = LayoutHeapPushData(set_layouts, start, robust, HeapPushPass::Assign);
            return BuildHeapMappings();
        }
        descriptor_mode = VulkanDescriptorMode::Sets;
    }

    SelectPushUniformBufferSet(set_layouts, descriptor_mode, caps);
    CreateDescriptorSetLayouts();
    CreatePipelineLayout(push_constant_range);
    push_constants_info.layout = pipeline_layout;
    return {};
}

} // namespace Moer::Render
