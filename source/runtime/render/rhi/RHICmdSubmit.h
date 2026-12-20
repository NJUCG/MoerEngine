#ifndef MOER_RHI_CMD_SUBMIT_H
#define MOER_RHI_CMD_SUBMIT_H

#include "RenderAPI.h"
#include "misc/STL.h"
#include "misc/Traits.h"
#include "misc/Types.h"
#include "rhi/RHICommandBase.h"
#include "rhi/RHICompletion.h"
#include "rhi/RHIQuery.h"
#include "rhi/RHIResource.h"
#include "rhi/RHISubmissionTopology.h"
#include "shader/ShaderPipeline.h"

#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace Moer::Render {

// A normal TickProfiling submit owns a complete profiler frame. Upper-level
// submission runtimes may instead split that frame across several immutable
// command sources while preserving one query-pool/reset/advance transaction.
enum class ERHIProfilingPhase : uint8 {
    Disabled,
    Complete,
    Begin,
    Continue,
    End,
};

// Resource dependency contract for one immutable submit. Vulkan requires
// Compiled: command order, ranges and complete src/dst barriers come from the
// caller (normally RDG). BackendTracked is retained for other RHI backends;
// Vulkan rejects it before native recording.
enum class ERHIResourceStateOwnership : uint8 {
    BackendTracked,
    Compiled,
};

// One recording generation owns its direct resources and any opaque owners
// supplied by custom commands / bindless users. Sealed submissions share this
// immutable payload when split; retirement owns it through all callback tiers.
struct RHICommandLifetime {
    UnorderedMap<RHIResource*, CountableRef<RHIResource>> resources;
    Array<std::shared_ptr<const void>>                    owners;
};

// Owns a private, unsubmitted native recording. Discarding the stream must
// release its storage without publishing any GPU work or completion results.
struct RHIRecordedCommands {
    virtual ~RHIRecordedCommands() = default;
};

// Optional timing boundaries for a single producer. Only the synchronous
// translation call may write these samples, never the submission or GPU.
struct RHIPassRecordingSample {
    size_t command_end = 0;
    double frontend_us = 0;
    double translation_us = 0;
};

// One batch per ordered merge. All producers join before this generation can
// be submitted. The native outputs keep the workspace alive until handoff.
struct RHITranslationBatch {
    virtual ~RHITranslationBatch() = default;
    virtual std::unique_ptr<RHIRecordedCommands> TryTranslate(
        std::span<const UniquePtr<Command>> commands,
        const TCachedArgArray&              arguments,
        std::span<RHIPassRecordingSample>   samples
    ) = 0;
};

struct RHITranslationRange {
    size_t                               begin;
    size_t                               end;
    std::unique_ptr<RHIRecordedCommands> recording{};
};

struct CmdSubmit {
    // Recorded commands, resource lifetime, cached arguments, and split segments.
    std::shared_ptr<const RHICommandLifetime> lifetime;
    Array<UniquePtr<Command>>                 cmds;
    TCachedArgArray                           cached_args;
    Array<RHISubmitSegment>                   segments;
    Array<RHITranslationRange>                translation_ranges;

    // Completion callbacks, GPU completion tokens, and query tokens.
    Array<std::function<void(void)>> callbacks;
    Array<std::function<void(void)>> success_callbacks;
    Array<GpuCompletionToken>        gpu_completion_tokens;
    GpuCompletionPublishBatch        gpu_completion_publish_batch{};
    Array<QueryToken>                query_tokens;
    // Optional owner ticket when a whole backend batch publishes Query
    // terminal states before per-submit Completion packets are enqueued.
    QueryPublishBatch query_publish_batch{};

    // Queue timeline synchronization and strong fence keepalives for rejection.
    Array<WaitEvent>   wait_events;
    Array<SignalEvent> signal_events;
    // SignalEvent is backend-facing raw identity. CommandList::Signal(FenceRef)
    // mirrors its strong owners here so rejection can detach the complete
    // lifetime set before Fence::Reject executes re-entrant user code.
    Array<FenceRef> signal_rejection_keepalives;

    // Execution policy, profiling phase, and debug label metadata.
    bool b_sync{false}; // force sync queue timeline
    // Kept as a compatibility bit for code which treats profiling as a submit
    // capability. profiling_phase is authoritative for split frames.
    bool                       b_tick_profiling{false};
    ERHIProfilingPhase         profiling_phase{ERHIProfilingPhase::Disabled};
    bool                       b_delete_resources{false};
    ERHIResourceStateOwnership resource_state_ownership{ERHIResourceStateOwnership::BackendTracked};
    ERHITranslateExecutionClass translate_execution_class{ERHITranslateExecutionClass::Parallel};
    // Non-zero only for a validated upper-level queue DAG. Backends may use
    // this to relax conservative cross-queue total ordering while retaining
    // native per-queue submission order.
    uint64      async_queue_scope{0};
    std::string debug_label;
    float4      debug_label_color = GpuMarkerPalette::Frame();

    // Lifecycle: move-only; replacement and destruction reject pending observers safely.
    RENDER_API CmdSubmit(
        Array<UniquePtr<Command>>&&               cmds,
        Array<std::function<void(void)>>&&        callbacks,
        Array<std::function<void(void)>>&&        success_callbacks,
        TCachedArgArray&&                         cached_args,
        std::shared_ptr<const RHICommandLifetime> lifetime = {}
    ) noexcept;
    RENDER_API CmdSubmit(CmdSubmit&& other) noexcept;
    RENDER_API CmdSubmit& operator=(CmdSubmit&& other) noexcept;
    RENDER_API ~CmdSubmit();

    // Fluent submission builders.
    CmdSubmit&& Wait(Fence* fence, uint64 wait_value) {
        wait_events.emplace_back(uint64(fence), wait_value);
        return std::move(*this);
    }

    CmdSubmit&& Wait(WaitEvent event) {
        wait_events.emplace_back(event);
        return std::move(*this);
    }

    CmdSubmit&& Signal(Fence* fence, uint64 signal_value) {
        signal_events.emplace_back(uint64(fence), signal_value);
        return std::move(*this);
    }

    CmdSubmit&& SetTranslateExecutionClass(ERHITranslateExecutionClass execution_class) {
        translate_execution_class = execution_class;
        return std::move(*this);
    }

    CmdSubmit&& SetResourceStateOwnership(ERHIResourceStateOwnership ownership) {
        resource_state_ownership = ownership;
        return std::move(*this);
    }

    bool HasExplicitResourceStateOwnership() const noexcept {
        return resource_state_ownership != ERHIResourceStateOwnership::BackendTracked;
    }

    CmdSubmit&& DeleteResources() {
        b_delete_resources = true;
        return std::move(*this);
    }

    CmdSubmit&& TickProfiling() {
        b_tick_profiling = true;
        profiling_phase  = ERHIProfilingPhase::Complete;
        return std::move(*this);
    }

    CmdSubmit&& SetProfilingPhase(ERHIProfilingPhase phase) {
        profiling_phase  = phase;
        b_tick_profiling = phase != ERHIProfilingPhase::Disabled;
        return std::move(*this);
    }

    ERHIProfilingPhase ProfilingPhase() const noexcept {
        // Preserve Complete semantics for any legacy producer which still
        // writes the compatibility bit directly.
        return profiling_phase != ERHIProfilingPhase::Disabled ?
                   profiling_phase :
               b_tick_profiling ? ERHIProfilingPhase::Complete :
                                  ERHIProfilingPhase::Disabled;
    }

    bool EmitsProfilingQueries() const noexcept {
        return ProfilingPhase() != ERHIProfilingPhase::Disabled;
    }

    bool BeginsProfilingFrame() const noexcept {
        const ERHIProfilingPhase phase = ProfilingPhase();
        return phase == ERHIProfilingPhase::Complete || phase == ERHIProfilingPhase::Begin;
    }

    bool EndsProfilingFrame() const noexcept {
        const ERHIProfilingPhase phase = ProfilingPhase();
        return phase == ERHIProfilingPhase::Complete || phase == ERHIProfilingPhase::End;
    }

    CmdSubmit&& DebugLabel(std::string_view label, float4 color = GpuMarkerPalette::Frame()) {
        debug_label       = label;
        debug_label_color = color;
        return std::move(*this);
    }

    // Two-phase rejection and completion publication helpers.
    RENDER_API void RejectPendingSignals() noexcept;
    RENDER_API void PublishPendingGpuCompletionOutcome(
        bool                      gpu_success,
        std::string_view          failure_reason,
        GpuCompletionPublishBatch batch
    ) noexcept;
    RENDER_API void PublishPendingGpuCompletionErrors(
        std::string_view          reason,
        GpuCompletionPublishBatch batch
    ) noexcept;
    RENDER_API void NotifyPendingGpuCompletions(GpuCompletionPublishBatch batch) noexcept;
    RENDER_API void RejectPendingGpuCompletions(std::string_view reason) noexcept;
    RENDER_API void PublishPendingQueryErrors(std::string_view reason, QueryPublishBatch batch) noexcept;
    RENDER_API void NotifyPendingQueries(QueryPublishBatch batch) noexcept;
    RENDER_API void RejectPendingQueries(std::string_view reason) noexcept;

    RENDER_API std::string ToString() const;

private:
    void MoveFrom(CmdSubmit&& other, bool clear_all_source) noexcept;
    void RejectDetached(std::string_view completion_reason, std::string_view query_reason) noexcept;
};

} // namespace Moer::Render

#endif // MOER_RHI_CMD_SUBMIT_H
