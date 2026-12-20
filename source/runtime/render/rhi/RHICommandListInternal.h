#ifndef MOER_RHI_COMMAND_LIST_INTERNAL_H
#define MOER_RHI_COMMAND_LIST_INTERNAL_H

#include "misc/STL.h"
#include "misc/Types.h"
#include "rhi/RHICommand.h"

#include <atomic>
#include <functional>

namespace Moer::Render::CommandListDetail {

inline uint64 NextNonZeroId(std::atomic<uint64>& counter) noexcept {
    uint64 id = counter.fetch_add(1, std::memory_order_relaxed);
    while (id == 0) {
        id = counter.fetch_add(1, std::memory_order_relaxed);
    }
    return id;
}

inline uint64 NextGpuCompletionTokenId() noexcept {
    static std::atomic<uint64> counter{1};
    return NextNonZeroId(counter);
}

inline void InvokeCallbacksNoexcept(Array<std::function<void()>>& callbacks) noexcept {
    for (auto& callback : callbacks) {
        if (!callback) {
            continue;
        }
        try {
            callback();
        } catch (...) {
            // An invalid query shape is already terminal. Cleanup callbacks
            // must not replace the structural error reported by FinishRecording().
        }
    }
}

inline void RejectDetachedSignalsNoexcept(Array<SignalEvent>& signals) noexcept {
    for (const SignalEvent& signal : signals) {
        auto* fence = reinterpret_cast<Fence*>(signal.timeline_handle);
        if (fence != nullptr) {
            try {
                fence->Reject(signal.value);
            } catch (...) {
            }
        }
    }
    signals.clear();
}

} // namespace Moer::Render::CommandListDetail

#endif // MOER_RHI_COMMAND_LIST_INTERNAL_H
