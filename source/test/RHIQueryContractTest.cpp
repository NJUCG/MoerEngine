#include "misc/Types.h"
#include "rhi/RHICommand.h"
#include "rhi/RHIDeviceImpl.h"
#include "rhi/RHIQuery.h"
#include "rhi/RHIThreadOwnership.h"

#include <atomic>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

namespace {

using namespace Moer::Render;
using namespace std::chrono_literals;

void Expect(bool _condition, std::string_view _message) {
    if (!_condition) {
        throw std::runtime_error(std::string(_message));
    }
}

bool WaitForFlag(const std::atomic_bool& _flag, std::chrono::milliseconds _timeout = 500ms) {
    const auto deadline = std::chrono::steady_clock::now() + _timeout;
    while (!_flag.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    return _flag.load(std::memory_order_acquire);
}

class QueryFenceProbe final : public Fence {
public:
    Moer::uint64 GetValue() const override {
        return 0;
    }

    bool Wait(Moer::uint64 _value) override {
        return _value == 0 && !IsRejected(_value);
    }

    void MarkSubmitted(Moer::uint64 _value) override {
        submitted_value.store(_value, std::memory_order_release);
    }

    bool WaitSubmitted(
        Moer::uint64,
        const std::atomic_bool* = nullptr
    ) override {
        return false;
    }

    bool IsRejected(Moer::uint64 _value) const override {
        return rejected_value.load(std::memory_order_acquire) == _value;
    }

    void Reject(Moer::uint64 _value) noexcept override {
        rejected_value.store(_value, std::memory_order_release);
    }

private:
    std::atomic<Moer::uint64> submitted_value{0};
    std::atomic<Moer::uint64> rejected_value{0};
};

template<typename TException, typename TCallback>
void ExpectThrows(TCallback&& _callback, std::string_view _message) {
    bool threw_expected = false;
    try {
        _callback();
    } catch (const TException&) {
        threw_expected = true;
    }
    Expect(threw_expected, _message);
}

const QueryCmd& QueryAt(const CmdSubmit& _submit, size_t _index) {
    Expect(_index < _submit.cmds.size(), "query command index is out of range");
    Expect(_submit.cmds[_index]->Type() == Command::EType::Query, "expected QueryCmd");
    return *static_cast<const QueryCmd*>(_submit.cmds[_index].get());
}

TimestampQueryResult TestTimestampResult() {
    return TimestampQueryResult{
        .begin_tick     = 120,
        .end_tick       = 180,
        .valid_bits     = 64,
        .tick_period_ns = 2.0,
        .duration_ns    = 120.0,
    };
}

OcclusionQueryResult TestOcclusionResult(
    Moer::uint64 _sample_count = 37,
    bool         _visible      = true
) {
    return OcclusionQueryResult{
        .sample_count = _sample_count,
        .visible      = _visible,
    };
}

OcclusionQueryResult TestVisibilityOnlyOcclusionResult(bool _visible) {
    return OcclusionQueryResult{
        .sample_count = std::nullopt,
        .visible      = _visible,
    };
}

void OcclusionPayloadAndBatchResolutionAreTyped() {
    CommandList single_list(EQueueType::Graphics);
    QueryToken  single = single_list.BeginOcclusionQuery("SingleOcclusion");
    single_list.EndOcclusionQuery(single);
    CmdSubmit single_submit = single_list.FinishRecording();

    Expect(
        !QueryBackendAccess::ResolveTimestamp(single, TestTimestampResult()),
        "timestamp resolution accepted an occlusion token"
    );
    Expect(
        single.GetFuture().Status() == QueryStatus::Pending,
        "wrong-kind resolution terminalized an occlusion query"
    );
    Expect(
        QueryBackendAccess::ResolveOcclusion(
            single, TestOcclusionResult(91, true)
        ),
        "occlusion resolution did not win the one-shot transition"
    );
    const QueryResult single_result = single.GetFuture().Get();
    Expect(
        single_result.status == QueryStatus::Ready &&
            single_result.kind == QueryKind::Occlusion &&
            single_result.query_id == single.Id() &&
            single_result.name == "SingleOcclusion" &&
            single_result.error_reason.empty(),
        "occlusion result lost its terminal metadata"
    );
    const auto* single_payload =
        std::get_if<OcclusionQueryResult>(&single_result.payload);
    Expect(
        single_payload != nullptr && single_payload->sample_count == 91 &&
            single_payload->visible,
        "occlusion result has the wrong typed payload"
    );

    CommandList visibility_list(EQueueType::Graphics);
    QueryToken visibility =
        visibility_list.BeginOcclusionQuery("VisibilityOnlyOcclusion");
    visibility_list.EndOcclusionQuery(visibility);
    CmdSubmit visibility_submit = visibility_list.FinishRecording();
    Expect(
        QueryBackendAccess::ResolveOcclusion(
            visibility, TestVisibilityOnlyOcclusionResult(true)
        ),
        "visibility-only occlusion resolution did not become terminal"
    );
    const QueryResult visibility_result = visibility.GetFuture().Get();
    const auto* visibility_payload =
        std::get_if<OcclusionQueryResult>(&visibility_result.payload);
    Expect(
        visibility_payload != nullptr &&
            !visibility_payload->sample_count.has_value() &&
            visibility_payload->visible,
        "visibility-only occlusion result exposed an inexact sample count"
    );

    CommandList timestamp_list(EQueueType::Graphics);
    QueryToken timestamp =
        timestamp_list.BeginTimestampQuery("WrongKindTimestamp");
    timestamp_list.EndTimestampQuery(timestamp);
    CmdSubmit timestamp_submit = timestamp_list.FinishRecording();
    Expect(
        !QueryBackendAccess::ResolveOcclusion(
            timestamp, TestOcclusionResult()
        ),
        "occlusion resolution accepted a timestamp token"
    );
    Expect(
        timestamp.GetFuture().Status() == QueryStatus::Pending,
        "wrong-kind occlusion resolution terminalized a timestamp query"
    );
    QueryBackendAccess::ResolveErrorIfPending(
        timestamp, "wrong-kind test cleanup"
    );

    CommandList batch_list(EQueueType::Graphics);
    QueryToken batch_first =
        batch_list.BeginOcclusionQuery("BatchOcclusionFirst");
    batch_list.EndOcclusionQuery(batch_first);
    QueryToken batch_second =
        batch_list.BeginOcclusionQuery("BatchOcclusionSecond");
    batch_list.EndOcclusionQuery(batch_second);
    CmdSubmit batch_submit = batch_list.FinishRecording();

    std::atomic<int> batch_callback_count{0};
    std::atomic_bool first_observed_second_ready{false};
    const QueryFuture second_future = batch_second.GetFuture();
    batch_first.Then([&](const QueryResult& _result) {
        const auto* payload =
            std::get_if<OcclusionQueryResult>(&_result.payload);
        first_observed_second_ready.store(
            _result.status == QueryStatus::Ready &&
                payload != nullptr && payload->sample_count == 11 &&
                second_future.Status() == QueryStatus::Ready,
            std::memory_order_release
        );
        batch_callback_count.fetch_add(1, std::memory_order_relaxed);
    });
    batch_second.Then([&](const QueryResult& _result) {
        const auto* payload =
            std::get_if<OcclusionQueryResult>(&_result.payload);
        if (_result.status == QueryStatus::Ready && payload != nullptr &&
            payload->sample_count == 0 && !payload->visible) {
            batch_callback_count.fetch_add(1, std::memory_order_relaxed);
        }
    });

    const QueryPublishBatch batch =
        QueryBackendAccess::BeginPublishBatch();
    Expect(
        QueryBackendAccess::PublishOcclusion(
            batch_first, TestOcclusionResult(11, true), batch
        ) &&
            QueryBackendAccess::PublishOcclusion(
                batch_second, TestOcclusionResult(0, false), batch
            ),
        "occlusion batch did not publish every result"
    );
    Expect(
        batch_callback_count.load(std::memory_order_relaxed) == 0,
        "occlusion batch released callbacks during publication"
    );
    QueryBackendAccess::NotifyTerminals(batch_submit.query_tokens, batch);
    Expect(
        first_observed_second_ready.load(std::memory_order_acquire) &&
            batch_callback_count.load(std::memory_order_relaxed) == 2,
        "occlusion batch did not publish peers before notification"
    );
}

void OcclusionQueueCapabilityAndCommandOpsAreExplicit() {
    CommandList graphics(EQueueType::Graphics);
    QueryToken token = graphics.BeginOcclusionQuery("GraphicsOcclusion");
    graphics.EndOcclusionQuery(token);
    CmdSubmit graphics_submit = graphics.FinishRecording();

    Expect(
        graphics_submit.cmds.size() == 2 &&
            QueryAt(graphics_submit, 0).Op() ==
                QueryCmd::EOp::BeginOcclusion &&
            QueryAt(graphics_submit, 1).Op() ==
                QueryCmd::EOp::EndOcclusion,
        "graphics occlusion query did not emit its exact command pair"
    );
    Expect(
        QueryAt(graphics_submit, 0).IsBegin() &&
            QueryAt(graphics_submit, 1).IsEnd() &&
            QueryAt(graphics_submit, 0).IsOcclusion() &&
            !QueryAt(graphics_submit, 0).IsTimestamp() &&
            QueryAt(graphics_submit, 0).GetQueueType() ==
                EQueueType::Graphics &&
            QueryAt(graphics_submit, 0).Token().Kind() ==
                QueryKind::Occlusion,
        "QueryCmd lost its occlusion operation, kind, or queue"
    );
    QueryBackendAccess::ResolveErrorIfPending(
        token, "graphics command contract cleanup"
    );

    for (const EQueueType queue :
         {EQueueType::Compute, EQueueType::Copy}) {
        CommandList unsupported(queue);
        QueryToken unsupported_token =
            unsupported.BeginOcclusionQuery("UnsupportedOcclusion");
        const QueryResult result = unsupported_token.GetFuture().Get();
        Expect(
            unsupported_token.Valid() &&
                unsupported_token.Kind() == QueryKind::Occlusion &&
                result.status == QueryStatus::Error &&
                !result.error_reason.empty(),
            "non-Graphics occlusion query did not return a capability Error"
        );
        unsupported.EndOcclusionQuery(unsupported_token);
        Expect(
            unsupported.IsEmpty(),
            "non-Graphics occlusion capability failure recorded a command"
        );
    }
}

void MixedQueryNestingIsStrictAndOcclusionIsNotRecursive() {
    CommandList mixed(EQueueType::Graphics);
    QueryToken outer_timestamp =
        mixed.BeginTimestampQuery("MixedOuterTimestamp");
    QueryToken occlusion = mixed.BeginOcclusionQuery("MixedOcclusion");
    QueryToken inner_timestamp =
        mixed.BeginTimestampQuery("MixedInnerTimestamp");

    Expect(
        mixed.HasOpenQueries() && mixed.HasOpenTimestampQueries() &&
            mixed.HasOpenOcclusionQueries(),
        "mixed query stack did not report every open kind"
    );
    ExpectThrows<std::logic_error>(
        [&] {
            mixed.EndOcclusionQuery(occlusion);
        },
        "mixed query stack accepted an out-of-order occlusion End"
    );
    ExpectThrows<std::logic_error>(
        [&] {
            [[maybe_unused]] QueryToken nested_occlusion =
                mixed.BeginOcclusionQuery("IllegalNestedOcclusion");
        },
        "nested occlusion query was accepted"
    );
    ExpectThrows<std::invalid_argument>(
        [&] {
            mixed.EndTimestampQuery(occlusion);
        },
        "EndTimestampQuery accepted an occlusion token"
    );
    ExpectThrows<std::invalid_argument>(
        [&] {
            mixed.EndOcclusionQuery(inner_timestamp);
        },
        "EndOcclusionQuery accepted a timestamp token"
    );

    mixed.EndTimestampQuery(inner_timestamp);
    mixed.EndOcclusionQuery(occlusion);
    mixed.EndTimestampQuery(outer_timestamp);
    Expect(
        !mixed.HasOpenQueries() && !mixed.HasOpenTimestampQueries() &&
            !mixed.HasOpenOcclusionQueries(),
        "closed mixed query stack still reported an open query"
    );

    CmdSubmit mixed_submit = mixed.FinishRecording();
    Expect(
        mixed_submit.cmds.size() == 6 &&
            QueryAt(mixed_submit, 0).Op() ==
                QueryCmd::EOp::BeginTimestamp &&
            QueryAt(mixed_submit, 1).Op() ==
                QueryCmd::EOp::BeginOcclusion &&
            QueryAt(mixed_submit, 2).Op() ==
                QueryCmd::EOp::BeginTimestamp &&
            QueryAt(mixed_submit, 3).Op() ==
                QueryCmd::EOp::EndTimestamp &&
            QueryAt(mixed_submit, 4).Op() ==
                QueryCmd::EOp::EndOcclusion &&
            QueryAt(mixed_submit, 5).Op() ==
                QueryCmd::EOp::EndTimestamp,
        "mixed query stack did not preserve strict LIFO command order"
    );

    CommandList owner(EQueueType::Graphics);
    CommandList foreign(EQueueType::Graphics);
    QueryToken owned = owner.BeginOcclusionQuery("OwnedOcclusion");
    ExpectThrows<std::invalid_argument>(
        [&] {
            foreign.EndOcclusionQuery(owned);
        },
        "a different CommandList accepted an occlusion token"
    );
    owner.EndOcclusionQuery(owned);
    CmdSubmit owner_submit = owner.FinishRecording();

    QueryBackendAccess::ResolveErrorIfPending(
        outer_timestamp, "mixed contract cleanup"
    );
    QueryBackendAccess::ResolveErrorIfPending(
        inner_timestamp, "mixed contract cleanup"
    );
    QueryBackendAccess::ResolveErrorIfPending(
        occlusion, "mixed contract cleanup"
    );
    QueryBackendAccess::ResolveErrorIfPending(
        owned, "mixed contract cleanup"
    );
}

void FutureIsThreadSafeOneShotAndContainsCallbackExceptions() {
    CommandList list(EQueueType::Graphics);
    QueryToken  token = list.BeginTimestampQuery("ConcurrentTimestamp");
    list.EndTimestampQuery(token);
    CmdSubmit submit = list.FinishRecording();

    QueryFuture future = token.GetFuture();
    Expect(future.Valid(), "recorded query returned an invalid future");
    Expect(!future.IsReady(), "new query future was already terminal");
    Expect(future.Status() == QueryStatus::Pending, "new query was not Pending");
    Expect(!future.WaitFor(1ms), "pending query unexpectedly satisfied WaitFor");
    Expect(!future.TryGet().has_value(), "pending query unexpectedly had a result");

    constexpr int            callback_thread_count = 32;
    std::atomic<int>         callback_count{0};
    std::atomic<bool>        start{false};
    std::vector<std::thread> threads{};
    threads.reserve(callback_thread_count);
    for (int index = 0; index < callback_thread_count; ++index) {
        threads.emplace_back([&, future] {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            future.Then([&](const QueryResult& _result) {
                Expect(
                    _result.status == QueryStatus::Ready, "concurrent callback observed a non-Ready result"
                );
                callback_count.fetch_add(1, std::memory_order_relaxed);
            });
        });
    }

    future.Then([](const QueryResult&) {
        throw std::runtime_error("client callback failure");
    });
    start.store(true, std::memory_order_release);
    for (std::thread& thread : threads) {
        thread.join();
    }

    Expect(
        QueryBackendAccess::ResolveTimestamp(token, TestTimestampResult()),
        "first timestamp completion did not win the one-shot transition"
    );
    future.Wait();
    Expect(future.WaitFor(1ms), "terminal future did not satisfy WaitFor");
    Expect(
        callback_count.load(std::memory_order_relaxed) == callback_thread_count,
        "pre-terminal callbacks were not invoked exactly once"
    );

    future.Then([&](const QueryResult& _result) {
        Expect(_result.status == QueryStatus::Ready, "post-terminal callback observed the wrong status");
        callback_count.fetch_add(1, std::memory_order_relaxed);
        throw std::runtime_error("post-terminal callback failure");
    });
    Expect(
        callback_count.load(std::memory_order_relaxed) == callback_thread_count + 1,
        "post-terminal callback was not invoked synchronously exactly once"
    );

    Expect(
        !QueryBackendAccess::ResolveErrorIfPending(token, "late rejection"),
        "a second terminal transition overwrote the Ready result"
    );
    const QueryResult result = future.Get();
    Expect(result.status == QueryStatus::Ready, "Get lost Ready status");
    Expect(result.kind == QueryKind::Timestamp, "Get lost query kind");
    Expect(result.query_id == token.Id(), "Get lost query identity");
    Expect(result.name == "ConcurrentTimestamp", "Get lost query name");
    Expect(result.error_reason.empty(), "Ready result retained an error reason");
    const auto* timestamp = std::get_if<TimestampQueryResult>(&result.payload);
    Expect(timestamp != nullptr, "Ready result has the wrong payload type");
    Expect(
        timestamp->begin_tick == 120 && timestamp->end_tick == 180 && timestamp->valid_bits == 64 &&
            timestamp->duration_ns == 120.0,
        "timestamp payload changed during resolution"
    );

    // Simulate Completion ordering: backend resolves first and the ordinary
    // rejection fallback becomes an idempotent no-op.
    for (auto& callback : submit.callbacks) {
        callback();
    }
    submit.callbacks.clear();
    submit.query_tokens.clear();
}

void RhiOwnersCannotWaitForPendingQueries() {
    constexpr ERHIThreadRole roles[]{ERHIThreadRole::Executor, ERHIThreadRole::Translate, ERHIThreadRole::Submission, ERHIThreadRole::Completion, ERHIThreadRole::RecordWorker};
    for (ERHIThreadRole role : roles) {
        CommandList       list(EQueueType::Graphics);
        const QueryToken  token  = list.BeginTimestampQuery("OwnerWaitGuard");
        const QueryFuture future = token.GetFuture();
        list.EndTimestampQuery(token);
        RHIThreadRoleScope scope(role);
        ExpectThrows<std::logic_error>([&] {
            future.Wait();
        },
                                       "RHI owner blocked on a pending query");
        ExpectThrows<std::logic_error>([&] {
            (void)future.WaitFor(0ms);
        },
                                       "RHI owner timed wait accepted a pending query");
        ExpectThrows<std::logic_error>([&] {
            (void)future.Get();
        },
                                       "RHI owner Get accepted a pending query");
        Expect(!future.TryGet().has_value(), "nonblocking read of a pending query changed its result");
        QueryBackendAccess::ResolveTimestamp(token, TimestampQueryResult{.begin_tick = 10, .end_tick = 20, .valid_bits = 64, .tick_period_ns = 1.0, .duration_ns = 10.0});
        future.Wait();
        Expect(future.WaitFor(0ms) && future.Get().status == QueryStatus::Ready, "RHI owner could not read an already terminal query");
    }
}

void ReadyAndErrorResolutionRaceHasOneWinner() {
    constexpr int race_iterations = 128;
    for (int iteration = 0; iteration < race_iterations; ++iteration) {
        CommandList list(EQueueType::Graphics);
        QueryToken  token = list.BeginTimestampQuery("ResolveRace");
        list.EndTimestampQuery(token);
        CmdSubmit submit = list.FinishRecording();

        std::atomic<int>  callback_count{0};
        std::atomic<bool> start{false};
        bool              ready_won = false;
        bool              error_won = false;
        token.Then([&](const QueryResult& _result) {
            Expect(
                _result.status == QueryStatus::Ready || _result.status == QueryStatus::Error,
                "resolve race callback observed a non-terminal result"
            );
            callback_count.fetch_add(1, std::memory_order_relaxed);
        });

        std::thread ready_thread([&] {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            ready_won = QueryBackendAccess::ResolveTimestamp(token, TestTimestampResult());
        });
        std::thread error_thread([&] {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            error_won = QueryBackendAccess::ResolveErrorIfPending(token, "injected completion failure");
        });
        start.store(true, std::memory_order_release);
        ready_thread.join();
        error_thread.join();

        Expect(ready_won != error_won, "Ready/Error race did not have exactly one winner");
        Expect(token.GetFuture().IsReady(), "Ready/Error race left the future Pending");
        Expect(
            callback_count.load(std::memory_order_relaxed) == 1,
            "Ready/Error race invoked its callback more or less than once"
        );
        const QueryResult result = token.GetFuture().Get();
        Expect(
            result.status == (ready_won ? QueryStatus::Ready : QueryStatus::Error),
            "Ready/Error race result disagrees with the winning resolver"
        );

        for (auto& callback : submit.callbacks) {
            callback();
        }
        submit.callbacks.clear();
        submit.query_tokens.clear();
    }
}

void ReadyBatchPublishesEveryPeerBeforeNotification() {
    CommandList list(EQueueType::Graphics);
    QueryToken  first = list.BeginTimestampQuery("ReadyBatchFirst");
    list.EndTimestampQuery(first);
    QueryToken second = list.BeginTimestampQuery("ReadyBatchSecond");
    list.EndTimestampQuery(second);
    CmdSubmit submit = list.FinishRecording();

    const QueryFuture second_future = second.GetFuture();
    std::atomic<int>  callback_count{0};
    std::atomic_bool  first_observed_second_ready{false};
    first.Then([&](const QueryResult& _result) {
        const bool peer_ready = second_future.WaitFor(100ms) && second_future.Status() == QueryStatus::Ready;
        first_observed_second_ready.store(
            _result.status == QueryStatus::Ready && peer_ready, std::memory_order_release
        );
        callback_count.fetch_add(1, std::memory_order_relaxed);
    });
    second.Then([&](const QueryResult& _result) {
        if (_result.status == QueryStatus::Ready) {
            callback_count.fetch_add(1, std::memory_order_relaxed);
        }
    });

    const QueryPublishBatch batch = QueryBackendAccess::BeginPublishBatch();
    Expect(
        QueryBackendAccess::PublishTimestamp(first, TestTimestampResult(), batch),
        "Ready batch did not publish its first query"
    );
    Expect(
        QueryBackendAccess::PublishTimestamp(second, TestTimestampResult(), batch),
        "Ready batch did not publish its second query"
    );
    Expect(
        callback_count.load(std::memory_order_relaxed) == 0,
        "Ready batch released a callback during its publish phase"
    );

    QueryBackendAccess::NotifyTerminals(submit.query_tokens, batch);
    Expect(
        first_observed_second_ready.load(std::memory_order_acquire),
        "first Ready callback could not observe its peer as terminal"
    );
    Expect(
        callback_count.load(std::memory_order_relaxed) == 2,
        "Ready batch did not notify both callbacks exactly once"
    );
}

void BulkErrorPathsPublishEveryPeerBeforeNotification() {
    QueryFuture      submit_first_future{};
    QueryFuture      submit_second_future{};
    std::atomic<int> submit_callback_count{0};
    std::atomic_bool submit_first_observed_second_error{false};
    {
        CommandList list(EQueueType::Graphics);
        QueryToken  first = list.BeginTimestampQuery("SubmitErrorFirst");
        list.EndTimestampQuery(first);
        QueryToken second = list.BeginTimestampQuery("SubmitErrorSecond");
        list.EndTimestampQuery(second);
        submit_first_future  = first.GetFuture();
        submit_second_future = second.GetFuture();

        first.Then([&](const QueryResult& _result) {
            const bool peer_error =
                submit_second_future.WaitFor(100ms) && submit_second_future.Status() == QueryStatus::Error;
            submit_first_observed_second_error.store(
                _result.status == QueryStatus::Error && peer_error, std::memory_order_release
            );
            submit_callback_count.fetch_add(1, std::memory_order_relaxed);
        });
        second.Then([&](const QueryResult& _result) {
            if (_result.status == QueryStatus::Error) {
                submit_callback_count.fetch_add(1, std::memory_order_relaxed);
            }
        });

        [[maybe_unused]] CmdSubmit abandoned = list.FinishRecording();
    }
    Expect(
        submit_first_observed_second_error.load(std::memory_order_acquire),
        "CmdSubmit Error callback could not observe its peer as terminal"
    );
    Expect(
        submit_callback_count.load(std::memory_order_relaxed) == 2,
        "CmdSubmit bulk Error did not notify both callbacks exactly once"
    );

    CommandList           cancellation_list(EQueueType::Graphics);
    QueryCancellationView cancellation = cancellation_list.GetQueryCancellationView();
    QueryToken            cancel_first = cancellation_list.BeginTimestampQuery("CancellationFirst");
    cancellation_list.EndTimestampQuery(cancel_first);
    QueryToken cancel_second = cancellation_list.BeginTimestampQuery("CancellationSecond");
    cancellation_list.EndTimestampQuery(cancel_second);

    const QueryFuture cancel_second_future = cancel_second.GetFuture();
    std::atomic<int>  cancellation_callback_count{0};
    std::atomic_bool  cancel_first_observed_second_error{false};
    cancel_first.Then([&](const QueryResult& _result) {
        const bool peer_error =
            cancel_second_future.WaitFor(100ms) && cancel_second_future.Status() == QueryStatus::Error;
        cancel_first_observed_second_error.store(
            _result.status == QueryStatus::Error && peer_error, std::memory_order_release
        );
        cancellation_callback_count.fetch_add(1, std::memory_order_relaxed);
    });
    cancel_second.Then([&](const QueryResult& _result) {
        if (_result.status == QueryStatus::Error) {
            cancellation_callback_count.fetch_add(1, std::memory_order_relaxed);
        }
    });

    std::atomic_bool cancellation_won{false};
    std::thread cancellation_thread([&] {
        cancellation_won.store(
            cancellation.Cancel("test cancellation"),
            std::memory_order_release
        );
    });
    cancellation_thread.join();
    Expect(
        cancellation_won.load(std::memory_order_acquire),
        "QueryCancellationView did not win its cancellation transition"
    );
    Expect(
        cancel_first.GetFuture().Status() == QueryStatus::Error &&
            cancel_second.GetFuture().Status() == QueryStatus::Error,
        "cancellation did not publish every token before returning"
    );
    Expect(
        cancellation_callback_count.load(std::memory_order_relaxed) == 0,
        "opaque cancellation released callbacks on the cancellation thread"
    );

    auto cleanup = cancellation_list.DrainOrdinaryCallbacksForRejection();
    Expect(
        cancel_first_observed_second_error.load(std::memory_order_acquire),
        "deferred cancellation callback could not observe its peer as terminal"
    );
    Expect(
        cancellation_callback_count.load(std::memory_order_relaxed) == 2,
        "ownership-boundary cancellation did not notify both callbacks exactly once"
    );
    for (auto& callback : cleanup) {
        callback();
    }
}

void LosingBatchCannotStealNotificationOwnership() {
    CommandList list(EQueueType::Graphics);
    QueryToken  token = list.BeginTimestampQuery("PublishTicketOwner");
    list.EndTimestampQuery(token);
    CmdSubmit submit = list.FinishRecording();

    std::atomic<int> callback_count{0};
    std::atomic_bool callback_observed_ready{false};
    token.Then([&](const QueryResult& _result) {
        callback_observed_ready.store(_result.status == QueryStatus::Ready, std::memory_order_release);
        callback_count.fetch_add(1, std::memory_order_relaxed);
    });

    const QueryPublishBatch ready_batch = QueryBackendAccess::BeginPublishBatch();
    Expect(
        QueryBackendAccess::PublishTimestamp(token, TestTimestampResult(), ready_batch),
        "Ready publisher did not win the terminal transition"
    );

    QueryBackendAccess::ResolveErrorsIfPending(submit.query_tokens, "competing rejection");
    Expect(
        callback_count.load(std::memory_order_relaxed) == 0,
        "losing Error batch stole the Ready publisher's callback ownership"
    );

    QueryBackendAccess::NotifyTerminal(token, ready_batch);
    Expect(
        callback_count.load(std::memory_order_relaxed) == 1 &&
            callback_observed_ready.load(std::memory_order_acquire),
        "Ready publisher did not retain exactly-once callback ownership"
    );

    CommandList stored_ticket_list(EQueueType::Graphics);
    QueryToken  stored_ticket_token =
        stored_ticket_list.BeginTimestampQuery("StoredPublishTicketOwner");
    stored_ticket_list.EndTimestampQuery(stored_ticket_token);
    CmdSubmit stored_ticket_submit = stored_ticket_list.FinishRecording();

    std::atomic<int> stored_ticket_callback_count{0};
    stored_ticket_token.Then([&](const QueryResult& _result) {
        if (_result.status == QueryStatus::Ready) {
            stored_ticket_callback_count.fetch_add(
                1, std::memory_order_relaxed
            );
        }
    });

    const QueryPublishBatch stored_ready_batch =
        QueryBackendAccess::BeginPublishBatch();
    stored_ticket_submit.query_publish_batch = stored_ready_batch;
    Expect(
        QueryBackendAccess::PublishTimestamp(
            stored_ticket_token,
            TestTimestampResult(),
            stored_ready_batch
        ),
        "stored-ticket Ready publisher did not win"
    );

    const QueryPublishBatch competing_error_batch =
        QueryBackendAccess::BeginPublishBatch();
    stored_ticket_submit.PublishPendingQueryErrors(
        "competing submit rejection",
        competing_error_batch
    );
    stored_ticket_submit.NotifyPendingQueries(
        stored_ticket_submit.query_publish_batch
    );
    Expect(
        stored_ticket_callback_count.load(std::memory_order_relaxed) == 1,
        "CmdSubmit overwrote the stored winning notification ticket"
    );
    QueryBackendAccess::NotifyTerminal(
        stored_ticket_token,
        stored_ready_batch
    );
    Expect(
        stored_ticket_callback_count.load(std::memory_order_relaxed) == 1,
        "stored winning ticket released its callback more than once"
    );
}

void PublishWakesWaitersBeforeDeferredCallbackNotification() {
    CommandList           list(EQueueType::Graphics);
    QueryCancellationView cancellation = list.GetQueryCancellationView();
    QueryToken            token        = list.BeginTimestampQuery("DeferredNotification");
    list.EndTimestampQuery(token);
    QueryFuture future = token.GetFuture();

    std::atomic<int>         callback_count{0};
    std::atomic_bool         waiter_entered{false};
    std::atomic_bool         waiter_returned{false};
    std::atomic<QueryStatus> waiter_status{QueryStatus::Pending};
    future.Then([&](const QueryResult& _result) {
        if (_result.status == QueryStatus::Error) {
            callback_count.fetch_add(1, std::memory_order_relaxed);
        }
    });

    std::thread waiter([&] {
        waiter_entered.store(true, std::memory_order_release);
        future.Wait();
        waiter_status.store(future.Status(), std::memory_order_release);
        waiter_returned.store(true, std::memory_order_release);
    });
    const bool  waiter_started = WaitForFlag(waiter_entered);
    std::this_thread::sleep_for(10ms);
    const bool pending_before_publication = !waiter_returned.load(std::memory_order_acquire);

    const QueryPublishBatch batch     = QueryBackendAccess::BeginPublishBatch();
    const bool              published = cancellation.PublishCancellation("deferred shutdown", batch);
    const bool              woke_before_notification      = published && WaitForFlag(waiter_returned);
    const int               callbacks_before_notification = callback_count.load(std::memory_order_relaxed);

    // Always release the callback owner before joining so a regression reports
    // a bounded failure instead of hanging the test executable.
    cancellation.NotifyCancellation(batch);
    if (!published) {
        QueryBackendAccess::ResolveErrorIfPending(token, "deferred shutdown test cleanup");
    }
    waiter.join();

    Expect(waiter_started, "waiter did not enter QueryFuture::Wait");
    Expect(pending_before_publication, "Pending QueryFuture waiter returned before publication");
    Expect(published, "deferred cancellation did not publish");
    Expect(
        woke_before_notification && waiter_status.load(std::memory_order_acquire) == QueryStatus::Error,
        "Publish did not wake a pre-blocked waiter before callback notification"
    );
    Expect(callbacks_before_notification == 0, "Publish released a callback that was intentionally deferred");
    Expect(
        callback_count.load(std::memory_order_relaxed) == 1, "deferred callback was not released exactly once"
    );

    auto cleanup = list.DrainOrdinaryCallbacksForRejection();
    for (auto& callback : cleanup) {
        callback();
    }
}

void CallbacksMayReleaseTheirLastQueryHandles() {
    CommandList terminal_list(EQueueType::Graphics);
    QueryToken  terminal_token = terminal_list.BeginTimestampQuery("SynchronousSelfRelease");
    terminal_list.EndTimestampQuery(terminal_token);
    CmdSubmit   terminal_submit = terminal_list.FinishRecording();
    QueryFuture terminal_future = terminal_token.GetFuture();
    Expect(
        QueryBackendAccess::ResolveTimestamp(terminal_token, TestTimestampResult()),
        "self-release setup did not resolve its query"
    );

    // Leave terminal_future as the only state owner before Then invokes the
    // already-terminal callback synchronously.
    terminal_submit.cmds.clear();
    terminal_submit.callbacks.clear();
    terminal_submit.query_tokens.clear();
    terminal_token = {};

    std::atomic<int> terminal_callback_count{0};
    std::atomic_bool result_survived_synchronous_release{false};
    terminal_future.Then([&](const QueryResult& _result) {
        terminal_future = {};
        result_survived_synchronous_release.store(
            _result.status == QueryStatus::Ready && _result.name == "SynchronousSelfRelease",
            std::memory_order_release
        );
        terminal_callback_count.fetch_add(1, std::memory_order_relaxed);
    });
    Expect(
        !terminal_future.Valid() && result_survived_synchronous_release.load(std::memory_order_acquire) &&
            terminal_callback_count.load(std::memory_order_relaxed) == 1,
        "synchronous Then callback could not release its last QueryFuture safely"
    );

    CommandList notify_list(EQueueType::Graphics);
    QueryToken  notify_token = notify_list.BeginTimestampQuery("NotifySelfRelease");
    notify_list.EndTimestampQuery(notify_token);
    CmdSubmit   notify_submit = notify_list.FinishRecording();
    QueryFuture notify_future = notify_token.GetFuture();

    std::atomic<int> notify_callback_count{0};
    std::atomic_bool first_result_survived_release{false};
    std::atomic_bool second_callback_observed_ready{false};
    notify_future.Then([&](const QueryResult& _result) {
        notify_future = {};
        notify_token  = {};
        first_result_survived_release.store(
            _result.status == QueryStatus::Ready && _result.name == "NotifySelfRelease",
            std::memory_order_release
        );
        notify_callback_count.fetch_add(1, std::memory_order_relaxed);
    });
    notify_future.Then([&](const QueryResult& _result) {
        second_callback_observed_ready.store(_result.status == QueryStatus::Ready, std::memory_order_release);
        notify_callback_count.fetch_add(1, std::memory_order_relaxed);
    });

    // Remove every packet-held token. NotifyTerminal's local strong state must
    // carry the result and remaining callbacks after the first callback drops
    // the last public handles.
    notify_submit.cmds.clear();
    notify_submit.callbacks.clear();
    notify_submit.query_tokens.clear();
    const QueryPublishBatch batch = QueryBackendAccess::BeginPublishBatch();
    Expect(
        QueryBackendAccess::PublishTimestamp(notify_token, TestTimestampResult(), batch),
        "multi-callback self-release query was not published"
    );
    QueryBackendAccess::NotifyTerminal(notify_token, batch);

    Expect(
        !notify_future.Valid() && !notify_token.Valid() &&
            first_result_survived_release.load(std::memory_order_acquire) &&
            second_callback_observed_ready.load(std::memory_order_acquire) &&
            notify_callback_count.load(std::memory_order_relaxed) == 2,
        "self-release invalidated the result or skipped a later callback"
    );
}

void PairingIsSameListSameKindAndStrictLifo() {
    CommandList first(EQueueType::Compute);
    QueryToken  outer = first.BeginTimestampQuery("Outer");
    QueryToken  inner = first.BeginTimestampQuery("Inner");

    ExpectThrows<std::logic_error>(
        [&] {
            first.EndTimestampQuery(outer);
        },
        "out-of-order query end was accepted"
    );
    first.EndTimestampQuery(inner);
    first.EndTimestampQuery(outer);
    CmdSubmit nested = first.FinishRecording();
    Expect(nested.cmds.size() == 4, "nested query pair emitted the wrong command count");
    Expect(QueryAt(nested, 0).IsBegin(), "outer query did not begin first");
    Expect(QueryAt(nested, 1).IsBegin(), "inner query did not begin second");
    Expect(QueryAt(nested, 2).IsEnd(), "inner query did not end first");
    Expect(QueryAt(nested, 3).IsEnd(), "outer query did not end last");
    Expect(
        QueryAt(nested, 0).Token().Id() == QueryAt(nested, 3).Token().Id() &&
            QueryAt(nested, 1).Token().Id() == QueryAt(nested, 2).Token().Id(),
        "nested query command identities were not paired"
    );
    Expect(
        QueryAt(nested, 0).GetQueueType() == EQueueType::Compute, "query command lost its recording queue"
    );

    CommandList owner(EQueueType::Graphics);
    CommandList foreign(EQueueType::Graphics);
    QueryToken  owned = owner.BeginTimestampQuery("Owned");
    ExpectThrows<std::invalid_argument>(
        [&] {
            foreign.EndTimestampQuery(owned);
        },
        "a different CommandList accepted the token"
    );
    owner.EndTimestampQuery(owned);
    CmdSubmit owner_submit = owner.FinishRecording();

    QueryToken foreign_token = foreign.BeginTimestampQuery("Foreign");
    foreign.EndTimestampQuery(foreign_token);
    CmdSubmit foreign_submit = foreign.FinishRecording();

    ExpectThrows<std::invalid_argument>(
        [&] {
            CommandList invalid_owner;
            invalid_owner.EndTimestampQuery(QueryToken{});
        },
        "an invalid token was accepted"
    );

    // Keep these test-only packets from reporting abandonment during teardown.
    QueryBackendAccess::ResolveErrorIfPending(outer, "test retired");
    QueryBackendAccess::ResolveErrorIfPending(inner, "test retired");
    QueryBackendAccess::ResolveErrorIfPending(owned, "test retired");
    QueryBackendAccess::ResolveErrorIfPending(foreign_token, "test retired");
}

void InvalidSubmissionRejectionAndDestructionAreTerminal() {
    QueryFuture unclosed_future{};
    {
        CommandList unclosed(EQueueType::Graphics);
        QueryToken  token = unclosed.BeginTimestampQuery("UnclosedSubmit");
        unclosed_future   = token.GetFuture();
        ExpectThrows<std::logic_error>(
            [&] {
                [[maybe_unused]] CmdSubmit rejected = unclosed.FinishRecording();
            },
            "Submit accepted an unclosed timestamp query"
        );
        Expect(unclosed.IsEmpty(), "invalid Submit retained a partial query stream");
    }
    QueryResult unclosed_result = unclosed_future.Get();
    Expect(
        unclosed_result.status == QueryStatus::Error && !unclosed_result.error_reason.empty(),
        "invalid Submit did not terminalize its query"
    );

    QueryFuture unclosed_occlusion_future{};
    {
        CommandList unclosed(EQueueType::Graphics);
        QueryToken token =
            unclosed.BeginOcclusionQuery("UnclosedOcclusionSubmit");
        unclosed_occlusion_future = token.GetFuture();
        ExpectThrows<std::logic_error>(
            [&] {
                [[maybe_unused]] CmdSubmit rejected = unclosed.FinishRecording();
            },
            "Submit accepted an unclosed occlusion query"
        );
        Expect(
            unclosed.IsEmpty(),
            "invalid Submit retained a partial occlusion query stream"
        );
    }
    const QueryResult unclosed_occlusion_result =
        unclosed_occlusion_future.Get();
    Expect(
        unclosed_occlusion_result.status == QueryStatus::Error &&
            unclosed_occlusion_result.kind == QueryKind::Occlusion &&
            !unclosed_occlusion_result.error_reason.empty(),
        "invalid Submit did not terminalize its occlusion query"
    );

    QueryFuture drained_future{};
    {
        CommandList rejected(EQueueType::Graphics);
        QueryToken  token = rejected.BeginTimestampQuery("Rejected");
        rejected.EndTimestampQuery(token);
        drained_future = token.GetFuture();
        auto callbacks = rejected.DrainOrdinaryCallbacksForRejection();
        Expect(drained_future.Status() == QueryStatus::Error, "rejection drain left a closed query Pending");
        for (auto& callback : callbacks) {
            callback();
        }
        Expect(rejected.IsEmpty(), "rejection drain retained query state");
    }

    QueryFuture list_destruction_future{};
    {
        CommandList abandoned(EQueueType::Graphics);
        QueryToken  token = abandoned.BeginTimestampQuery("AbandonedList");
        abandoned.EndTimestampQuery(token);
        list_destruction_future = token.GetFuture();
    }
    Expect(
        list_destruction_future.Get().status == QueryStatus::Error,
        "CommandList destruction left a query Pending"
    );

    QueryFuture submit_destruction_future{};
    {
        CommandList list(EQueueType::Graphics);
        QueryToken  token = list.BeginTimestampQuery("AbandonedSubmit");
        list.EndTimestampQuery(token);
        submit_destruction_future                   = token.GetFuture();
        [[maybe_unused]] CmdSubmit abandoned_submit = list.FinishRecording();
    }
    Expect(
        submit_destruction_future.Get().status == QueryStatus::Error,
        "CmdSubmit destruction left a query Pending"
    );

    CommandList copy(EQueueType::Copy);
    QueryToken  copy_token = copy.BeginTimestampQuery("CopyTimestamp");
    QueryFuture copy_future = copy_token.GetFuture();
    Expect(
        copy_future.Status() == QueryStatus::Pending,
        "Copy queue timestamp query was rejected before backend capability resolution"
    );
    copy.EndTimestampQuery(copy_token);
    CmdSubmit copy_submit = copy.FinishRecording();
    Expect(
        copy_submit.cmds.size() == 2 &&
            copy_submit.query_tokens.size() == 1 &&
            QueryAt(copy_submit, 0).Op() == QueryCmd::EOp::BeginTimestamp &&
            QueryAt(copy_submit, 1).Op() == QueryCmd::EOp::EndTimestamp &&
            QueryAt(copy_submit, 0).IsTimestamp() &&
            QueryAt(copy_submit, 1).IsTimestamp() &&
            QueryAt(copy_submit, 0).GetQueueType() == EQueueType::Copy &&
            QueryAt(copy_submit, 1).GetQueueType() == EQueueType::Copy &&
            QueryAt(copy_submit, 0).Token().Id() == copy_token.Id() &&
            QueryAt(copy_submit, 1).Token().Id() == copy_token.Id(),
        "Copy timestamp query did not preserve its backend-resolved command pair"
    );

    std::atomic<int> copy_callback_count{0};
    copy_future.Then([&](const QueryResult& _result) {
        Expect(
            _result.status == QueryStatus::Error,
            "Copy timestamp rejection cleanup produced the wrong terminal state"
        );
        copy_callback_count.fetch_add(1, std::memory_order_relaxed);
    });
    copy_submit.RejectPendingQueries("Copy contract cleanup");
    copy_submit.RejectPendingQueries("duplicate Copy contract cleanup");
    Expect(
        copy_future.Get().status == QueryStatus::Error &&
            copy_callback_count.load(std::memory_order_relaxed) == 1,
        "Copy timestamp rejection cleanup did not notify exactly once"
    );
}

void SignalRejectionPrecedesQueryCallbacksAndPreservesReentrantState() {
    QueryFenceProbe  list_destruction_fence{};
    std::atomic<int> list_destruction_callback_count{0};
    std::atomic_bool list_destruction_observed_signal{false};
    {
        CommandList list(EQueueType::Graphics);
        list.Signal(&list_destruction_fence, 11);
        QueryToken token = list.BeginTimestampQuery("ListDestructionOrder");
        list.EndTimestampQuery(token);
        token.Then([&](const QueryResult& _result) {
            list_destruction_observed_signal.store(
                _result.status == QueryStatus::Error && list_destruction_fence.IsRejected(11),
                std::memory_order_release
            );
            list_destruction_callback_count.fetch_add(1, std::memory_order_relaxed);
        });
    }
    Expect(
        list_destruction_observed_signal.load(std::memory_order_acquire) &&
            list_destruction_callback_count.load(std::memory_order_relaxed) == 1,
        "CommandList destruction notified Query before rejecting its signal"
    );

    QueryFenceProbe  submit_destruction_fence{};
    std::atomic<int> submit_destruction_callback_count{0};
    std::atomic_bool submit_destruction_observed_signal{false};
    {
        CommandList list(EQueueType::Graphics);
        list.Signal(&submit_destruction_fence, 12);
        QueryToken token = list.BeginTimestampQuery("SubmitDestructionOrder");
        list.EndTimestampQuery(token);
        token.Then([&](const QueryResult& _result) {
            submit_destruction_observed_signal.store(
                _result.status == QueryStatus::Error && submit_destruction_fence.IsRejected(12),
                std::memory_order_release
            );
            submit_destruction_callback_count.fetch_add(1, std::memory_order_relaxed);
        });
        [[maybe_unused]] CmdSubmit submit = list.FinishRecording();
    }
    Expect(
        submit_destruction_observed_signal.load(std::memory_order_acquire) &&
            submit_destruction_callback_count.load(std::memory_order_relaxed) == 1,
        "CmdSubmit destruction notified Query before rejecting its signal"
    );

    QueryFenceProbe  replaced_submit_fence{};
    QueryFenceProbe  incoming_submit_fence{};
    QueryFenceProbe  reentrant_submit_fence{};
    std::atomic<int> submit_move_callback_count{0};
    std::atomic_bool submit_move_observed_signal{false};
    CommandList      old_submit_list(EQueueType::Graphics);
    old_submit_list.Signal(&replaced_submit_fence, 21);
    QueryToken replaced_submit_token = old_submit_list.BeginTimestampQuery("ReplacedSubmit");
    old_submit_list.EndTimestampQuery(replaced_submit_token);
    CmdSubmit destination_submit = old_submit_list.FinishRecording();
    replaced_submit_token.Then([&](const QueryResult& _result) {
        submit_move_observed_signal.store(
            _result.status == QueryStatus::Error && replaced_submit_fence.IsRejected(21),
            std::memory_order_release
        );
        destination_submit.Signal(&reentrant_submit_fence, 23);
        submit_move_callback_count.fetch_add(1, std::memory_order_relaxed);
    });

    CommandList incoming_submit_list(EQueueType::Graphics);
    incoming_submit_list.Signal(&incoming_submit_fence, 22);
    CmdSubmit incoming_submit = incoming_submit_list.FinishRecording();
    destination_submit        = std::move(incoming_submit);
    Expect(
        submit_move_observed_signal.load(std::memory_order_acquire) &&
            submit_move_callback_count.load(std::memory_order_relaxed) == 1,
        "CmdSubmit move assignment notified Query before rejecting its signal"
    );
    Expect(
        destination_submit.signal_events.size() == 2, "CmdSubmit move assignment overwrote a reentrant signal"
    );
    destination_submit.RejectPendingSignals();
    Expect(
        incoming_submit_fence.IsRejected(22) && reentrant_submit_fence.IsRejected(23),
        "CmdSubmit move assignment did not preserve both installed signals"
    );

    QueryFenceProbe  replaced_list_fence{};
    QueryFenceProbe  incoming_list_fence{};
    QueryFenceProbe  reentrant_list_fence{};
    std::atomic<int> list_move_callback_count{0};
    std::atomic_bool list_move_observed_signal{false};
    std::atomic_bool list_move_recorded_reentrant_query{false};
    QueryFuture      reentrant_move_future{};
    CommandList      destination_list(EQueueType::Graphics);
    destination_list.Signal(&replaced_list_fence, 31);
    QueryToken replaced_list_token = destination_list.BeginTimestampQuery("ReplacedList");
    destination_list.EndTimestampQuery(replaced_list_token);
    replaced_list_token.Then([&](const QueryResult& _result) {
        list_move_observed_signal.store(
            _result.status == QueryStatus::Error && replaced_list_fence.IsRejected(31),
            std::memory_order_release
        );
        destination_list.Signal(&reentrant_list_fence, 33);
        QueryToken reentrant = destination_list.BeginTimestampQuery("ReentrantMoveQuery");
        destination_list.EndTimestampQuery(reentrant);
        reentrant_move_future = reentrant.GetFuture();
        list_move_recorded_reentrant_query.store(true, std::memory_order_release);
        list_move_callback_count.fetch_add(1, std::memory_order_relaxed);
    });

    CommandList incoming_list(EQueueType::Graphics);
    incoming_list.Signal(&incoming_list_fence, 32);
    destination_list = std::move(incoming_list);
    Expect(
        list_move_observed_signal.load(std::memory_order_acquire) &&
            list_move_recorded_reentrant_query.load(std::memory_order_acquire) &&
            list_move_callback_count.load(std::memory_order_relaxed) == 1,
        "CommandList move assignment lost ordering or reentrant recording"
    );
    {
        CmdSubmit preserved = destination_list.FinishRecording();
        Expect(
            preserved.signal_events.size() == 2 && preserved.query_tokens.size() == 1,
            "CommandList move assignment overwrote reentrant Query/signal state"
        );
        preserved.RejectPendingSignals();
        preserved.RejectPendingQueries("test cleanup");
    }
    Expect(
        incoming_list_fence.IsRejected(32) && reentrant_list_fence.IsRejected(33) &&
            reentrant_move_future.Get().status == QueryStatus::Error,
        "CommandList move assignment did not retain its reentrant generation"
    );

    QueryFenceProbe  drained_list_fence{};
    QueryFenceProbe  reentrant_drain_fence{};
    std::atomic<int> drain_callback_count{0};
    std::atomic_bool drain_observed_signal{false};
    std::atomic_bool drain_recorded_reentrant_query{false};
    QueryFuture      reentrant_drain_future{};
    CommandList      drained_list(EQueueType::Graphics);
    drained_list.Signal(&drained_list_fence, 41);
    QueryToken drained_token = drained_list.BeginTimestampQuery("DrainedList");
    drained_list.EndTimestampQuery(drained_token);
    drained_token.Then([&](const QueryResult& _result) {
        drain_observed_signal.store(
            _result.status == QueryStatus::Error && drained_list_fence.IsRejected(41),
            std::memory_order_release
        );
        drained_list.Signal(&reentrant_drain_fence, 42);
        QueryToken reentrant = drained_list.BeginTimestampQuery("ReentrantDrainQuery");
        drained_list.EndTimestampQuery(reentrant);
        reentrant_drain_future = reentrant.GetFuture();
        drain_recorded_reentrant_query.store(true, std::memory_order_release);
        drain_callback_count.fetch_add(1, std::memory_order_relaxed);
    });

    auto cleanup = drained_list.DrainOrdinaryCallbacksForRejection();
    for (auto& callback : cleanup) {
        callback();
    }
    Expect(
        drain_observed_signal.load(std::memory_order_acquire) &&
            drain_recorded_reentrant_query.load(std::memory_order_acquire) &&
            drain_callback_count.load(std::memory_order_relaxed) == 1,
        "rejection drain lost signal ordering or reentrant recording"
    );
    {
        CmdSubmit preserved = drained_list.FinishRecording();
        Expect(
            preserved.signal_events.size() == 1 && preserved.query_tokens.size() == 1,
            "rejection drain cleared its reentrant Query/signal generation"
        );
        preserved.RejectPendingSignals();
        preserved.RejectPendingQueries("test cleanup");
    }
    Expect(
        reentrant_drain_fence.IsRejected(42) && reentrant_drain_future.Get().status == QueryStatus::Error,
        "rejection drain did not retain its reentrant generation"
    );
}

void MoveAndSubmitRetainIdentityAndLifetime() {
    QueryFuture moved_future{};
    CmdSubmit   moved_submit = CommandList(EQueueType::Graphics).FinishRecording();
    {
        CommandList source(EQueueType::Graphics);
        QueryToken  token = source.BeginTimestampQuery("MovedList");
        moved_future      = token.GetFuture();

        CommandList destination(std::move(source));
        destination.EndTimestampQuery(token);
        ExpectThrows<std::invalid_argument>(
            [&] {
                source.EndTimestampQuery(token);
            },
            "moved-from CommandList retained query ownership"
        );

        CmdSubmit sealed = destination.FinishRecording();
        Expect(sealed.query_tokens.size() == 1, "Submit lost its strong QueryToken owner");
        moved_submit = std::move(sealed);
        Expect(
            moved_submit.query_tokens.size() == 1 && sealed.query_tokens.empty(),
            "CmdSubmit move duplicated or dropped query ownership"
        );
    }
    Expect(
        moved_future.Status() == QueryStatus::Pending,
        "CommandList/token destruction outlived the moved CmdSubmit owner"
    );
    Expect(
        QueryBackendAccess::ResolveTimestamp(moved_submit.query_tokens.front(), TestTimestampResult()),
        "moved CmdSubmit token could not be resolved"
    );
    for (auto& callback : moved_submit.callbacks) {
        callback();
    }
    moved_submit.callbacks.clear();
    moved_submit.query_tokens.clear();
    Expect(moved_future.Get().status == QueryStatus::Ready, "moved query did not retain the Ready result");

    QueryFuture moved_occlusion_future{};
    {
        CommandList source(EQueueType::Graphics);
        QueryToken token =
            source.BeginOcclusionQuery("MovedOcclusionList");
        moved_occlusion_future = token.GetFuture();

        CommandList destination(std::move(source));
        destination.EndOcclusionQuery(token);
        ExpectThrows<std::invalid_argument>(
            [&] {
                source.EndOcclusionQuery(token);
            },
            "moved-from CommandList retained occlusion query ownership"
        );

        CmdSubmit submit = destination.FinishRecording();
        Expect(
            submit.query_tokens.size() == 1 &&
                QueryAt(submit, 0).Op() ==
                    QueryCmd::EOp::BeginOcclusion &&
                QueryAt(submit, 1).Op() ==
                    QueryCmd::EOp::EndOcclusion,
            "CommandList move lost its occlusion query stream"
        );
        Expect(
            QueryBackendAccess::ResolveOcclusion(
                submit.query_tokens.front(),
                TestOcclusionResult(123, true)
            ),
            "moved occlusion query could not be resolved"
        );
    }
    const QueryResult moved_occlusion_result =
        moved_occlusion_future.Get();
    const auto* moved_occlusion_payload =
        std::get_if<OcclusionQueryResult>(
            &moved_occlusion_result.payload
        );
    Expect(
        moved_occlusion_result.status == QueryStatus::Ready &&
            moved_occlusion_payload != nullptr &&
            moved_occlusion_payload->sample_count == 123,
        "moved occlusion query did not retain its Ready payload"
    );

    QueryFuture overwritten_future{};
    CmdSubmit   destination = CommandList(EQueueType::Graphics).FinishRecording();
    {
        CommandList list(EQueueType::Graphics);
        QueryToken  token = list.BeginTimestampQuery("OverwrittenSubmit");
        list.EndTimestampQuery(token);
        overwritten_future = token.GetFuture();
        destination        = list.FinishRecording();
    }
    destination = CommandList(EQueueType::Graphics).FinishRecording();
    Expect(
        overwritten_future.Get().status == QueryStatus::Error,
        "CmdSubmit move assignment left replaced query ownership Pending"
    );
}

void CancellationViewIsStableAndGenerationScoped() {
    CommandList sealed_list(EQueueType::Graphics);
    QueryCancellationView sealed_view =
        sealed_list.GetQueryCancellationView();
    QueryToken sealed_token =
        sealed_list.BeginTimestampQuery("SealedGenerationTimestamp");
    sealed_list.EndTimestampQuery(sealed_token);
    QueryFuture sealed_future = sealed_token.GetFuture();
    CmdSubmit sealed_submit = sealed_list.FinishRecording();
    Expect(
        !sealed_view.Cancel("late stale-view cancellation"),
        "a stale cancellation view mutated a submitted generation"
    );
    Expect(
        sealed_future.Status() == QueryStatus::Pending,
        "stale cancellation changed the submitted query result"
    );
    Expect(
        QueryBackendAccess::ResolveTimestamp(
            sealed_submit.query_tokens.front(), TestTimestampResult()
        ),
        "submitted generation could not resolve after stale cancellation lost"
    );
    Expect(
        sealed_future.Get().status == QueryStatus::Ready,
        "submitted generation lost its Ready result after stale cancellation"
    );

    CommandList           list(EQueueType::Graphics);
    QueryCancellationView first_generation = list.GetQueryCancellationView();
    Expect(first_generation.Valid(), "CommandList exposed an invalid cancellation view");

    QueryToken existing = list.BeginTimestampQuery("BeforeCancel");
    list.EndTimestampQuery(existing);
    QueryToken existing_occlusion =
        list.BeginOcclusionQuery("OcclusionBeforeCancel");
    list.EndOcclusionQuery(existing_occlusion);
    Expect(
        first_generation.Cancel("recording source shutdown"),
        "first cancellation did not win the generation transition"
    );
    Expect(!first_generation.Cancel("duplicate shutdown"), "cancellation domain was not one-shot");
    Expect(
        existing.GetFuture().Get().status == QueryStatus::Error &&
            existing_occlusion.GetFuture().Get().status ==
                QueryStatus::Error,
        "cancellation did not terminate every existing query kind"
    );

    QueryToken late = list.BeginTimestampQuery("AfterCancel");
    Expect(
        late.GetFuture().Status() == QueryStatus::Error,
        "registration after cancellation did not fail immediately"
    );
    list.EndTimestampQuery(late);
    CmdSubmit cancelled_submit = list.FinishRecording();

    QueryCancellationView second_generation = list.GetQueryCancellationView();
    Expect(
        second_generation.Valid() && !second_generation.IsCancelled(),
        "Submit did not create an independent cancellation generation"
    );
    Expect(first_generation.IsCancelled(), "old cancellation view changed identity after Submit");

    QueryToken next = list.BeginTimestampQuery("NextGeneration");
    list.EndTimestampQuery(next);
    Expect(
        next.GetFuture().Status() == QueryStatus::Pending, "old cancellation leaked into the next generation"
    );
    Expect(
        second_generation.Cancel("next generation shutdown"),
        "new cancellation view could not cancel its own generation"
    );
    Expect(
        next.GetFuture().Get().status == QueryStatus::Error,
        "new generation cancellation left its token Pending"
    );
}

} // namespace

int main() {
    static_assert(std::is_copy_constructible_v<QueryFuture>);
    static_assert(std::is_copy_constructible_v<QueryToken>);
    static_assert(std::is_nothrow_copy_constructible_v<QueryToken>);
    static_assert(!std::is_copy_constructible_v<QueryCancellationDomain>);
    static_assert(std::is_copy_constructible_v<QueryCancellationView>);

    try {
        OcclusionPayloadAndBatchResolutionAreTyped();
        OcclusionQueueCapabilityAndCommandOpsAreExplicit();
        MixedQueryNestingIsStrictAndOcclusionIsNotRecursive();
        FutureIsThreadSafeOneShotAndContainsCallbackExceptions();
        RhiOwnersCannotWaitForPendingQueries();
        ReadyAndErrorResolutionRaceHasOneWinner();
        ReadyBatchPublishesEveryPeerBeforeNotification();
        BulkErrorPathsPublishEveryPeerBeforeNotification();
        LosingBatchCannotStealNotificationOwnership();
        PublishWakesWaitersBeforeDeferredCallbackNotification();
        CallbacksMayReleaseTheirLastQueryHandles();
        PairingIsSameListSameKindAndStrictLifo();
        InvalidSubmissionRejectionAndDestructionAreTerminal();
        SignalRejectionPrecedesQueryCallbacksAndPreservesReentrantState();
        MoveAndSubmitRetainIdentityAndLifetime();
        CancellationViewIsStableAndGenerationScoped();
    } catch (const std::exception& exception) {
        std::cerr << "RHIQueryContract: " << exception.what() << '\n';
        return 1;
    }

    std::cout << "RHIQueryContract: all checks passed\n";
    return 0;
}
