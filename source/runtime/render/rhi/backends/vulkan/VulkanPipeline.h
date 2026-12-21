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

struct VulkanBindingInfo {
    VkDescriptorSetLayoutBinding reflection{};
    // For stage sets, an absent argument denotes the shared parameter UBO.
    // Table sets are bound as a whole and never read individual arguments.
    std::optional<uint32> argument;

    // Descriptor heap mapping. Both offsets are in bytes.
    uint32                push_data_offset = 0; // Position of the base, index or address in push data.
    std::optional<uint32> descriptor_offset;    // Relative to the shared per-draw descriptor allocation.
};

struct VulkanSetLayout {
    Array<VulkanBindingInfo>    bindings; // Only live bindings, sorted by binding number.
    Array<VkDescriptorPoolSize> pool_sizes; // Per allocation, only for transient native sets.
    uint32                      bindless_argument_count = 0;
    uint64                      table_page_bytes        = 0;

    const VkDescriptorSetLayoutBinding& TableBinding() const {
        assert(bindings.size() == 1 && bindings.front().reflection.binding == 0);
        return bindings.front().reflection;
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

    bool UsesPushDescriptor() const {
        return use_push_descriptor;
    }

    const Map<uint32, VulkanSetLayout>& GetSetLayouts() const {
        return set_layouts;
    }

    std::span<const IndexedShaderArgument> GetResourceIndices() const {
        return resource_indices;
    }

    uint32 GetParameterSize() const {
        return parameter_size;
    }

    uint32 GetConstantSize() const {
        return constant_size;
    }

    uint64 GetResourceDescriptorSize() const {
        return resource_descriptor_size;
    }

    uint32 GetHeapPushSize() const {
        return heap_push_size;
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
    Array<VkDescriptorSetAndBindingMappingEXT> InitPipelineLayout();
    void CreatePipelineLayout();
    void CreateDescriptorSetLayouts();
    Array<VkDescriptorSetAndBindingMappingEXT> BuildHeapMappings();

    // Bind lower sets first so rebinding them cannot disturb higher sets.
    Map<uint32, VulkanSetLayout>        set_layouts;
    Array<IndexedShaderArgument>        resource_indices;
    uint32                              parameter_size = 0;
    uint32                              constant_size  = 0;
    VulkanDescriptorMode                descriptor_mode = VulkanDescriptorMode::Sets;
    bool                                use_push_descriptor      = false;
    uint64                              resource_descriptor_size = 0;
    uint32                              heap_push_size           = 0;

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