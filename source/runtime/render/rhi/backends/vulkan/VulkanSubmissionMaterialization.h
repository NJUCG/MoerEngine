#pragma once

#include "rhi/executor/RHIExecutorBackend.h"
#include "log/LogSystem.h"

#include <cassert>
#include <memory>
#include <mutex>

// Backend-internal source splitting and completion ownership. Shared with the
// integration tests without exposing a test operation on the runtime executor.
namespace Moer::Render::VulkanSubmissionDetail {

inline bool SubmitHasSideEffects(const CmdSubmit& submit) {
    return submit.lifetime || !submit.callbacks.empty() || !submit.success_callbacks.empty() ||
           !submit.gpu_completion_tokens.empty() ||
           !submit.query_tokens.empty() ||
           !submit.wait_events.empty() || !submit.signal_events.empty() || submit.b_sync ||
           submit.b_tick_profiling || submit.b_delete_resources;
}

inline void InvokeSourceCallbacksNoexcept(
    Array<std::function<void()>>& callbacks,
    std::string_view              context
) noexcept {
    for (std::function<void()>& callback : callbacks) {
        if (!callback) {
            continue;
        }
        try {
            callback();
        } catch (const std::exception& error) {
            try {
                LOG_ERROR("{} callback threw: {}", context, error.what());
            } catch (...) {
            }
        } catch (...) {
            try {
                LOG_ERROR("{} callback threw", context);
            } catch (...) {
            }
        }
    }
    callbacks.clear();
}

class VulkanMultiSegmentCompletionState final {
public:
    explicit VulkanMultiSegmentCompletionState(Array<FenceRef>&& _segment_outcomes) :
        segment_outcomes(std::move(_segment_outcomes)),
        ordinary_retired(segment_outcomes.size(), uint8{0}),
        success_retired(segment_outcomes.size(), uint8{0}),
        ordinary_remaining(segment_outcomes.size()),
        success_remaining(segment_outcomes.size()) {}

    void AdoptSourceCallbacks(
        Array<std::function<void()>>&& _callbacks,
        Array<std::function<void()>>&& _success_callbacks
    ) noexcept {
        callbacks         = std::move(_callbacks);
        success_callbacks = std::move(_success_callbacks);
    }

    const FenceRef& SegmentOutcome(size_t segment_index) const noexcept {
        return segment_outcomes[segment_index];
    }

    void RetireOrdinary(size_t segment_index) noexcept {
        Array<std::function<void()>> final_callbacks{};
        {
            std::lock_guard lock(mutex);
            if (segment_index >= ordinary_retired.size() ||
                ordinary_retired[segment_index] != 0) {
                return;
            }
            ordinary_retired[segment_index] = 1;
            assert(ordinary_remaining != 0);
            --ordinary_remaining;
            if (ordinary_remaining != 0) {
                return;
            }
            final_callbacks = std::move(callbacks);
        }

        InvokeSourceCallbacksNoexcept(
            final_callbacks,
            "[RHIExecutor][Vulkan][MultiSegment] ordinary"
        );
    }

    void RetireSuccess(size_t segment_index) noexcept {
        Array<std::function<void()>> final_success_callbacks{};
        {
            std::lock_guard lock(mutex);
            if (segment_index >= success_retired.size() ||
                success_retired[segment_index] != 0) {
                return;
            }
            // Every packet runs its ordinary tier before its success tier.
            // Treat a violation as a backend ownership bug instead of
            // allowing the aggregate success tier to overtake ordinary work.
            if (ordinary_retired[segment_index] == 0) {
                std::terminate();
            }
            success_retired[segment_index] = 1;
            assert(success_remaining != 0);
            --success_remaining;
            if (success_remaining != 0) {
                return;
            }
            final_success_callbacks = std::move(success_callbacks);
        }

        InvokeSourceCallbacksNoexcept(
            final_success_callbacks,
            "[RHIExecutor][Vulkan][MultiSegment] success"
        );
    }

private:
    Array<FenceRef>              segment_outcomes{};
    Array<uint8>                 ordinary_retired{};
    Array<uint8>                 success_retired{};
    size_t                       ordinary_remaining{0};
    size_t                       success_remaining{0};
    std::mutex                   mutex{};
    Array<std::function<void()>> callbacks{};
    Array<std::function<void()>> success_callbacks{};
};

#if MOER_VULKAN_TEST_SUPPORT
struct VulkanExecutableSourceMetadata {
    uint32 original_source_index{0};
    uint32 source_segment_index{0};
    uint32 source_segment_count{1};
    bool   cross_native_predecessor_wait{false};
};

#endif

struct VulkanSegmentMaterializationResult {
    bool                                  changed{false};
    size_t                                original_source_count{0};
    size_t                                cross_native_wait_count{0};
#if MOER_VULKAN_TEST_SUPPORT
    Array<VulkanExecutableSourceMetadata> sources{};
#endif
};

inline CmdSubmit MakeEmptySubmit() {
    return CmdSubmit(
        Array<UniquePtr<Command>>{},
        Array<std::function<void()>>{},
        Array<std::function<void()>>{},
        TCachedArgArray{}
    );
}

VulkanSegmentMaterializationResult
MaterializeMultiSegmentBatch(RHISubmissionBatch& batch, const RHIQueueTopology& queue_topology);

} // namespace Moer::Render::VulkanSubmissionDetail
