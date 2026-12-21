#pragma once

#include "rhi/executor/RHIExecutor.h"

#include <exception>
#include <string_view>

// Implementation details shared by request preparation, publication and rejection.
namespace Moer::Render::RHIExecutorDetail {

inline bool IsSubmissionQueue(EQueueType queue) {
    return queue == EQueueType::Graphics || queue == EQueueType::Compute || queue == EQueueType::Copy;
}

void ReportExecutorFailure(
    std::string_view          operation,
    std::string_view          stage,
    const std::exception_ptr& failure
) noexcept;

std::shared_ptr<RHIBackendExecutor> CreateBackendExecutor(uint32 submission_batch_window);

void FinalizeRejectedSubmissions(
    Array<CmdSubmit>&& submits,
    std::string_view              reason,
    RHIPresentRequest*            present = nullptr
) noexcept;

void FinalizeRejectedBackendBatch(RHISubmissionBatch&& batch, std::string_view reason) noexcept;

} // namespace Moer::Render::RHIExecutorDetail
