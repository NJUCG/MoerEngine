#include "VulkanCooperativeSupport.h"
#include "misc/Types.h"

#include "log/LogSystem.h"

#include <string>

namespace Moer::Render {

namespace {

CooperativeMatrixModeInfo BuildCooperativeMatrixModeInfo(const VkCooperativeMatrixPropertiesKHR& mode) {
    CooperativeMatrixModeInfo info{};
    info.m_size                  = mode.MSize;
    info.n_size                  = mode.NSize;
    info.k_size                  = mode.KSize;
    info.a_type                  = static_cast<uint32>(mode.AType);
    info.b_type                  = static_cast<uint32>(mode.BType);
    info.c_type                  = static_cast<uint32>(mode.CType);
    info.result_type             = static_cast<uint32>(mode.ResultType);
    info.saturating_accumulation = (mode.saturatingAccumulation == VK_TRUE);
    info.scope                   = static_cast<uint32>(mode.scope);
    return info;
}

CooperativeVectorModeInfo BuildCooperativeVectorModeInfo(const VkCooperativeVectorPropertiesNV& mode) {
    CooperativeVectorModeInfo info{};
    info.input_type            = static_cast<uint32>(mode.inputType);
    info.input_interpretation  = static_cast<uint32>(mode.inputInterpretation);
    info.matrix_interpretation = static_cast<uint32>(mode.matrixInterpretation);
    info.bias_interpretation   = static_cast<uint32>(mode.biasInterpretation);
    info.result_type           = static_cast<uint32>(mode.resultType);
    info.transpose             = (mode.transpose == VK_TRUE);
    return info;
}

std::string
BuildUnsupportedCooperativeExtensionList(const VulkanDeviceCapabilities& optional_extensions) {
    std::string unsupported_extensions;

    const auto append_extension = [&](std::string_view extension_name) {
        if (!unsupported_extensions.empty()) {
            unsupported_extensions += ", ";
        }
        unsupported_extensions += extension_name;
    };

    if (!optional_extensions.IsCooperativeMatrixEnabled()) {
        append_extension(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
    }
    if (!optional_extensions.IsCooperativeVectorEnabled()) {
        append_extension(VK_NV_COOPERATIVE_VECTOR_EXTENSION_NAME);
    }

    return unsupported_extensions;
}

} // namespace

void LogCooperativeSupportSummary(
    const VulkanDeviceCapabilities& optional_extensions,
    const VulkanOptionalDeviceProperties& optional_properties
) {
    const std::string unsupported_extensions = BuildUnsupportedCooperativeExtensionList(optional_extensions);
    if (!unsupported_extensions.empty()) {
        LOG_INFO(
            "VulkanRHI: Cooperative extensions are not supported: {}. Cooperative-related passes in raster "
            "renderer will be disabled.",
            unsupported_extensions
        );
        return;
    }

    LOG_INFO(
        "VulkanRHI: Cooperative support - matrix={} robust={} matrix_modes={} vector={} training={} "
        "vector_modes={} inference_ready={} float16={} int8={} vulkan_memory_model={}",
        optional_extensions.IsCooperativeMatrixEnabled(),
        optional_extensions.IsCooperativeMatrixRobustBufferAccessEnabled(),
        optional_properties.cooperative_matrix_supports.size(),
        optional_extensions.IsCooperativeVectorEnabled(),
        optional_extensions.IsCooperativeVectorTrainingEnabled(),
        optional_properties.cooperative_vector_supports.size(),
        optional_extensions.IsCooperativeInferenceEnabled(),
        optional_extensions.has_shader_float16,
        optional_extensions.has_shader_int8,
        optional_extensions.has_vulkan_memory_model
    );
}

CooperativeExtensionInfo BuildCooperativeExtensionInfo(
    const VulkanDeviceCapabilities& optional_extensions,
    const VulkanOptionalDeviceProperties& optional_properties
) {
    CooperativeExtensionInfo info{};

    info.extension_enabled = optional_extensions.IsCooperativeInferenceEnabled();
    info.matrix_supported  = optional_extensions.IsCooperativeMatrixEnabled();
    info.matrix_robust_buffer_access_supported =
        optional_extensions.IsCooperativeMatrixRobustBufferAccessEnabled();
    info.vector_supported              = optional_extensions.IsCooperativeVectorEnabled();
    info.vector_training_supported     = optional_extensions.IsCooperativeVectorTrainingEnabled();
    info.inference_ready               = optional_extensions.IsCooperativeInferenceEnabled();
    info.low_precision_supported       = optional_extensions.HasCooperativeLowPrecisionSupport();
    info.storage_supported             = optional_extensions.HasCooperativeStorageSupport();
    info.vulkan_memory_model_supported = optional_extensions.has_vulkan_memory_model;
    info.shader_float16_supported      = optional_extensions.has_shader_float16;
    info.shader_int8_supported         = optional_extensions.has_shader_int8;

    info.matrix_supported_stages =
        optional_properties.cooperative_matrix_properties.cooperativeMatrixSupportedStages;
    info.vector_supported_stages =
        optional_properties.cooperative_vector_properties.cooperativeVectorSupportedStages;
    info.vector_training_float16_accumulation =
        (optional_properties.cooperative_vector_properties.cooperativeVectorTrainingFloat16Accumulation ==
         VK_TRUE);
    info.vector_training_float32_accumulation =
        (optional_properties.cooperative_vector_properties.cooperativeVectorTrainingFloat32Accumulation ==
         VK_TRUE);
    info.max_vector_components =
        optional_properties.cooperative_vector_properties.maxCooperativeVectorComponents;

    info.matrix_modes.reserve(optional_properties.cooperative_matrix_supports.size());
    for (const auto& mode : optional_properties.cooperative_matrix_supports) {
        info.matrix_modes.push_back(BuildCooperativeMatrixModeInfo(mode));
    }

    info.vector_modes.reserve(optional_properties.cooperative_vector_supports.size());
    for (const auto& mode : optional_properties.cooperative_vector_supports) {
        info.vector_modes.push_back(BuildCooperativeVectorModeInfo(mode));
    }

    return info;
}

} // namespace Moer::Render
