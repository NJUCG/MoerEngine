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

void CmdSubmit::MoveFrom(CmdSubmit&& _other, bool _clear_all_source) noexcept {
    lifetime                     = std::move(_other.lifetime);
    cmds                         = std::move(_other.cmds);
    cached_args                  = std::move(_other.cached_args);
    segments                     = std::move(_other.segments);
    callbacks                    = std::move(_other.callbacks);
    success_callbacks            = std::move(_other.success_callbacks);
    gpu_completion_tokens        = std::move(_other.gpu_completion_tokens);
    gpu_completion_publish_batch = _other.gpu_completion_publish_batch;
    query_tokens                 = std::move(_other.query_tokens);
    query_publish_batch          = _other.query_publish_batch;
    wait_events                  = std::move(_other.wait_events);
    signal_events                = std::move(_other.signal_events);
    signal_rejection_keepalives  = std::move(_other.signal_rejection_keepalives);
    b_sync                       = _other.b_sync;
    b_tick_profiling             = _other.b_tick_profiling;
    profiling_phase              = _other.profiling_phase;
    b_delete_resources           = _other.b_delete_resources;
    resource_state_ownership     = _other.resource_state_ownership;
    translate_execution_class    = _other.translate_execution_class;
    async_queue_scope            = _other.async_queue_scope;
    debug_label                  = std::move(_other.debug_label);
    debug_label_color            = _other.debug_label_color;

    _other.gpu_completion_tokens.clear();
    _other.gpu_completion_publish_batch = {};
    _other.query_tokens.clear();
    _other.query_publish_batch = {};
    _other.signal_events.clear();
    _other.signal_rejection_keepalives.clear();

    if (_clear_all_source) {
        _other.cmds.clear();
        _other.callbacks.clear();
        _other.success_callbacks.clear();
        _other.cached_args.clear();
        _other.segments.clear();
        _other.wait_events.clear();
        _other.debug_label.clear();
    }
}

void CmdSubmit::RejectDetached(
    std::string_view _completion_reason,
    std::string_view _query_reason
) noexcept {
    const GpuCompletionPublishBatch completion_batch =
        gpu_completion_publish_batch.Valid() ? gpu_completion_publish_batch :
                                               GpuCompletionBackendAccess::BeginPublishBatch();
    PublishPendingGpuCompletionErrors(_completion_reason, completion_batch);

    const QueryPublishBatch query_batch =
        query_publish_batch.Valid() ? query_publish_batch : QueryBackendAccess::BeginPublishBatch();
    PublishPendingQueryErrors(_query_reason, query_batch);

    // Publication wakes Wait/Get but does not release callbacks. Publish first
    // so a synchronous Fence::Reject hook can safely wait on either host
    // observation; reject every signal before callback notification.
    RejectPendingSignals();
    NotifyPendingGpuCompletions(completion_batch);
    NotifyPendingQueries(query_batch);
}

CmdSubmit::CmdSubmit(CmdSubmit&& _other) noexcept {
    MoveFrom(std::move(_other), false);
}

CmdSubmit& CmdSubmit::operator=(CmdSubmit&& _other) noexcept {
    if (this == &_other) {
        return *this;
    }

    CmdSubmit replaced(std::move(*this));
    MoveFrom(std::move(_other), true);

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
    bool                      _gpu_success,
    std::string_view          _failure_reason,
    GpuCompletionPublishBatch _batch
) noexcept {
    const GpuCompletionPublishBatch effective_batch =
        gpu_completion_publish_batch.Valid() ? gpu_completion_publish_batch : _batch;
    gpu_completion_publish_batch = effective_batch;
    GpuCompletionBackendAccess::PublishOutcome(
        gpu_completion_tokens, _gpu_success, _failure_reason, effective_batch
    );
}

void CmdSubmit::PublishPendingGpuCompletionErrors(
    std::string_view          _reason,
    GpuCompletionPublishBatch _batch
) noexcept {
    PublishPendingGpuCompletionOutcome(false, _reason, _batch);
}

void CmdSubmit::NotifyPendingGpuCompletions(GpuCompletionPublishBatch _batch) noexcept {
    Array<GpuCompletionToken>       tokens = std::move(gpu_completion_tokens);
    const GpuCompletionPublishBatch effective_batch =
        gpu_completion_publish_batch.Valid() ? gpu_completion_publish_batch : _batch;
    gpu_completion_publish_batch = {};
    GpuCompletionBackendAccess::NotifyTerminals(tokens, effective_batch);
}

void CmdSubmit::RejectPendingGpuCompletions(std::string_view _reason) noexcept {
    const GpuCompletionPublishBatch batch =
        gpu_completion_publish_batch.Valid() ? gpu_completion_publish_batch :
                                               GpuCompletionBackendAccess::BeginPublishBatch();
    PublishPendingGpuCompletionErrors(_reason, batch);
    NotifyPendingGpuCompletions(batch);
}

void CmdSubmit::PublishPendingQueryErrors(std::string_view _reason, QueryPublishBatch _batch) noexcept {
    const QueryPublishBatch effective_batch =
        query_publish_batch.Valid() ? query_publish_batch : _batch;
    query_publish_batch = effective_batch;
    QueryBackendAccess::PublishErrorsIfPending(query_tokens, _reason, effective_batch);
}

void CmdSubmit::NotifyPendingQueries(QueryPublishBatch _batch) noexcept {
    Array<QueryToken> tokens = std::move(query_tokens);
    query_publish_batch      = {};
    QueryBackendAccess::NotifyTerminals(tokens, _batch);
}

void CmdSubmit::RejectPendingQueries(std::string_view _reason) noexcept {
    const QueryPublishBatch batch =
        query_publish_batch.Valid() ? query_publish_batch : QueryBackendAccess::BeginPublishBatch();
    PublishPendingQueryErrors(_reason, batch);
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
