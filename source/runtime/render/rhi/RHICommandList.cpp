#include "PixelFormat.h"
#include "RHIDeviceImpl.h"
#include "misc/STL.h"
#include "misc/Types.h"
#include "rhi/RHICommand.h"
#include "rhi/RHICommandListInternal.h"
#include "rhi/RHICommon.h"
#include "rhi/RHIResource.h"
#include "rhi/RHIPipelineState.h"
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
std::atomic<uint64> g_query_owner_id{1};
} // namespace

CommandList::CommandList() : CommandList(EQueueType::Graphics) {}

CommandList::CommandList(EQueueType _queue_type) :
    queue_type(_queue_type),
    query_owner_id(NextNonZeroId(g_query_owner_id)) {
    ValidateRHICommandAccess("CommandList construction");
    assert(
        _queue_type == EQueueType::Graphics || _queue_type == EQueueType::Compute ||
        _queue_type == EQueueType::Copy
    );
}

CommandList::~CommandList() {
    GpuCompletionCancellationView completion_cancellation =
        gpu_completion_cancellation_domain.GetView();
    QueryCancellationView query_cancellation =
        query_cancellation_domain.GetView();
    const GpuCompletionPublishBatch completion_batch =
        GpuCompletionBackendAccess::BeginPublishBatch();
    const QueryPublishBatch query_batch =
        QueryBackendAccess::BeginPublishBatch();

    CmdSubmit rejected(
        std::move(commands),
        std::move(callbacks),
        std::move(success_callbacks),
        std::move(cached_args),
        std::move(lifetime)
    );
    rejected.gpu_completion_tokens =
        std::move(gpu_completion_tokens);
    rejected.query_tokens = std::move(query_tokens);
    rejected.signal_events = std::move(signal_events);
    rejected.signal_rejection_keepalives =
        std::move(signal_rejection_keepalives);
    Array<QueryToken> rejected_active_queries =
        std::move(active_query_stack);
    while (!scope_stack.empty()) {
        scope_stack.pop();
    }
    timestamp_scope_names.clear();
    gpu_scope_recorder = {};
    active_gpu_scope_id = 0;
    active_gpu_scope_depth = 0;
    gpu_scope_suppression_depth = 0;
    gpu_scope_recorder_bound_this_generation = false;
    suppress_legacy_gpu_profiling_this_generation = false;

    // No externally observable rejection may run while the dying object still
    // exposes an extractable command generation.
    current_barriers = nullptr;

    const bool completion_cancellation_published =
        completion_cancellation.PublishCancellation(
            "GPU completion command list was destroyed before submission",
            completion_batch
        );
    rejected.PublishPendingGpuCompletionErrors(
        "GPU completion command list was destroyed before submission",
        completion_batch
    );
    const bool cancellation_published =
        query_cancellation.PublishCancellation(
            "query command list was destroyed before submission",
            query_batch
        );
    rejected.PublishPendingQueryErrors(
        "query command list was destroyed before submission",
        query_batch
    );
    // Publication wakes Wait/Get but does not release callbacks. A
    // Fence::Reject hook may synchronously wait on either host observation.
    rejected.RejectPendingSignals();
    if (completion_cancellation_published) {
        completion_cancellation.NotifyCancellation(completion_batch);
    } else {
        completion_cancellation.NotifyPublishedCancellation();
    }
    rejected.NotifyPendingGpuCompletions(completion_batch);
    if (cancellation_published) {
        query_cancellation.NotifyCancellation(query_batch);
    } else {
        query_cancellation.NotifyPublishedCancellation();
    }
    rejected.NotifyPendingQueries(query_batch);
    (void)rejected_active_queries;
}

CommandList::CommandList(CommandList&& other) :
    CommandList(other.queue_type) {
    *this = std::move(other);
}

CommandList& CommandList::operator=(CommandList&& other) {
    if (this == &other) {
        return *this;
    }
    if (managed_recording_lease_count != 0 ||
        other.managed_recording_lease_count != 0) {
        throw std::logic_error(
            "CommandList move is forbidden while graph-managed recording is active"
        );
    }

    // Allocate the replacement generation before changing either list. Once
    // ownership starts moving, every remaining operation below is noexcept.
    GpuCompletionCancellationDomain moved_from_completion_domain{};
    QueryCancellationDomain         moved_from_query_domain{};
    GpuCompletionCancellationView replaced_completion_cancellation =
        gpu_completion_cancellation_domain.GetView();
    const GpuCompletionPublishBatch replaced_completion_batch =
        GpuCompletionBackendAccess::BeginPublishBatch();
    QueryCancellationView replaced_query_cancellation =
        query_cancellation_domain.GetView();
    const QueryPublishBatch replaced_query_batch =
        QueryBackendAccess::BeginPublishBatch();

    CmdSubmit replaced(
        std::move(commands),
        std::move(callbacks),
        std::move(success_callbacks),
        std::move(cached_args),
        std::move(lifetime)
    );
    replaced.gpu_completion_tokens =
        std::move(gpu_completion_tokens);
    replaced.query_tokens = std::move(query_tokens);
    replaced.signal_events = std::move(signal_events);
    replaced.signal_rejection_keepalives =
        std::move(signal_rejection_keepalives);
    replaced.translate_execution_class =
        translate_execution_class;
    replaced.resource_state_ownership =
        resource_state_ownership;
    Array<QueryToken> replaced_active_queries =
        std::move(active_query_stack);
    while (!scope_stack.empty()) {
        scope_stack.pop();
    }
    timestamp_scope_names.clear();
    gpu_scope_recorder = {};
    active_gpu_scope_id = 0;
    active_gpu_scope_depth = 0;
    gpu_scope_suppression_depth = 0;
    gpu_scope_recorder_bound_this_generation = false;
    suppress_legacy_gpu_profiling_this_generation = false;

    lifetime                    = std::move(other.lifetime);
    commands                    = std::move(other.commands);
    translation_ranges          = std::move(other.translation_ranges);
    current_barriers            = other.current_barriers;
    callbacks                   = std::move(other.callbacks);
    success_callbacks           = std::move(other.success_callbacks);
    gpu_completion_tokens       =
        std::move(other.gpu_completion_tokens);
    gpu_completion_cancellation_domain =
        std::move(other.gpu_completion_cancellation_domain);
    query_tokens                = std::move(other.query_tokens);
    active_query_stack          = std::move(other.active_query_stack);
    query_cancellation_domain   = std::move(other.query_cancellation_domain);
    signal_events               = std::move(other.signal_events);
    signal_rejection_keepalives =
        std::move(other.signal_rejection_keepalives);
    cached_args                 = std::move(other.cached_args);
    queue_type                  = other.queue_type;
    translate_execution_class   = other.translate_execution_class;
    resource_state_ownership    = other.resource_state_ownership;
    seal_generation             = other.seal_generation;
    static_assert(noexcept(scope_stack.swap(other.scope_stack)));
    static_assert(
        noexcept(timestamp_scope_names.swap(other.timestamp_scope_names))
    );
    scope_stack.swap(other.scope_stack);
    timestamp_scope_names.swap(other.timestamp_scope_names);
    gpu_scope_recorder          =
        std::move(other.gpu_scope_recorder);
    active_gpu_scope_id         = other.active_gpu_scope_id;
    active_gpu_scope_depth      = other.active_gpu_scope_depth;
    gpu_scope_suppression_depth =
        other.gpu_scope_suppression_depth;
    gpu_scope_recorder_bound_this_generation =
        other.gpu_scope_recorder_bound_this_generation;
    suppress_legacy_gpu_profiling_this_generation =
        other.suppress_legacy_gpu_profiling_this_generation;
    query_owner_id              = other.query_owner_id;

    other.current_barriers          = nullptr;
    other.translate_execution_class =
        ERHITranslateExecutionClass::Parallel;
    other.resource_state_ownership =
        ERHIResourceStateOwnership::BackendTracked;
    other.seal_generation   = 0;
    other.query_owner_id    = NextNonZeroId(g_query_owner_id);
    other.query_cancellation_domain = std::move(moved_from_query_domain);
    other.gpu_completion_cancellation_domain =
        std::move(moved_from_completion_domain);
    other.gpu_completion_tokens.clear();
    other.query_tokens.clear();
    other.active_query_stack.clear();
    other.signal_events.clear();
    other.signal_rejection_keepalives.clear();
    other.commands.clear();
    other.translation_ranges.clear();
    other.callbacks.clear();
    other.success_callbacks.clear();
    other.cached_args.clear();
    while (!other.scope_stack.empty()) {
        other.scope_stack.pop();
    }
    other.timestamp_scope_names.clear();
    other.gpu_scope_recorder = {};
    other.active_gpu_scope_id = 0;
    other.active_gpu_scope_depth = 0;
    other.gpu_scope_suppression_depth = 0;
    other.gpu_scope_recorder_bound_this_generation = false;
    other.suppress_legacy_gpu_profiling_this_generation = false;

    // Install the complete incoming generation before rejecting a Fence,
    // publishing a terminal Future (which wakes Wait/Get), or releasing a
    // callback. Re-entrant recording therefore targets only the replacement.
    const bool replaced_completion_cancellation_published =
        replaced_completion_cancellation.PublishCancellation(
            "GPU completion command list was replaced before submission",
            replaced_completion_batch
        );
    replaced.PublishPendingGpuCompletionErrors(
        "GPU completion command list was replaced before submission",
        replaced_completion_batch
    );
    const bool replaced_cancellation_published =
        replaced_query_cancellation.PublishCancellation(
            "query command list was replaced before submission",
            replaced_query_batch
        );
    replaced.PublishPendingQueryErrors(
        "query command list was replaced before submission",
        replaced_query_batch
    );
    replaced.RejectPendingSignals();
    if (replaced_completion_cancellation_published) {
        replaced_completion_cancellation.NotifyCancellation(
            replaced_completion_batch
        );
    } else {
        replaced_completion_cancellation.
            NotifyPublishedCancellation();
    }
    replaced.NotifyPendingGpuCompletions(
        replaced_completion_batch
    );
    if (replaced_cancellation_published) {
        replaced_query_cancellation.NotifyCancellation(
            replaced_query_batch
        );
    } else {
        replaced_query_cancellation.NotifyPublishedCancellation();
    }
    replaced.NotifyPendingQueries(replaced_query_batch);
    (void)replaced_active_queries;
    return *this;
}

CommandList::ManagedRecordingLease::~ManagedRecordingLease() {
    Release();
}

CommandList::ManagedRecordingLease::ManagedRecordingLease(
    ManagedRecordingLease&& other
) noexcept :
    command_list(std::exchange(other.command_list, nullptr)) {}

CommandList::ManagedRecordingLease&
CommandList::ManagedRecordingLease::operator=(ManagedRecordingLease&& other) noexcept {
    if (this != &other) {
        Release();
        command_list = std::exchange(other.command_list, nullptr);
    }
    return *this;
}

void CommandList::ManagedRecordingLease::Release() noexcept {
    if (command_list == nullptr) {
        return;
    }
    assert(command_list->managed_recording_lease_count > 0);
    --command_list->managed_recording_lease_count;
    command_list = nullptr;
}

CommandList::ManagedRecordingLease CommandList::AcquireManagedRecordingLease() {
    if (managed_recording_lease_count != 0) {
        throw std::logic_error("CommandList already has a managed recording lease");
    }
    ++managed_recording_lease_count;
    return ManagedRecordingLease(*this);
}


void CommandList::BeginResourceAccesses(std::span<const RHIResourceAccess> accesses, std::string_view label) {
    ValidateRHICommandAccess("CommandList::BeginResourceAccesses");
    for (const auto& access : accesses) {
        std::visit([this](const auto& view) {
            Retain(view);
        },
                   access.resource);
    }
    commands.push_back(MakeUnique<ResourceAccessScopeCmd>(accesses, true, label));
}

void CommandList::EndResourceAccesses() {
    ValidateRHICommandAccess("CommandList::EndResourceAccesses");
    commands.push_back(MakeUnique<ResourceAccessScopeCmd>(std::span<const RHIResourceAccess>{}, false, "EndResourceAccesses"));
}

CmdSubmit CommandList::FinishRecording() {
    ValidateRHICommandAccess("CommandList::Submit");
    if (managed_recording_lease_count != 0) {
        throw std::logic_error(
            "CommandList::FinishRecording is forbidden while graph-managed recording is active"
        );
    }
    if (!active_query_stack.empty()) {
        Array<std::function<void()>> cleanup_callbacks =
            DrainOrdinaryCallbacksForRejection();
        InvokeCallbacksNoexcept(cleanup_callbacks);
        throw std::logic_error(
            "CommandList::FinishRecording rejected an unclosed query"
        );
    }
    // Construct the next recording generation before transferring callbacks,
    // signals, and query ownership into CmdSubmit. Allocation failure therefore
    // leaves the current generation intact and terminalizable.
    GpuCompletionCancellationDomain next_completion_domain{};
    QueryCancellationDomain         next_query_domain{};
    GpuCompletionCancellationView submitted_completion_cancellation =
        gpu_completion_cancellation_domain.GetView();
    QueryCancellationView submitted_query_cancellation =
        query_cancellation_domain.GetView();
    ++seal_generation;
    if (!scope_stack.empty()) {
        assert(scope_stack.empty() && "CommandList::FinishRecording called with unclosed GPU marker scopes");
        // Keep release builds/captures structurally valid even if a caller
        // violates the API contract. Debug builds fail above at the source.
        while (!scope_stack.empty()) {
            const ScopeState& scope = scope_stack.top();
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
    }
    const bool has_submit_side_effects =
        !callbacks.empty() || !success_callbacks.empty() ||
        !gpu_completion_tokens.empty() || !signal_events.empty();
    Array<RHISubmitSegment> submit_segments{};
    if (!commands.empty() || has_submit_side_effects) {
        // Allocate the segment before transferring signal/callback ownership.
        // If allocation fails, the CommandList remains intact and can still
        // be retried or terminally drained by the recording owner.
        submit_segments.emplace_back(RHISubmitSegment{
            .queue = queue_type,
            .begin = 0,
            .end   = commands.size(),
        });
    }

    CmdSubmit submit(
        std::move(commands),
        std::move(callbacks),
        std::move(success_callbacks),
        std::move(cached_args),
        std::move(lifetime)
    );
    submit.gpu_completion_tokens = std::move(gpu_completion_tokens);
    submit.query_tokens = std::move(query_tokens);
    submit.signal_events = std::move(signal_events);
    submit.signal_rejection_keepalives =
        std::move(signal_rejection_keepalives);
    submit.segments           = std::move(submit_segments);
    submit.translation_ranges = std::move(translation_ranges);
    submit.translate_execution_class = translate_execution_class;
    submit.resource_state_ownership   = resource_state_ownership;
    Array<GpuCompletionToken>
        deferred_completion_cancellation_tokens{};
    const GpuCompletionPublishBatch
        deferred_completion_cancellation_batch =
            submitted_completion_cancellation.
                TakePublishedCancellationBatch(
                    deferred_completion_cancellation_tokens
                );
    if (deferred_completion_cancellation_batch.Valid()) {
        submit.gpu_completion_tokens.swap(
            deferred_completion_cancellation_tokens
        );
        submit.gpu_completion_publish_batch =
            deferred_completion_cancellation_batch;
    }
    // Opaque shutdown publishes Query Error while deliberately retaining the
    // callback ticket until the producer reaches an ownership boundary. If
    // that boundary is FinishRecording(), transfer the complete cancellation token set
    // and its original ticket into CmdSubmit instead of losing the owner when
    // this CommandList rotates to its next recording generation.
    Array<QueryToken> deferred_cancellation_tokens{};
    const QueryPublishBatch deferred_cancellation_batch =
        submitted_query_cancellation.TakePublishedCancellationBatch(
            deferred_cancellation_tokens
        );
    if (deferred_cancellation_batch.Valid()) {
        submit.query_tokens.swap(deferred_cancellation_tokens);
        submit.query_publish_batch = deferred_cancellation_batch;
    }
    commands.clear();
    translation_ranges.clear();
    callbacks.clear();
    success_callbacks.clear();
    gpu_completion_tokens.clear();
    query_tokens.clear();
    active_query_stack.clear();
    gpu_completion_cancellation_domain =
        std::move(next_completion_domain);
    query_cancellation_domain = std::move(next_query_domain);
    signal_events.clear();
    signal_rejection_keepalives.clear();
    timestamp_scope_names.clear();
    gpu_scope_recorder = {};
    active_gpu_scope_id = 0;
    active_gpu_scope_depth = 0;
    gpu_scope_suppression_depth = 0;
    gpu_scope_recorder_bound_this_generation = false;
    suppress_legacy_gpu_profiling_this_generation = false;
    translate_execution_class = ERHITranslateExecutionClass::Parallel;
    resource_state_ownership  = ERHIResourceStateOwnership::BackendTracked;
    return std::move(submit);
}

std::shared_ptr<RHITranslationBatch> CommandList::CreateTranslationBatch() {
    return RenderDevice::IsInitialized() ? RenderDevice::Get().GetImpl()->CreateGraphicsTranslationBatch() : nullptr;
}

void CommandList::FinishTranslationRange(RHITranslationBatch* batch, std::span<RHIPassRecordingSample> samples) {
    if (commands.empty() || !translation_ranges.empty() || !scope_stack.empty() ||
        current_barriers || HasOpenQueries() || queue_type != EQueueType::Graphics ||
        resource_state_ownership != ERHIResourceStateOwnership::Compiled ||
        translate_execution_class != ERHITranslateExecutionClass::Parallel) {
        return;
    }
    translation_ranges.push_back({0, commands.size()});
    if (batch) {
        RHIThreadRoleScope translate(ERHIThreadRole::Translate);
        translation_ranges.back().recording = batch->TryTranslate(commands, cached_args, samples);
    }
}

void CommandList::AppendRecorded(CommandList&& _source) {
    ValidateRHICommandAccess("CommandList::AppendRecorded");
    if (this == &_source) {
        throw std::invalid_argument(
            "CommandList cannot append its own recording generation"
        );
    }
    if (_source.managed_recording_lease_count != 0) {
        throw std::logic_error(
            "CommandList merge is forbidden while graph-managed recording is active"
        );
    }
    if (queue_type != _source.queue_type) {
        throw std::invalid_argument(
            "frontend CommandList merge requires matching queue types"
        );
    }
    if (resource_state_ownership != _source.resource_state_ownership) {
        throw std::invalid_argument(
            "frontend CommandList merge requires matching resource-state ownership"
        );
    }
    if (current_barriers != nullptr || _source.current_barriers != nullptr) {
        throw std::logic_error(
            "frontend CommandList merge requires every barrier batch to be closed"
        );
    }
    // A complete child stream can be nested inside the destination's scope.
    // Only the source is sealed; the parent's recording lease stays intact.
    if (!_source.scope_stack.empty() || _source.HasOpenQueries()) {
        throw std::logic_error(
            "frontend CommandList merge requires closed marker and query scopes"
        );
    }
    if (gpu_completion_cancellation_domain.IsCancelled() ||
        _source.gpu_completion_cancellation_domain.IsCancelled() ||
        query_cancellation_domain.IsCancelled() ||
        _source.query_cancellation_domain.IsCancelled()) {
        throw std::logic_error(
            "frontend CommandList merge cannot consume a cancelled recording generation"
        );
    }

    const size_t destination_cache_size = cached_args.size();
    const size_t source_cache_size      = _source.cached_args.size();
    if (destination_cache_size > std::numeric_limits<uint32>::max() ||
        source_cache_size > std::numeric_limits<uint32>::max() ||
        source_cache_size >
            std::numeric_limits<uint32>::max() - destination_cache_size) {
        throw std::overflow_error(
            "frontend CommandList cached-argument index overflow"
        );
    }
    for (const auto& command : _source.commands) {
        if (command != nullptr &&
            !command->CachedArgumentReferencesAreValid(source_cache_size)) {
            throw std::out_of_range(
                "frontend CommandList contains an invalid cached-argument reference"
            );
        }
    }

    auto merged_timestamp_names = timestamp_scope_names;
    for (const std::string& name : _source.timestamp_scope_names) {
        if (!merged_timestamp_names.emplace(name).second) {
            throw std::logic_error(
                "frontend CommandList merge produced a duplicate legacy GPU timestamp scope"
            );
        }
    }

    const ERHITranslateExecutionClass merged_translate_class =
        translate_execution_class ==
                    ERHITranslateExecutionClass::SerialControl ||
                _source.translate_execution_class ==
                    ERHITranslateExecutionClass::SerialControl ?
            ERHITranslateExecutionClass::SerialControl :
            ERHITranslateExecutionClass::Parallel;

    if (managed_recording_lease_count != 0 && merged_translate_class != translate_execution_class) {
        throw std::logic_error("a nested stream cannot change its parent's translation class");
    }

    // FinishRecording() is only a frontend sealing operation. It rotates the source's
    // cancellation generation and packages every side payload without
    // publishing anything to RHI.
    CmdSubmit source = _source.FinishRecording();
    if (source.gpu_completion_publish_batch.Valid() ||
        source.query_publish_batch.Valid() || !source.wait_events.empty() ||
        source.b_sync || source.EmitsProfilingQueries() ||
        source.async_queue_scope != 0 ||
        !source.debug_label.empty()) {
        throw std::logic_error(
            "frontend CommandList source contains submit-boundary metadata"
        );
    }

    const auto reserve_append = [](auto& destination, const auto& input) {
        if (input.size() > destination.max_size() - destination.size()) {
            throw std::length_error(
                "frontend CommandList merge exceeds container capacity"
            );
        }
        const size_t required = destination.size() + input.size();
        if (required > destination.capacity()) {
            // Exact-size reserves on every appended pass repeatedly move the
            // entire frame prefix. Preserve amortized growth while reserving
            // before any source payload is moved.
            const size_t capacity = destination.capacity();
            const size_t growth = std::min(capacity / 2, destination.max_size() - capacity);
            destination.reserve(std::max(required, capacity + growth));
        }
    };
    // Nested scopes and queries must begin and end in the same native buffer.
    if (!scope_stack.empty() || HasOpenQueries() || managed_recording_lease_count != 0)
        source.translation_ranges.clear();
    reserve_append(commands, source.cmds);
    reserve_append(translation_ranges, source.translation_ranges);
    reserve_append(callbacks, source.callbacks);
    reserve_append(success_callbacks, source.success_callbacks);
    reserve_append(gpu_completion_tokens, source.gpu_completion_tokens);
    reserve_append(query_tokens, source.query_tokens);
    reserve_append(signal_events, source.signal_events);
    reserve_append(
        signal_rejection_keepalives,
        source.signal_rejection_keepalives
    );
    reserve_append(cached_args, source.cached_args);

    // Extend this still-mutable generation's cancellation reachability before
    // moving the source tokens. If allocation fails, the sealed source packet
    // rejects itself and the destination command payload remains unchanged.
    for (const auto& token : source.gpu_completion_tokens) {
        gpu_completion_cancellation_domain.Register(token);
    }
    for (const auto& token : source.query_tokens) {
        query_cancellation_domain.Register(token);
    }

    KeepAlive(source.lifetime);

    const uint32 cache_offset = static_cast<uint32>(destination_cache_size);
    for (auto& command : source.cmds) {
        if (command != nullptr) {
            command->RebaseCachedArgumentReferences(cache_offset);
        }
    }

    const auto append_moved = [](auto& destination, auto& input) {
        destination.insert(
            destination.end(),
            std::make_move_iterator(input.begin()),
            std::make_move_iterator(input.end())
        );
        input.clear();
    };
    for (auto& range : source.translation_ranges) {
        range.begin += commands.size();
        range.end += commands.size();
    }
    append_moved(translation_ranges, source.translation_ranges);
    append_moved(commands, source.cmds);
    append_moved(callbacks, source.callbacks);
    append_moved(success_callbacks, source.success_callbacks);
    append_moved(gpu_completion_tokens, source.gpu_completion_tokens);
    append_moved(query_tokens, source.query_tokens);
    append_moved(signal_events, source.signal_events);
    append_moved(
        signal_rejection_keepalives,
        source.signal_rejection_keepalives
    );
    append_moved(cached_args, source.cached_args);

    timestamp_scope_names.swap(merged_timestamp_names);
    translate_execution_class = merged_translate_class;

    // The destination FinishRecording() creates one segment spanning the concatenated
    // stream. Per-source frontend segments must not survive as native submit
    // boundaries.
    source.segments.clear();
}

Array<std::function<void()>> CommandList::DrainOrdinaryCallbacksForRejection() {
    GpuCompletionCancellationView rejected_completion_cancellation =
        gpu_completion_cancellation_domain.GetView();
    QueryCancellationView rejected_query_cancellation =
        query_cancellation_domain.GetView();
    // Allocate the legacy callback adapter before the destructive drain.
    if (lifetime && !callbacks.empty()) {
        callbacks.emplace_back([owner = std::shared_ptr<const RHICommandLifetime>(lifetime)] {});
    }
    CmdSubmit rejected = PrepareRecordingRejectionDrain();

    const GpuCompletionPublishBatch rejected_completion_batch =
        GpuCompletionBackendAccess::BeginPublishBatch();
    const bool rejected_completion_cancellation_published =
        rejected_completion_cancellation.PublishCancellation(
            "GPU completion command list was rejected before completion",
            rejected_completion_batch
        );
    rejected.PublishPendingGpuCompletionErrors(
        "GPU completion command list was rejected before completion",
        rejected_completion_batch
    );
    const QueryPublishBatch rejected_query_batch =
        QueryBackendAccess::BeginPublishBatch();
    const bool rejected_cancellation_published =
        rejected_query_cancellation.PublishCancellation(
            "query command list was rejected before completion",
            rejected_query_batch
        );
    rejected.PublishPendingQueryErrors(
        "query command list was rejected before completion",
        rejected_query_batch
    );
    // Publication wakes Wait/Get but does not release callbacks. Publish the
    // complete host batch first so Fence::Reject may safely wait on it, then
    // terminalize signals before any callback notification.
    rejected.RejectPendingSignals();

    if (rejected_completion_cancellation_published) {
        rejected_completion_cancellation.NotifyCancellation(
            rejected_completion_batch
        );
    } else {
        rejected_completion_cancellation.
            NotifyPublishedCancellation();
    }
    rejected.NotifyPendingGpuCompletions(
        rejected_completion_batch
    );
    if (rejected_cancellation_published) {
        rejected_query_cancellation.NotifyCancellation(
            rejected_query_batch
        );
    } else {
        rejected_query_cancellation.NotifyPublishedCancellation();
    }
    rejected.NotifyPendingQueries(rejected_query_batch);

    Array<std::function<void()>> cleanup_callbacks =
        std::move(rejected.callbacks);
    rejected.success_callbacks.clear();
    return cleanup_callbacks;
}

CmdSubmit CommandList::PrepareRecordingRejectionDrain() {
    if (managed_recording_lease_count != 0) {
        throw std::logic_error(
            "CommandList rejection draining is forbidden while graph-managed recording is active"
        );
    }
    return PrepareRecordingRejectionDrain(
        RecordingRejectionPreparation{}
    );
}

CmdSubmit CommandList::PrepareRecordingRejectionDrain(
    RecordingRejectionPreparation&& preparation
) noexcept {
    // Batch owners verify this for every sibling before entering the
    // allocation-free commit phase.
    assert(managed_recording_lease_count == 0);
    ++seal_generation;
    CmdSubmit rejected(
        std::move(commands),
        std::move(callbacks),
        std::move(success_callbacks),
        std::move(cached_args),
        std::move(lifetime)
    );
    rejected.gpu_completion_tokens =
        std::move(gpu_completion_tokens);
    rejected.query_tokens = std::move(query_tokens);
    rejected.signal_events = std::move(signal_events);
    rejected.signal_rejection_keepalives =
        std::move(signal_rejection_keepalives);
    rejected.translate_execution_class =
        translate_execution_class;
    rejected.resource_state_ownership =
        resource_state_ownership;

    // These containers can also own shared state or strings whose final
    // release may execute arbitrary destructors. Move them away before the
    // live object installs its replacement generation; their local lifetime
    // ends only after that installation is complete.
    Array<QueryToken> rejected_active_queries =
        std::move(active_query_stack);

    // Every potentially re-entrant owner now lives in rejected or a passive
    // local. Mutating the moved-from containers below cannot destroy old
    // payload.
    commands.clear();
    translation_ranges.clear();
    callbacks.clear();
    success_callbacks.clear();
    gpu_completion_tokens.clear();
    query_tokens.clear();
    active_query_stack.clear();
    gpu_completion_cancellation_domain =
        std::move(preparation.completion_domain);
    query_cancellation_domain =
        std::move(preparation.query_domain);
    signal_events.clear();
    signal_rejection_keepalives.clear();
    cached_args.clear();
    current_barriers = nullptr;
    while (!scope_stack.empty()) {
        scope_stack.pop();
    }
    timestamp_scope_names.clear();
    gpu_scope_recorder = {};
    active_gpu_scope_id = 0;
    active_gpu_scope_depth = 0;
    gpu_scope_suppression_depth = 0;
    gpu_scope_recorder_bound_this_generation = false;
    suppress_legacy_gpu_profiling_this_generation = false;
    translate_execution_class =
        ERHITranslateExecutionClass::Parallel;
    resource_state_ownership =
        ERHIResourceStateOwnership::BackendTracked;
    (void)rejected_active_queries;
    return rejected;
}

bool CommandList::IsEmpty() const {
    return !lifetime && commands.empty() && callbacks.empty() &&
           success_callbacks.empty() && gpu_completion_tokens.empty() &&
           signal_events.empty() && signal_rejection_keepalives.empty() &&
           cached_args.empty() && query_tokens.empty() &&
           active_query_stack.empty();
}


void CommandList::RetainResource(RHIResource* resource) {
    ValidateRHICommandAccess("CommandList::RetainResource");
    if (!resource) {
        return;
    }
    if (!lifetime) {
        lifetime = std::make_shared<RHICommandLifetime>();
    }
    lifetime->resources.try_emplace(resource, resource);
}

void CommandList::KeepAlive(std::shared_ptr<const void> owner) {
    ValidateRHICommandAccess("CommandList::KeepAlive");
    if (!owner) {
        return;
    }
    if (!lifetime) {
        lifetime = std::make_shared<RHICommandLifetime>();
    }
    lifetime->owners.emplace_back(std::move(owner));
}

void CommandList::Retain(const ArrayArguments& args) {
    if (args.bindless_views)
        KeepAlive(args.bindless_views);
    for (const auto& arg : args.args) {
        std::visit([this](const auto& value) {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, BufferView> || std::is_same_v<T, TextureView>) {
                Retain(value);
            } else if constexpr (std::is_same_v<T, BufferViewArray> || std::is_same_v<T, TextureViewArray>) {
                for (const auto& view : value) {
                    Retain(view);
                }
            } else if constexpr (std::is_same_v<T, BindlessArrayRef> || std::is_same_v<T, RaytracingTlasRef>) {
                RetainResource(value.Get());
            }
        },
                   arg);
    }
}

void CommandList::Retain(const TShaderArgArray& _args) {
    if (const auto* args = std::get_if<ArrayArguments>(&_args)) {
        Retain(*args);
    }
    // ArrayArgReference resources were retained by RegisterArgs().
}

void CommandList::Retain(const RenderPassInfo& pass) {
    for (const auto& attachment : pass.color_attachments) {
        RetainResource(attachment.target);
    }
    RetainResource(pass.depth_attachment.target);
}

void CommandList::Retain(const IndirectDrawParam& draw) {
    Retain(draw.buffer);
    if (draw.count_buffer) {
        Retain(*draw.count_buffer);
    }
}

void CommandList::Retain(const MeshDrawData& draw) {
    for (const auto& vertex : draw.vtx_views) {
        RetainResource(vertex.buffer);
    }
    if (const auto* index = std::get_if<IndexBuffer>(&draw.idx_view)) {
        Retain(index->buffer);
    }
    if (draw.indirect_draw_param) {
        Retain(*draw.indirect_draw_param);
    }
}

void CommandList::Retain(const DispatchMeshData& draw) {
    if (const auto* indirect = std::get_if<IndirectDrawParam>(&draw.draw_param)) {
        Retain(*indirect);
    }
}

ArrayArgReference CommandList::RegisterArgs(ArrayArguments&& args) {
    ValidateRHICommandAccess("CommandList::RegisterArgs");
    Retain(args);
    cached_args.push_back(std::move(args));
    return ArrayArgReference(cached_args.size() - 1);
}

} // namespace Moer::Render
