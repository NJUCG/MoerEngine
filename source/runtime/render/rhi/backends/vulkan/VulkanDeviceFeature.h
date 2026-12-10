#pragma once

#include "VulkanCommon.h"

namespace Moer::Render {

// Value snapshot. Native query/create chains are local to their Vulkan calls.
class VulkanDeviceFeatures {
public:
    static VulkanDeviceFeatures QuerySupportedFeatures(VkPhysicalDevice gpu);
    bool SupportsRequiredFeatures() const;

    const VkPhysicalDeviceFeatures& GetCore10Features() const { return core_1_0; }
    const VkPhysicalDeviceVulkan11Features& GetCore11Features() const { return core_1_1; }
    const VkPhysicalDeviceVulkan12Features& GetCore12Features() const { return core_1_2; }
    const VkPhysicalDeviceVulkan13Features& GetCore13Features() const { return core_1_3; }

private:
    VkPhysicalDeviceFeatures         core_1_0{};
    VkPhysicalDeviceVulkan11Features core_1_1{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    VkPhysicalDeviceVulkan12Features core_1_2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan13Features core_1_3{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
};

// Enabled optional capabilities, with no native chain or separate lifetime.
class VulkanDeviceCapabilities final {
public:
    // Optional features that were enabled when creating the logical device.
    inline bool IsCooperativeMatrixEnabled() const {
        return has_khr_cooperative_matrix;
    }

    inline bool IsCooperativeMatrixRobustBufferAccessEnabled() const {
        return has_khr_cooperative_matrix_robust_buffer_access;
    }

    inline bool IsCooperativeVectorEnabled() const {
        return has_nv_cooperative_vector;
    }

    inline bool IsCooperativeVectorTrainingEnabled() const {
        return has_nv_cooperative_vector_training;
    }

    // cooperative bundle 依赖的 core feature 前置条件。
    inline bool HasCooperativeLowPrecisionSupport() const {
        return has_shader_float16 || has_shader_int8;
    }

    inline bool HasCooperativeStorageSupport() const {
        return has_storage_buffer_16bit_access || has_uniform_and_storage_buffer_16bit_access ||
               has_storage_buffer_8bit_access || has_uniform_and_storage_buffer_8bit_access;
    }

    inline bool IsCooperativeInferenceEnabled() const {
        return IsCooperativeMatrixEnabled() && IsCooperativeVectorEnabled() && has_vulkan_memory_model &&
               HasCooperativeLowPrecisionSupport() && HasCooperativeStorageSupport();
    }

    // optional extensions
    bool has_ext_descriptor_heap                         = false;
    bool has_khr_maintenance5                            = false;
    bool has_descriptor_buffer_push                      = false;
    bool has_ext_descriptor_buffer                       = false;
    bool has_khr_acceleration_structure                  = false;
    bool has_khr_ray_tracing_pipeline                    = false;
    bool has_khr_ray_query                               = false;
    bool has_khr_cooperative_matrix                      = false;
    bool has_khr_cooperative_matrix_robust_buffer_access = false;
    bool has_nv_cooperative_vector                       = false;
    bool has_nv_cooperative_vector_training              = false;

    bool has_memory_priority              = false;
    bool has_pageable_device_local_memory = false;

    // cooperative bundle 依赖的 core feature 前置条件。
    bool has_shader_float16                          = false;
    bool has_shader_int8                             = false;
    bool has_vulkan_memory_model                     = false;
    bool has_storage_buffer_16bit_access             = false;
    bool has_uniform_and_storage_buffer_16bit_access = false;
    bool has_storage_buffer_8bit_access              = false;
    bool has_uniform_and_storage_buffer_8bit_access  = false;
};

} // namespace Moer::Render
