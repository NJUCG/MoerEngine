#pragma once

#include "misc/Types.h"

#include <algorithm>

namespace Moer::Render {

// Render-thread history for one renderer. A unit is the workload already
// declared by the pass. Samples exclude queue wait, GPU time and join latency.
class RenderGraphRecordingProfile {
public:
    uint32 TargetWork() const noexcept {
        return target_work;
    }

    void Observe(uint64 work, double cpu_us) noexcept {
        if (!work || !(cpu_us > 0.0)) return;
        const double sample = cpu_us / static_cast<double>(work);
        us_per_unit = us_per_unit == 0.0 ? sample : us_per_unit + (sample - us_per_unit) * 0.125;

        // A starting policy, not a timing guarantee. Limit changes to a factor
        // of two and keep a dead band to avoid repartitioning on small jitter.
        constexpr double target_us = 200.0;
        const double candidate = std::clamp(target_us / us_per_unit, 4.0, 64.0);
        if (candidate <= target_work * 0.8 || candidate >= target_work * 1.25) {
            target_work = std::clamp(static_cast<uint32>(candidate + 0.5), target_work / 2, target_work * 2);
        }
    }

private:
    double us_per_unit{0.0};
    uint32 target_work{8};
};

} // namespace Moer::Render
