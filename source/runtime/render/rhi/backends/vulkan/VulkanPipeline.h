#pragma once

#include "VulkanCommon.h"
#include "VulkanDescriptorMode.h"
#include "VulkanPipelineArgument.h"
#include "misc/Types.h"
#include "rhi/RHIResource.h"
#include "rhi/ShaderResourceIndex.h"

#include <optional>
#include <span>
#include <variant>

namespace Moer::Render {

class VulkanDevice;

// Physical slots 0..63 address logical C++ arguments. Generated uniform
// blocks follow them and are never part of the logical active-argument mask.
inline constexpr uint32 first_index_block = 64;
inline constexpr uint32 automatic_table_argument = UINT32_MAX;
inline constexpr uint32 automatic_table_capacity = 256;

struct VulkanDescriptorBindingInfo {
    VkDescriptorSetLayoutBinding vk_binding{};
    uint32                       argument_index = 0;
};
struct VulkanDescriptorSetLayoutCreateInfo {
    UnorderedMap<uint32, VulkanDescriptorBindingInfo> bindings{};
    bool                                            is_bindless = false;
};

struct VulkanResourceBinding {
    uint32           binding_index;
    uint32           argument_index;
    VkDescriptorType descriptor_type;
    uint32           descriptor_count;
    uint64           byte_offset      = 0;          // Binding offset relative to the set start.
    uint32           heap_push_offset = UINT32_MAX; // Scalar buffer address or immutable sampler index.

    bool Active(uint64 mask) const {
        return descriptor_count && (argument_index >= first_index_block || (mask & (uint64(1) << argument_index)));
    }
};
struct VulkanResourceSetBindings {
    Array<VulkanResourceBinding> bindings;
    uint64                       allocation_size = 0; // Includes alignment and extra padding.
};

template<VkDescriptorType DescriptorType>
struct VulkanBindlessBinding {
    static_assert(
        DescriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
            DescriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
            DescriptorType == VK_DESCRIPTOR_TYPE_SAMPLER ||
            DescriptorType == VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
        "Unsupported bindless descriptor type"
    );
    static constexpr VkDescriptorType descriptor_type = DescriptorType;

    uint32 argument_index;   // Index in ArrayArguments.
    uint32 descriptor_count; // Number of descriptors in this array binding.
};
using VulkanBindlessBufferBinding  = VulkanBindlessBinding<VK_DESCRIPTOR_TYPE_STORAGE_BUFFER>;
using VulkanBindlessImageBinding   = VulkanBindlessBinding<VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE>;
using VulkanBindlessSamplerBinding = VulkanBindlessBinding<VK_DESCRIPTOR_TYPE_SAMPLER>;

using VulkanSetResourceBindings = std::variant<
    VulkanResourceSetBindings,
    VulkanBindlessBufferBinding,
    VulkanBindlessImageBinding,
    VulkanBindlessSamplerBinding,
    VulkanBindlessBinding<VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR>>;

struct VulkanDescriptorSetBinding {
    uint32 buffer_index     = 0;
    bool push             = false;
    uint32 heap_push_offset = 0;
    // Ordinary sets: relative to the draw's resource allocation.
    // Bindless sets: absolute offset in the bound descriptor buffer.
    uint64                    byte_offset = 0;
    VulkanSetResourceBindings resource_bindings;
    // Generated arrays are backed by the submission, not a user BindlessArray.
    VkDescriptorType automatic_type = VK_DESCRIPTOR_TYPE_MAX_ENUM;
    uint64 table_size = 0;
    uint64 table_binding_offset = 0;
    uint32 indexed_argument_count = 0;

    bool IsAutomatic() const {
        return automatic_type != VK_DESCRIPTOR_TYPE_MAX_ENUM;
    }
};

struct VulkanBindlessIndexAddressBinding {
    uint32 argument_index;
    uint32 byte_offset;
};

struct VulkanPipelineBindingTemplate {
    // Ordinary resources, bindless buffers, and bindless images/samplers.
    static constexpr size_t descriptor_buffer_capacity = 3;

    VulkanDescriptorMode                          mode = VulkanDescriptorMode::Sets;
    Array<VkDescriptorSetAndBindingMappingEXT>    heap_mappings;
    VkShaderDescriptorSetAndBindingMappingInfoEXT heap_mapping_info{
        VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT
    };
    uint32 heap_push_size = 0;
    // Ascending order prevents lower-set rebinding from disturbing sets just bound above it.
    Map<uint32, VulkanDescriptorSetBinding> set_bindings;
    // Native upload metadata for user bytes; stage visibility covers the whole block.
    VkPushConstantsInfoKHR push_constants_info{};
    // The user upload excludes this backend-owned 64-bit address.
    std::optional<VulkanBindlessIndexAddressBinding> bindless_index_address;
    uint64                                           resource_descriptor_allocation_size = 0;
    Array<Array<IndexedShaderArgument>> index_blocks;
    // Shared immutable metadata; bindless addresses are resolved per recording.
    Array<VkDescriptorBufferBindingInfoEXT> descriptor_buffers;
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
    // Immutable native handles and rendering compatibility.
    inline VkPipeline GetHandle() const {
        return pipeline;
    }

    inline const VkPipelineLayout GetPipelineLayout() const {
        return pipeline_layout;
    }

    VulkanDescriptorMode GetDescriptorMode() const {
        return binding_template->mode;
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

    // Build the native layout and its immutable recording template.
    void InitPipelineLayout(
        UnorderedMap<uint32, VulkanDescriptorSetLayoutCreateInfo>&& set_layout_infos,
        std::optional<VkPushConstantRange>                          push_constant_range,
        uint32                                                      user_constant_byte_size,
        std::optional<VulkanBindlessIndexAddressBinding>            bindless_index_address
    );

    // Shared by all recordings that use this pipeline.
    UniquePtr<VulkanPipelineBindingTemplate> binding_template;

private:
    // Layout construction helpers; temporary create data remains call-local.
    UniquePtr<VulkanPipelineBindingTemplate> BuildPipelineBindingTemplate(
        const UnorderedMap<uint32, VulkanDescriptorSetLayoutCreateInfo>& set_layout_infos,
        const std::optional<VkPushConstantRange>&                        push_constant_range
    );
    void CreatePipelineLayout(const std::optional<VkPushConstantRange>& push_constant_range);

protected:
    friend VulkanDevice;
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
