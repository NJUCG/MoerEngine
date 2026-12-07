#include "PixelFormat.h"
#include "RHIImpl.h"
#include "misc/STL.h"
#include "misc/Types.h"
#include "rhi/RHICommand.h"
#include "rhi/RHICommandListInternal.h"
#include "rhi/RHICommon.h"
#include "rhi/RHIResource.h"
#include "rhi/RHIResourceInitializer.h"
#include "rhi/RHIThreadOwnership.h"
#include "shader/ShaderPipeline.h"
#include "shader/ShaderResourceManager.h"

#include <algorithm>
#include <atomic>
#include <iterator>
#include <limits>
#include <stdexcept>

namespace Moer::Render {
using CommandListDetail::InvokeCallbacksNoexcept;
using CommandListDetail::NextNonZeroId;
using CommandListDetail::RejectDetachedSignalsNoexcept;

namespace {
std::atomic<uint64> g_query_token_id{1};
} // namespace

void CommandList::PushScope(std::string_view _name, float4 _color) {
    ValidateRHICommandAccess("CommandList::PushScope");
    assert(!_name.empty() && "GPU marker scope name must not be empty");
    const std::string scope_name = _name.empty() ? "Unnamed GPU Scope" : std::string(_name);
    commands.push_back(
        MakeUnique<ScopeCmd>(
            scope_name, true, false, _color, queue_type
        )
    );
    scope_stack.emplace(ScopeState{
        .name = scope_name,
        .color = _color,
        .timed_scope = false,
        .legacy_timestamp = false,
        .previous_gpu_scope_id = active_gpu_scope_id,
        .previous_gpu_scope_depth = active_gpu_scope_depth,
    });
}

void CommandList::PushScopeWithTimeScope(std::string_view _name, float4 _color) {
    ValidateRHICommandAccess("CommandList::PushScopeWithTimeScope");
    assert(!_name.empty() && "GPU timestamp scope name must not be empty");
    const std::string scope_name = _name.empty() ? "Unnamed GPU Timestamp Scope" : std::string(_name);
    // Once a recording generation is explicitly bound to the modern sink it
    // must never fall back to the legacy profiler. A stream may close while
    // producers are still recording; that becomes a bounded dropped subtree,
    // not a mixed modern/legacy query stream.
    const bool modern_scope = gpu_scope_recorder.IsBound();
    const bool legacy_timestamp_allowed =
        !suppress_legacy_gpu_profiling_this_generation;
    bool       legacy_timestamp = false;
    if (!modern_scope && legacy_timestamp_allowed) {
        legacy_timestamp =
            timestamp_scope_names.emplace(scope_name).second;
        assert(
            legacy_timestamp &&
            "GPU timestamp scope names must be unique within a legacy profiled submission"
        );
    }

    // Allocate all visual-marker storage before reserving a bounded modern
    // scope. Once admission succeeds, no later marker allocation can strand
    // the reservation.
    auto marker = MakeUnique<ScopeCmd>(
        scope_name,
        true,
        legacy_timestamp,
        _color,
        queue_type
    );
    commands.reserve(commands.size() + (modern_scope ? 2 : 1));

    GpuScopeCompletionTicket scope_ticket{};
    if (modern_scope) {
        if (gpu_scope_suppression_depth != 0) {
            gpu_scope_recorder.RecordSuppressedScope();
        } else {
            scope_ticket = gpu_scope_recorder.TryBeginScope(
                scope_name,
                active_gpu_scope_id,
                active_gpu_scope_depth
            );
        }
    }
    const bool suppresses_modern_children =
        modern_scope && !scope_ticket.Valid();

    ScopeState scope{
        .name = scope_name,
        .color = _color,
        .timed_scope = true,
        .legacy_timestamp = legacy_timestamp,
        .gpu_scope_ticket = scope_ticket,
        .previous_gpu_scope_id = active_gpu_scope_id,
        .previous_gpu_scope_depth = active_gpu_scope_depth,
        .suppresses_modern_children =
            suppresses_modern_children,
    };
    bool scope_state_installed = false;
    try {
        scope_stack.emplace(std::move(scope));
        scope_state_installed = true;
        commands.emplace_back(std::move(marker));
    } catch (...) {
        if (scope_state_installed) {
            scope_stack.pop();
        }
        scope_ticket.Fail(
            "GPU scope marker allocation failed before query recording"
        );
        if (legacy_timestamp) {
            timestamp_scope_names.erase(scope_name);
        }
        throw;
    }

    if (!scope_ticket.Valid()) {
        if (suppresses_modern_children) {
            ++gpu_scope_suppression_depth;
        }
        return;
    }

    try {
        QueryToken query = BeginTimestampQueryWithCallback(
            scope_name,
            [scope_ticket](const QueryResult& _result) noexcept {
                scope_ticket.Resolve(_result);
            }
        );
        scope_stack.top().timestamp_query = std::move(query);
        active_gpu_scope_id = scope_ticket.ScopeId();
        ++active_gpu_scope_depth;
    } catch (...) {
        commands.pop_back();
        scope_stack.pop();
        scope_ticket.Fail(
            "GPU scope query recording failed before submission"
        );
        throw;
    }
}

void CommandList::PopScope() {
    if (scope_stack.empty()) {
        assert(false && "PopScope called without a matching PushScope");
        return;
    }
    const ScopeState& scope = scope_stack.top();
    assert(
        !scope.timed_scope &&
        "PopScope must match PushScope, not PushScopeWithTimeScope"
    );
    commands.push_back(
        MakeUnique<ScopeCmd>(
            scope.name,
            false,
            scope.legacy_timestamp,
            scope.color,
            queue_type
        )
    );
    scope_stack.pop();
}

void CommandList::PopScopeWithTimeScope() {
    if (scope_stack.empty()) {
        assert(false && "PopScopeWithTimeScope called without a matching push");
        return;
    }
    const ScopeState& scope = scope_stack.top();
    assert(
        scope.timed_scope &&
        "PopScopeWithTimeScope must match PushScopeWithTimeScope, not PushScope"
    );
    auto marker = MakeUnique<ScopeCmd>(
        scope.name,
        false,
        scope.legacy_timestamp,
        scope.color,
        queue_type
    );
    commands.reserve(
        commands.size() +
        (scope.gpu_scope_ticket.Valid() ? 2 : 1)
    );
    if (scope.gpu_scope_ticket.Valid()) {
        EndTimestampQuery(scope.timestamp_query);
        active_gpu_scope_id = scope.previous_gpu_scope_id;
        active_gpu_scope_depth =
            scope.previous_gpu_scope_depth;
    } else if (scope.suppresses_modern_children) {
        assert(gpu_scope_suppression_depth != 0);
        if (gpu_scope_suppression_depth != 0) {
            --gpu_scope_suppression_depth;
        }
    }
    commands.emplace_back(std::move(marker));
    scope_stack.pop();
}

CommandList& CommandList::SetGpuScopeRecorder(
    GpuScopeRecorder _recorder
) {
    if (!scope_stack.empty() || HasOpenQueries()) {
        throw std::logic_error(
            "GPU scope recorder cannot change while a marker or query is open"
        );
    }
    if (gpu_scope_recorder_bound_this_generation) {
        throw std::logic_error(
            "GPU scope recorder is immutable for one CommandList recording generation"
        );
    }
    if (suppress_legacy_gpu_profiling_this_generation) {
        throw std::logic_error(
            "GPU profiling mode is immutable for one CommandList recording generation"
        );
    }
    // An empty recorder is an admission failure, not an opt-out signal.
    // Callers that do not want modern profiling simply never call this API.
    // A once-bound recorder whose stream later closes remains accepted and
    // fail-closed through IsBound(), preventing silent legacy fallback.
    if (!_recorder.IsBound()) {
        throw std::invalid_argument(
            "GPU scope recorder must own an admitted recording source"
        );
    }
    if (_recorder.BoundQueueBinding().queue != queue_type) {
        throw std::invalid_argument(
            "GPU scope recorder queue must match its CommandList"
        );
    }
    if (!timestamp_scope_names.empty()) {
        throw std::logic_error(
            "GPU scope recorder must be bound before any legacy timed scope in a CommandList recording generation"
        );
    }
    gpu_scope_recorder = std::move(_recorder);
    active_gpu_scope_id = 0;
    active_gpu_scope_depth = 0;
    gpu_scope_suppression_depth = 0;
    gpu_scope_recorder_bound_this_generation =
        gpu_scope_recorder.IsBound();
    return *this;
}

CommandList&
CommandList::SuppressLegacyGpuProfilingForGeneration() {
    if (!scope_stack.empty() || HasOpenQueries()) {
        throw std::logic_error(
            "GPU profiling mode cannot change while a marker or query is open"
        );
    }
    if (gpu_scope_recorder_bound_this_generation ||
        gpu_scope_recorder.IsBound()) {
        throw std::logic_error(
            "GPU profiling mode is immutable for one CommandList recording generation"
        );
    }
    if (!timestamp_scope_names.empty()) {
        throw std::logic_error(
            "legacy GPU profiling can only be suppressed before any timed scope"
        );
    }
    suppress_legacy_gpu_profiling_this_generation = true;
    active_gpu_scope_id = 0;
    active_gpu_scope_depth = 0;
    gpu_scope_suppression_depth = 0;
    return *this;
}


void CommandList::AddCallback(std::function<void()>&& _callback) {
    ValidateRHICommandAccess("CommandList::AddCallback");
    callbacks.emplace_back(std::move(_callback));
}

void CommandList::AddSuccessCallback(std::function<void()>&& _callback) {
    ValidateRHICommandAccess("CommandList::AddSuccessCallback");
    success_callbacks.emplace_back(std::move(_callback));
}

GpuCompletionFuture CommandList::TrackGpuCompletion(
    std::string_view _name
) {
    ValidateRHICommandAccess("CommandList::TrackGpuCompletion");
    GpuCompletionToken token(
        CommandListDetail::NextGpuCompletionTokenId(), _name
    );
    GpuCompletionFuture future = token.GetFuture();
    gpu_completion_tokens.emplace_back(std::move(token));
    gpu_completion_cancellation_domain.Register(
        gpu_completion_tokens.back()
    );
    return future;
}

QueryToken CommandList::BeginTimestampQuery(std::string_view _name) {
    return BeginTimestampQueryWithCallback(_name, {});
}

QueryToken CommandList::BeginTimestampQueryWithCallback(
    std::string_view      _name,
    QueryFuture::Callback _callback
) {
    ValidateRHICommandAccess("CommandList::BeginTimestampQuery");
    QueryToken token(
        NextNonZeroId(g_query_token_id),
        QueryKind::Timestamp,
        query_owner_id,
        _name
    );

    const size_t command_count  = commands.size();
    const size_t callback_count = callbacks.size();
    const size_t query_count    = query_tokens.size();
    const size_t stack_depth    = active_query_stack.size();
    try {
        // Register observer storage before mutating the CommandList. If the
        // callback array allocation fails, no open native query has been
        // recorded and the caller can release its bounded admission directly.
        token.Then(std::move(_callback));
        query_cancellation_domain.Register(token);

        auto command = MakeUnique<QueryCmd>(
            token,
            QueryCmd::EOp::BeginTimestamp,
            queue_type,
            token.Name()
        );
        std::function<void()> rejection_fallback = [token] {
            QueryBackendAccess::ResolveErrorIfPending(
                token,
                "timestamp query submission did not reach GPU completion"
            );
        };

        commands.reserve(commands.size() + 1);
        callbacks.reserve(callbacks.size() + 1);
        query_tokens.reserve(query_tokens.size() + 1);
        active_query_stack.reserve(active_query_stack.size() + 1);
        commands.emplace_back(std::move(command));
        callbacks.emplace_back(std::move(rejection_fallback));
        query_tokens.emplace_back(token);
        active_query_stack.emplace_back(token);
    } catch (...) {
        commands.resize(command_count);
        callbacks.resize(callback_count);
        query_tokens.resize(query_count);
        active_query_stack.resize(stack_depth);
        QueryBackendAccess::ResolveErrorIfPending(
            token,
            "timestamp query recording failed before Begin was committed"
        );
        throw;
    }
    return token;
}

void CommandList::EndTimestampQuery(const QueryToken& _token) {
    if (!_token.Valid()) {
        throw std::invalid_argument(
            "EndTimestampQuery requires a valid QueryToken"
        );
    }
    if (_token.OwnerId() != query_owner_id) {
        throw std::invalid_argument(
            "EndTimestampQuery token belongs to another CommandList"
        );
    }
    if (_token.Kind() != QueryKind::Timestamp) {
        throw std::invalid_argument(
            "EndTimestampQuery token has the wrong query kind"
        );
    }
    if (active_query_stack.empty()) {
        throw std::logic_error(
            "EndTimestampQuery has no matching open query"
        );
    }
    if (active_query_stack.back().Id() != _token.Id()) {
        throw std::logic_error(
            "EndTimestampQuery violates strict LIFO query pairing"
        );
    }

    auto command = MakeUnique<QueryCmd>(
        _token,
        QueryCmd::EOp::EndTimestamp,
        queue_type,
        _token.Name()
    );
    commands.emplace_back(std::move(command));
    active_query_stack.pop_back();
}

QueryToken CommandList::BeginOcclusionQuery(std::string_view _name) {
    ValidateRHICommandAccess("CommandList::BeginOcclusionQuery");
    if (HasOpenOcclusionQueries()) {
        throw std::logic_error(
            "nested occlusion queries are unsupported"
        );
    }

    QueryToken token(
        NextNonZeroId(g_query_token_id),
        QueryKind::Occlusion,
        query_owner_id,
        _name
    );
    query_cancellation_domain.Register(token);

    // Vulkan and D3D visibility queries execute inside a graphics command
    // stream. Return an inspectable terminal capability result on every other
    // queue without manufacturing an untranslatable QueryCmd.
    if (queue_type != EQueueType::Graphics) {
        QueryBackendAccess::ResolveErrorIfPending(
            token,
            "occlusion queries are unsupported on non-Graphics queues"
        );
        return token;
    }

    auto command = MakeUnique<QueryCmd>(
        token,
        QueryCmd::EOp::BeginOcclusion,
        queue_type,
        token.Name()
    );
    std::function<void()> rejection_fallback = [token] {
        QueryBackendAccess::ResolveErrorIfPending(
            token,
            "occlusion query submission did not reach GPU completion"
        );
    };

    commands.reserve(commands.size() + 1);
    callbacks.reserve(callbacks.size() + 1);
    query_tokens.reserve(query_tokens.size() + 1);
    active_query_stack.reserve(active_query_stack.size() + 1);

    const size_t command_count  = commands.size();
    const size_t callback_count = callbacks.size();
    const size_t query_count    = query_tokens.size();
    const size_t stack_depth    = active_query_stack.size();
    try {
        commands.emplace_back(std::move(command));
        callbacks.emplace_back(std::move(rejection_fallback));
        query_tokens.emplace_back(token);
        active_query_stack.emplace_back(token);
    } catch (...) {
        commands.resize(command_count);
        callbacks.resize(callback_count);
        query_tokens.resize(query_count);
        active_query_stack.resize(stack_depth);
        QueryBackendAccess::ResolveErrorIfPending(
            token,
            "occlusion query recording failed before Begin was published"
        );
        throw;
    }
    return token;
}

void CommandList::EndOcclusionQuery(const QueryToken& _token) {
    if (!_token.Valid()) {
        throw std::invalid_argument(
            "EndOcclusionQuery requires a valid QueryToken"
        );
    }
    if (_token.OwnerId() != query_owner_id) {
        throw std::invalid_argument(
            "EndOcclusionQuery token belongs to another CommandList"
        );
    }
    if (_token.Kind() != QueryKind::Occlusion) {
        throw std::invalid_argument(
            "EndOcclusionQuery token has the wrong query kind"
        );
    }
    if (queue_type != EQueueType::Graphics) {
        // BeginOcclusionQuery on Compute/Copy intentionally records no Begin
        // command and resolves the returned token as a capability Error.
        if (_token.GetFuture().Status() == QueryStatus::Error) {
            return;
        }
        throw std::logic_error(
            "non-Graphics occlusion token has no terminal capability result"
        );
    }
    if (active_query_stack.empty()) {
        throw std::logic_error(
            "EndOcclusionQuery has no matching open query"
        );
    }
    if (active_query_stack.back().Id() != _token.Id()) {
        throw std::logic_error(
            "EndOcclusionQuery violates strict LIFO query pairing"
        );
    }

    auto command = MakeUnique<QueryCmd>(
        _token,
        QueryCmd::EOp::EndOcclusion,
        queue_type,
        _token.Name()
    );
    commands.emplace_back(std::move(command));
    active_query_stack.pop_back();
}

void CommandList::RejectPendingQueries(std::string_view _reason) noexcept {
    const QueryPublishBatch batch = QueryBackendAccess::BeginPublishBatch();
    QueryCancellationView cancellation =
        query_cancellation_domain.GetView();
    Array<QueryToken> tokens = std::move(query_tokens);
    const bool cancellation_published =
        cancellation.PublishCancellation(_reason, batch);
    QueryBackendAccess::PublishErrorsIfPending(
        tokens, _reason, batch
    );
    if (cancellation_published) {
        cancellation.NotifyCancellation(batch);
    } else {
        cancellation.NotifyPublishedCancellation();
    }
    QueryBackendAccess::NotifyTerminals(tokens, batch);
}

void CommandList::RejectPendingGpuCompletions(
    std::string_view _reason
) noexcept {
    GpuCompletionCancellationView cancellation =
        gpu_completion_cancellation_domain.GetView();
    Array<GpuCompletionToken> tokens =
        std::move(gpu_completion_tokens);
    const GpuCompletionPublishBatch batch =
        GpuCompletionBackendAccess::BeginPublishBatch();
    const bool cancellation_published =
        cancellation.PublishCancellation(_reason, batch);
    GpuCompletionBackendAccess::PublishErrorsIfPending(
        tokens, _reason, batch
    );
    if (cancellation_published) {
        cancellation.NotifyCancellation(batch);
    } else {
        cancellation.NotifyPublishedCancellation();
    }
    GpuCompletionBackendAccess::NotifyTerminals(tokens, batch);
}

void CommandList::RejectPendingSignals() noexcept {
    Array<SignalEvent> rejected_signals = std::move(signal_events);
    Array<FenceRef> rejected_signal_keepalives =
        std::move(signal_rejection_keepalives);
    signal_events.clear();
    signal_rejection_keepalives.clear();
    RejectDetachedSignalsNoexcept(rejected_signals);
    (void)rejected_signal_keepalives;
}

void CommandList::Signal(Fence* _fence, uint64 _signal_value) {
    ValidateRHICommandAccess("CommandList::Signal");
    if (_fence == nullptr || _signal_value == 0) {
        throw std::invalid_argument(
            "CommandList::Signal requires a valid fence and non-zero value"
        );
    }
    signal_events.emplace_back(uint64(_fence), _signal_value);
}

void CommandList::Signal(const FenceRef& _fence, uint64 _signal_value) {
    ValidateRHICommandAccess("CommandList::Signal");
    if (!_fence.IsValid() || _signal_value == 0) {
        throw std::invalid_argument(
            "CommandList::Signal requires a valid fence and non-zero value"
        );
    }

    // SignalEvent is a backend-facing raw identity. Prepare every allocation
    // before publishing either half of the pair so an allocation failure can
    // never leave a raw fence without its strong-reference keepalive.
    std::function<void()> keepalive = [fence = _fence] {};
    callbacks.reserve(callbacks.size() + 1);
    signal_events.reserve(signal_events.size() + 1);
    signal_rejection_keepalives.reserve(
        signal_rejection_keepalives.size() + 1
    );
    callbacks.emplace_back(std::move(keepalive));
    signal_rejection_keepalives.emplace_back(_fence);
    signal_events.emplace_back(uint64(_fence.Get()), _signal_value);
}

} // namespace Moer::Render
