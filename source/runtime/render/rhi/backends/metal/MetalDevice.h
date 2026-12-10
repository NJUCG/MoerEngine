#pragma once

#include "misc/Types.h"
#include "rhi/RHIDeviceImpl.h"
#include "taskgraph/Event.h"

#include <memory>

namespace Moer::Render {

// Metal RHI entry point. Resource, pipeline, queue, and presentation
// implementations live in their respective backend files.
class MetalDevice final : public RenderDevice::Impl {
public:
    MetalDevice();
    ~MetalDevice() override;

    FenceRef CreateFence() override;
    BufferRef             CreateBuffer(std::string_view, uint32, uint32, EBufferUsageFlags, EPixelFormat) override;
    TextureRef CreateTexture(std::string_view, const TextureInfo&) override;
    BindlessArrayRef      CreateBindlessArray(uint32) override;
    RaytracingGeometryRef CreateRaytracingGeometry(const RaytracingGeometryInfo&) override;
    RaytracingSceneRef CreateRaytracingScene() override;
    CommandQueue& GetCommandQueue(EQueueType) override;
    CopyQueue& GetCopyQueue() override;
    RHIQueueTopology GetQueueTopology() const override;
    SwapchainRef CreateSwapchain(const SwapchainCreateInfo&) override;
    PipelineHandle CreatePipeline(GfxPsoCreateInfo&&, PipelineShaderInfo&&) override;
    PipelineHandle CreatePipeline(PipelineShaderInfo&&) override;
    void WaitIdle() override;
    bool SupportsTessellation() const override;
    uint32                GetMaxTessellationFactor() const override;

private:
    struct Native;
    std::unique_ptr<Native> native_;
};

// Internal smoke-test bridges for GPU readback and bindless argument-buffer
// checks. They do not expose native Metal objects to renderer passes.
RENDER_API void* GetMetalNativeTexture(Texture* texture) noexcept;
RENDER_API void* GetMetalNativeBuffer(Buffer* buffer) noexcept;
RENDER_API void* GetMetalNativeBindlessIndexBuffer(BindlessArray* array) noexcept;
RENDER_API void* GetMetalNativeBindlessArgumentBuffer(BindlessArray* array, uint32 set) noexcept;
RENDER_API void* GetMetalNativeComputePipeline(PipelineHandle pipeline) noexcept;

} // namespace Moer::Render
