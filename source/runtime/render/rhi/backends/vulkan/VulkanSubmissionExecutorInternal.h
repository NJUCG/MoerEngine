#ifndef MOER_VULKAN_SUBMISSION_EXECUTOR_INTERNAL_H
#define MOER_VULKAN_SUBMISSION_EXECUTOR_INTERNAL_H

#include "VulkanSubmissionExecutor.h"
#include "rhi/RHICommon.h"
#include "rhi/executor/RHIExecutorBackend.h"

#include <limits>
#include <string_view>

namespace Moer::Render::VulkanSubmissionInternal {

bool SameNativeQueue(const RHIQueueTopology& topology, EQueueType lhs, EQueueType rhs);
bool IsNativeQueue(EQueueType queue);
bool IsCopyCommand(Command::EType type);
bool IsParallelTranslateCandidate(const CmdSubmit& entry);

struct BatchPreflightResult {
    bool             valid{true};
    std::string_view reason{"none"};
    size_t           source_index{std::numeric_limits<size_t>::max()};
    size_t           command_index{std::numeric_limits<size_t>::max()};
};

BatchPreflightResult ValidateBatch(const RHISubmissionBatch& batch);
void                 ResolveRejectedPresent(std::optional<RHIPresentRequest>& present);

} // namespace Moer::Render::VulkanSubmissionInternal

#endif // MOER_VULKAN_SUBMISSION_EXECUTOR_INTERNAL_H
