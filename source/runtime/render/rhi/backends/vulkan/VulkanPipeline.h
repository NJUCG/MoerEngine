#pragma once

#include "VulkanCommon.h"
#include "VulkanDescriptorMode.h"
#include "VulkanPipelineArgument.h"
#include "misc/Types.h"
#include "rhi/RHIResource.h"
#include "rhi/ShaderResourceIndex.h"

#include <cassert>
#include <optional>
#include <span>

namespace Moer::Render {

class VulkanDevice;
struct VulkanPipelineReflection;

inline constexpr uint32 descriptor_page_capacity = 256;

enum class VulkanSetKind : uint8 {
    Ordinary,
    PushDescriptor,
    Indexed
};

struct VulkanBindingInfo {
    VkDescriptorSetLayoutBinding reflection{};

    // Ordinary and push sets read either a C++ argument or a generated UBO.
    // Indexed sets bind the whole table and never look up a single argument.
    enum class Source : uint8 {
        Argument,
        IndexBlock
    };
    Source source       = Source::Argument;
    uint32 source_index = 0;

    uint64                set_byte_offset = 0; // Within the set or indexed table page.
    std::optional<uint32> heap_value_push_offset; // Push data slot for a buffer address or sampler index.

    bool Active(uint64 mask) const {
        return reflection.descriptorCount &&
               (source == Source::IndexBlock || (mask & (uint64(1) << source_index)));
    }
};

struct VulkanSetLayout {
    VulkanSetKind            kind = VulkanSetKind::Ordinary;
    Array<VulkanBindingInfo> bindings; // Sorted by shader binding number, without gaps in storage.

    // Ordinary sets start here within the current draw or dispatch allocation.
    uint64 draw_byte_offset = 0;

    // Heap mode pushes the set base separately from individual binding values.
    uint32 heap_base_push_offset = 0;

    // Indexed sets use a shared table or a page reserved for this submission.
    uint32 indexed_argument_count = 0;
    uint64 table_page_bytes       = 0;

    const VulkanBindingInfo& IndexedBinding() const {
        assert(kind == VulkanSetKind::Indexed && bindings.size() == 1 && bindings.front().reflection.binding == 0);
        return bindings.front();
    }
};

class VulkanPipelineState : public PipelineState {
    enum EType {
        GFX,
        Compute,
        RT
    };

public:
    // Native pipeline lifetime.
    VulkanPipelineState(VulkanDevice* _device, EType _type = EType::GFX, uint64 active_argument_bits = 0) :
        PipelineState(active_argument_bits),
        device(_device),
        pipeline(VK_NULL_HANDLE),
        pipeline_layout(VK_NULL_HANDLE),
        type(_type) {};
    virtual ~VulkanPipelineState();

protected:
    void Destroy() override;

public:
    // Shared by all command recordings once pipeline creation completes.
    VkPipeline GetHandle() const {
        return pipeline;
    }

    VkPipelineLayout GetPipelineLayout() const {
        return pipeline_layout;
    }

    VulkanDescriptorMode GetDescriptorMode() const {
        return descriptor_mode;
    }

    const Map<uint32, VulkanSetLayout>& GetSetLayouts() const {
        return set_layouts;
    }

    const Array<Array<IndexedShaderArgument>>& GetIndexBlocks() const {
        return index_blocks;
    }

    uint64 GetResourceDescriptorSize() const {
        return resource_descriptor_size;
    }

    uint32 GetHeapPushSize() const {
        return heap_push_size;
    }

    const VkPushConstantsInfoKHR& GetPushConstantsInfo() const {
        return push_constants_info;
    }

    const std::optional<VkDescriptorBufferBindingInfoEXT>& GetDescriptorBuffer() const {
        return descriptor_buffer;
    }

    VkDescriptorSetLayout GetDescriptorSetLayout(uint32 set) const {
        return descriptor_set_layouts.at(set);
    }

    bool UsesStencilAttachment() const {
        return b_uses_stencil_attachment;
    }

    uint32 GetViewMask() const {
        return view_mask;
    }

    // Shader argument metadata shared by recording and state validation.
    const VulkanArgumentInfo& GetArgumentInfo(uint32 argument_index) const {
        return argument_infos[argument_index];
    }

    std::span<const VulkanArgumentInfo> GetArgumentInfos() const {
        return argument_infos;
    }

    VkPipelineBindPoint GetPipelineBindPoint() const {
        switch (type) {
            case GFX:
                return VK_PIPELINE_BIND_POINT_GRAPHICS;
            case Compute:
                return VK_PIPELINE_BIND_POINT_COMPUTE;
            case RT:
                return VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR;
            default:
                return VK_PIPELINE_BIND_POINT_GRAPHICS;
        }
    }

private:
    friend VulkanDevice;

    // Heap mappings are needed only while creating the native pipeline.
    Array<VkDescriptorSetAndBindingMappingEXT> InitFromReflection(VulkanPipelineReflection&& reflection);
    Array<VkDescriptorSetAndBindingMappingEXT> InitPipelineLayout(
        const VkPushConstantRange& push_constant_range,
        uint32                     user_constant_byte_size
    );
    void                                       CreatePipelineLayout(const VkPushConstantRange& push_constant_range);
    void                                       CreateDescriptorSetLayouts();
    Array<VkDescriptorSetAndBindingMappingEXT> BuildHeapMappings();

    // Bind lower sets first so rebinding them cannot disturb higher sets.
    Map<uint32, VulkanSetLayout>                    set_layouts;
    Array<Array<IndexedShaderArgument>>             index_blocks;
    VulkanDescriptorMode                            descriptor_mode          = VulkanDescriptorMode::Sets;
    uint64                                          resource_descriptor_size = 0;
    uint32                                          heap_push_size           = 0;
    VkPushConstantsInfoKHR                          push_constants_info{};
    std::optional<VkDescriptorBufferBindingInfoEXT> descriptor_buffer;

    // Owned native objects and reflection data; device outlives the pipeline.
    VulkanDevice*                device;
    Array<VulkanArgumentInfo>    argument_infos;
    VkPipeline                   pipeline;
    VkPipelineLayout             pipeline_layout;
    Array<VkDescriptorSetLayout> descriptor_set_layouts;
    EType                        type;
    bool                         b_uses_stencil_attachment = false;
    uint32                       view_mask                 = 0;
};

} // namespace Moer::Render
