#include "VulkanDevice.h"
#include "PixelFormat.h"
#include "VulkanBindlessTables.h"
#include "VulkanCommandList.h"
#include "VulkanCommandQueries.h"
#include "VulkanCommandRecorder.h"
#include "VulkanDebugCallback.h"
#include "VulkanEnumTranslator.h"
#include "VulkanMacroUtils.h"
#include "VulkanPlatform.h"
#include "VulkanQueue.h"
#include "VulkanRHIResource.h"
#include "VulkanRaytracingResource.h"
#include "VulkanSwapchain.h"
#include "VulkanTimeline.h"
#include "misc/Types.h"
#if MOER_VULKAN_TEST_SUPPORT
#include "vulkan/VulkanSubmissionTestHooksInternal.h"
#endif
#include "plugin/VulkanCooperativeSupport.h"
#include "plugin/VulkanNrdPlugin.h"
#include <string_view>

#include "log/LogSystem.h"
#include "misc/STL.h"
#include "profile/ProfileScope.h"
#include "rhi/RHICommand.h"
#include "rhi/RHICommon.h"
#include "rhi/RHIMultiview.h"
#include "rhi/RHIResource.h"
#include "rhi/RHIPipelineState.h"

#include "Core.h"
#include "shader/ShaderResourceManager.h"
#include "taskgraph/ThreadManager.h"
#include "vulkan/vk_enum_string_helper.h"

#include "VulkanMemoryAllocator.h"

#include <algorithm>
#include <array>
#include <config.h>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <platform/Platform.h>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <variant>

#ifndef MOER_STR
#define MOER_STR(x)  #x
#define MOER_XSTR(x) MOER_STR(x)
#endif

namespace Moer::Render {

VulkanDevice::VulkanDevice() : RenderDevice::Impl() {
    try {
        InitVulkanInstance();

        gpu = SelectGpu();
        InitGpu();

        CreateDevice();
        CreateMemoryAllocator();

        CreateInternalResources();

#if WITH_NRD
        nrd_plugin = MakeUnique<Ext::VulkanNrdPlugin>(this);
#endif
        LogGpuEnvironment();
    } catch (...) {
        Destroy();
        throw;
    }
}

void VulkanDevice::PostInit() {
    CreateInternalShaders();
}

VulkanDevice::~VulkanDevice() {
    Destroy();
}

/**
     * @brief init vulkan instance
     * check instance layers and extensions, create instance, load functions using volk
     */
void VulkanDevice::InitVulkanInstance() {
    VK_CHECK_RESULT(volkInitialize());

    VkApplicationInfo application_info{};
    application_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    // application_info.pApplicationName = MACRO_STR(__ENGINE_NAME__);
    // application_info.applicationVersion = VK_MAKE_VERSION(PROJECT_VERSION_MAJOR, PROJECT_VERSION_MINOR, PROJECT_VERSION_PATCH);
    application_info.pEngineName = MACRO_STR(__ENGINE_NAME__);
    application_info.engineVersion =
        VK_MAKE_VERSION(PROJECT_VERSION_MAJOR, PROJECT_VERSION_MINOR, PROJECT_VERSION_PATCH);
    application_info.apiVersion = k_vulkan_api_version;

    VkInstanceCreateInfo instance_create_info{};
    instance_create_info.sType            = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    instance_create_info.pNext            = nullptr;
    instance_create_info.flags            = 0;
    instance_create_info.pApplicationInfo = &application_info;

    // instance layer
    constexpr std::string_view vk_layer_path = MOER_XSTR(MOER_VK_LAYER_PATH);
    std::filesystem::path      layer_path(vk_layer_path);
    if (std::filesystem::exists(layer_path)) {
        Platform::SetEnv("VK_LAYER_PATH", MOER_XSTR(MOER_VK_LAYER_PATH));
        LOG_INFO("Set VK_LAYER_PATH to {}", MOER_XSTR(MOER_VK_LAYER_PATH));
    }

    const auto instance_layers = [&]() {
        uint32 instance_layer_count = 0;
        vkEnumerateInstanceLayerProperties(&instance_layer_count, nullptr);
        Array<VkLayerProperties> instance_layer_properties(instance_layer_count);
        vkEnumerateInstanceLayerProperties(&instance_layer_count, instance_layer_properties.data());

        Set<std::string> layers;
        for (auto layer_property : instance_layer_properties)
            layers.insert(layer_property.layerName);

        return layers;
    }();

    const auto& is_layer_valid = [&](std::string_view view) {
        if (!instance_layers.contains(view.data())) {
            LOG_WARNING("Layer '{}' is not supported.", view.data());
            return false;
        }
        return true;
    };

    TLayerArray instance_layers_required;
    VulkanPlatform::GetInstanceLayers(instance_layers_required);

    validation_layer_requested = std::ranges::any_of(
        instance_layers_required,
        [](std::string_view layer) { return layer == "VK_LAYER_KHRONOS_validation"; }
    );
    validation_layer_available =
        instance_layers.contains("VK_LAYER_KHRONOS_validation");

    VkDebugUtilsMessengerCreateInfoEXT debug_create_info{};
    Array<const char*>                 instance_layers_loaded;
    bool                               b_validation_layer_enabled = false;

    for (const auto& layer : instance_layers_required) {
        if (is_layer_valid(layer)) {
            if (layer == "VK_LAYER_KHRONOS_validation") {
                PopulateDebugMessengerCreateInfo(debug_create_info);
                debug_create_info.pNext    = instance_create_info.pNext;
                instance_create_info.pNext = &debug_create_info;
                b_validation_layer_enabled = true;
            }
            instance_layers_loaded.emplace_back(layer.data());
        }
        // other layers, not fully implemented
    }
    instance_create_info.enabledLayerCount   = instance_layers_loaded.size();
    instance_create_info.ppEnabledLayerNames = instance_layers_loaded.data();

    // instance extension
    const auto instance_extensions = [&]() {
        Set<std::string> extensions;

        uint32 prop_count = 0;
        VK_CHECK_RESULT(vkEnumerateInstanceExtensionProperties(nullptr, &prop_count, nullptr));
        Array<VkExtensionProperties> extension_props;
        if (prop_count > 0) {
            extension_props.resize(prop_count);
            VK_CHECK_RESULT(
                vkEnumerateInstanceExtensionProperties(nullptr, &prop_count, extension_props.data())
            );
            for (const auto& prop : extension_props) {
                extensions.insert(prop.extensionName);
            }
        }

        return extensions;
    }();

    const auto& is_extension_supported = [&](const std::string& ext) {
        if (!instance_extensions.contains(ext)) {
            LOG_ERROR("Reqired instance extension '{}' is not supported", ext);
            return false;
        }
        return true;
    };

    const auto instance_extensions_required = VulkanInitialization::RequiredInstanceExtensions();
    Array<const char*> instance_extensions_loaded;
    bool               b_instance_extensions_fully_supported = true;
    for (const auto& ext : instance_extensions_required) {
        if (is_extension_supported(ext))
            instance_extensions_loaded.emplace_back(ext);
        else
            b_instance_extensions_fully_supported = false;
    }
    CHECK_ASSERT(
        b_instance_extensions_fully_supported, "Not all required instance extensions are supported."
    );

    instance_create_info.enabledExtensionCount   = instance_extensions_loaded.size();
    instance_create_info.ppEnabledExtensionNames = instance_extensions_loaded.data();

    VK_CHECK_RESULT(vkCreateInstance(&instance_create_info, nullptr, &instance));
    volkLoadInstance(instance);

    if (b_validation_layer_enabled) {
        SetupDebugUtilsMessengerEXT();
    }
    validation_layer_enabled =
        b_validation_layer_enabled && debug_utils_messenger != VK_NULL_HANDLE;
}

/**
    * @brief Select gpu, check extension support, etc.
    * Only check core extensions and core features support.
    * @return selected gpu
    */
VkPhysicalDevice VulkanDevice::SelectGpu() {
    uint32 gpu_count = 0;
    VK_CHECK_RESULT(vkEnumeratePhysicalDevices(instance, &gpu_count, nullptr));
    CHECK_ASSERT(gpu_count, "No GPU with Vulkan support found!");

    Array<VkPhysicalDevice> gpu_list(gpu_count);
    VK_CHECK_RESULT(vkEnumeratePhysicalDevices(instance, &gpu_count, gpu_list.data()));

    // lambda helpers
    const auto& extensions_required = VulkanInitialization::RequiredDeviceExtensions();

    const auto& is_extensions_required_supported = [&](VkPhysicalDevice gpu) {
        // 只检查 GPU 是否声明支持对应扩展，不检查 feature 结构体细节
        auto gpu_extensions = VulkanDevice::GetGpuExtensions(gpu);

        for (const auto& extension : extensions_required) {
            if (!gpu_extensions.contains(extension)) {
                return false;
            }
        }

        return true;
    };

    const auto& is_core_features_supported = [&](VkPhysicalDevice gpu) {
        auto gpu_features = VulkanDeviceFeatures::QuerySupportedFeatures(gpu);
        bool ok           = gpu_features.SupportsRequiredFeatures();
        if (!ok) {
            LOG_ERROR("GPU does NOT satisfy required core Vulkan features.");
        }
        return ok;
    };

    // 候选 GPU：与 priority 成对保存，避免仅部分 GPU 满足条件时 priority 下标与 gpu_list 错位
    struct SelectGpuCandidate {
        VkPhysicalDevice gpu;
        uint8            priority;
    };
    Array<SelectGpuCandidate> gpu_candidates;
    gpu_candidates.reserve(gpu_count);

    for (auto* candidate_gpu : gpu_list) {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(candidate_gpu, &props);
        if (props.apiVersion < k_vulkan_api_version) {
            LOG_WARNING("Skipping GPU '{}': Vulkan 1.3 or newer is required", props.deviceName);
            continue;
        }

        uint8 priority = 0;
        switch (props.deviceType) {
            case VK_PHYSICAL_DEVICE_TYPE_OTHER:
                priority += 0;
                break;
            case VK_PHYSICAL_DEVICE_TYPE_CPU:
                priority += 1;
                break;
            case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
                priority += 2;
                break;
            case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
                priority += 3;
                break;
            case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
                priority += 4;
                break;
            default:
                LOG_ERROR("GPU Device type is invalid!");
        }

        auto indices = SelectQueueFamilyIndices(candidate_gpu);
        if (indices.IsComplete() && is_extensions_required_supported(candidate_gpu) &&
            is_core_features_supported(candidate_gpu)) {
            priority += 100;
            gpu_candidates.push_back(SelectGpuCandidate{candidate_gpu, priority});
        }
    }

    if (gpu_candidates.empty()) {
        LOG_ERROR("No available GPU. Details:");

        // 仅在失败分支里输出调试信息：按 GPU 输出缺失的必需扩展
        for (const auto& candidate_gpu : gpu_list) {
            VkPhysicalDeviceProperties props{};
            vkGetPhysicalDeviceProperties(candidate_gpu, &props);

            auto gpu_extensions = VulkanDevice::GetGpuExtensions(candidate_gpu);

            std::string log_msg;
            log_msg += std::string("GPU '") + props.deviceName + "':\n";

            bool has_missing = false;
            for (const auto& extension : extensions_required) {
                if (!gpu_extensions.contains(extension)) {
                    has_missing = true;
                    log_msg += std::string(extension) + "\n";
                }
            }

            if (has_missing) {
                LOG_ERROR("{}", log_msg);
            }
        }

        CHECK_ASSERT(false, "No available GPU(discrete, etc.) found!");
    }

    const auto highest_priority_iter = std::max_element(
        gpu_candidates.begin(),
        gpu_candidates.end(),
        [](const SelectGpuCandidate& a, const SelectGpuCandidate& b) {
            return a.priority < b.priority;
        }
    );

    return highest_priority_iter->gpu;
}

/**
     * @brief Initialize GPU, query features, properties, memory, queue family, etc.
     */
void VulkanDevice::InitGpu() {
    device_info.core_features = VulkanDeviceFeatures::QuerySupportedFeatures(gpu);
    device_info.core_properties = VulkanCoreDeviceProperties::QueryGpuProperties(gpu);

    // Query core memory properties
    vkGetPhysicalDeviceMemoryProperties(gpu, &device_info.memory_properties);

    // Select queue families, then retain their hardware properties.
    device_info.queue_family_indices = SelectQueueFamilyIndices(gpu);
    device_info.queue_family_props   = VulkanDevice::GetQueueFamilyProperties(gpu);

    LOG_INFO("VulkanRHI: GPU initialized.");
    LOG_INFO(
        "\n- DeviceName: {}."
        "\n- API={}.{}.{} (0x{:x}) Driver=0x{:x} VendorId=0x{:x}."
        "\n- DeviceID=0x{:x} Type={}."
        "\n- Max Descriptor Sets Bound {}, Timestamps {}.",
        device_info.core_properties.core_1_0.deviceName,
        VK_API_VERSION_MAJOR(device_info.core_properties.core_1_0.apiVersion),
        VK_API_VERSION_MINOR(device_info.core_properties.core_1_0.apiVersion),
        VK_API_VERSION_PATCH(device_info.core_properties.core_1_0.apiVersion),
        device_info.core_properties.core_1_0.apiVersion,
        device_info.core_properties.core_1_0.driverVersion,
        device_info.core_properties.core_1_0.vendorID,
        device_info.core_properties.core_1_0.deviceID,
        VK_TYPE_TO_STRING(VkPhysicalDeviceType, device_info.core_properties.core_1_0.deviceType),
        device_info.core_properties.core_1_0.limits.maxBoundDescriptorSets,
        device_info.core_properties.core_1_0.limits.timestampComputeAndGraphics
    );
}

void VulkanDevice::LogGpuEnvironment() const {
    const auto& properties = device_info.core_properties.core_1_0;
    const char* device_type = "unknown";
    switch (properties.deviceType) {
        case VK_PHYSICAL_DEVICE_TYPE_OTHER:
            device_type = "other";
            break;
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
            device_type = "integrated_gpu";
            break;
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
            device_type = "discrete_gpu";
            break;
        case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
            device_type = "virtual_gpu";
            break;
        case VK_PHYSICAL_DEVICE_TYPE_CPU:
            device_type = "cpu";
            break;
        default:
            break;
    }

    constexpr char hex_digits[] = "0123456789abcdef";
    std::string    device_uuid;
    device_uuid.reserve(VK_UUID_SIZE * 2);
    for (const uint8 byte : device_info.core_properties.core_1_1.deviceUUID) {
        device_uuid.push_back(hex_digits[byte >> 4]);
        device_uuid.push_back(hex_digits[byte & 0x0f]);
    }

    LOG_INFO(
        "[Vulkan][GPU_ENV] schema=1 backend=vulkan "
        "validation_requested={} validation_layer_available={} validation_enabled={} "
        "device_type={} vendor_id=0x{:08x} device_id=0x{:08x} device_uuid={} "
        "requested_api={}.{}.{} device_api={}.{}.{} api_variant={} "
        "device_api_raw=0x{:08x} driver_id={} driver_version_raw=0x{:08x}",
        validation_layer_requested,
        validation_layer_available,
        validation_layer_enabled,
        device_type,
        properties.vendorID,
        properties.deviceID,
        device_uuid,
        VK_API_VERSION_MAJOR(k_vulkan_api_version),
        VK_API_VERSION_MINOR(k_vulkan_api_version),
        VK_API_VERSION_PATCH(k_vulkan_api_version),
        VK_API_VERSION_MAJOR(properties.apiVersion),
        VK_API_VERSION_MINOR(properties.apiVersion),
        VK_API_VERSION_PATCH(properties.apiVersion),
        VK_API_VERSION_VARIANT(properties.apiVersion),
        properties.apiVersion,
        static_cast<uint32>(device_info.core_properties.core_1_2.driverID),
        properties.driverVersion
    );
}

void VulkanDevice::CreateDevice() {
    const uint32 graphics_family =
        device_info.queue_family_indices.graphics.value();
    const uint32 compute_family =
        device_info.queue_family_indices.compute.value();
    const bool can_split_same_family_compute =
        compute_family == graphics_family &&
        compute_family < device_info.queue_family_props.size() &&
        device_info.queue_family_props[compute_family].queueCount >= 2;
    const uint32 compute_queue_index =
        can_split_same_family_compute ? 1u : 0u;

    std::set<uint32> unique_family_indices = {
        graphics_family,
        device_info.queue_family_indices.present.value(),
        compute_family,
        device_info.queue_family_indices.transfer.value()
    };

    // setup queue info
    Moer::Array<VkDeviceQueueCreateInfo> queue_create_infos;

    const std::array queue_priorities{1.0f, 1.0f};
    for (const auto& queue_family_index : unique_family_indices) {
        VkDeviceQueueCreateInfo queue_create_info{};
        queue_create_info.sType            = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        queue_create_info.queueFamilyIndex = queue_family_index;
        queue_create_info.queueCount =
            queue_family_index == compute_family ?
                compute_queue_index + 1 :
                1;
        queue_create_info.pQueuePriorities = queue_priorities.data();

        queue_create_infos.push_back(queue_create_info);
    }

    VkDeviceCreateInfo device_create_info{};
    device_create_info.sType                = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    device_create_info.queueCreateInfoCount = static_cast<uint32>(queue_create_infos.size());
    device_create_info.pQueueCreateInfos    = queue_create_infos.data();

    VK_CHECK_RESULT(VulkanInitialization::CreateDevice(gpu, device_create_info, device_info, device));
    volkLoadDevice(device);
    for (const char* extension : device_info.enabled_extensions) {
        LOG_INFO("Loading Vulkan device extension: {}", extension);
    }
    LogCooperativeSupportSummary(device_info.capabilities, device_info.optional_properties);
    cooperative_extension_info =
        BuildCooperativeExtensionInfo(device_info.capabilities, device_info.optional_properties);

    vkGetDeviceQueue(device, graphics_family, 0, &graphics_queue_handle);

    vkGetDeviceQueue(device, device_info.queue_family_indices.present.value(), 0, &present_queue_handle);
    vkGetDeviceQueue(
        device,
        compute_family,
        compute_queue_index,
        &compute_queue_handle
    );
    vkGetDeviceQueue(device, device_info.queue_family_indices.transfer.value(), 0, &transfer_queue_handle);

    graphics_command_recorder = MakeUnique<VulkanCommandRecorder>(*this, EQueueType::Graphics);
    compute_command_recorder  = MakeUnique<VulkanCommandRecorder>(*this, EQueueType::Compute);
    copy_command_recorder     = MakeUnique<VulkanCommandRecorder>(*this, EQueueType::Copy);

    graphics_command_queue = MakeUnique<VulkanCommandQueue>(*this, EQueueType::Graphics);
    SetResourceName(uint64(graphics_queue_handle), VK_OBJECT_TYPE_QUEUE, "GraphicsQueue");
    compute_command_queue = MakeUnique<VulkanCommandQueue>(*this, EQueueType::Compute);
    SetResourceName(uint64(compute_queue_handle), VK_OBJECT_TYPE_QUEUE, "ComputeQueue");
    copy_queue = MakeUnique<VulkanCopyQueue>(*this);
    SetResourceName(uint64(transfer_queue_handle), VK_OBJECT_TYPE_QUEUE, "TransferQueue");

    if (graphics_queue_handle == transfer_queue_handle) {
        LOG_WARNING(
            "gfx and transfer share the same VkQueue handle. "
            "Using shared host synchronization for queue operations."
        );
    }
    if (compute_queue_handle == graphics_queue_handle) {
        LOG_WARNING(
            "compute and gfx share the same VkQueue handle. "
            "Using shared host synchronization for queue operations."
        );
    } else if (compute_family == graphics_family) {
        LOG_INFO(
            "compute and gfx use distinct VkQueue handles in family {} "
            "(graphics_index=0 compute_index={}).",
            graphics_family,
            compute_queue_index
        );
    }
}

void VulkanDevice::CreateMemoryAllocator() {
    VmaAllocatorCreateInfo alloc_create_info{};

    VmaVulkanFunctions vma_functions{};
    vma_functions.vkGetPhysicalDeviceProperties           = vkGetPhysicalDeviceProperties;
    vma_functions.vkGetPhysicalDeviceMemoryProperties     = vkGetPhysicalDeviceMemoryProperties;
    vma_functions.vkAllocateMemory                        = vkAllocateMemory;
    vma_functions.vkFreeMemory                            = vkFreeMemory;
    vma_functions.vkMapMemory                             = vkMapMemory;
    vma_functions.vkUnmapMemory                           = vkUnmapMemory;
    vma_functions.vkFlushMappedMemoryRanges               = vkFlushMappedMemoryRanges;
    vma_functions.vkInvalidateMappedMemoryRanges          = vkInvalidateMappedMemoryRanges;
    vma_functions.vkBindBufferMemory                      = vkBindBufferMemory;
    vma_functions.vkBindImageMemory                       = vkBindImageMemory;
    vma_functions.vkGetBufferMemoryRequirements           = vkGetBufferMemoryRequirements;
    vma_functions.vkGetImageMemoryRequirements            = vkGetImageMemoryRequirements;
    vma_functions.vkCreateBuffer                          = vkCreateBuffer;
    vma_functions.vkDestroyBuffer                         = vkDestroyBuffer;
    vma_functions.vkCreateImage                           = vkCreateImage;
    vma_functions.vkDestroyImage                          = vkDestroyImage;
    vma_functions.vkCmdCopyBuffer                         = vkCmdCopyBuffer;
    vma_functions.vkGetBufferMemoryRequirements2KHR       = vkGetBufferMemoryRequirements2;
    vma_functions.vkGetImageMemoryRequirements2KHR        = vkGetImageMemoryRequirements2;
    vma_functions.vkBindBufferMemory2KHR                  = vkBindBufferMemory2;
    vma_functions.vkBindImageMemory2KHR                   = vkBindImageMemory2;
    vma_functions.vkGetPhysicalDeviceMemoryProperties2KHR = vkGetPhysicalDeviceMemoryProperties2;

    alloc_create_info.vulkanApiVersion = k_vulkan_api_version;

    alloc_create_info.instance         = instance;
    alloc_create_info.physicalDevice   = gpu;
    alloc_create_info.device           = device;
    alloc_create_info.pVulkanFunctions = &vma_functions;

    //capable of using buffer via device address(64bit) passed to shader.
    alloc_create_info.flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
    if (device_info.capabilities.has_memory_priority) {
        alloc_create_info.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_PRIORITY_BIT;
    }

#if WITH_CUDA
    // 因为上文 vma_functions 传的是指针，所以这里可以直接修改
    vma_functions.vkGetMemoryWin32HandleKHR = vkGetMemoryWin32HandleKHR;

    // 这里的代码是应vma要求写的，需要手动设置handleTypes，以便跨graphics api使用
    std::vector<VkExternalMemoryHandleTypeFlagsKHR> handleTypes(
        device_info.memory_properties.memoryTypeCount
    );
    for (uint32 i = 0; i < handleTypes.size(); i++) {
        if ((device_info.memory_properties.memoryTypes[i].propertyFlags &
             VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) > 0) {
            // 只针对gpu内存，设置winn32标记位
            handleTypes[i] = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
            // handleTypes[i] = 0;
        }
    }

    alloc_create_info.pTypeExternalMemoryHandleTypes = handleTypes.data();
#endif

    VK_CHECK_RESULT(vmaCreateAllocator(&alloc_create_info, &allocator));

    LOG_INFO("Vulkan Memory Allocator initialized with api version: {}.", alloc_create_info.vulkanApiVersion);
}

namespace {

ShaderBindingMode ReadShaderBindingMode() {
    const auto* value = std::getenv("MOER_AUTO_BINDLESS");
    if (!value || std::string_view(value) == "1")
        return ShaderBindingMode::AutomaticBindless;
    if (std::string_view(value) == "0")
        return ShaderBindingMode::Ordinary;
    throw std::invalid_argument("MOER_AUTO_BINDLESS must be 0 (ordinary) or 1 (bindless)");
}

// Override the device preference for backend validation and comparison on the same GPU.
std::optional<VulkanDescriptorMode> ReadDescriptorModeOverride() {
    const char* mode = std::getenv("MOER_VULKAN_DESCRIPTORS");
    if (!mode)
        return std::nullopt;

    const std::string_view requested(mode);
    if (requested == "auto")
        return std::nullopt;
    if (requested == "sets")
        return VulkanDescriptorMode::Sets;
    if (requested == "heap")
        return VulkanDescriptorMode::Heap;
    throw std::runtime_error("Requested Vulkan descriptor backend is unavailable or invalid");
}

// Only an explicit "0" requests disabling push descriptors for comparison.
bool ReadPushDescriptorDisableOverride() {
    const char* push = std::getenv("MOER_VULKAN_PUSH_DESCRIPTORS");
    return push && std::string_view(push) == "0";
}

} // namespace

void VulkanDevice::CreateDescriptorHeap() {
    const auto& ext   = GetCapabilities();
    const auto& props = GetOptionalProperties();
    descriptor_caps   = {
        .heap   = ext.has_ext_descriptor_heap,
        .push =
            HasDeviceExtension(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME) && !ReadPushDescriptorDisableOverride(),
        .max_push_descriptors = props.push_descriptor_properties.maxPushDescriptors,
        .max_push_data        = static_cast<uint32>(props.descriptor_heap_properties.maxPushDataSize),
    };
    if (descriptor_caps.heap) {
        auto& fn           = descriptor_heap_functions;
        fn.write_resources = reinterpret_cast<PFN_vkWriteResourceDescriptorsEXT>(
            vkGetDeviceProcAddr(device, "vkWriteResourceDescriptorsEXT")
        );
        fn.write_samplers = reinterpret_cast<PFN_vkWriteSamplerDescriptorsEXT>(
            vkGetDeviceProcAddr(device, "vkWriteSamplerDescriptorsEXT")
        );
        fn.bind_resources = reinterpret_cast<PFN_vkCmdBindResourceHeapEXT>(
            vkGetDeviceProcAddr(device, "vkCmdBindResourceHeapEXT")
        );
        fn.bind_samplers = reinterpret_cast<PFN_vkCmdBindSamplerHeapEXT>(
            vkGetDeviceProcAddr(device, "vkCmdBindSamplerHeapEXT")
        );
        fn.push_data =
            reinterpret_cast<PFN_vkCmdPushDataEXT>(vkGetDeviceProcAddr(device, "vkCmdPushDataEXT"));
        descriptor_caps.heap =
            fn.write_resources && fn.write_samplers && fn.bind_resources && fn.bind_samplers && fn.push_data;
    }
    descriptor_mode = ResolveVulkanDescriptorMode(descriptor_caps, ReadDescriptorModeOverride());
    shader_binding_mode = ReadShaderBindingMode();
    LOG_INFO("Vulkan descriptors: backend={}, push={}, binding={}", VulkanDescriptorModeName(descriptor_mode),
             descriptor_caps.push, shader_binding_mode == ShaderBindingMode::Ordinary ? "ordinary" : "bindless");
    if (descriptor_mode == VulkanDescriptorMode::Heap)
        global_descriptor_heap.emplace(*this);
}

void VulkanDevice::CreateInternalShaders() {
    internal_shaders = MakeUnique<DeviceInternalShaders>();
    internal_shaders->sd_component_shuffle =
        ShaderManager::Get().Compute<ComponentShuffleShader>("core/utils/ShuffleBufferIndices.hlsl");
}

void VulkanDevice::DestroyInternalShaders() {
    internal_shaders.reset();
}

void VulkanDevice::CreateInternalResources() {

    CreateImmutableSamplers();
    CreateDescriptorHeap();
    bindless_tables = std::make_unique<VulkanBindlessTables>(*this);
}

void VulkanDevice::DestroyInternalResources() {
    bindless_tables.reset();
    DestroyImmutableSamplers();
    DestroyDescriptorHeap();
}

void VulkanDevice::CreateImmutableSamplers() {

    VkSamplerCreateInfo sampler_create_info{.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler_create_info.borderColor             = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    sampler_create_info.unnormalizedCoordinates = VK_FALSE;
    sampler_create_info.mipmapMode              = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sampler_create_info.mipLodBias              = 0.0f;
    sampler_create_info.minLod                  = 0.0f;
    sampler_create_info.maxLod                  = VK_LOD_CLAMP_NONE;
    for (uint32 i = 0; i < immutable_sampler_count; ++i) {
        ESamplerFilter          filter           = ESamplerFilter(i % SF_Num);
        ESamplerAddressMode     address_mode     = ESamplerAddressMode((i / SF_Num) % SAM_Num);
        ESamplerCompareFunction compare_function = ESamplerCompareFunction(i / (SAM_Num * uint32(SF_Num)));

        sampler_create_info.minFilter = sampler_create_info.magFilter =
            VulkanEnumTranslator::METoVKMinMagFilterMode(filter);
        sampler_create_info.addressModeU     = sampler_create_info.addressModeV =
            sampler_create_info.addressModeW = VulkanEnumTranslator::METoVKWrapMode(address_mode);

        sampler_create_info.compareOp =
            VulkanEnumTranslator::METoVKCompareOp(ECompareOption(compare_function));
        sampler_create_info.compareEnable = compare_function != SCF_NEVER;

        immutable_sampler_infos[i] = sampler_create_info;
        VK_CHECK_RESULT(vkCreateSampler(device, &sampler_create_info, VK_NULL_HANDLE, &immutable_samplers[i]));
    }
}

void VulkanDevice::DestroyImmutableSamplers() {
    for (auto& sampler : immutable_samplers) {
        if (sampler) {
            vkDestroySampler(device, sampler, VK_NULL_HANDLE);
            sampler = VK_NULL_HANDLE;
        }
    }
}

void VulkanDevice::DestroyDescriptorHeap() {
    global_descriptor_heap.reset();
}

void VulkanDevice::Destroy() {
#if WITH_NRD
    nrd_plugin.reset();
#endif
    compute_command_queue.reset();
    graphics_command_queue.reset();
    copy_queue.reset();
    compute_command_recorder.reset();
    graphics_command_recorder.reset();
    copy_command_recorder.reset();
    shutdown_sync_completed.store(
        queue_sync_complete_count.load(std::memory_order_acquire) >= 3,
        std::memory_order_release
    );
    LogFaultSummary();
    DestroyInternalShaders();
    FlushDeferredReleases();
    DestroyInternalResources();
    FlushDeferredReleases();
    if (allocator) {
        vmaDestroyAllocator(allocator);
        allocator = VK_NULL_HANDLE;
    }
    if (device) {
        vkDestroyDevice(device, VK_NULL_HANDLE);
    }
    device = VK_NULL_HANDLE;

    // The callback coalesces non-error messages. Flush before removing the
    // messenger so short-lived GPU gate processes cannot lose a final warning.
    FlushBufferedDebugMessages();
    if (debug_utils_messenger != VK_NULL_HANDLE) {
        vkDestroyDebugUtilsMessengerEXT(
            instance, debug_utils_messenger, VK_NULL_HANDLE
        );
        debug_utils_messenger = VK_NULL_HANDLE;
    }
    if (instance != VK_NULL_HANDLE) {
        vkDestroyInstance(instance, VK_NULL_HANDLE);
        instance = VK_NULL_HANDLE;
    }
    // The VkInstanceCreateInfo pNext callback is active during instance
    // destruction even after the explicit messenger is gone.
    FlushBufferedDebugMessages();

    LOG_INFO("VulkanRHI: Device destroyed.");

    // Assertion failed: m_pMetadata->IsEmpty() && "Some allocations were not freed before destruction of this memory block!"
}

Set<std::string> VulkanDevice::GetGpuExtensions(VkPhysicalDevice gpu, const char* layer_name) {
    uint32   gpu_extension_count = 0;
    VkResult result = vkEnumerateDeviceExtensionProperties(gpu, layer_name, &gpu_extension_count, nullptr);
    if (result != VK_SUCCESS || gpu_extension_count == 0) {
        return {};
    }

    Array<VkExtensionProperties> gpu_extensions(gpu_extension_count);
    result =
        vkEnumerateDeviceExtensionProperties(gpu, layer_name, &gpu_extension_count, gpu_extensions.data());
    if (result != VK_SUCCESS) {
        return {};
    }

    Set<std::string> ret;
    for (const auto& extension : gpu_extensions)
        ret.insert(extension.extensionName);

    return ret;
}

TQueueFamilyPropertiesArray VulkanDevice::GetQueueFamilyProperties(VkPhysicalDevice gpu) {
    uint32 queue_family_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &queue_family_count, nullptr);
    assert(queue_family_count > 0);
    TQueueFamilyPropertiesArray queue_family_props(queue_family_count);
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &queue_family_count, queue_family_props.data());

    return queue_family_props;
}

static int32 FindQueueFamilyIndex(
    std::span<const VkQueueFamilyProperties> queue_family_props,
    VkQueueFlags                             required_queue_flags,
    VkQueueFlags                             exclude_queue_flags
) {
    for (uint32 i = 0; i < queue_family_props.size(); ++i) {
        const VkQueueFlags flags = queue_family_props[i].queueFlags;
        if ((flags & required_queue_flags) == required_queue_flags &&
            (flags & exclude_queue_flags) == 0) {
            return static_cast<int32>(i);
        }
    }
    return -1;
}

uint32 VulkanDevice::GetQueueFamilyIndex(EQueueType type) const {
    switch (type) {

        case EQueueType::Graphics:
            return device_info.queue_family_indices.graphics.value();
        case EQueueType::Compute:
            return device_info.queue_family_indices.compute.value();
        case EQueueType::Copy:
            return device_info.queue_family_indices.transfer.value();
        case EQueueType::Num: {
            break;
        }
        case EQueueType::Ignore: {
            return VK_QUEUE_FAMILY_IGNORED;
        }
    }
    assert(false && "Invalid queue type.");
    return VK_QUEUE_FAMILY_IGNORED;
}

uint32 VulkanDevice::GetTimestampValidBits(
    EQueueType queue_type
) const {
    const uint32 family_index = GetQueueFamilyIndex(queue_type);
    return family_index < device_info.queue_family_props.size() ?
               device_info.queue_family_props[family_index].
                   timestampValidBits :
               0u;
}

VkQueueFlags VulkanDevice::GetQueueFamilyFlags(
    EQueueType queue_type
) const {
    const uint32 family_index = GetQueueFamilyIndex(queue_type);
    return family_index < device_info.queue_family_props.size() ?
               device_info.queue_family_props[family_index].queueFlags :
               VkQueueFlags{0};
}

EVulkanTimestampQueryResetMode
VulkanDevice::GetTimestampQueryResetMode(
    EQueueType queue_type,
    uint32     effective_valid_bits
) const {
    if (effective_valid_bits == 0) {
        return EVulkanTimestampQueryResetMode::Unsupported;
    }
    const VkQueueFlags queue_flags =
        GetQueueFamilyFlags(queue_type);
    if ((queue_flags &
         (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) != 0) {
        return EVulkanTimestampQueryResetMode::CommandBuffer;
    }
    // VulkanDevice passes the queried Vulkan 1.2 feature chain unchanged to
    // vkCreateDevice. A supported hostQueryReset value is therefore also the
    // enabled value used by this native host-reset path.
    if ((queue_flags & VK_QUEUE_TRANSFER_BIT) != 0 &&
        device_info.core_features.GetCore12Features().hostQueryReset ==
            VK_TRUE) {
        return EVulkanTimestampQueryResetMode::Host;
    }
    return EVulkanTimestampQueryResetMode::Unsupported;
}

EVulkanTimestampQueryResetMode
VulkanDevice::GetTimestampQueryResetMode(
    EQueueType queue_type
) const {
    return GetTimestampQueryResetMode(
        queue_type, GetTimestampValidBits(queue_type)
    );
}

QueueFamilyIndices VulkanDevice::SelectQueueFamilyIndices(VkPhysicalDevice gpu) const {
    QueueFamilyIndices indices;

    auto queue_family_props = GetQueueFamilyProperties(gpu);
    // AMD GPU的DMA/Transfer队列功能受限，提交包含Barrier/LayoutTransition的命令会导致DeviceLost
    // 所以如果检测到AMD GPU，就强制transfer队列 = graphics队列
    VkPhysicalDeviceProperties gpu_props{};
    vkGetPhysicalDeviceProperties(gpu, &gpu_props);
    const bool is_amd = (gpu_props.vendorID == 0x1002);

    const int32 graphics = FindQueueFamilyIndex(queue_family_props, VK_QUEUE_GRAPHICS_BIT, 0);
    if (graphics < 0) {
        return indices;
    }
    indices.graphics   = graphics;
    indices.present    = graphics;
    if (is_amd) {
        indices.transfer = graphics;
        LOG_WARNING(
            "AMD GPU '{}' (vendorID={:#x}) detected. "
            "Forcing transfer queue = graphics to avoid DMA queue VK_ERROR_DEVICE_LOST.",
            gpu_props.deviceName,
            gpu_props.vendorID
        );
    } else {
        int32 transfer = FindQueueFamilyIndex(
            queue_family_props, VK_QUEUE_TRANSFER_BIT, VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT
        );
        if (transfer < 0) {
            transfer = FindQueueFamilyIndex(queue_family_props, VK_QUEUE_TRANSFER_BIT, VK_QUEUE_GRAPHICS_BIT);
        }
        if (transfer < 0) {
            transfer = graphics;
        }
        indices.transfer = transfer;
    }

    const int32 compute = FindQueueFamilyIndex(queue_family_props, VK_QUEUE_COMPUTE_BIT, VK_QUEUE_GRAPHICS_BIT);
    if (compute >= 0) {
        indices.compute = compute;
    } else {
        indices.compute = graphics;
    }

    return indices;
}

bool VulkanDevice::HasDeviceExtension(std::string_view ext_name) const {
    return std::ranges::any_of(device_info.enabled_extensions, [&](const char* name) {
        return name == ext_name;
    });
}

bool VulkanDevice::IsExtensionCooperativeEnabled() const {
    return device_info.capabilities.IsCooperativeInferenceEnabled();
}

const CooperativeExtensionInfo& VulkanDevice::GetCooperativeExtensionInfo() const {
    return cooperative_extension_info;
}

bool VulkanDevice::TryConvertCooperativeVectorMatrix(
    const CooperativeVectorConversionDesc& desc,
    std::span<const byte>                  src_data,
    std::span<byte>                        dst_data
) const {
    const auto log_error = [&](std::string_view message) {
        LOG_ERROR("VulkanRHI: TryConvertCooperativeVectorMatrix failed: {}", message);
    };

    if (!device_info.capabilities.IsCooperativeVectorEnabled()) {
        log_error("VK_NV_cooperative_vector is not enabled on the current device.");
        return false;
    }
    if (vkConvertCooperativeVectorMatrixNV == nullptr) {
        log_error("vkConvertCooperativeVectorMatrixNV is unavailable.");
        return false;
    }
    if (src_data.empty() || dst_data.empty()) {
        log_error("Source and destination buffers must be non-empty.");
        return false;
    }

    size_t required_dst_size = dst_data.size_bytes();

    VkConvertCooperativeVectorMatrixInfoNV info{};
    info.sType               = VK_STRUCTURE_TYPE_CONVERT_COOPERATIVE_VECTOR_MATRIX_INFO_NV;
    info.srcSize             = src_data.size_bytes();
    info.srcData.hostAddress = src_data.data();
    info.pDstSize            = &required_dst_size;
    info.dstData.hostAddress = dst_data.data();
    info.srcComponentType    = static_cast<VkComponentTypeKHR>(desc.src_component_type);
    info.dstComponentType    = static_cast<VkComponentTypeKHR>(desc.dst_component_type);
    info.numRows             = desc.num_rows;
    info.numColumns          = desc.num_columns;
    info.srcLayout           = static_cast<VkCooperativeVectorMatrixLayoutNV>(desc.src_layout);
    info.srcStride           = desc.src_stride;
    info.dstLayout           = static_cast<VkCooperativeVectorMatrixLayoutNV>(desc.dst_layout);
    info.dstStride           = desc.dst_stride;

    const VkResult result = vkConvertCooperativeVectorMatrixNV(device, &info);
    if (result != VK_SUCCESS) {
        log_error(string_VkResult(result));
        return false;
    }
    if (required_dst_size > dst_data.size_bytes()) {
        LOG_ERROR(
            "VulkanRHI: TryConvertCooperativeVectorMatrix failed: destination buffer is too small "
            "(required={} bytes, actual={} bytes).",
            required_dst_size,
            dst_data.size_bytes()
        );
        return false;
    }

    return true;
}

void VulkanDevice::PopulateDebugMessengerCreateInfo(VkDebugUtilsMessengerCreateInfoEXT& create_info) {
    create_info = {};

    create_info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
    create_info.messageSeverity =
        VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
        VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    create_info.messageType     = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                                   VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                                   VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    create_info.pfnUserCallback = DebugCallback;
}

void VulkanDevice::FlushDebugMessages() const {
    FlushBufferedDebugMessages();
}

void VulkanDevice::WaitIdle() {
    if (IsDeviceLost()) {
        return;
    }

    std::unique_lock<std::shared_mutex> gate(native_queue_gate);
    if (IsDeviceLost()) {
        return;
    }

    Array<std::unique_lock<std::mutex>> queue_locks;
    const auto                         queue_mutexes = GetUniqueQueueHostMutexes();
    queue_locks.reserve(queue_mutexes.size());
    for (auto* mutex : queue_mutexes) {
        queue_locks.emplace_back(*mutex);
    }

    const VulkanOperationContext context{.operation = EVulkanFaultOperation::DeviceWaitIdle};
#if MOER_VULKAN_TEST_SUPPORT
    NotifyVulkanDeviceIdleWait(context);
#endif
    const VkResult               result = vkDeviceWaitIdle(device);
    if (result != VK_SUCCESS) {
        if (TryBeginFirstFault(result)) {
            PublishFirstFaultLocked(context, result, false, false);
        }
        if (result != VK_ERROR_DEVICE_LOST) {
            EmergencyExitWithoutVulkanCleanup(context, result);
        }
    }
}

void VulkanDevice::SetupDebugUtilsMessengerEXT() {
    VkDebugUtilsMessengerCreateInfoEXT debug_utils_messenger_create_info{};
    PopulateDebugMessengerCreateInfo(debug_utils_messenger_create_info);
    VK_CHECK_RESULT(vkCreateDebugUtilsMessengerEXT(
        instance, &debug_utils_messenger_create_info, nullptr, &debug_utils_messenger
    ));
}

CommandQueue& VulkanDevice::GetCommandQueue(EQueueType type) {

    switch (type) {
        case EQueueType::Graphics:
            return *graphics_command_queue;
        case EQueueType::Compute:
            return *compute_command_queue;
        case EQueueType::Copy:
        default:
            assert(false && "Unknown queue type.");
    }
    return *graphics_command_queue;
}

VulkanCommandRecorder& VulkanDevice::GetCommandRecorder(EQueueType type) {
    switch (type) {
        case EQueueType::Graphics:
            return *graphics_command_recorder;
        case EQueueType::Compute:
            return *compute_command_recorder;
        case EQueueType::Copy:
            return *copy_command_recorder;
        default:
            throw std::invalid_argument("Unsupported Vulkan command recorder queue type");
    }
}

RHIQueueTopology VulkanDevice::GetQueueTopology() const {
    const uint32 graphics_native_id = 0;
    const uint32 compute_native_id =
        compute_queue_handle == graphics_queue_handle ? graphics_native_id : 1u;
    const uint32 copy_native_id =
        transfer_queue_handle == graphics_queue_handle ?
            graphics_native_id :
        transfer_queue_handle == compute_queue_handle ?
            compute_native_id :
            compute_native_id + 1;

    return RHIQueueTopology{
        .graphics = RHIQueueBinding{
            EQueueType::Graphics,
            graphics_native_id,
            device_info.queue_family_indices.graphics.value(),
        },
        .compute = RHIQueueBinding{
            EQueueType::Compute,
            compute_native_id,
            device_info.queue_family_indices.compute.value(),
        },
        .copy = RHIQueueBinding{
            EQueueType::Copy,
            copy_native_id,
            device_info.queue_family_indices.transfer.value(),
        },
    };
}

CopyQueue& VulkanDevice::GetCopyQueue() {
    return *copy_queue;
}

TextureRef VulkanDevice::CreateTexture(
    std::string_view  name,
    const TextureInfo& _info
) {
    TextureInfo info = _info;
    if (!info.debug_name.has_value()) {
        info.debug_name = std::string(name);
    }
    return TextureRef{MoerNew(VulkanTexture)(info, this)};
}

BufferRef VulkanDevice::CreateBuffer(
    std::string_view  name,
    uint32            element_cnt,
    uint32            byte_stride,
    EBufferUsageFlags usage,
    EPixelFormat      format
) {
    BufferInfo info{element_cnt, byte_stride, usage, format};
    return BufferRef{MoerNew(VulkanBuffer)(name, info, *this)};
}

BindlessArrayRef VulkanDevice::CreateBindlessArray(uint32 max_size) {
    if (max_size > RenderDevice::k_default_bindless_array_size)
        throw std::invalid_argument("Vulkan bindless array exceeds the supported size");
    return MoerNew(DirectBindlessArray)(*bindless_tables, max_size);
}

FenceRef VulkanDevice::CreateFence() {
    return FenceRef{MoerNew(VulkanTimeline)(*this)};
}

#pragma region[ raytracing ]

RaytracingGeometryRef VulkanDevice::CreateRaytracingGeometry(const RaytracingGeometryInfo& info) {
    return RaytracingGeometryRef{MoerNew(VulkanRaytracingGeometry)(info, this)};
}

RaytracingSceneRef VulkanDevice::CreateRaytracingScene() {
    return RaytracingSceneRef{MoerNew(VulkanRaytracingScene)(this)};
}

#pragma endregion

SwapchainRef VulkanDevice::CreateSwapchain(const SwapchainCreateInfo& info) {
    return SwapchainRef{MoerNew(VulkanSwapchain)(*this, info)};
}

void VulkanDevice::EnqueueDeferredRelease(RHIResource* object) {
    deferred_release_queue.Push(object);
}

void VulkanDevice::FlushDeferredReleases() {
    Array<RHIResource*> objects;
    deferred_release_queue.PopAll(objects);
    for (auto* object : objects) {
        MoerDelete(object);
    }
}

VkSampler VulkanDevice::GetSampler(Sampler sampler) const {
    return immutable_samplers[GetSamplerIndex(sampler)];
}

void VulkanDevice::SetResourceName(uint64 handle, VkObjectType type, const std::string_view name) {

    VkDebugUtilsObjectNameInfoEXT name_info{VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT};
    name_info.objectType   = type;
    name_info.objectHandle = handle;
    name_info.pObjectName  = name.data();
    vkSetDebugUtilsObjectNameEXT(device, &name_info);
}

RuntimePlugin* VulkanDevice::LoadPlugin(std::string_view name) {
#if WITH_NRD
    if (name == Ext::NRDPlugin::name) {
        return nrd_plugin.get();
    }
#endif
    return nullptr;
}

void VulkanDevice::CopyData(const BufferView& dst, const void* data, uint64 size) {
    auto* buffer = ResourceCast(dst.buffer);
    VK_CHECK_RESULT(
        vmaCopyMemoryToAllocation(allocator, data, buffer->GetAllocation(), dst.GetByteOffset(), size)
    );
}
void VulkanDevice::CopyData(void* dst, const BufferView& src, uint64 size) {
    auto* buffer = ResourceCast(src.buffer);
    VK_CHECK_RESULT(
        vmaCopyAllocationToMemory(allocator, buffer->GetAllocation(), src.GetByteOffset(), dst, size)
    );
}

}; // namespace Moer::Render
