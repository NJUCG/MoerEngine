#ifndef VULKAN_NRD_PLUGIN_H
#define VULKAN_NRD_PLUGIN_H

#include "rhi/plugin/NrdPlugin.h"

namespace Moer::Render {
class VulkanDevice;
}

namespace Moer::Render::Ext {

class VulkanNrdPlugin : public NRDPlugin {
public:
    VulkanNrdPlugin(VulkanDevice* device) : device(device) {}
    ~VulkanNrdPlugin() = default;

    SharedPtr<NRDInterface> CreateInterface(
        uint8  max_frame_in_flight = 0,
        uint16 frame_width         = 0,
        uint16 frame_height        = 0
    ) override;

    SharedPtr<NRDInterface> RecreateInterface(
        SharedPtr<NRDInterface> _interface,
        uint16                  frame_width  = 0,
        uint16                  frame_height = 0
    ) override;

private:
    VulkanDevice* device;
};

}; // namespace Moer::Render::Ext
#endif // VULKAN_NRD_PLUGIN_H
