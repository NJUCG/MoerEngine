#include "VulkanCommandProfiler.h"
#include "VulkanDevice.h"
#include "log/LogSystem.h"
#include "misc/Types.h"

#include <cassert>
#include <chrono>

namespace Moer::Render {

VulkanTimestampProfiler::VulkanTimestampProfiler(VulkanNativeQueryPool& pool) : timestamp_pool(pool) {

    timestamp_period = timestamp_pool.GetDevice().GetCoreProperties().core_1_0.limits.timestampPeriod;
    name2sample.reserve(100);
}
void VulkanTimestampProfiler::CollectProfiling(VkCommandBuffer cb) {
    bool b_any_query_used = queries_used[cur_frame].any();
    if (b_any_query_used) {
        VkResult result = vkGetQueryPoolResults(
            timestamp_pool.GetDevice().GetDevice(),
            timestamp_pool.GetHandle(),
            s_max_num_profiler_queries_per_frame * cur_frame,
            s_max_num_profiler_queries_per_frame,
            sizeof(query_pool_results),
            query_pool_results.data(),
            sizeof(query_pool_results[0]) * 2, // each result contain two int
            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT
        );

        if (result != VK_SUCCESS && result != VK_NOT_READY) {
            LOG_ERROR("Failed call to vkGetQueryPoolResults, error code = {}\n", uint64(result));
            b_any_query_used = false;
        }
    }

    if (b_any_query_used) {
        for (auto& [name, sample] : name2sample) {
            // clang-format off
                if (IsQueryUsed (sample.index * 2 + 0 + cur_frame * s_max_num_profiler_queries_per_frame)
                    && IsQueryUsed(sample.index * 2 + 1 + cur_frame * s_max_num_profiler_queries_per_frame)
                    && query_pool_results[sample.index * 2 * 2 + 1] != 0 // first *2 for begin/end, second *2 for query result
                    && query_pool_results[(sample.index * 2 + 1) * 2 + 1] != 0) {
                // clang-format on

                uint64 begin = query_pool_results[sample.index * 2 * 2 + 0];
                uint64 end   = query_pool_results[(sample.index * 2 + 1) * 2 + 0];
                sample.Record(end - begin);
            } else {
                // not valid
                sample.Reset();
            }
        }
    } else {
        query_pool_results.fill(0);
    }

    vkCmdResetQueryPool(
        cb,
        timestamp_pool.GetHandle(),
        s_max_num_profiler_queries_per_frame * cur_frame,
        s_max_num_profiler_queries_per_frame
    );

    queries_used[cur_frame].reset();
}

int VulkanTimestampProfiler::GetQueryStorageIndex(std::string_view _name) {
    const std::string name{_name};
    if (const auto found = name2sample.find(name); found != name2sample.end()) {
        return found->second.index;
    }
    if (name2sample.size() >= s_query_max_storage) {
        LOG_ERROR(
            "GPU profiler query-name capacity ({}) exhausted; skipping timestamp scope '{}'.", s_query_max_storage, name
        );
        return -1;
    }
    const int index = static_cast<int>(name2sample.size());
    name2sample.emplace(name, Sample(index));
    return index;
}

void VulkanTimestampProfiler::BeginProfilerSession(
    VulkanCommandList&      cmd_list,
    std::string_view        name,
    VkPipelineStageFlagBits stage
) {
    const int storage_index = GetQueryStorageIndex(name);
    if (storage_index < 0) {
        return;
    }
    uint32 idx = storage_index * 2 + 0 + cur_frame * s_max_num_profiler_queries_per_frame;
    vkCmdWriteTimestamp(cmd_list.GetHandle(), stage, timestamp_pool.GetHandle(), idx);
    SetQueryUsed(idx);
    assert(IsQueryUsed(idx + 1) == false && "Query already used");
}

void VulkanTimestampProfiler::EndProfilerSession(
    VulkanCommandList&      cmd_list,
    std::string_view        name,
    VkPipelineStageFlagBits stage
) {
    const int storage_index = GetQueryStorageIndex(name);
    if (storage_index < 0) {
        return;
    }
    uint32 idx = storage_index * 2 + 1 + cur_frame * s_max_num_profiler_queries_per_frame;
    vkCmdWriteTimestamp(cmd_list.GetHandle(), stage, timestamp_pool.GetHandle(), idx);
    SetQueryUsed(idx);
    assert(IsQueryUsed(idx - 1) == true && "Query not used");
}

VulkanCommandProfiler::VulkanCommandProfiler(VulkanDevice& _device, EQueueType _queue_type) :
    timestamp_pool(
        _device,
        VK_QUERY_TYPE_TIMESTAMP,
        s_queue_max_frame_in_flight * s_query_max_storage * 4,
        _queue_type
    ),
    storage(timestamp_pool) {}

void VulkanCommandProfiler::BeginSplitFrame() {
    ResetSplitFrame();
    split_frame.active  = true;
    split_frame.started = std::chrono::steady_clock::now();
}

void VulkanCommandProfiler::EndSplitFrame() {
    if (!split_frame.active) {
        split_frame.active  = true;
        split_frame.started = std::chrono::steady_clock::now();
    }

    const double execute_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - split_frame.started).count();
    storage.RegisterCpuTimestamp("Queue Execution", execute_ms);
    storage.AdvanceFrame();
    ResetSplitFrame();
}

void VulkanCommandProfiler::ResetSplitFrame() noexcept {
    split_frame = {};
}

void VulkanCommandProfiler::FinishRecording(const CmdSubmit& submit, double elapsed_ms) noexcept {
    if (submit.cmds.empty() && submit.recordings.empty()) {
        return;
    }
    try {
        if (submit.ProfilingPhase() == ERHIProfilingPhase::Complete) {
            storage.RegisterCpuTimestamp("Queue Execution", elapsed_ms);
            storage.AdvanceFrame();
        } else if (submit.EndsProfilingFrame()) {
            EndSplitFrame();
        }
    } catch (...) {
        // Optional CPU statistics cannot invalidate an already recorded packet.
        ResetSplitFrame();
        try {
            LOG_WARNING("[VulkanCommandProfiler] failed to record CPU profiling statistics");
        } catch (...) {
        }
    }
}

ProfileData VulkanCommandProfiler::GetProfilerEntry() {
    std::unique_lock<std::mutex> lock(mutex);
    return cached_entry;
}
} // namespace Moer::Render
