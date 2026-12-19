#ifndef MOER_RHI_IMPL_H
#define MOER_RHI_IMPL_H

#include "PixelFormat.h"
#include "misc/STL.h"
#include "misc/Types.h"
#include "rhi/RHI.h"
#include "rhi/RHICommand.h"
#include "rhi/RHICommands.h"
#include "rhi/RHICommon.h"
#include "rhi/RHIResource.h"
#include "shader/ShaderPipeline.h"
#include "shader/ShaderResourceManager.h"
#include <variant>
namespace Moer::Render {

struct ComponentShuffleShader : public ComputePipeline {
    struct Arg {
        uint32 stride;
        uint32 component_cnt;
    };

    DEFINE_COMPUTE_PIPELINE_CLASS(ComponentShuffleShader);

    DEFINE_SHADER_CONSTANT(Arg, args);
    DEFINE_SHADER_BUFFER(indices);
    DEFINE_SHADER_BUFFER(src);
    DEFINE_SHADER_BUFFER(dst);

    DEFINE_SHADER_ARGS(args, indices, src, dst);
};

struct DeviceInternalShaders {
    ComponentShuffleShader sd_component_shuffle{};
};

class RenderDevice::Impl {
public:
    Impl() {}

    virtual ~Impl() = default;
    virtual void PostInit() {}

    // Optional optimization for immutable graphics commands at the end of an RDG job.
    virtual std::unique_ptr<RHIRecordedCommands> TryTranslateGraphicsRange(
        std::span<const UniquePtr<Command>>, const TCachedArgArray&
    ) { return {}; }

public:
    virtual FenceRef  CreateFence() = 0;
    virtual BufferRef CreateBuffer(
        std::string_view  name,
        uint32            element_cnt,
        uint32            byte_stride,
        EBufferUsageFlags usage,
        EPixelFormat      format
    ) = 0;

    TextureRef CreateTexture(
        std::string_view   name,
        ETextureDimension  dimension,
        Extent3D           size,
        EPixelFormat       format,
        ETextureUsageFlags usage,
        uint32             mip_cnt    = 1,
        uint32             array_size = 1
    ) {
        const bool b_depth =
            uint32(ETextureUsageFlags::DEPTH_STENCIL_ATTACHMENT & usage) != 0;
        TextureInfo info{
            dimension,
            usage,
            format,
            b_depth ? EClearAttachment::DEPTH_STENCIL :
                      EClearAttachment::COLOR,
            size,
            uint8(mip_cnt),
            uint8((dimension == ETextureDimension::TEX_CUBE ? 6 : 1) * array_size),
            1
        };
        info.aspect_flags =
            b_depth ? ETextureAspectFlags::DEPTH_SLICE :
                      ETextureAspectFlags::COLOR;
        info.debug_name = std::string(name);
        return CreateTexture(name, info);
    }

    virtual TextureRef
    CreateTexture(std::string_view name, const TextureInfo& info) = 0;

    DepthBufferRef CreateDepthBuffer(
        std::string_view   name,
        Extent2D           size,
        EPixelFormat       format,
        uint32             array_size = 1,
        ETextureUsageFlags usage      = ETextureUsageFlags::DEPTH_STENCIL_ATTACHMENT
    ) {
        const ETextureDimension dimension =
            array_size > 1 ? ETextureDimension::TEX_2D_ARRAY : ETextureDimension::TEX_2D;
        return DepthBufferRef(MoerNew(DepthBuffer)(
            CreateTexture(name, dimension, size, format, usage, 1, array_size)
        ));
    }

    virtual BindlessArrayRef CreateBindlessArray(uint32 max_size) = 0;

    /// Raytracing
    virtual RaytracingGeometryRef CreateRaytracingGeometry(const RaytracingGeometryInfo& init) = 0;

    virtual RaytracingSceneRef CreateRaytracingScene() = 0;

    virtual CommandQueue& GetCommandQueue(EQueueType type) = 0;

    virtual CopyQueue& GetCopyQueue() = 0;

    virtual RHIQueueTopology GetQueueTopology() const = 0;

    virtual SwapchainRef CreateSwapchain(const SwapchainCreateInfo& info) = 0;

    virtual PipelineHandle
    CreatePipeline(GfxPsoCreateInfo&& pso_info, PipelineShaderInfo&& shaders) = 0; //gfx
    virtual PipelineHandle CreatePipeline(PipelineShaderInfo&& shaders)        = 0; //compute

    virtual RuntimePlugin* LoadPlugin(std::string_view name) {
        return nullptr;
    }

    virtual void FlushDebugMessages() const {
        ; // do nothing by default
    }

    virtual bool SupportsTessellation() const {
        return false;
    }

    virtual uint32 GetMaxTessellationFactor() const {
        return 0;
    }

    virtual bool SupportsMultiview(uint32) const {
        return false;
    }

    // A backend may fix the binding mode for all pipeline stages at device creation.
    virtual ShaderBindingMode ResolveShaderBindingMode(ShaderBindingMode requested) const {
        return requested;
    }

    virtual bool SupportsAutomaticBindless(IndexedResourceKind kind) const {
        return false;
    }

    virtual bool SupportsRaytracingAccelerationStructures() const {
        return false;
    }

    virtual bool IsExtensionCooperativeEnabled() const {
        return false;
    }

    virtual const CooperativeExtensionInfo& GetCooperativeExtensionInfo() const {
        static const CooperativeExtensionInfo s_empty_info{};
        return s_empty_info;
    }

    virtual bool TryConvertCooperativeVectorMatrix(
        const CooperativeVectorConversionDesc&,
        std::span<const byte>,
        std::span<byte>
    ) const {
        return false;
    }

    virtual void WaitIdle() {};
};

} // namespace Moer::Render
#endif
