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

    virtual void      Wait(WaitEvent _event)         = 0;
    virtual WaitEvent Execute(CmdSubmit&& _submit)   = 0;
    // Present the contents of _target through the backend-owned swapchain.
    // The backend handles drawable acquisition, transfer, and native present.
    virtual void Present(
        SwapchainRef      _swapchain,
        TextureView       _target,
        PresentReceiptRef _receipt = {}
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

    virtual WaitEvent Execute(CmdSubmit&& _submit) = 0;

    virtual void CopyFrom(BufferView _src, BufferView _dst)        = 0;
    virtual void CopyFrom(TextureView _src, TextureView _dst)      = 0;
    virtual void CopyFrom(TextureView _src, BufferView _dst)       = 0;
    virtual void CopyFrom(BufferView _src, TextureView _dst)       = 0;
    virtual void CopyFrom(std::span<byte> _data, BufferView _dst)  = 0;
    virtual void CopyFrom(std::span<byte> _data, TextureView _dst) = 0;

    virtual FenceRef GetFenceHandle()       = 0;
    virtual void     Sync(uint64 _timeline) = 0;

    CopyQueue& operator=(CopyQueue& other)  = delete;
    CopyQueue(const CopyQueue& other)       = delete;
    CopyQueue& operator=(CopyQueue&& other) = delete;
    CopyQueue(CopyQueue&& other)            = delete;
};

} // namespace Moer::Render

#endif // MOER_RHI_COMMAND_QUEUE_H
