#ifndef MOER_ENGINE_RHI_COMPLETION_H
#define MOER_ENGINE_RHI_COMPLETION_H

#include "RenderAPI.h"
#include "misc/STL.h"

#include "misc/Types.h"
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace Moer::Render {

enum class GpuCompletionStatus : uint8 {
    Pending = 0,
    Ready   = 1,
    Error   = 2,
};

struct GpuCompletionResult {
    GpuCompletionStatus status{GpuCompletionStatus::Pending};
    uint64              completion_id{0};
    std::string         name{};
    std::string         error_reason{};
};

class GpuCompletionToken;

// Copyable host observation handle for one logical GPU submission. It does
// not expose a backend fence: native synchronization remains owned by the
// Submission/Completion pipeline. Pending transitions to Ready or Error once.
// A terminal status is an observation result, not a recording-ownership
// handoff. Opaque shutdown may publish Error while a producer or commit gate
// is still Pending; only all ownership gates becoming terminal permits its
// CommandList to be inspected.
class RENDER_API GpuCompletionFuture {
    struct SharedState;

public:
    using Callback = std::function<void(const GpuCompletionResult&)>;

    GpuCompletionFuture() = default;

    [[nodiscard]] bool Valid() const noexcept;
    [[nodiscard]] bool IsReady() const noexcept;
    [[nodiscard]] GpuCompletionStatus Status() const noexcept;

    // Blocking on a pending future from an RHI owner thread would deadlock
    // its own producer, so Wait/WaitFor/Get throw std::logic_error there.
    // Terminal results remain readable from every thread.
    void Wait() const;
    [[nodiscard]] bool WaitFor(std::chrono::nanoseconds timeout) const;

    template<typename Rep, typename Period>
    [[nodiscard]] bool WaitFor(
        std::chrono::duration<Rep, Period> timeout
    ) const {
        return WaitFor(
            std::chrono::duration_cast<std::chrono::nanoseconds>(timeout)
        );
    }

    [[nodiscard]] GpuCompletionResult Get() const;
    [[nodiscard]] std::optional<GpuCompletionResult> TryGet() const;

    // A registered callback runs exactly once. Exceptions from user code are
    // contained by the resolving Completion/rejection owner.
    void Then(Callback callback) const;

private:
    explicit GpuCompletionFuture(
        std::shared_ptr<SharedState> state
    ) noexcept;

    static GpuCompletionFuture Create(
        uint64           completion_id,
        std::string_view name
    );

    bool PublishReady(uint64 notification_owner) const noexcept;
    bool PublishError(
        std::string_view reason,
        uint64           notification_owner
    ) const noexcept;
    void NotifyTerminal(uint64 notification_owner) const noexcept;

    std::shared_ptr<SharedState> state_{};

    friend class GpuCompletionToken;
};

// Strong identity retained by CommandList, CmdSubmit and the native
// Completion packet. Mutation is restricted to GpuCompletionBackendAccess.
class RENDER_API GpuCompletionToken {
public:
    GpuCompletionToken() = default;

    [[nodiscard]] bool Valid() const noexcept;
    [[nodiscard]] bool IsReady() const noexcept;
    [[nodiscard]] uint64              Id() const noexcept;
    [[nodiscard]] const std::string& Name() const noexcept;
    [[nodiscard]] GpuCompletionFuture GetFuture() const noexcept;

    void Then(GpuCompletionFuture::Callback callback) const;

private:
    GpuCompletionToken(
        uint64           id,
        std::string_view name
    );

    bool PublishReady(uint64 notification_owner) const noexcept;
    bool PublishErrorIfPending(
        std::string_view reason,
        uint64           notification_owner
    ) const noexcept;
    void NotifyTerminal(uint64 notification_owner) const noexcept;

    uint64                             id_{0};
    std::shared_ptr<const std::string> name_{};
    GpuCompletionFuture              future_{};

    friend class CommandList;
    friend class GpuCompletionBackendAccess;
};

// Opaque ticket separating terminal-state publication from callback release.
// The transaction that first publishes a result owns its callback release.
// Publication and notification remain separate across completion and cancellation.
class RENDER_API GpuCompletionPublishBatch {
public:
    GpuCompletionPublishBatch() = default;

    [[nodiscard]] bool Valid() const noexcept {
        return notification_owner_ != 0;
    }

private:
    explicit GpuCompletionPublishBatch(
        uint64 notification_owner
    ) noexcept :
        notification_owner_(notification_owner) {}

    uint64 notification_owner_{0};

    friend class GpuCompletionBackendAccess;
    friend class GpuCompletionCancellationDomain;
    friend class GpuCompletionCancellationView;
};

class RENDER_API GpuCompletionBackendAccess final {
public:
    [[nodiscard]] static GpuCompletionPublishBatch
    BeginPublishBatch() noexcept;

    static bool ResolveReady(const GpuCompletionToken& token) noexcept;
    static bool ResolveErrorIfPending(
        const GpuCompletionToken& token,
        std::string_view          reason
    ) noexcept;

    static bool PublishReady(
        const GpuCompletionToken& token,
        GpuCompletionPublishBatch batch
    ) noexcept;
    static bool PublishErrorIfPending(
        const GpuCompletionToken& token,
        std::string_view          reason,
        GpuCompletionPublishBatch batch
    ) noexcept;
    static void NotifyTerminal(
        const GpuCompletionToken& token,
        GpuCompletionPublishBatch batch
    ) noexcept;

    static void PublishReady(
        std::span<const GpuCompletionToken> tokens,
        GpuCompletionPublishBatch           batch
    ) noexcept;
    static void PublishErrorsIfPending(
        std::span<const GpuCompletionToken> tokens,
        std::string_view                    reason,
        GpuCompletionPublishBatch           batch
    ) noexcept;
    static void PublishOutcome(
        std::span<const GpuCompletionToken> tokens,
        bool                                gpu_success,
        std::string_view                    failure_reason,
        GpuCompletionPublishBatch           batch
    ) noexcept;
    static void NotifyTerminals(
        std::span<const GpuCompletionToken> tokens,
        GpuCompletionPublishBatch           batch
    ) noexcept;
    static void ResolveErrorsIfPending(
        std::span<const GpuCompletionToken> tokens,
        std::string_view                    reason
    ) noexcept;
};

struct GpuCompletionCancellationState;
class CommandList;

// Thread-safe shutdown view for one mutable CommandList generation. Cancel
// publishes Error immediately so Wait/Get are bounded, while callback release
// stays deferred until the producer reaches a safe ownership boundary. It
// neither completes producer/commit gates nor seals/transfers its CommandList;
// their owners must still stop mutation and Signal()/Fail() those gates.
class RENDER_API GpuCompletionCancellationView {
public:
    GpuCompletionCancellationView() = default;

    [[nodiscard]] bool Valid() const noexcept;
    [[nodiscard]] bool IsCancelled() const noexcept;

    bool Cancel(
        std::string_view reason =
            "GPU completion generation was cancelled"
    ) const noexcept;
    bool PublishCancellation(
        std::string_view          reason,
        GpuCompletionPublishBatch batch
    ) const noexcept;
    void NotifyCancellation(
        GpuCompletionPublishBatch batch
    ) const noexcept;
    void NotifyPublishedCancellation() const noexcept;

private:
    [[nodiscard]] GpuCompletionPublishBatch
    TakePublishedCancellationBatch(
        Array<GpuCompletionToken>& tokens
    ) const noexcept;

    explicit GpuCompletionCancellationView(
        std::shared_ptr<GpuCompletionCancellationState> state
    ) noexcept;

    std::shared_ptr<GpuCompletionCancellationState> state_{};

    friend class GpuCompletionCancellationDomain;
    friend class CommandList;
};

class RENDER_API GpuCompletionCancellationDomain {
public:
    GpuCompletionCancellationDomain();

    GpuCompletionCancellationDomain(
        const GpuCompletionCancellationDomain&
    ) = delete;
    GpuCompletionCancellationDomain& operator=(
        const GpuCompletionCancellationDomain&
    ) = delete;
    GpuCompletionCancellationDomain(
        GpuCompletionCancellationDomain&&
    ) noexcept = default;
    GpuCompletionCancellationDomain& operator=(
        GpuCompletionCancellationDomain&&
    ) noexcept = default;

    [[nodiscard]] GpuCompletionCancellationView GetView() const noexcept;
    [[nodiscard]] bool IsCancelled() const noexcept;
    void Register(const GpuCompletionToken& token) const;

private:
    std::shared_ptr<GpuCompletionCancellationState> state_{};
};

} // namespace Moer::Render

#endif
