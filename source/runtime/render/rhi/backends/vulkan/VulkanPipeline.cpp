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

void VulkanPipelineState::CreatePipelineLayout() {
    VkPipelineLayoutCreateInfo pipeline_layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pipeline_layout_info.setLayoutCount         = descriptor_set_layouts.size();
    pipeline_layout_info.pSetLayouts            = descriptor_set_layouts.data();
    VK_CHECK_RESULT(
        vkCreatePipelineLayout(device->GetDevice(), &pipeline_layout_info, nullptr, &pipeline_layout)
    );
}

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
    // The pipeline owns each successful creation even if a later layout fails.
    descriptor_set_layouts.resize(last_set + 1, VK_NULL_HANDLE);
    for (uint32 set = 0; set <= last_set; ++set) {
        auto&       handle = descriptor_set_layouts[set];
        const auto  it     = set_layouts.find(set);
        const auto* layout = it == set_layouts.end() ? nullptr : &it->second;
        if (layout && IsBindlessSet(set)) {
            const auto& table = layout->reflection;
            handle            = VulkanBindlessTables::CreateLayout(
                device->GetDevice(), table.descriptorType, table.descriptorCount
            );
        } else {
            VkDescriptorSetLayoutCreateInfo create{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            if (layout) {
                if (use_push_descriptor)
                    create.flags |= VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
                create.bindingCount = 1;
                create.pBindings    = &layout->reflection;
            }
            VkDescriptorSetLayout native_layout = VK_NULL_HANDLE;
            VK_CHECK_RESULT(vkCreateDescriptorSetLayout(device->GetDevice(), &create, nullptr, &native_layout));
            handle = native_layout;
        }
    }
}

Array<VkDescriptorSetAndBindingMappingEXT> VulkanPipelineState::BuildHeapMappings() {
    auto&                                      storage = device->GetGlobalDescriptorHeap();
    Array<VkDescriptorSetAndBindingMappingEXT> mappings;
    for (auto& [set, layout] : set_layouts) {
        const auto& reflection = layout.reflection;
        const auto type = reflection.descriptorType;
        const auto size = storage.GetDescriptorSize(type);
        auto& map = mappings.emplace_back();
        map.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_AND_BINDING_MAPPING_EXT;
        map.descriptorSet = set;
        map.bindingCount  = 1;
        map.resourceMask  = VK_SPIRV_RESOURCE_TYPE_ALL_EXT;
        if (type == VK_DESCRIPTOR_TYPE_SAMPLER) {
            map.source = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_CONSTANT_OFFSET_EXT;
            map.sourceData.constantOffset.heapArrayStride = size;
        } else if (set == 0 && !resource_descriptor_size) {
            map.source = VK_DESCRIPTOR_MAPPING_SOURCE_PUSH_ADDRESS_EXT;
            map.sourceData.pushAddressOffset = layout.heap_push_offset;
        } else {
            if (IsPagedBindlessSet(set))
                layout.table_page_bytes = uint64(reflection.descriptorCount) * size;
            map.source = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT;
            map.sourceData.pushIndex.pushOffset      = layout.heap_push_offset;
            map.sourceData.pushIndex.heapIndexStride = 1;
            map.sourceData.pushIndex.heapArrayStride = size;
        }
    }
    return mappings;
}

Array<VkDescriptorSetAndBindingMappingEXT> VulkanPipelineState::InitPipelineLayout() {
    const auto& caps = device->GetDescriptorCapabilities();
    descriptor_mode = device->GetDescriptorMode();
    if (descriptor_mode == VulkanDescriptorMode::Heap) {
        // Heap push data contains only the UBO address/offset and table bases.
        // Robust buffer access needs a descriptor carrying the range.
        const bool robust = device->GetCoreFeatures().GetCore10Features().robustBufferAccess;
        uint32 bytes = 0;
        for (auto& [set, layout] : set_layouts) {
            if (layout.reflection.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER)
                continue;
            layout.heap_push_offset = bytes;
            bytes += set == 0 && !robust ? sizeof(uint64) : sizeof(uint32);
        }
        if (bytes <= caps.max_push_data) {
            heap_push_size = bytes;
            if (parameter_size && robust) {
                auto& heap = device->GetGlobalDescriptorHeap();
                resource_descriptor_size = Moer::AlignUp<uint64>(
                    heap.GetDescriptorSize(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER), heap.GetStorageAlignment()
                );
            }
            return BuildHeapMappings();
        }
        descriptor_mode = VulkanDescriptorMode::Sets;
    }

    use_push_descriptor = UseVulkanPushDescriptor(descriptor_mode, caps, parameter_size);
    CreateDescriptorSetLayouts();
    CreatePipelineLayout();
    return {};
}

} // namespace Moer::Render
