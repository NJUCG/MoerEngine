#pragma once

#include "misc/Types.h"

#include <string>
#include <unordered_map>

namespace Moer::Render {

// RDG names are unique within one graph and stable across pass reordering.
// Only the render thread updates this renderer's history, after a successful merge.
class RenderGraphRecordingProfile {
public:
    double EstimateUs(const std::string& name, uint32 cold_work) {
        auto& pass = history[name];
        pass.last_seen = frame;
        // Eight default passes per 200 us task until we have a measurement.
        return pass.cpu_us > 0.0 ? pass.cpu_us : 25.0 * cold_work;
    }

    void Observe(const std::string& name, double cpu_us) noexcept {
        auto pass = history.find(name);
        if (pass == history.end() || !(cpu_us > 0.0)) return;
        auto& estimate = pass->second.cpu_us;
        estimate = estimate == 0.0 ? cpu_us : estimate + (cpu_us - estimate) * 0.125;
    }

    void FinishFrame() noexcept {
        // Keep temporarily disabled effects warm without accumulating dynamic names.
        if (++frame % 120 == 0) {
            std::erase_if(history, [this](const auto& item) { return frame - item.second.last_seen > 120; });
        }
    }

private:
    struct PassHistory {
        double cpu_us = 0.0;
        uint64 last_seen = 0;
    };
    uint64 frame = 0;
    std::unordered_map<std::string, PassHistory> history;
};

} // namespace Moer::Render
