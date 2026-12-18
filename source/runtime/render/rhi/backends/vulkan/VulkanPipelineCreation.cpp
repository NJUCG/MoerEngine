#include "VulkanBindlessTables.h"
#include "VulkanDevice.h"
#include "VulkanEnumTranslator.h"
#include "VulkanMacroUtils.h"
#include "VulkanPipeline.h"
#include "VulkanVertexFormat.h"
#include "misc/RAII.h"
#include "misc/Types.h"
#include "rhi/RHIMultiview.h"
#include "rhi/ShaderConstantLayout.h"
#include "rhi/ShaderStageUtils.h"

#include <algorithm>
#include <array>
#include <stdexcept>

namespace Moer::Render {

bool VulkanDevice::SupportsAutomaticBindless(IndexedResourceKind kind) const {
    const auto& limits = GetCoreProperties().core_1_0.limits;
    const auto& props  = GetCoreProperties().core_1_2;
    const auto& core   = GetCoreFeatures().GetCore10Features();
    const auto& ext    = GetCoreFeatures().GetCore12Features();
    const auto  info   = ResourceInfo(kind);
    if (limits.maxBoundDescriptorSets <= info.set)
        return false;
    const auto fits = [](uint32 stage, uint32 set, uint32 update_stage, uint32 update_set) {
        return std::min({stage, set, update_stage, update_set}) >= descriptor_page_capacity;
    };
    switch (info.descriptor) {
        case VDT_ACCELERATION_STRUCTURE: {
            const auto& as = GetOptionalProperties().acceleration_structure_properties;
            return fits(as.maxPerStageDescriptorAccelerationStructures, as.maxDescriptorSetAccelerationStructures,
                        as.maxPerStageDescriptorUpdateAfterBindAccelerationStructures,
                        as.maxDescriptorSetUpdateAfterBindAccelerationStructures);
        }
        case VDT_UNIFORM_BUFFER:
            return core.shaderUniformBufferArrayDynamicIndexing &&
                   fits(limits.maxPerStageDescriptorUniformBuffers, limits.maxDescriptorSetUniformBuffers,
                        props.maxPerStageDescriptorUpdateAfterBindUniformBuffers, props.maxDescriptorSetUpdateAfterBindUniformBuffers);
        case VDT_STORAGE_IMAGE:
        case VDT_STORAGE_TEXEL_BUFFER:
            if (info.descriptor == VDT_STORAGE_TEXEL_BUFFER &&
                (!ext.shaderStorageTexelBufferArrayDynamicIndexing || !ext.descriptorBindingStorageTexelBufferUpdateAfterBind))
                return false;
            return core.shaderStorageImageArrayDynamicIndexing &&
                   fits(limits.maxPerStageDescriptorStorageImages, limits.maxDescriptorSetStorageImages,
                        props.maxPerStageDescriptorUpdateAfterBindStorageImages, props.maxDescriptorSetUpdateAfterBindStorageImages);
        case VDT_UNIFORM_TEXEL_BUFFER:
            return ext.shaderUniformTexelBufferArrayDynamicIndexing && ext.descriptorBindingUniformTexelBufferUpdateAfterBind &&
                   fits(limits.maxPerStageDescriptorSampledImages, limits.maxDescriptorSetSampledImages,
                        props.maxPerStageDescriptorUpdateAfterBindSampledImages, props.maxDescriptorSetUpdateAfterBindSampledImages);
        default:
            return true;
    }
}

struct VulkanPipelineReflection {
    Map<uint32, VulkanSetLayout>        set_layouts;
    uint32                              constant_size  = 0;
    uint32                              parameter_size = 0;
    Array<IndexedShaderArgument>        resource_indices;
    Array<VulkanArgumentInfo>           argument_infos;
    uint64                              active_argument_bits = 0;
};

Array<VkDescriptorSetAndBindingMappingEXT> VulkanPipelineState::InitFromReflection(VulkanPipelineReflection&& reflection) {
    argument_infos = std::move(reflection.argument_infos);
    set_layouts    = std::move(reflection.set_layouts);
    resource_indices = std::move(reflection.resource_indices);
    parameter_size   = reflection.parameter_size;
    constant_size    = reflection.constant_size;
    return InitPipelineLayout();
}

namespace {

VkDescriptorType METoVkDescriptorType(uint32 _desc_type) {
    EVulkanDescriptorType desc_type = EVulkanDescriptorType(_desc_type);
    switch (desc_type) {
        case VDT_UNIFORM_BUFFER:
            return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        case VDT_STORAGE_BUFFER:
            return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        case VDT_UNIFORM_TEXEL_BUFFER:
            return VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
        case VDT_STORAGE_TEXEL_BUFFER:
            return VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
        case VDT_SAMPLER:
            return VK_DESCRIPTOR_TYPE_SAMPLER;
        case VDT_SAMPLED_IMAGE:
            return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        case VDT_STORAGE_IMAGE:
            return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        case VDT_INPUT_ATTACHMENT:
            return VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
        case VDT_ACCELERATION_STRUCTURE:
            return VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
        default:
            throw std::invalid_argument("Invalid Vulkan descriptor type");
    }
}

VkPipelineStageFlags2 ToVulkanPipelineStageFlags(VkShaderStageFlagBits shader_stage) {
    switch (shader_stage) {

        case VK_SHADER_STAGE_VERTEX_BIT:
            return VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT;
        case VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT:
            return VK_PIPELINE_STAGE_2_TESSELLATION_CONTROL_SHADER_BIT;
        case VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT:
            return VK_PIPELINE_STAGE_2_TESSELLATION_EVALUATION_SHADER_BIT;
        case VK_SHADER_STAGE_GEOMETRY_BIT:
            return VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT;
        case VK_SHADER_STAGE_FRAGMENT_BIT:
            return VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        case VK_SHADER_STAGE_COMPUTE_BIT:
            return VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        case VK_SHADER_STAGE_ALL_GRAPHICS:
            return VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT;
        case VK_SHADER_STAGE_ALL:
            return VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        case VK_SHADER_STAGE_RAYGEN_BIT_KHR:
            return VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR;
        case VK_SHADER_STAGE_ANY_HIT_BIT_KHR:
            return VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR;
        case VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR:
            return VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR;
        case VK_SHADER_STAGE_MISS_BIT_KHR:
            return VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR;
        case VK_SHADER_STAGE_INTERSECTION_BIT_KHR:
            return VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR;
        case VK_SHADER_STAGE_CALLABLE_BIT_KHR:
            return VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR;
        case VK_SHADER_STAGE_TASK_BIT_EXT:
            return VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_NV;
        case VK_SHADER_STAGE_MESH_BIT_EXT:
            return VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_NV;
        default:
            assert(false && "Invalid Shader Stage.");
    }
    return VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
}

void MarkShaderArgumentActive(
    uint32                    argument_index,
    bool                      is_active,
    VulkanPipelineReflection& out_reflection
) {
    if (is_active) {
        out_reflection.active_argument_bits |= uint64(1) << argument_index;
    }
}

void MergeDescriptorBinding(
    uint32                              set,
    const VkDescriptorSetLayoutBinding& incoming,
    VulkanPipelineReflection&           out_reflection,
    std::optional<uint32>               argument = std::nullopt
) {
    auto& bindings = out_reflection.set_layouts[set].bindings;
    const auto it = std::ranges::lower_bound(bindings, incoming.binding, {}, [](const VulkanBindingInfo& entry) {
        return entry.reflection.binding;
    });
    if (it == bindings.end() || it->reflection.binding != incoming.binding) {
        bindings.insert(it, VulkanBindingInfo{incoming, argument});
        return;
    }
    auto& binding = it->reflection;
    if (it->argument != argument || binding.descriptorType != incoming.descriptorType ||
        binding.descriptorCount != incoming.descriptorCount)
        throw std::invalid_argument("Conflicting Vulkan descriptors at set " + std::to_string(set) +
                                    ", binding " + std::to_string(incoming.binding));
    binding.stageFlags |= incoming.stageFlags;
}

void MergeBindlessTable(
    uint32                    set,
    VkDescriptorType          type,
    VkShaderStageFlagBits     stage,
    VulkanPipelineReflection& out_reflection
) {
    if (!IsBindlessSet(set))
        throw std::invalid_argument("Unexpected Vulkan bindless table set " + std::to_string(set));
    const uint32 count = set == VulkanBindlessTables::samplers ? VulkanDevice::bindless_sampler_count :
                         IsPagedBindlessSet(set) ? descriptor_page_capacity : VulkanBindlessTables::capacity;
    const VkDescriptorSetLayoutBinding table{
        .binding         = 0,
        .descriptorType  = type,
        .descriptorCount = count,
        .stageFlags      = static_cast<VkShaderStageFlags>(stage)
    };
    MergeDescriptorBinding(set, table, out_reflection);
}

void AccumulateExplicitBindlessBindings(
    const ReflectParamInfo::BindlessArray& resources,
    uint32                                 argument_index,
    VkShaderStageFlagBits                  shader_stage,
    VulkanPipelineReflection&              out_reflection
) {
    out_reflection.argument_infos[argument_index].stages |= ToVulkanPipelineStageFlags(shader_stage);
    const auto add = [&](const auto& table, uint32 set, VkDescriptorType type) {
        if (!table)
            return;
        if (table->set != set || table->binding != 0)
            throw std::invalid_argument("Unexpected Vulkan bindless table location");
        MergeBindlessTable(set, type, shader_stage, out_reflection);
        MarkShaderArgumentActive(argument_index, table->custom_flag.active, out_reflection);
    };
    add(resources.buffer, VulkanBindlessTables::buffers, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    add(resources.image, VulkanBindlessTables::images, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
    add(resources.sampler, VulkanBindlessTables::samplers, VK_DESCRIPTOR_TYPE_SAMPLER);
}

void AccumulateResourceIndices(
    const ShaderParametersInfoMap&        parameters,
    std::span<const PipelineArgumentInfo> arguments,
    const PackedParameterLayout&          layout,
    VkShaderStageFlagBits                 stage,
    VulkanPipelineReflection&             out_reflection
) {
    for (const auto& index : ResolveResourceIndices(parameters, arguments, &layout)) {
        const auto resource = ResourceInfo(index.kind);
        MergeBindlessTable(resource.set, METoVkDescriptorType(resource.descriptor), stage, out_reflection);
        auto& indices = out_reflection.resource_indices;
        const auto existing = std::ranges::find(indices, index.argument, &IndexedShaderArgument::argument);
        if (existing == indices.end()) {
            indices.push_back(index);
            out_reflection.set_layouts.at(resource.set).bindless_argument_count += index.count;
            out_reflection.parameter_size = std::max(out_reflection.parameter_size, index.byte_offset + 4u * index.count);
        } else if (existing->kind != index.kind || existing->layout != index.layout) {
            throw std::invalid_argument("Incompatible bindless resource types across stages: " +
                                        std::string(arguments[index.argument].name));
        }
        auto& usage         = out_reflection.argument_infos[index.argument];
        usage.resource_type = resource.access;
        usage.texel_format = index.layout.format;
        if (resource.argument == SDA_Texture)
            usage.image_sampling = resource.access == SRT_UAV ? VulkanImageSampling::Storage : VulkanImageSampling::Sampled;
        usage.stages |= ToVulkanPipelineStageFlags(stage);
        MarkShaderArgumentActive(index.argument, true, out_reflection);
    }
}

void AccumulateOrdinaryResource(
    const ReflectParamInfo::Resource&     resource,
    std::string_view                      name,
    std::span<const PipelineArgumentInfo> arguments,
    VkShaderStageFlagBits                 stage,
    VulkanPipelineReflection&             out
) {
    const auto found = std::ranges::find(arguments, name, &PipelineArgumentInfo::name);
    const auto type = METoVkDescriptorType(resource.desc_type);
    const auto expected = type == VK_DESCRIPTOR_TYPE_SAMPLER ? SDA_Sampler :
                          type == VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR ? SDA_TLAS :
                          type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ?
                              SDA_Texture : SDA_Buffer;
    if (found == arguments.end() || found->cpp_info.type != expected || !found->cpp_info.array_size)
        throw std::invalid_argument("Missing or incompatible Vulkan shader argument: " + std::string(name));
    // A runtime-sized array has a reflected count of zero and uses the C++ capacity.
    if (resource.count && resource.count != found->cpp_info.array_size)
        throw std::invalid_argument("Vulkan descriptor array size mismatch: " + std::string(name));

    const auto argument = static_cast<uint32>(found - arguments.begin());
    const VkDescriptorSetLayoutBinding binding{
        resource.binding, type, found->cpp_info.array_size, static_cast<VkShaderStageFlags>(stage), nullptr
    };
    MergeDescriptorBinding(resource.set, binding, out, argument);
    auto& usage = out.argument_infos[argument];
    const auto access = static_cast<EShaderResourceType>(resource.resource_type);
    const auto sampling = static_cast<VulkanImageSampling>(resource.sampled);
    const auto format = type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER ?
                            resource.format : PF_UNDEFINED;
    if (usage.stages && (usage.resource_type != access || usage.image_sampling != sampling || usage.texel_format != format))
        throw std::invalid_argument("Incompatible Vulkan resource usage across stages: " + std::string(name));
    usage.resource_type = access;
    usage.image_sampling = sampling;
    usage.texel_format = format;
    usage.stages |= ToVulkanPipelineStageFlags(stage);
    MarkShaderArgumentActive(argument, true, out);
}

void AccumulateShaderPipelineBindings(
    const SingleShaderInfo&               shader,
    std::span<const PipelineArgumentInfo> arguments,
    VkShaderStageFlagBits                 shader_stage,
    ShaderBindingMode                     mode,
    VulkanPipelineReflection&             out_reflection
) {
    const auto& parameters = *shader.shader_param_map;
    const auto& reflection_map = parameters.reflect_map;
    const bool ordinary = mode == ShaderBindingMode::Ordinary;
    if (ordinary && !parameters.resource_indices.empty())
        throw std::invalid_argument("Indexed shader supplied to an ordinary Vulkan device");

    bool has_parameters = false;
    for (const auto& [name, entry] : reflection_map) {
        const auto* resource = entry.GetSpirvReflection().TryGetResource();
        if (!resource || !resource->custom_flag.active)
            continue;
        if (ordinary && resource->set != VulkanStageSet(shader.shader_type))
            throw std::invalid_argument("Unexpected ordinary Vulkan stage set for " + name);
        if (name == ShaderParametersInfoMap::packed_block_name) {
            if (resource->desc_type != VDT_UNIFORM_BUFFER ||
                (!ordinary && (resource->set != 0 || resource->binding != 0)))
                throw std::invalid_argument("Unexpected Vulkan parameter UBO binding");
            has_parameters = true;
            MergeDescriptorBinding(
                resource->set,
                {resource->binding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, static_cast<VkShaderStageFlags>(shader_stage), nullptr},
                out_reflection
            );
        } else if (ordinary) {
            AccumulateOrdinaryResource(*resource, name, arguments, shader_stage, out_reflection);
        } else {
            throw std::invalid_argument("Vulkan pipeline requires a bindless resource: " + name);
        }
    }
    if (!has_parameters && !parameters.resource_indices.empty())
        throw std::invalid_argument("Missing Vulkan parameter UBO");
    for (uint32 argument_index = 0; argument_index < arguments.size(); ++argument_index) {
        const auto& argument = arguments[argument_index];
        if (argument.cpp_info.type != SDA_Constant && argument.cpp_info.type != SDA_BindlessArray)
            continue;
        const auto  reflection_name =
            argument.cpp_info.type == SDA_BindlessArray ? ReflectParamInfo::bdls_name : argument.name;
        const auto found = reflection_map.find(std::string(reflection_name));
        if (found == reflection_map.end()) {
            continue;
        }

        const auto& reflection = found->second.GetSpirvReflection();
        if (argument.cpp_info.type == SDA_BindlessArray) {
            AccumulateExplicitBindlessBindings(
                reflection.Get<ReflectParamInfo::BindlessArray>(argument.name, "BindlessArray"),
                argument_index, shader_stage, out_reflection
            );
        } else {
            const auto& constant = reflection.Get<ReflectParamInfo::Constant>(argument.name, "Constant");
            if (constant.custom_flag.active && !has_parameters)
                throw std::invalid_argument("Vulkan user constants require the packed parameter UBO");
            MarkShaderArgumentActive(argument_index, constant.custom_flag.active, out_reflection);
        }
    }
}

VulkanPipelineReflection ReflectPipeline(
    std::span<const SingleShaderInfo* const> shaders,
    const PipelineShaderInfo&                shader_info,
    ShaderBindingMode                        mode,
    uint32                                   max_uniform_range
) {
    VulkanPipelineReflection reflection_info;
    const auto arguments = shader_info.argument_metadata.GetArguments();
    if (arguments.size() > 64)
        throw std::invalid_argument("Vulkan pipelines support at most 64 logical arguments in the active mask");
    std::optional<PackedParameterLayout> layout;
    if (mode == ShaderBindingMode::AutomaticBindless)
        layout.emplace(shader_info.argument_metadata);
    reflection_info.constant_size = ValidatePipelineConstants(shader_info, max_uniform_range);
    reflection_info.parameter_size = reflection_info.constant_size;
    reflection_info.argument_infos.resize(arguments.size());
    for (const auto* shader : shaders) {
        const auto shader_stage = static_cast<VkShaderStageFlagBits>(
            VulkanEnumTranslator::METoVKShaderStageFlags(shader->shader_type)
        );
        AccumulateShaderPipelineBindings(*shader, arguments, shader_stage, mode, reflection_info);
        if (layout)
            AccumulateResourceIndices(*shader->shader_param_map, arguments, *layout, shader_stage, reflection_info);
    }
    reflection_info.parameter_size = (reflection_info.parameter_size + 15u) & ~15u;
    if (reflection_info.parameter_size > max_uniform_range)
        throw std::invalid_argument("Packed Vulkan parameters exceed maxUniformBufferRange");
    for (const auto& [set, table] : reflection_info.set_layouts)
        if (IsPagedBindlessSet(set) && table.bindless_argument_count > descriptor_page_capacity)
            throw std::invalid_argument("Vulkan pipeline exceeds bindless table capacity at set " + std::to_string(set));
    return reflection_info;
}

Array<VkPipelineShaderStageCreateInfo>
CreateVulkanShaderStages(VkDevice device, std::span<const SingleShaderInfo* const> shaders) {
    Array<VkPipelineShaderStageCreateInfo> stages;
    stages.reserve(shaders.size());
    try {
        for (const auto* shader : shaders) {
            VkShaderModuleCreateInfo module_info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            module_info.codeSize = shader->shader_data.size();
            module_info.pCode    = reinterpret_cast<const uint32*>(shader->shader_data.data());
            VkShaderModule module;
            VK_CHECK_RESULT(vkCreateShaderModule(device, &module_info, nullptr, &module));
            VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
            stage.stage = static_cast<VkShaderStageFlagBits>(
                VulkanEnumTranslator::METoVKShaderStageFlags(shader->shader_type)
            );
            stage.module = module;
            stage.pName  = shader->entry_point.data();
            stages.push_back(stage);
        }
    } catch (...) {
        for (const auto& stage : stages) {
            vkDestroyShaderModule(device, stage.module, nullptr);
        }
        throw;
    }
    return stages;
}

VkShaderDescriptorSetAndBindingMappingInfoEXT HeapMappingInfo(
    const Array<VkDescriptorSetAndBindingMappingEXT>& mappings
) {
    VkShaderDescriptorSetAndBindingMappingInfoEXT info{
        VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT
    };
    info.mappingCount = static_cast<uint32>(mappings.size());
    info.pMappings    = mappings.data();
    return info;
}

bool ValidateGraphicsPipelineCreateInfo(
    const VulkanDevice&       device,
    const VulkanDeviceInfo&   device_info,
    const GfxPsoCreateInfo&   create_info,
    const PipelineShaderInfo& shader_info
) {
    if (const auto error = ValidateGraphicsShaderStages(shader_info.shaders); !error.empty()) {
        LOG_ERROR("Cannot create Vulkan graphics pipeline: {}", error);
        return false;
    }
    const uint32 required_view_count = Multiview::RequiredViewCount(create_info.view_mask);
    if (create_info.view_mask != 0 && !device.SupportsMultiview(required_view_count)) {
        LOG_ERROR(
            "Cannot create multiview graphics pipeline: view_mask=0x{:x} requires {} views, "
            "but the selected device supports at most {} (feature enabled={}).",
            create_info.view_mask,
            required_view_count,
            device_info.core_properties.core_1_1.maxMultiviewViewCount,
            device_info.core_features.GetCore11Features().multiview == VK_TRUE
        );
        return false;
    }

    const bool uses_tessellation = FindShaderStage(shader_info.shaders, ST_HULL) != nullptr;
    if (uses_tessellation) {
        const uint32 patch_control_points = create_info.patch_control_points;
        const uint32 max_patch_size       = device_info.core_properties.core_1_0.limits.maxTessellationPatchSize;
        if (!device.SupportsTessellation()) {
            LOG_ERROR("Cannot create tessellation pipeline: the Vulkan device does not support tessellation "
                      "shaders.");
            return false;
        }
        if (create_info.primitive_topology != EPrimitiveTopology::PATCH_LIST) {
            LOG_ERROR("Cannot create tessellation pipeline: primitive topology must be PATCH_LIST.");
            return false;
        }
        if (patch_control_points == 0 || patch_control_points > max_patch_size) {
            LOG_ERROR(
                "Cannot create tessellation pipeline: patch control point count {} is outside [1, {}].",
                patch_control_points,
                max_patch_size
            );
            return false;
        }
    } else if (create_info.primitive_topology == EPrimitiveTopology::PATCH_LIST) {
        LOG_ERROR("Cannot create PATCH_LIST pipeline without Hull and Domain shaders.");
        return false;
    }
    return true;
}

VkPipelineColorBlendAttachmentState ToVulkanBlendAttachment(const RHIBlendAttachmentInfo& info) {
    VkPipelineColorBlendAttachmentState state{};
    state.blendEnable         = (info.color_blend_op != BO_ADD || info.color_dst_blend_factor != BF_ZERO ||
                         info.color_src_blend_factor != BF_ONE || info.alpha_blend_op != BO_ADD ||
                         info.alpha_dst_blend_factor != BF_ZERO || info.alpha_src_blend_factor != BF_ONE) ?
                                    VK_TRUE :
                                    VK_FALSE;
    state.srcColorBlendFactor = VulkanEnumTranslator::METoVKBlendFactor(info.color_src_blend_factor);
    state.dstColorBlendFactor = VulkanEnumTranslator::METoVKBlendFactor(info.color_dst_blend_factor);
    state.colorBlendOp        = VulkanEnumTranslator::METoVKBlendOp(info.color_blend_op);
    state.srcAlphaBlendFactor = VulkanEnumTranslator::METoVKBlendFactor(info.alpha_src_blend_factor);
    state.dstAlphaBlendFactor = VulkanEnumTranslator::METoVKBlendFactor(info.alpha_dst_blend_factor);
    state.alphaBlendOp        = VulkanEnumTranslator::METoVKBlendOp(info.alpha_blend_op);
    state.colorWriteMask      = (info.color_write_mask & CW_RED) ? VK_COLOR_COMPONENT_R_BIT : 0;
    state.colorWriteMask |= (info.color_write_mask & CW_GREEN) ? VK_COLOR_COMPONENT_G_BIT : 0;
    state.colorWriteMask |= (info.color_write_mask & CW_BLUE) ? VK_COLOR_COMPONENT_B_BIT : 0;
    state.colorWriteMask |= (info.color_write_mask & CW_ALPHA) ? VK_COLOR_COMPONENT_A_BIT : 0;
    return state;
}

VkPipelineRasterizationStateCreateInfo ToVulkanRasterizationState(const RHIRasterizeInfo& info) {
    VkPipelineRasterizationStateCreateInfo state{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    state.depthClampEnable        = info.b_depth_clamp_enable ? VK_TRUE : VK_FALSE;
    state.rasterizerDiscardEnable = VK_FALSE;
    state.polygonMode             = VulkanEnumTranslator::METoVKPolygonMode(info.fill_mode);
    state.cullMode                = VulkanEnumTranslator::METoVKCullModeFlags(info.cull_mode);
    state.frontFace =
        info.b_front_counter_clockwise ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    state.depthBiasEnable         = info.b_depth_bias ? VK_TRUE : VK_FALSE;
    state.depthBiasConstantFactor = info.depth_bias;
    state.depthBiasClamp          = info.depth_bias_clamp;
    state.depthBiasSlopeFactor    = info.depth_bias_slop_factor;
    state.lineWidth               = 1.0f;
    return state;
}

VkPipelineMultisampleStateCreateInfo ToVulkanMultisampleState(const RHIMultisampleStateInfo& info) {
    VkPipelineMultisampleStateCreateInfo state{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    state.rasterizationSamples  = VulkanEnumTranslator::METoVKSampleCountFlagBits(info.sample_count);
    state.sampleShadingEnable   = VK_FALSE;
    state.minSampleShading      = 1.0f;
    state.pSampleMask           = nullptr;
    state.alphaToCoverageEnable = VK_FALSE;
    state.alphaToOneEnable      = VK_FALSE;
    return state;
}

VkPipelineDepthStencilStateCreateInfo ToVulkanDepthStencilState(const RHIDepthStencilStateInfo& info) {
    VkPipelineDepthStencilStateCreateInfo state{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    state.depthTestEnable =
        (info.b_enable_depth_write || info.depth_test_op != ECompareOption::CO_NEVER) ? VK_TRUE : VK_FALSE;
    state.depthWriteEnable      = info.b_enable_depth_write;
    state.depthCompareOp        = VulkanEnumTranslator::METoVKCompareOp(info.depth_test_op);
    state.depthBoundsTestEnable = VK_FALSE;
    state.minDepthBounds        = 0.0f;
    state.maxDepthBounds        = 1.0f;

    state.stencilTestEnable =
        (info.b_enable_front_face_stencil || info.b_enable_back_face_stencil) ? VK_TRUE : VK_FALSE;

    if (info.b_enable_front_face_stencil) {
        state.front.failOp = VulkanEnumTranslator::METoVKStencilOp(info.front_face_stencil_fail_stencil_op);
        state.front.passOp = VulkanEnumTranslator::METoVKStencilOp(info.front_face_pass_stencil_op);
        state.front.depthFailOp =
            VulkanEnumTranslator::METoVKStencilOp(info.front_face_depth_fail_stencil_op);
        state.front.compareOp   = VulkanEnumTranslator::METoVKCompareOp(info.front_face_stencil_test);
        state.front.compareMask = info.stencil_readmask;
        state.front.writeMask   = info.stencil_writemask;
        state.front.reference   = 0;
    } else {
        state.front.failOp      = VK_STENCIL_OP_KEEP;
        state.front.passOp      = VK_STENCIL_OP_KEEP;
        state.front.depthFailOp = VK_STENCIL_OP_KEEP;
        state.front.compareOp   = VK_COMPARE_OP_ALWAYS;
        state.front.compareMask = 0;
        state.front.writeMask   = 0;
        state.front.reference   = 0;
    }

    if (info.b_enable_back_face_stencil) {
        state.back.failOp = VulkanEnumTranslator::METoVKStencilOp(info.back_face_stencil_fail_stencil_op);
        state.back.passOp = VulkanEnumTranslator::METoVKStencilOp(info.back_face_pass_stencil_op);
        state.back.depthFailOp = VulkanEnumTranslator::METoVKStencilOp(info.back_face_depth_fail_stencil_op);
        state.back.compareOp   = VulkanEnumTranslator::METoVKCompareOp(info.back_face_stencil_test);
        state.back.compareMask = info.stencil_readmask;
        state.back.writeMask   = info.stencil_writemask;
        state.back.reference   = 0;
    } else {
        state.back.failOp      = VK_STENCIL_OP_KEEP;
        state.back.passOp      = VK_STENCIL_OP_KEEP;
        state.back.depthFailOp = VK_STENCIL_OP_KEEP;
        state.back.compareOp   = VK_COMPARE_OP_ALWAYS;
        state.back.compareMask = 0;
        state.back.writeMask   = 0;
        state.back.reference   = 0;
    }
    return state;
}

// Temporary native graphics-pipeline descriptions and their backing arrays, used only during creation.
struct VulkanGraphicsPipelineCreateData {
    Array<VkFormat>                            color_attachment_formats;
    Array<VkPipelineColorBlendAttachmentState> color_blend_attachments;
    Array<VkVertexInputBindingDescription>     vertex_bindings;
    Array<VkVertexInputAttributeDescription>   vertex_attributes;
    StaticArray<VkDynamicState, 2> dynamic_states = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};

    VkGraphicsPipelineCreateInfo vk_create_info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    VkPipelineRenderingCreateInfo        rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    VkPipelineVertexInputStateCreateInfo vertex_input{
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO
    };
    VkPipelineInputAssemblyStateCreateInfo input_assembly{
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO
    };
    VkPipelineViewportStateCreateInfo      viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    VkPipelineRasterizationStateCreateInfo rasterization{
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO
    };
    VkPipelineMultisampleStateCreateInfo  multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO
    };
    VkPipelineTessellationStateCreateInfo tessellation{
        VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO
    };
    VkPipelineDepthStencilStateCreateInfo depth_stencil{
        VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO
    };
    VkPipelineColorBlendStateCreateInfo color_blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    VkPipelineDynamicStateCreateInfo    dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    bool                                uses_stencil_attachment = false;

    VulkanGraphicsPipelineCreateData() = default;
    // Internal pointers refer to this object's storage, so its address must remain stable.
    VulkanGraphicsPipelineCreateData(const VulkanGraphicsPipelineCreateData&)            = delete;
    VulkanGraphicsPipelineCreateData& operator=(const VulkanGraphicsPipelineCreateData&) = delete;
    VulkanGraphicsPipelineCreateData(VulkanGraphicsPipelineCreateData&&)                 = delete;
    VulkanGraphicsPipelineCreateData& operator=(VulkanGraphicsPipelineCreateData&&)      = delete;
};

void InitializeGraphicsAttachmentState(
    const GfxPsoCreateInfo&           create_info,
    VulkanGraphicsPipelineCreateData& create_data
) {
    const uint32 attachment_count = create_info.color_attachment_count;
    create_data.color_attachment_formats.resize(attachment_count);
    create_data.color_blend_attachments.resize(attachment_count);
    for (uint32 index = 0; index < attachment_count; ++index) {
        const RHIColorAttachmentInfo& attachment = create_info.color_attachments_info[index];
        create_data.color_attachment_formats[index] = VulkanEnumTranslator::METoVKFormat(attachment.pixel_format);
        create_data.color_blend_attachments[index]  = ToVulkanBlendAttachment(attachment.blend_state_info);
    }

    create_data.rendering.viewMask                = create_info.view_mask;
    create_data.rendering.colorAttachmentCount    = attachment_count;
    create_data.rendering.pColorAttachmentFormats = create_data.color_attachment_formats.data();
    create_data.rendering.depthAttachmentFormat =
        VulkanEnumTranslator::METoVKFormat(create_info.depth_stencil_format);

    // Only declare a stencil attachment when the PSO actually enables stencil tests.
    const bool depth_has_stencil = create_info.depth_stencil_format == PF_D32_SFLOAT_S8_UINT ||
                                   create_info.depth_stencil_format == PF_D24_UNORM_S8_UINT ||
                                   create_info.depth_stencil_format == PF_D16_UNORM_S8_UINT ||
                                   create_info.depth_stencil_format == PF_S8_UINT;
    const bool stencil_enabled = create_info.depth_stencil_info.b_enable_front_face_stencil ||
                                 create_info.depth_stencil_info.b_enable_back_face_stencil;
    create_data.uses_stencil_attachment = depth_has_stencil && stencil_enabled;
    create_data.rendering.stencilAttachmentFormat =
        create_data.uses_stencil_attachment ? create_data.rendering.depthAttachmentFormat : VK_FORMAT_UNDEFINED;

    create_data.color_blend.logicOp         = VK_LOGIC_OP_COPY;
    create_data.color_blend.logicOpEnable   = VK_FALSE;
    create_data.color_blend.attachmentCount = attachment_count;
    create_data.color_blend.pAttachments    = create_data.color_blend_attachments.data();
}

void InitializeGraphicsVertexInputState(
    const GfxPsoCreateInfo&           create_info,
    VulkanGraphicsPipelineCreateData& create_data
) {
    uint32 binding_index = 0;
    create_data.vertex_bindings.reserve(create_info.vertex_stream.bindings.size());
    uint32 attribute_count = 0;
    for (const VertexBinding& binding : create_info.vertex_stream.bindings) {
        attribute_count += binding.vertex_elements.size();
    }
    uint32 attribute_location = 0;
    create_data.vertex_attributes.reserve(attribute_count);
    for (const VertexBinding& binding : create_info.vertex_stream.bindings) {
        uint32 binding_stride   = 0;
        uint32 attribute_offset = 0;
        for (const VertexElement& attribute : binding.vertex_elements) {
            const VkFormat format = ToVulkanVertexFormat(attribute.format);
            if (format == VK_FORMAT_UNDEFINED) {
                throw std::invalid_argument("Invalid Vulkan vertex attribute format");
            }
            create_data.vertex_attributes.emplace_back(
                attribute_location++, binding_index, format, attribute_offset
            );
            attribute_offset += GetVertexFormatByteSize(attribute.format);
            binding_stride = attribute_offset;
        }
        create_data.vertex_bindings.emplace_back(
            binding_index, binding_stride, VulkanEnumTranslator::METoVKVertexInputRate(binding.input_rate)
        );
        ++binding_index;
    }
    create_data.vertex_input.vertexBindingDescriptionCount   = uint32(create_data.vertex_bindings.size());
    create_data.vertex_input.pVertexBindingDescriptions      = create_data.vertex_bindings.data();
    create_data.vertex_input.vertexAttributeDescriptionCount = uint32(create_data.vertex_attributes.size());
    create_data.vertex_input.pVertexAttributeDescriptions    = create_data.vertex_attributes.data();
}

void InitializeGraphicsPipelineCreateData(
    const GfxPsoCreateInfo&                          create_info,
    std::span<const VkPipelineShaderStageCreateInfo> shader_stages,
    VkPipelineLayout                                 layout,
    VulkanGraphicsPipelineCreateData&                create_data
) {
    InitializeGraphicsAttachmentState(create_info, create_data);
    InitializeGraphicsVertexInputState(create_info, create_data);

    create_data.input_assembly.topology =
        VulkanEnumTranslator::METoVKPrimitiveTopology(create_info.primitive_topology);
    create_data.input_assembly.primitiveRestartEnable = VK_FALSE;
    create_data.viewport.viewportCount                = create_info.multi_view_count;
    create_data.viewport.scissorCount                 = create_info.multi_view_count;
    create_data.rasterization                         = ToVulkanRasterizationState(create_info.rasterizer_info);
    create_data.multisample                           = ToVulkanMultisampleState(create_info.multisample_info);
    create_data.tessellation.patchControlPoints       = create_info.patch_control_points;
    create_data.depth_stencil                         = ToVulkanDepthStencilState(create_info.depth_stencil_info);
    create_data.dynamic.dynamicStateCount             = create_data.dynamic_states.size();
    create_data.dynamic.pDynamicStates                = create_data.dynamic_states.data();

    const bool uses_tessellation = std::ranges::any_of(
        shader_stages, [](const VkPipelineShaderStageCreateInfo& stage) {
            return stage.stage == VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT;
        }
    );
    VkGraphicsPipelineCreateInfo& info = create_data.vk_create_info;
    info.pNext               = &create_data.rendering;
    info.flags                         = 0;
    info.stageCount                    = static_cast<uint32>(shader_stages.size());
    info.pStages             = shader_stages.data();
    info.pVertexInputState   = &create_data.vertex_input;
    info.pInputAssemblyState = &create_data.input_assembly;
    info.pTessellationState  = uses_tessellation ? &create_data.tessellation : nullptr;
    info.pViewportState      = &create_data.viewport;
    info.pRasterizationState = &create_data.rasterization;
    info.pMultisampleState   = &create_data.multisample;
    info.pDepthStencilState  = &create_data.depth_stencil;
    info.pColorBlendState    = &create_data.color_blend;
    info.pDynamicState       = &create_data.dynamic;
    info.layout              = layout;
    info.basePipelineIndex   = -1;
}

} // namespace

PipelineHandle
VulkanDevice::CreatePipeline(GfxPsoCreateInfo&& create_info, PipelineShaderInfo&& shader_info) {
    if (!ValidateGraphicsPipelineCreateInfo(*this, device_info, create_info, shader_info)) {
        return {};
    }

    const Array<const SingleShaderInfo*> ordered_shaders =
        GetGraphicsShadersInStageOrder(shader_info.shaders);
    auto reflection_info = ReflectPipeline(
        ordered_shaders, shader_info, shader_binding_mode, device_info.core_properties.core_1_0.limits.maxUniformBufferRange
    );

    UniquePtr<VulkanPipelineState> vk_pso = MakeUnique<VulkanPipelineState>(
        this, VulkanPipelineState::GFX, reflection_info.active_argument_bits
    );
    Array<VkPipelineShaderStageCreateInfo> shader_stages = CreateVulkanShaderStages(device, ordered_shaders);
    auto shader_module_cleanup = OnScopeExit([&]() {
        for (const VkPipelineShaderStageCreateInfo& shader_stage : shader_stages) {
            vkDestroyShaderModule(device, shader_stage.module, nullptr);
        }
    });

    const auto mappings     = vk_pso->InitFromReflection(std::move(reflection_info));
    const auto mapping_info = HeapMappingInfo(mappings);

    VulkanGraphicsPipelineCreateData create_data;
    InitializeGraphicsPipelineCreateData(
        create_info, shader_stages, vk_pso->GetPipelineLayout(), create_data
    );
    VkPipelineCreateFlags2CreateInfoKHR flags2{VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR};
    if (vk_pso->GetDescriptorMode() == VulkanDescriptorMode::Heap) {
        for (auto& stage : shader_stages)
            stage.pNext = &mapping_info;
        flags2.flags                     = VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT;
        flags2.pNext                     = create_data.vk_create_info.pNext;
        create_data.vk_create_info.pNext = &flags2;
    }
    vk_pso->b_uses_stencil_attachment = create_data.uses_stencil_attachment;
    vk_pso->view_mask                 = create_info.view_mask;
    VK_CHECK_RESULT(vkCreateGraphicsPipelines(
        device, VK_NULL_HANDLE, 1, &create_data.vk_create_info, nullptr, &vk_pso->pipeline
    ));

    return PipelineHandle{vk_pso.release()};
}

PipelineHandle VulkanDevice::CreatePipeline(PipelineShaderInfo&& shader_info) {
    if (const std::string_view error = ValidateComputeShaderStages(shader_info.shaders); !error.empty()) {
        LOG_ERROR("Cannot create Vulkan compute pipeline: {}", error);
        return {};
    }
    const SingleShaderInfo* shader = &shader_info.shaders.front();
    const std::span<const SingleShaderInfo* const> stages(&shader, 1);
    auto reflection_info = ReflectPipeline(
        stages, shader_info, shader_binding_mode, device_info.core_properties.core_1_0.limits.maxUniformBufferRange
    );
    UniquePtr<VulkanPipelineState> vk_pso =
        MakeUnique<VulkanPipelineState>(this, VulkanPipelineState::Compute, reflection_info.active_argument_bits);
    Array<VkPipelineShaderStageCreateInfo> shader_stages = CreateVulkanShaderStages(device, stages);
    auto shader_module_cleanup = OnScopeExit([&]() {
        vkDestroyShaderModule(device, shader_stages.front().module, nullptr);
    });

    const auto mappings     = vk_pso->InitFromReflection(std::move(reflection_info));
    const auto mapping_info = HeapMappingInfo(mappings);

    VkComputePipelineCreateInfo pipeline_create_info{};
    pipeline_create_info.sType             = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    pipeline_create_info.flags             = 0;
    pipeline_create_info.stage             = shader_stages.front();
    pipeline_create_info.layout            = vk_pso->GetPipelineLayout();
    pipeline_create_info.basePipelineIndex = -1;
    VkPipelineCreateFlags2CreateInfoKHR flags2{VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR};
    if (vk_pso->GetDescriptorMode() == VulkanDescriptorMode::Heap) {
        pipeline_create_info.stage.pNext = &mapping_info;
        flags2.flags                     = VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT;
        pipeline_create_info.pNext       = &flags2;
    }
    VK_CHECK_RESULT(vkCreateComputePipelines(
        device, VK_NULL_HANDLE, 1, &pipeline_create_info, nullptr, &vk_pso->pipeline
    ));

    return PipelineHandle{vk_pso.release()};
}

} // namespace Moer::Render
