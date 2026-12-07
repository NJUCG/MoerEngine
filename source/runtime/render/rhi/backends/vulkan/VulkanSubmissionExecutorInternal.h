#ifndef MOER_VULKAN_SUBMISSION_EXECUTOR_INTERNAL_H
#define MOER_VULKAN_SUBMISSION_EXECUTOR_INTERNAL_H

#include "VulkanSubmissionExecutor.h"
#include "rhi/RHICommon.h"
#include "rhi/executor/RHIExecutorBackend.h"

#include <limits>
#include <string_view>

namespace Moer::Render::VulkanSubmissionInternal {

bool SameNativeQueue(const RHIQueueTopology& _topology, EQueueType _lhs, EQueueType _rhs);
bool SubmitContainsQuery(const CmdSubmit& _submit);
bool IsNativeQueue(EQueueType _queue);
bool IsCopyCommand(Command::EType _type);
bool IsParallelTranslateCandidate(const RHISubmissionRequest& _entry);

struct BatchPreflightResult {
    bool             valid{true};
    std::string_view reason{"none"};
    size_t           source_index{std::numeric_limits<size_t>::max()};
    size_t           command_index{std::numeric_limits<size_t>::max()};
};

BatchPreflightResult ValidateBatch(const RHISubmissionBatch& _batch);
const char*          TopologyErrorName(ERHISubmissionTopologyError _error);
void                 ResolveRejectedPresent(std::optional<RHIPresentRequest>& _present);

} // namespace Moer::Render::VulkanSubmissionInternal

#endif // MOER_VULKAN_SUBMISSION_EXECUTOR_INTERNAL_H
