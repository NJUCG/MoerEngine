#pragma once

#include "misc/Types.h"
#include "rendergraph/RenderGraph.h"
#include "rendergraph/RenderGraphRecordingProfile.h"
#include "rhi/RHICommand.h"
#include "taskgraph/TaskGraph.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <span>
#include <vector>

namespace Moer::Render {

namespace Detail {
struct RecordingRange {
    uint32 first_unit = 0;
    uint32 unit_count = 0;
};
} // namespace Detail

// Render-thread history stays outside the workers. Producers only receive
// disjoint slots in this frame's execution order, fixed before dispatch.
struct RenderGraph::RecordingTimings {
    void Prepare(const RenderGraph& graph, RenderGraphRecordingProfile* history) {
        if (!history) return;
        profile = history;
        const auto& units = graph.compiled_plan.frontend_record_units;
        estimates.reserve(units.size());
        samples.resize(units.size());
        for (const auto& unit : units) {
            estimates.push_back(profile->EstimateUs(graph.passes[unit.pass.pass_id].name, unit.recording_workload));
        }
    }

    std::span<RHIPassRecordingSample> ForRange(Detail::RecordingRange range) {
        if (!profile) return {};
        return std::span(samples).subspan(range.first_unit, range.unit_count);
    }

    void Commit(const RenderGraph& graph) noexcept {
        if (!profile) return;
        for (const auto& unit : graph.compiled_plan.frontend_record_units) {
            const auto& sample = samples[unit.source_index];
            profile->Observe(graph.passes[unit.pass.pass_id].name, sample.frontend_us + sample.translation_us);
        }
        profile->FinishFrame();
    }

    struct PassTimer {
        using Clock = std::chrono::steady_clock;
        RHIPassRecordingSample* sample;
        const CommandList&      commands;
        Clock::time_point       start = sample ? Clock::now() : Clock::time_point{};

        ~PassTimer() {
            if (!sample) return;
            sample->command_end = commands.GetRecordedCommandCount();
            sample->frontend_us = std::chrono::duration<double, std::micro>(Clock::now() - start).count();
        }
    };

    std::vector<double> estimates;

private:
    RenderGraphRecordingProfile* profile = nullptr;
    std::vector<RHIPassRecordingSample> samples;
};

} // namespace Moer::Render

namespace Moer::Render::Detail {

struct RecordingDispatch {
    uint32   first_unit = 0;
    uint32   unit_count = 0;
    bool     parallel = false;
};

// Compiler groups describe CPU ordering; these ranges describe the actual
// producers for this execution. Disabling concurrency allows neighboring
// groups to share storage without changing their callback order.
inline std::vector<RecordingDispatch> BuildRecordingDispatches(
    const RenderGraph::CompiledPlan& plan, bool parallel_enabled
) {
    const bool can_parallel = parallel_enabled && TaskGraph::IsInitialized() &&
        TaskGraph::GetInterface().GetWorkerThreadCount() > 1;
    std::vector<RecordingDispatch> dispatches;
    dispatches.reserve(plan.frontend_dispatch_groups.size());
    for (const auto& group : plan.frontend_dispatch_groups) {
        const bool parallel = can_parallel &&
            group.record_policy == RenderGraph::PassRecordPolicy::ParallelAllowed;
        // A release and the following acquire retire on different submissions.
        const bool external_boundary = plan.frontend_record_units[group.first_unit].external ||
            (group.first_unit && plan.frontend_record_units[group.first_unit - 1].external);
        if (!external_boundary && !parallel && !dispatches.empty() && !dispatches.back().parallel) {
            dispatches.back().unit_count += group.unit_count;
        } else {
            dispatches.push_back({group.first_unit, group.unit_count, parallel});
        }
    }
    return dispatches;
}

// Keep contiguous, indivisible passes. Without a profile use the declared work
// and the original eight-unit granularity.
inline std::vector<RecordingRange> PartitionRecordingRange(
    std::span<const RenderGraph::CompiledFrontendRecordUnit> units,
    RecordingDispatch                                        dispatch,
    uint32                                                   worker_count,
    std::span<const uint8>                                   split_before = {},
    std::span<const double>                                  estimated_us = {}
) {
    std::vector<RecordingRange> ranges;
    if (dispatch.unit_count == 0) { return ranges; }
    const uint32 end        = dispatch.first_unit + dispatch.unit_count;
    const auto cost = [&](uint32 index) -> double {
        return estimated_us.empty() ? units[index].recording_workload : estimated_us[index];
    };
    double total_work = 0;
    for (uint32 index = dispatch.first_unit; index < end; ++index) {
        total_work += cost(index);
    }
    const double fair_share = total_work / std::max(1u, worker_count);
    const double target_work = estimated_us.empty() ? std::max(8.0, std::ceil(fair_share)) :
                                                      std::max(200.0, fair_share);

    // Timing noise around an even split should not create an extra task.
    const double upper_limit = estimated_us.empty() ? target_work : target_work * 1.05;
    uint32 first = dispatch.first_unit;
    double work  = 0;
    for (uint32 index = first; index < end; ++index) {
        if (index != first) {
            const auto& previous = units[index - 1];
            const auto& current = units[index];
            const bool boundary = previous.target_queue != current.target_queue ||
                previous.native_translate_class != ERHITranslateExecutionClass::Parallel ||
                current.native_translate_class != ERHITranslateExecutionClass::Parallel ||
                (!split_before.empty() && split_before[index] != 0);
            if (boundary || (dispatch.parallel &&
                (work >= target_work || work + cost(index) > upper_limit))) {
                ranges.push_back({first, index - first});
                first = index;
                work = 0;
            }
        }
        work += cost(index);
    }
    ranges.push_back({first, end - first});
    return ranges;
}

} // namespace Moer::Render::Detail
