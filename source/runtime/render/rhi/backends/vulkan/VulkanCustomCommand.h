#ifndef VULKAN_CUSTOM_COMMAND_H
#define VULKAN_CUSTOM_COMMAND_H

#include "rhi/RHIDeviceImpl.h"

#include "VulkanPipelineArgument.h"
#include "VulkanPlatform.h"

namespace Moer::Render {

struct VulkanCustomDispatchCmd : public CustomDispatchCmd {
public:
    struct ResourceUsage {
        TArg               resource;
        VulkanArgumentInfo info;

        template<typename Arg>
            requires(std::is_constructible_v<TArg, Arg &&>)
        ResourceUsage(Arg&& argument, const VulkanArgumentInfo& argument_info) :
            resource(std::forward<Arg>(argument)),
            info(argument_info) {}
    };

    virtual std::span<const ResourceUsage> GetResourceUsages() const = 0;

    // Opt in only when the caller declares every public resource in RDG and
    // Execute synchronizes private work, returning public resources in their
    // declared pass states. GetResourceUsages is checked against those public
    // declarations; it never causes inferred barriers or preferred-state restoration.
    virtual bool PreservesCompiledResourceStates() const { return false; }

    // Inline commands read immutable inputs and only encode into the supplied
    // buffer. Worker commands may be discarded before a submission exists.
    // External SDKs advance private state once during ordered preparation and
    // supply a self-contained secondary command buffer for replay.
    enum class RecordingMode : uint8 { Queue, Worker, External };
    virtual RecordingMode GetRecordingMode() const noexcept { return RecordingMode::Queue; }

    // TODO: If translation must mutate shared CPU resource state, add explicit
    // producer/consumer dependencies (e.g. UE's RHIThreadFence and LastMutate)
    // before permitting it. GPU submission order cannot protect CPU readers.

    void IterateArgs(const std::function<void(const TArg&, ERHIAccessFlags)>& visit) const final {
        for (const auto& usage : GetResourceUsages()) {
            visit(usage.resource, usage.info.GetAccess());
        }
    }

    struct VulkanDispatchContext {
        VkInstance       instance;
        VkPhysicalDevice gpu;
        VkDevice         device;
        VkCommandBuffer  cmd_list;
    };

public:
    VulkanCustomDispatchCmd()  = default;
    ~VulkanCustomDispatchCmd() = default;

    virtual void Execute(const VulkanDispatchContext& context) const = 0;
};

} // namespace Moer::Render

#endif
