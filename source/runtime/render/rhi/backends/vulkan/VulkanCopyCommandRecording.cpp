#include "VulkanCommandQueries.h"
#include "VulkanCommandRecorder.h"
#include "VulkanDevice.h"
#include "VulkanMacroUtils.h"
#include "VulkanQueueInternal.h"
#include "misc/Types.h"
#if MOER_VULKAN_TEST_SUPPORT
#include "vulkan/VulkanSubmissionTestHooksInternal.h"
#endif

#include <algorithm>
#include <exception>
#include <limits>

namespace Moer::Render {

void VulkanCommandRecorder::RecordCopy(VulkanPendingSubmission& pending) noexcept {
    assert(GetCurrentRHIThreadRole() == ERHIThreadRole::Translate);
    assert(queue_type == EQueueType::Copy);
    assert(pending.execution_lease.OwnsGate());
    if (pending.submission_outcome.has_value()) {
        return;
    }
    try {
        pending.resource_state_program = VulkanResourceStateValidator::Compile(pending.submit);
        if (device.IsFaulted()) {
            device.RecordRejectedSubmit();
            pending.submission_outcome = VulkanOperationResult{EVulkanOperationStatus::Rejected, device.GetFirstFaultResult()};
            return;
        }

        auto reject_before_native_record = [&](const VulkanOperationResult& outcome,
                                               std::string_view             reason) {
            try {
                LOG_ERROR(
                    "[RHIExecutor][Vulkan] Copy rejected before native "
                    "record: timeline={} reason={} VkResult={}",
                    pending.timeline,
                    reason,
                    static_cast<int32>(outcome.result)
                );
            } catch (...) {
            }
            device.RecordRejectedSubmit();
            pending.submission_outcome    = outcome;
            pending.recoverable_rejection = outcome.status == EVulkanOperationStatus::Rejected &&
                                             !device.IsFaulted() && outcome.result != VK_ERROR_DEVICE_LOST;
        };

        if (!SupportsCompiledCommands(pending.submit, EQueueType::Copy)) {
            reject_before_native_record(
                {EVulkanOperationStatus::Rejected, VK_ERROR_FEATURE_NOT_PRESENT},
                "Copy submission requires compiled commands and explicit barriers"
            );
            return;
        }

        size_t               timestamp_query_slot_count = 0;
        Array<uint64>        open_timestamp_queries{};
        UnorderedSet<uint64> seen_timestamp_queries{};
        for (const UniquePtr<Command>& command : pending.submit.cmds) {
            if (!command || command->Type() != Command::EType::Query) {
                continue;
            }
            const auto& query = *static_cast<const QueryCmd*>(command.get());
            if (!query.IsTimestamp() || query.GetQueueType() != EQueueType::Copy || !query.Token().Valid() ||
                query.Token().Kind() != QueryKind::Timestamp) {
                reject_before_native_record(
                    VulkanOperationResult{EVulkanOperationStatus::Rejected, VK_ERROR_FEATURE_NOT_PRESENT},
                    "Copy payload contains a non-Copy timestamp query"
                );
                return;
            }
            const bool token_owned_by_submit = std::any_of(
                pending.submit.query_tokens.begin(),
                pending.submit.query_tokens.end(),
                [&query](const QueryToken& token) {
                    return token.Valid() && token.Id() == query.Token().Id() && token.Kind() == QueryKind::Timestamp;
                }
            );
            if (!token_owned_by_submit) {
                reject_before_native_record(
                    VulkanOperationResult{EVulkanOperationStatus::Rejected, VK_ERROR_FEATURE_NOT_PRESENT},
                    "Copy timestamp query token is not owned by the submit"
                );
                return;
            }
            if (query.IsBegin()) {
                if (!seen_timestamp_queries.emplace(query.Token().Id()).second) {
                    reject_before_native_record(
                        VulkanOperationResult{EVulkanOperationStatus::Rejected, VK_ERROR_FEATURE_NOT_PRESENT},
                        "Copy timestamp query token is recorded more than once"
                    );
                    return;
                }
                open_timestamp_queries.push_back(query.Token().Id());
            } else if (open_timestamp_queries.empty() || open_timestamp_queries.back() != query.Token().Id()) {
                reject_before_native_record(
                    VulkanOperationResult{EVulkanOperationStatus::Rejected, VK_ERROR_FEATURE_NOT_PRESENT},
                    "Copy timestamp query boundaries are malformed"
                );
                return;
            } else {
                open_timestamp_queries.pop_back();
            }
            ++timestamp_query_slot_count;
        }
        if (!open_timestamp_queries.empty()) {
            reject_before_native_record(
                VulkanOperationResult{EVulkanOperationStatus::Rejected, VK_ERROR_FEATURE_NOT_PRESENT},
                "Copy timestamp query boundaries are incomplete"
            );
            return;
        }
        if (timestamp_query_slot_count > std::numeric_limits<uint32>::max()) {
            reject_before_native_record(
                VulkanOperationResult{EVulkanOperationStatus::Rejected, VK_ERROR_OUT_OF_POOL_MEMORY},
                "Copy timestamp query slot count exceeds uint32 capacity"
            );
            return;
        }

        uint32 effective_timestamp_valid_bits = device.GetTimestampValidBits(EQueueType::Copy);
#if MOER_VULKAN_TEST_SUPPORT
        if (timestamp_query_slot_count != 0) {
            const VulkanScriptedTimestampValidBitsOverrideForTesting* scripted_override =
                GetVulkanScriptedTimestampValidBitsOverrideForTesting();
            if (scripted_override != nullptr) {
                effective_timestamp_valid_bits = std::min(
                    effective_timestamp_valid_bits,
                    scripted_override->callback(
                        scripted_override->context, EQueueType::Copy, effective_timestamp_valid_bits
                    )
                );
            }
        }
#endif
        const EVulkanTimestampQueryResetMode timestamp_reset_mode =
            device.GetTimestampQueryResetMode(EQueueType::Copy, effective_timestamp_valid_bits);
        const bool suppress_timestamp_queries =
            timestamp_query_slot_count != 0 && timestamp_reset_mode == EVulkanTimestampQueryResetMode::Unsupported;

        pending.command_contexts.emplace_back(AcquireContext());
        VulkanCommandContext& command_context = *pending.command_contexts.front();
        try {
            if (timestamp_query_slot_count != 0) {
                command_context.ConfigureTimestampCapabilityForRecording(
                    effective_timestamp_valid_bits, timestamp_reset_mode
                );
            }
            command_context.EnsureQueryCapacity(suppress_timestamp_queries ? 0 : timestamp_query_slot_count, 0);
        } catch (const std::exception& error) {
            try {
                LOG_ERROR(
                    "[RHIExecutor][Vulkan] Copy query pool preparation "
                    "failed: {}",
                    error.what()
                );
            } catch (...) {
            }
            const bool device_faulted = device.IsFaulted();
            reject_before_native_record(
                VulkanOperationResult{
                    device_faulted ? EVulkanOperationStatus::Faulted : EVulkanOperationStatus::Rejected,
                    device_faulted ? device.GetFirstFaultResult() : VK_ERROR_OUT_OF_POOL_MEMORY
                },
                "Copy query pool preparation failed"
            );
            return;
        } catch (...) {
            const bool device_faulted = device.IsFaulted();
            reject_before_native_record(
                VulkanOperationResult{
                    device_faulted ? EVulkanOperationStatus::Faulted : EVulkanOperationStatus::Rejected,
                    device_faulted ? device.GetFirstFaultResult() : VK_ERROR_OUT_OF_POOL_MEMORY
                },
                "Copy query pool preparation failed"
            );
            return;
        }
        RecordCopyCommands(command_context, pending.submit, suppress_timestamp_queries);
        pending.has_native_commands = true;
        return;
    } catch (const VulkanCallError& error) {
        device.RecordRejectedSubmit();
        device.TryLatchFirstFault(pending.context, error.GetResult(), false);
        pending.submission_outcome = VulkanOperationResult{EVulkanOperationStatus::Faulted, error.GetResult()};
    } catch (const std::exception& error) {
        try {
            LOG_ERROR("[RHIExecutor][Vulkan] Copy translation threw: {}", error.what());
        } catch (...) {
        }
    } catch (...) {
        try {
            LOG_ERROR("[RHIExecutor][Vulkan] Copy translation threw");
        } catch (...) {
        }
    }

    if (!pending.submission_outcome.has_value()) {
        device.RecordRejectedSubmit();
        pending.submission_outcome = VulkanOperationResult{EVulkanOperationStatus::Faulted, VK_ERROR_UNKNOWN};
    }
}

} // namespace Moer::Render
