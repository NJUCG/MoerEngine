#pragma once

#include "misc/Types.h"
#include "rhi/RHICmdSubmit.h"
#include "rhi/RHIPresentReceipt.h"

#include <optional>
#include <utility>

namespace Moer::Render {

enum class ERHIExecSubmitFlags : uint8 {
    None     = 0,
    FlushGPU = 1 << 0,
};

constexpr bool HasRHIExecSubmitFlag(ERHIExecSubmitFlags flags, ERHIExecSubmitFlags flag) noexcept {
    return (static_cast<uint8>(flags) & static_cast<uint8>(flag)) != 0;
}

enum class ERHISyncDepth : uint8 {
    RHI     = 0,
    Present = 1,
};

struct RHIPresentRequest {
    SwapchainRef      swapchain{};
    TextureRef        source_texture{};
    TextureView       source{};
    PresentReceiptRef receipt{};

    RHIPresentRequest()                                    = default;
    RHIPresentRequest(const RHIPresentRequest&)            = default;
    RHIPresentRequest& operator=(const RHIPresentRequest&) = default;

    RHIPresentRequest(RHIPresentRequest&& other) noexcept : source(other.source) {
        swapchain.Swap(other.swapchain);
        source_texture.Swap(other.source_texture);
        receipt.swap(other.receipt);
        other.source = {};
    }

    RHIPresentRequest& operator=(RHIPresentRequest&& other) noexcept {
        if (this == &other) {
            return *this;
        }
        swapchain.Swap(other.swapchain);
        source_texture.Swap(other.source_texture);
        receipt.swap(other.receipt);
        std::swap(source, other.source);
        return *this;
    }

    RHIPresentRequest(SwapchainRef _swapchain, TextureView _source, PresentReceiptRef _receipt = {}) :
        swapchain(std::move(_swapchain)),
        source_texture(_source.texture),
        source(_source),
        receipt(std::move(_receipt)) {}
};

// One ordered list of single-queue submits, optionally followed by Present.
struct RHISubmissionBatch {
    uint64                           sequence{0};
    Array<CmdSubmit>      submits{};
    std::optional<RHIPresentRequest> present{};

    RHISubmissionBatch()                                         = default;
    RHISubmissionBatch(RHISubmissionBatch&&) noexcept            = default;
    RHISubmissionBatch& operator=(RHISubmissionBatch&&) noexcept = default;
    RHISubmissionBatch(const RHISubmissionBatch&)                = delete;
    RHISubmissionBatch& operator=(const RHISubmissionBatch&)     = delete;
};

class RHIBackendExecutor {
public:
    virtual ~RHIBackendExecutor() = default;

    // RHIExecutor serializes Enqueue/Flush publication order. Sync may run
    // concurrently after its preceding batches have been published, so each
    // backend must safely linearize Sync against later Enqueue/Flush calls.

    // Normal return transfers responsibility for all further processing,
    // including rejection, to the backend; it does not imply GPU acceptance.
    // If Enqueue throws, only the unconsumed suffix remains in _batch for the
    // caller to reject. The backend remains responsible for the consumed prefix.
    virtual void Enqueue(RHISubmissionBatch&& batch) = 0;

    // Blocking host boundary for preceding backend work at the requested depth.
    // Return only after the boundary completes, including CPU retirement;
    // rejected submissions may still satisfy it. Throw if Sync itself cannot
    // complete. Failure does not imply resources are safe to release.
    virtual void Sync(ERHISyncDepth depth = ERHISyncDepth::RHI) = 0;

    // Non-blocking request for progress; does not guarantee native GPU
    // submission or completion.
    virtual void Flush() = 0;

    // Publish non-blocking cancellation before RHIExecutor waits for
    // concurrent Sync callers. Backends without cancellable host waits may
    // keep the default no-op implementation.
    virtual void BeginShutdown() noexcept {}
    virtual void ShutDown() = 0;
};

} // namespace Moer::Render
