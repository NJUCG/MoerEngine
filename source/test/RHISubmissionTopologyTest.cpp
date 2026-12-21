#include "rhi/RHICommand.h"
#include "rhi/executor/RHIExecutorBackend.h"

#include <array>
#include <cstdio>
#include <utility>

using namespace Moer::Render;

int main() {
    constexpr std::array queues{EQueueType::Graphics, EQueueType::Copy, EQueueType::Compute, EQueueType::Graphics};
    RHISubmissionBatch batch;
    for (const auto queue : queues) {
        CommandList list(queue);
        if (queue == EQueueType::Compute) {
            list.SetTranslateExecutionClass(ERHITranslateExecutionClass::SerialControl);
        }
        list.AddCallback([] {});
        batch.submits.emplace_back(list.FinishRecording());
        // The next recording generation keeps the queue, without inheriting callbacks or serial policy.
        auto next = list.FinishRecording();
        if (next.queue != queue || next.HasWork() ||
            next.translate_execution_class != ERHITranslateExecutionClass::Parallel) {
            std::fputs("Unexpected state after sealing a command list\n", stderr);
            return 1;
        }
    }
    const auto moved = std::move(batch);
    for (size_t i = 0; i < queues.size(); ++i) {
        const auto& submit = moved.submits[i];
        const bool serial = submit.translate_execution_class == ERHITranslateExecutionClass::SerialControl;
        if (submit.queue != queues[i] || !submit.HasWork() || !submit.cmds.empty() ||
            submit.callbacks.size() != 1 || serial != (queues[i] == EQueueType::Compute)) {
            std::fputs("Batch lost its queue order, callback or translation boundary\n", stderr);
            return 1;
        }
    }
    return 0;
}
