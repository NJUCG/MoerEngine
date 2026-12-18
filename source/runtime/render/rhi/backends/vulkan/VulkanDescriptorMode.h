#pragma once

#include "misc/Types.h"
#include <optional>
#include <stdexcept>

namespace Moer::Render {

// Pipelines use the device backend unless a concrete binding constraint requires
// a fallback. Bindless resource access does not determine descriptor storage.
enum class VulkanDescriptorMode : uint8 {
    Sets,
    Heap
};

struct VulkanDescriptorCapabilities {
    bool     heap                 = false;
    bool     push                 = false;
    uint32   max_push_descriptors = 0;
    uint32   max_push_data        = 0;
};

// No request uses the automatic preference; an explicit request must be available.
constexpr VulkanDescriptorMode ResolveVulkanDescriptorMode(
    const VulkanDescriptorCapabilities& caps,
    std::optional<VulkanDescriptorMode> requested = std::nullopt
) {
    if (requested) {
        if (*requested == VulkanDescriptorMode::Sets ||
            (*requested == VulkanDescriptorMode::Heap && caps.heap)) {
            return *requested;
        }
        throw std::runtime_error("Requested Vulkan descriptor backend is unavailable or invalid");
    }

    return caps.heap ? VulkanDescriptorMode::Heap : VulkanDescriptorMode::Sets;
}

// Only the single parameter UBO can be pushed. The resource tables stay bound.
constexpr bool UseVulkanPushDescriptor(
    VulkanDescriptorMode                mode,
    const VulkanDescriptorCapabilities& caps,
    uint32                              parameter_size
) {
    return mode == VulkanDescriptorMode::Sets && parameter_size != 0 && caps.push && caps.max_push_descriptors != 0;
}

constexpr const char* VulkanDescriptorModeName(VulkanDescriptorMode mode) {
    switch (mode) {
        case VulkanDescriptorMode::Heap:
            return "heap";
        default:
            return "sets";
    }
}

} // namespace Moer::Render
