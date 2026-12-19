#include "rhi/RHICmdSubmit.h"

namespace Moer::Render {

CmdSubmit::CmdSubmit(
    Array<UniquePtr<Command>>&&               _cmds,
    Array<std::function<void(void)>>&&        _callbacks,
    Array<std::function<void(void)>>&&        _success_callbacks,
    TCachedArgArray&&                         _cached_args,
    std::shared_ptr<const RHICommandLifetime> _lifetime
) noexcept :
    lifetime(std::move(_lifetime)),
    cmds(std::move(_cmds)),
    cached_args(std::move(_cached_args)),
    callbacks(std::move(_callbacks)),
    success_callbacks(std::move(_success_callbacks)) {}

void CmdSubmit::MoveFrom(CmdSubmit&& other, bool clear_all_source) noexcept {
    lifetime                     = std::move(other.lifetime);
    cmds                         = std::move(other.cmds);
    cached_args                  = std::move(other.cached_args);
    segments                     = std::move(other.segments);
    translation_ranges           = std::move(other.translation_ranges);
    callbacks                    = std::move(other.callbacks);
    success_callbacks            = std::move(other.success_callbacks);
    gpu_completion_tokens        = std::move(other.gpu_completion_tokens);
    gpu_completion_publish_batch = other.gpu_completion_publish_batch;
    query_tokens                 = std::move(other.query_tokens);
    query_publish_batch          = other.query_publish_batch;
    wait_events                  = std::move(other.wait_events);
    signal_events                = std::move(other.signal_events);
    signal_rejection_keepalives  = std::move(other.signal_rejection_keepalives);
    b_sync                       = other.b_sync;
    b_tick_profiling             = other.b_tick_profiling;
    profiling_phase              = other.profiling_phase;
    b_delete_resources           = other.b_delete_resources;
    resource_state_ownership     = other.resource_state_ownership;
    translate_execution_class    = other.translate_execution_class;
    async_queue_scope            = other.async_queue_scope;
    debug_label                  = std::move(other.debug_label);
    debug_label_color            = other.debug_label_color;

    other.gpu_completion_tokens.clear();
    other.gpu_completion_publish_batch = {};
    other.query_tokens.clear();
    other.query_publish_batch = {};
    other.signal_events.clear();
    other.signal_rejection_keepalives.clear();

    if (clear_all_source) {
        other.cmds.clear();
        other.callbacks.clear();
        other.success_callbacks.clear();
        other.cached_args.clear();
        other.segments.clear();
        other.wait_events.clear();
        other.debug_label.clear();
    }
}

void CmdSubmit::RejectDetached(
    std::string_view completion_reason,
    std::string_view query_reason
) noexcept {
    const GpuCompletionPublishBatch completion_batch =
        gpu_completion_publish_batch.Valid() ? gpu_completion_publish_batch :
                                               GpuCompletionBackendAccess::BeginPublishBatch();
    PublishPendingGpuCompletionErrors(completion_reason, completion_batch);

    const QueryPublishBatch query_batch =
        query_publish_batch.Valid() ? query_publish_batch : QueryBackendAccess::BeginPublishBatch();
    PublishPendingQueryErrors(query_reason, query_batch);

    // Publication wakes Wait/Get but does not release callbacks. Publish first
    // so a synchronous Fence::Reject hook can safely wait on either host
    // observation; reject every signal before callback notification.
    RejectPendingSignals();
    NotifyPendingGpuCompletions(completion_batch);
    NotifyPendingQueries(query_batch);
}

CmdSubmit::CmdSubmit(CmdSubmit&& other) noexcept {
    MoveFrom(std::move(other), false);
}

CmdSubmit& CmdSubmit::operator=(CmdSubmit&& other) noexcept {
    if (this == &other) {
        return *this;
    }

    CmdSubmit replaced(std::move(*this));
    MoveFrom(std::move(other), true);

    // The replacement is fully installed before any Fence rejection,
    // waiter wake-up, or callback can re-enter this object.
    replaced.RejectDetached(
        "GPU completion submit was replaced before completion",
        "query submit was replaced before completion"
    );
    return *this;
}

CmdSubmit::~CmdSubmit() {
    // A synchronous Fence/Future observer may re-enter while this destructor is
    // still active. Detach every rejected payload first so it cannot be
    // extracted or revisited.
    auto                             rejected_lifetime = std::move(lifetime);
    Array<UniquePtr<Command>>        rejected_cmds = std::move(cmds);
    TCachedArgArray                  rejected_cached_args = std::move(cached_args);
    Array<RHISubmitSegment>          rejected_segments = std::move(segments);
    Array<std::function<void(void)>> rejected_callbacks = std::move(callbacks);
    Array<std::function<void(void)>> rejected_success_callbacks = std::move(success_callbacks);
    Array<GpuCompletionToken>        rejected_completion_tokens = std::move(gpu_completion_tokens);
    const GpuCompletionPublishBatch  completion_batch =
        gpu_completion_publish_batch.Valid() ? gpu_completion_publish_batch :
                                               GpuCompletionBackendAccess::BeginPublishBatch();
    Array<QueryToken>        rejected_query_tokens = std::move(query_tokens);
    const QueryPublishBatch  query_batch =
        query_publish_batch.Valid() ? query_publish_batch : QueryBackendAccess::BeginPublishBatch();
    Array<WaitEvent>   rejected_wait_events = std::move(wait_events);
    Array<SignalEvent> rejected_signals = std::move(signal_events);
    Array<FenceRef>    rejected_signal_keepalives = std::move(signal_rejection_keepalives);
    std::string        rejected_debug_label = std::move(debug_label);

    gpu_completion_publish_batch = {};
    query_publish_batch          = {};
    b_sync                       = false;
    b_tick_profiling             = false;
    profiling_phase              = ERHIProfilingPhase::Disabled;
    b_delete_resources           = false;
    resource_state_ownership     = ERHIResourceStateOwnership::BackendTracked;
    translate_execution_class    = ERHITranslateExecutionClass::Parallel;
    async_queue_scope            = 0;

    GpuCompletionBackendAccess::PublishErrorsIfPending(
        rejected_completion_tokens,
        "GPU completion submit was destroyed before completion",
        completion_batch
    );
    QueryBackendAccess::PublishErrorsIfPending(
        rejected_query_tokens, "query submit was destroyed before completion", query_batch
    );
    for (const SignalEvent& signal : rejected_signals) {
        auto* fence = reinterpret_cast<Fence*>(signal.timeline_handle);
        if (fence != nullptr) {
            fence->Reject(signal.value);
        }
    }
    GpuCompletionBackendAccess::NotifyTerminals(rejected_completion_tokens, completion_batch);
    QueryBackendAccess::NotifyTerminals(rejected_query_tokens, query_batch);

    (void)rejected_lifetime;
    (void)rejected_cmds;
    (void)rejected_cached_args;
    (void)rejected_segments;
    (void)rejected_callbacks;
    (void)rejected_success_callbacks;
    (void)rejected_wait_events;
    (void)rejected_signal_keepalives;
    (void)rejected_debug_label;
}

void CmdSubmit::RejectPendingSignals() noexcept {
    Array<SignalEvent> rejected_signals = std::move(signal_events);
    Array<FenceRef>    rejected_signal_keepalives = std::move(signal_rejection_keepalives);
    signal_events.clear();
    signal_rejection_keepalives.clear();
    for (const SignalEvent& signal : rejected_signals) {
        auto* fence = reinterpret_cast<Fence*>(signal.timeline_handle);
        if (fence != nullptr) {
            fence->Reject(signal.value);
        }
    }
    (void)rejected_signal_keepalives;
}

void CmdSubmit::PublishPendingGpuCompletionOutcome(
    bool                      gpu_success,
    std::string_view          failure_reason,
    GpuCompletionPublishBatch batch
) noexcept {
    const GpuCompletionPublishBatch effective_batch =
        gpu_completion_publish_batch.Valid() ? gpu_completion_publish_batch : batch;
    gpu_completion_publish_batch = effective_batch;
    GpuCompletionBackendAccess::PublishOutcome(
        gpu_completion_tokens, gpu_success, failure_reason, effective_batch
    );
}

void CmdSubmit::PublishPendingGpuCompletionErrors(
    std::string_view          reason,
    GpuCompletionPublishBatch batch
) noexcept {
    PublishPendingGpuCompletionOutcome(false, reason, batch);
}

void CmdSubmit::NotifyPendingGpuCompletions(GpuCompletionPublishBatch batch) noexcept {
    Array<GpuCompletionToken>       tokens = std::move(gpu_completion_tokens);
    const GpuCompletionPublishBatch effective_batch =
        gpu_completion_publish_batch.Valid() ? gpu_completion_publish_batch : batch;
    gpu_completion_publish_batch = {};
    GpuCompletionBackendAccess::NotifyTerminals(tokens, effective_batch);
}

void CmdSubmit::RejectPendingGpuCompletions(std::string_view reason) noexcept {
    const GpuCompletionPublishBatch batch =
        gpu_completion_publish_batch.Valid() ? gpu_completion_publish_batch :
                                               GpuCompletionBackendAccess::BeginPublishBatch();
    PublishPendingGpuCompletionErrors(reason, batch);
    NotifyPendingGpuCompletions(batch);
}

void CmdSubmit::PublishPendingQueryErrors(std::string_view reason, QueryPublishBatch batch) noexcept {
    const QueryPublishBatch effective_batch =
        query_publish_batch.Valid() ? query_publish_batch : batch;
    query_publish_batch = effective_batch;
    QueryBackendAccess::PublishErrorsIfPending(query_tokens, reason, effective_batch);
}

void CmdSubmit::NotifyPendingQueries(QueryPublishBatch batch) noexcept {
    Array<QueryToken> tokens = std::move(query_tokens);
    query_publish_batch      = {};
    QueryBackendAccess::NotifyTerminals(tokens, batch);
}

void CmdSubmit::RejectPendingQueries(std::string_view reason) noexcept {
    const QueryPublishBatch batch =
        query_publish_batch.Valid() ? query_publish_batch : QueryBackendAccess::BeginPublishBatch();
    PublishPendingQueryErrors(reason, batch);
    NotifyPendingQueries(batch);
}

std::string CmdSubmit::ToString() const {
    std::string str = "Commands: [";
    for (const auto& cmd : cmds) {
        str += cmd->name;
        str += ", ";
    }
    str += "]";
    return str;
}

} // namespace Moer::Render
