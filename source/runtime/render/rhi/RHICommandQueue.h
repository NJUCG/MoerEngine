#ifndef MOER_RHI_COMMAND_QUEUE_H
#define MOER_RHI_COMMAND_QUEUE_H

#include "RenderAPI.h"
#include "rhi/RHIPresentReceipt.h"
#include "rhi/RHIProfileData.h"
#include "rhi/RHIResource.h"

#include <span>

namespace Moer::Render {

struct CmdSubmit;
struct WaitEvent;

class RENDER_API CommandQueue {
public:
    CommandQueue()          = default;
    virtual ~CommandQueue() = default;

    virtual void      Wait(WaitEvent event)         = 0;
    virtual WaitEvent Execute(CmdSubmit&& submit)   = 0;
    // Present the contents of _target through the backend-owned swapchain.
    // The backend handles drawable acquisition, transfer, and native present.
    virtual void Present(
        SwapchainRef      swapchain,
        TextureView       target,
        PresentReceiptRef receipt = {}
    )                                                = 0;
    virtual void        Sync()                       = 0;
    virtual ProfileData GetProfilerEntry()           = 0;

    CommandQueue& operator=(CommandQueue& other)  = delete;
    CommandQueue(const CommandQueue& other)       = delete;
    CommandQueue& operator=(CommandQueue&& other) = delete;
    CommandQueue(CommandQueue&& other)            = delete;
};

class RENDER_API CopyQueue {
public:
    CopyQueue()          = default;
    virtual ~CopyQueue() = default;

    virtual WaitEvent Execute(CmdSubmit&& submit) = 0;

    virtual void CopyFrom(BufferView src, BufferView dst)        = 0;
    virtual void CopyFrom(TextureView src, TextureView dst)      = 0;
    virtual void CopyFrom(TextureView src, BufferView dst)       = 0;
    virtual void CopyFrom(BufferView src, TextureView dst)       = 0;
    virtual void CopyFrom(std::span<byte> data, BufferView dst)  = 0;
    virtual void CopyFrom(std::span<byte> data, TextureView dst) = 0;

    virtual FenceRef GetFenceHandle()       = 0;
    virtual void     Sync(uint64 timeline) = 0;

    CopyQueue& operator=(CopyQueue& other)  = delete;
    CopyQueue(const CopyQueue& other)       = delete;
    CopyQueue& operator=(CopyQueue&& other) = delete;
    CopyQueue(CopyQueue&& other)            = delete;
};

} // namespace Moer::Render

#endif // MOER_RHI_COMMAND_QUEUE_H
