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
    Array<VkDescriptorSetLayoutBinding> bindings;
    for (uint32 set = 0; set <= last_set; ++set) {
        auto&       handle = descriptor_set_layouts[set];
        const auto  it     = set_layouts.find(set);
        auto*       layout = it == set_layouts.end() ? nullptr : &it->second;
        if (layout && IsBindlessSet(set)) {
            const auto& table = layout->TableBinding();
            handle            = VulkanBindlessTables::CreateLayout(
                device->GetDevice(), table.descriptorType, table.descriptorCount
            );
        } else {
            VkDescriptorSetLayoutCreateInfo create{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            if (layout) {
                if (set == 0 && use_push_descriptor)
                    create.flags |= VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
                bindings.clear();
                for (const auto& binding : layout->bindings) {
                    const auto& info = binding.reflection;
                    bindings.push_back(info);
                    if (set == 0 && use_push_descriptor)
                        continue;
                    auto& sizes = layout->pool_sizes;
                    const auto found = std::ranges::find(sizes, info.descriptorType, &VkDescriptorPoolSize::type);
                    if (found == sizes.end())
                        sizes.push_back({info.descriptorType, info.descriptorCount});
                    else
                        found->descriptorCount += info.descriptorCount;
                }
                create.bindingCount = static_cast<uint32>(bindings.size());
                create.pBindings    = bindings.data();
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
    const bool robust = device->GetCoreFeatures().GetCore10Features().robustBufferAccess;
    const auto reserve = [&](uint32 size) {
        const auto offset = Moer::AlignUp(heap_push_size, size);
        heap_push_size = offset + size;
        return offset;
    };
    // All ordinary resource descriptors share one allocation base. Each table
    // has its own base, and all stages can share the parameter buffer address.
    std::optional<uint32> allocation_base, parameter_address;
    for (auto& [set, layout] : set_layouts) {
        for (auto& binding : layout.bindings) {
            const auto& reflection = binding.reflection;
            const auto type = reflection.descriptorType;
            const auto size = storage.GetDescriptorSize(type);
            auto& map = mappings.emplace_back();
            map.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_AND_BINDING_MAPPING_EXT;
            map.descriptorSet = set;
            map.firstBinding  = reflection.binding;
            map.bindingCount  = 1;
            map.resourceMask  = VK_SPIRV_RESOURCE_TYPE_ALL_EXT;
            if (set == VulkanBindlessTables::samplers) {
                map.source = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_CONSTANT_OFFSET_EXT;
                map.sourceData.constantOffset.heapArrayStride = size;
                continue;
            }
            if (!IsBindlessSet(set) && !binding.argument && !robust) {
                if (!parameter_address)
                    parameter_address = reserve(sizeof(uint64));
                binding.push_data_offset = *parameter_address;
                map.source = VK_DESCRIPTOR_MAPPING_SOURCE_PUSH_ADDRESS_EXT;
                map.sourceData.pushAddressOffset = binding.push_data_offset;
                continue;
            }

            map.source = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT;
            auto& index = map.sourceData.pushIndex;
            index.heapArrayStride = size;
            index.heapIndexStride = 1;
            if (IsBindlessSet(set)) {
                binding.push_data_offset = reserve(sizeof(uint32));
                if (IsPagedBindlessSet(set))
                    layout.table_page_bytes = uint64(reflection.descriptorCount) * size;
            } else if (type == VK_DESCRIPTOR_TYPE_SAMPLER) {
                binding.push_data_offset = reserve(sizeof(uint32));
                index.heapIndexStride = size;
            } else {
                if (!allocation_base)
                    allocation_base = reserve(sizeof(uint32));
                binding.push_data_offset = *allocation_base;
                binding.descriptor_offset = static_cast<uint32>(resource_descriptor_size);
                index.heapOffset = *binding.descriptor_offset;
                resource_descriptor_size += Moer::AlignUp<uint64>(
                    uint64(reflection.descriptorCount) * size, storage.GetStorageAlignment()
                );
            }
            index.pushOffset = binding.push_data_offset;
        }
    }
    return mappings;
}

Array<VkDescriptorSetAndBindingMappingEXT> VulkanPipelineState::InitPipelineLayout() {
    const auto& caps = device->GetDescriptorCapabilities();
    descriptor_mode = device->GetDescriptorMode();
    if (descriptor_mode == VulkanDescriptorMode::Heap) {
        auto mappings = BuildHeapMappings();
        if (heap_push_size <= caps.max_push_data)
            return mappings;
        descriptor_mode = VulkanDescriptorMode::Sets;
        heap_push_size = 0;
        resource_descriptor_size = 0;
    }

    // The shared parameter UBO can be pushed only if it occupies set 0 alone.
    const auto zero = set_layouts.find(0);
    use_push_descriptor = zero != set_layouts.end() && zero->second.bindings.size() == 1 &&
                          !zero->second.bindings.front().argument &&
                          UseVulkanPushDescriptor(descriptor_mode, caps, parameter_size);
    CreateDescriptorSetLayouts();
    CreatePipelineLayout();
    return {};
}

} // namespace Moer::Render
