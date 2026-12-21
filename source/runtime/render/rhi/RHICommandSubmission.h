#pragma once

#include "rhi/RHICommand.h"
#include "rhi/executor/RHIExecutorBackend.h"

#include <cassert>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>

namespace Moer::Render {

enum class ERHIRecordingStatus : uint8 {
    Pending,
    Succeeded,
    Failed,
};

// A producer publishes success or failure once. Graph observers and Sync
// can join this CPU work without occupying the executor thread.
class RENDER_API RHIRecordingGate final {
public:
    static std::shared_ptr<RHIRecordingGate> Create(bool initially_complete = false);

    // Idempotent. Returns true only for the transition to the complete state.
    bool                              Signal() noexcept;
    bool                              Fail() noexcept;
    [[nodiscard]] bool                IsComplete() const noexcept;
    [[nodiscard]] ERHIRecordingStatus Status() const noexcept;
    [[nodiscard]] ERHIRecordingStatus Wait() const noexcept;

private:
    explicit RHIRecordingGate(bool initially_complete) :
        status(
            initially_complete ? ERHIRecordingStatus::Succeeded :
                                  ERHIRecordingStatus::Pending
        ) {}
    bool Complete(ERHIRecordingStatus status) noexcept;

    mutable std::mutex              mutex;
    mutable std::condition_variable cv;
    ERHIRecordingStatus             status{ERHIRecordingStatus::Pending};
};

using RHIRecordingGateRef = std::shared_ptr<RHIRecordingGate>;

// Read-only publication capability. Producers retain RHIRecordingGateRef and
// therefore the only Signal/Fail authority; setup and publication hooks may observe status but cannot complete a gate early.
class RENDER_API RHIRecordingGateView final {
public:
    RHIRecordingGateView() = default;
    RHIRecordingGateView(const RHIRecordingGateRef& gate) : gate(gate) {}

    [[nodiscard]] explicit operator bool() const noexcept {
        return static_cast<bool>(gate);
    }

    [[nodiscard]] bool IsComplete() const noexcept {
        return gate && gate->IsComplete();
    }

    // Requires a valid view; an absent gate has no recording status.
    [[nodiscard]] ERHIRecordingStatus Status() const noexcept {
        assert(gate);
        return gate->Status();
    }

    friend bool operator==(
        const RHIRecordingGateView& lhs,
        const RHIRecordingGateView& rhs
    ) noexcept {
        return lhs.gate == rhs.gate;
    }

private:
    RHIRecordingGateRef gate{};
};

struct RHIRecordingFencePoint {
    FenceRef fence{};
    uint64   value{0};
};

struct RHIRecordingSubmitMetadata {
    std::optional<std::string>                 debug_label{};
    float4                                     debug_label_color{GpuMarkerPalette::Pass()};
    std::optional<ERHIProfilingPhase>          profiling_phase{};
    std::optional<ERHITranslateExecutionClass> translate_execution_class{};
    Array<RHIRecordingFencePoint> wait_fences{};
    Array<RHIRecordingFencePoint> signal_fences{};
    /**
     * Non-zero scopes opt a contiguous graph transaction into dependency-led
     * cross-native-queue overlap. Zero preserves the legacy total GPU order.
     */
    uint64 async_queue_scope{0};
};

// Producer-side description. Only the graph and its recording hooks observe
// per-range progress. The executor receives a complete immutable batch.
struct RHIRecordingSource {
    SharedPtr<CommandList>     command_list{};
    RHIRecordingGateView       completion{};
    RHIRecordingGateView       commit{};
    RHIRecordingSubmitMetadata submit_metadata{};
};

// The producer retains its own cancellation and rejection state until all writers join.
struct RHIRecordingObservers;
using RHIRecordingObserverRef = std::shared_ptr<RHIRecordingObservers>;

// The graph registers a range before handing its list to a worker. Only the
// owner can publish or discard the group after releasing every recording lease.
RENDER_API void ObserveRecording(RHIRecordingObserverRef& observers, std::span<const RHIRecordingSource> sources);
[[nodiscard]] RENDER_API bool SubmitRecorded(RHIRecordingObserverRef& observers, Array<RHIRecordingSource>& sources);
RENDER_API void DiscardRecording(RHIRecordingObserverRef& observers, Array<RHIRecordingSource>& sources) noexcept;

// Direct value-owned lists use the same all-or-nothing preparation boundary.
RENDER_API void SubmitCommandLists(
    Array<CommandList>&& command_lists,
    ERHIExecSubmitFlags  flags   = ERHIExecSubmitFlags::FlushGPU,
    RHIPresentRequest*   present = nullptr
);

} // namespace Moer::Render
