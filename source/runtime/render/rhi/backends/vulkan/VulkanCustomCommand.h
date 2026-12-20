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

    // Parallel also allows recording before submission acceptance. Execute
    // must only encode private commands and tolerate discard or re-recording.
    virtual ERHITranslateExecutionClass TranslationClass() const noexcept {
        return ERHITranslateExecutionClass::SerialControl;
    }

    // Opt in when Execute must run once in order on the sealing thread.
    // The owner must serialize access to mutable SDK state across submissions.
    virtual bool CanRecordAtSeal() const noexcept { return false; }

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
