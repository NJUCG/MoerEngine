#include "RHIDeviceImpl.h"
#include "PixelFormat.h"
#include "misc/Types.h"
#include "rhi/RHI.h"
#include "rhi/RHICommon.h"
#include "rhi/RHIResource.h"
#include "rhi/RHIThreadOwnership.h"
#include "shader/ShaderResourceManager.h"

#include "rhi/plugin/NrdPlugin.h"

#include <limits>
#include <stdexcept>

namespace Moer::Render {
PipelineHandle RenderDevice::CreatePipeline(GfxPsoCreateInfo&& pso_info, PipelineShaderInfo&& shaders) {
    ValidateRHICommandAccess("RenderDevice::CreatePipeline");
    return impl->CreatePipeline(std::move(pso_info), std::move(shaders));
}

PipelineHandle RenderDevice::CreatePipeline(PipelineShaderInfo&& shaders) {
    ValidateRHICommandAccess("RenderDevice::CreatePipeline");
    return impl->CreatePipeline(std::move(shaders));
}

TextureRef RenderDevice::CreateTexture(
    Extent2D           size,
    EPixelFormat       format,
    ETextureUsageFlags usage,
    uint32             mip_cnt,
    uint32             array_size
) {
    ValidateRHICommandAccess("RenderDevice::CreateTexture");
    ETextureDimension dim = array_size > 1 ? ETextureDimension::TEX_2D_ARRAY : ETextureDimension::TEX_2D;

    return impl->CreateTexture("User2DTexture", dim, size, format, usage, mip_cnt, array_size);
}

TextureRef RenderDevice::CreateTexture(
    Extent3D           size,
    EPixelFormat       format,
    ETextureUsageFlags usage,
    uint32             mip_cnt,
    uint32             array_size
) {
    ValidateRHICommandAccess("RenderDevice::CreateTexture");
    ETextureDimension dim =
        size.z > 1 ? ETextureDimension::TEX_3D :
                      (array_size > 1 ? ETextureDimension::TEX_2D_ARRAY : ETextureDimension::TEX_2D);

    return impl->CreateTexture("UserTexture", dim, size, format, usage, mip_cnt, array_size);
}

TextureRef RenderDevice::CreateTexture(
    std::string_view   name,
    Extent3D           size,
    EPixelFormat       format,
    ETextureUsageFlags usage,
    uint32             mip_cnt,
    uint32             array_size
) {
    ValidateRHICommandAccess("RenderDevice::CreateTexture");
    ETextureDimension dim =
        size.z > 1 ? ETextureDimension::TEX_3D :
                      (array_size > 1 ? ETextureDimension::TEX_2D_ARRAY : ETextureDimension::TEX_2D);

    return impl->CreateTexture(name, dim, size, format, usage, mip_cnt, array_size);
}

TextureRef
RenderDevice::CreateTexture(std::string_view name, const TextureInfo& info) {
    ValidateRHICommandAccess("RenderDevice::CreateTexture");
    return impl->CreateTexture(name, info);
}

TextureRef RenderDevice::CreateCubeMap(
    std::string_view   name,
    Extent2D           size,
    EPixelFormat       format,
    ETextureUsageFlags usage,
    uint32             mip_cnt
) {
    ValidateRHICommandAccess("RenderDevice::CreateCubeMap");
    ETextureDimension dim = ETextureDimension::TEX_CUBE; // TODO:未来支持CUBE_ARRAY
    return impl->CreateTexture(name, dim, size, format, usage, mip_cnt, 1);
}

DepthBufferRef RenderDevice::CreateDepthBuffer(
    std::string_view   name,
    Extent2D           size,
    EPixelFormat       format,
    uint32             array_size,
    ETextureUsageFlags usage
) {
    ValidateRHICommandAccess("RenderDevice::CreateDepthBuffer");
    return impl->CreateDepthBuffer(name, size, format, array_size, usage);
}

BindlessArrayRef RenderDevice::CreateBindlessArray(uint32 max_size) {
    ValidateRHICommandAccess("RenderDevice::CreateBindlessArray");
    return impl->CreateBindlessArray(max_size);
}

FenceRef RenderDevice::CreateFence() {
    ValidateRHICommandAccess("RenderDevice::CreateFence");
    return impl->CreateFence();
}

RHIQueueTopology RenderDevice::GetQueueTopology() const {
    return impl->GetQueueTopology();
}

SwapchainRef RenderDevice::CreateSwapchain(const SwapchainCreateInfo& info) {
    ValidateRHICommandAccess("RenderDevice::CreateSwapchain");
    return impl->CreateSwapchain(info);
}

BufferRef RenderDevice::CreateBuffer(
    std::string_view  name,
    uint32            element_cnt,
    uint32            stride,
    EBufferUsageFlags usage,
    EPixelFormat      format
) {
    ValidateRHICommandAccess("RenderDevice::CreateBuffer");
    return impl->CreateBuffer(name, element_cnt, stride, usage, format);
}

BufferRef RenderDevice::CreateBuffer(std::string_view name, const BufferInfo& info) {
    if (info.size > std::numeric_limits<uint32>::max()) {
        throw std::out_of_range("buffer element count exceeds the current RHI limit");
    }
    return CreateBuffer(
        name,
        static_cast<uint32>(info.size),
        info.stride,
        info.usage,
        info.format
    );
}

const EShaderPlatform RenderDevice::GetShaderPlatform() const {
    switch (rhi_type) {
        case ERHIType::Vulkan:
            return EShaderPlatform::SP_VULKAN_SM6;
        case ERHIType::D3D12:
            return EShaderPlatform::SP_WIN_D3D_SM6;
        case ERHIType::Metal:
            return EShaderPlatform::SP_METAL_MSL;
        default:
            return EShaderPlatform::SP_Num;
    }
}

bool RenderDevice::SupportsTessellation() const {
    return impl && impl->SupportsTessellation();
}

uint32 RenderDevice::GetMaxTessellationFactor() const {
    return impl ? impl->GetMaxTessellationFactor() : 0;
}

bool RenderDevice::SupportsMultiview(uint32 view_count) const {
    return impl && impl->SupportsMultiview(view_count);
}

bool RenderDevice::SupportsRaytracingAccelerationStructures() const {
    return impl && impl->SupportsRaytracingAccelerationStructures();
}

RaytracingGeometryRef RenderDevice::CreateRaytracingGeometry(const RaytracingGeometryInfo& init) {
    ValidateRHICommandAccess("RenderDevice::CreateRaytracingGeometry");
    return impl->CreateRaytracingGeometry(init);
}

RaytracingSceneRef RenderDevice::CreateRaytracingScene() {
    ValidateRHICommandAccess("RenderDevice::CreateRaytracingScene");
    return impl->CreateRaytracingScene();
}

template<DeviceExt Ext>
Ext* RenderDevice::LoadPlugin() const {
    return static_cast<Ext*>(impl->LoadPlugin(Ext::name));
}

bool RenderDevice::IsExtensionCooperativeEnabled() const {
    return impl && impl->IsExtensionCooperativeEnabled();
}

const CooperativeExtensionInfo& RenderDevice::GetCooperativeExtensionInfo() const {
    static const CooperativeExtensionInfo s_empty_info{};
    return impl ? impl->GetCooperativeExtensionInfo() : s_empty_info;
}

bool RenderDevice::TryConvertCooperativeVectorMatrix(
    const CooperativeVectorConversionDesc& desc,
    std::span<const byte>                  src_data,
    std::span<byte>                        dst_data
) const {
    return impl && impl->TryConvertCooperativeVectorMatrix(desc, src_data, dst_data);
}

void RenderDevice::FlushDebugMessages() const {
    impl->FlushDebugMessages();
}

void RenderDevice::WaitIdle() {
    impl->WaitIdle();
}

template RENDER_API Ext::NRDPlugin* RenderDevice::LoadPlugin<Ext::NRDPlugin>() const;

} // namespace Moer::Render
