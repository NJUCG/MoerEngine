#ifndef RHI_H
#define RHI_H
#include "Core.h"
#include "PixelFormat.h"
#include "RenderAPI.h"
#include "misc/Types.h"
#include "rhi/RHICommon.h"
#include "rhi/RHIResource.h"
#include "rhi/RHISubmissionPipelinePolicy.h"
#include "rhi/plugin/RHICooperative.h"
#include "taskgraph/ThreadManager.h"
#include <filesystem>
#include <memory>
#include <span>
#include <type_traits>

// Forward declarations to break circular dependency
namespace Moer::Render {
class CommandQueue;
class CopyQueue;
class RenderDevice;
} // namespace Moer::Render

#include "rhi/RHICommand.h"

struct RHIInitInfo {
    Moer::uint32 max_frame_in_flight = 3;
    bool         ray_tracing         = false;
};

struct DeviceInitInfo {
    ERHIType         rhi_type;
    std::string_view name;
    std::string_view rhi_api_version;
    Moer::uint32     submission_batch_window =
        Moer::Render::RHISubmissionPipelinePolicy::DefaultBatchWindow;
};
namespace Moer::Render {

template<typename T>
static T ResolveConfigAs(const DeviceInitInfo& info);

template<typename T>
struct user_trivial_type {
    //has user defined const expr user_flag
    template<typename U>
    static auto Test(U* p) -> decltype(U::user_trival_type, std::true_type{});
    static auto Test(...) -> std::false_type;

    static constexpr bool value = decltype(Test(static_cast<T*>(nullptr)))::value;
};

#define USER_TRIVIAL_TYPE(T)                \
    template<>                              \
    struct user_trivial_type<T> {           \
        static constexpr bool value = true; \
    }

USER_TRIVIAL_TYPE(uint2);
USER_TRIVIAL_TYPE(uint3);
USER_TRIVIAL_TYPE(uint4);
USER_TRIVIAL_TYPE(int2);
USER_TRIVIAL_TYPE(int3);
USER_TRIVIAL_TYPE(int4);
USER_TRIVIAL_TYPE(float2);
USER_TRIVIAL_TYPE(float3);
USER_TRIVIAL_TYPE(float4);
USER_TRIVIAL_TYPE(float2x2);
USER_TRIVIAL_TYPE(float3x3);
USER_TRIVIAL_TYPE(float4x4);

#undef USER_TRIVIAL_TYPE

template<typename T>
static constexpr bool user_trivial_type_v = user_trivial_type<T>::value;

// RuntimePlugin用于承载运行时可选插件
// 旧名字为DeviceExtension，重命名是为了避免和Vulkan API扩展概念混淆
class RuntimePlugin {
protected:
    virtual ~RuntimePlugin() = default;
};

template<typename T>
concept DeviceExt =
    std::is_base_of_v<RuntimePlugin, T> && std::is_same_v<const std::string_view, decltype(T::name)>;

class RenderDevice {
public:
    RENDER_API static void          Init(DeviceInitInfo&& info);
    RENDER_API static void          Dispose();
    RENDER_API static RenderDevice& Get();
    RENDER_API static bool          IsInitialized();

public:
    template<typename TElement>
        requires(
            std::is_trivially_copyable_v<TElement> && std::is_standard_layout_v<TElement> ||
            NumericType<TElement> || user_trivial_type_v<TElement>
        )
    BufferRef CreateBuffer(
        std::string_view  name,
        uint32            element_cnt,
        EBufferUsageFlags usage,
        EPixelFormat      format = PF_UNDEFINED
    ) {
        return CreateBuffer(name, element_cnt, sizeof(TElement), usage, format);
    }

    /** Runtime-stride allocation used by resource pools and typed graph allocators. */
    RENDER_API BufferRef CreateBuffer(std::string_view name, const BufferInfo& info);

    RENDER_API TextureRef CreateTexture(
        Extent2D           size,
        EPixelFormat       format,
        ETextureUsageFlags usage,
        uint32             mip_cnt    = 1,
        uint32             array_size = 1
    );

    RENDER_API TextureRef CreateTexture(
        Extent3D           size,
        EPixelFormat       format,
        ETextureUsageFlags usage,
        uint32             mip_cnt    = 1,
        uint32             array_size = 1
    );

    RENDER_API TextureRef CreateTexture(
        std::string_view   name,
        Extent3D           size,
        EPixelFormat       format,
        ETextureUsageFlags usage,
        uint32             mip_cnt    = 1,
        uint32             array_size = 1
    );

    RENDER_API TextureRef
    CreateTexture(std::string_view name, const TextureInfo& info);

    RENDER_API TextureRef CreateCubeMap(
        std::string_view   name,
        Extent2D           size,
        EPixelFormat       format,
        ETextureUsageFlags usage,
        uint32             mip_cnt = 1
    );

    RENDER_API DepthBufferRef CreateDepthBuffer(
        std::string_view   name,
        Extent2D           size,
        EPixelFormat       format,
        uint32             array_size = 1,
        ETextureUsageFlags usage      = ETextureUsageFlags::DEPTH_STENCIL_ATTACHMENT
    );

    static constexpr uint32     k_default_bindless_array_size = 5000;
    RENDER_API BindlessArrayRef CreateBindlessArray(uint32 max_size = k_default_bindless_array_size);

    RENDER_API const EShaderPlatform GetShaderPlatform() const;

    ERHIType GetRHIType() const {
        return rhi_type;
    }

    RENDER_API bool SupportsTessellation() const;
    RENDER_API uint32 GetMaxTessellationFactor() const;
    RENDER_API bool   SupportsMultiview(uint32 view_count) const;
    RENDER_API bool SupportsRaytracingAccelerationStructures() const;

    RENDER_API PipelineHandle
    CreatePipeline(GfxPsoCreateInfo&& pso_info, PipelineShaderInfo&& shaders); //gfx
    RENDER_API PipelineHandle CreatePipeline(PipelineShaderInfo&& shaders);     //compute

    RENDER_API CommandQueue& GetCommandQueue(EQueueType type);

    RENDER_API CopyQueue& GetCopyQueue();

    /** Physical queue/family mapping used by executable render-graph plans. */
    RENDER_API RHIQueueTopology GetQueueTopology() const;

    RENDER_API SwapchainRef CreateSwapchain(const SwapchainCreateInfo& info);

    RENDER_API FenceRef CreateFence();

    RENDER_API RaytracingGeometryRef CreateRaytracingGeometry(const RaytracingGeometryInfo& init);

    RENDER_API RaytracingSceneRef CreateRaytracingScene();

    class Impl;

    RENDER_API Impl* GetImpl() const {
        return impl.get();
    }

    template<DeviceExt Ext>
    RENDER_API Ext* LoadPlugin() const;

    RENDER_API bool IsExtensionCooperativeEnabled() const;
    RENDER_API const CooperativeExtensionInfo& GetCooperativeExtensionInfo() const;
    RENDER_API bool TryConvertCooperativeVectorMatrix(
        const CooperativeVectorConversionDesc& desc,
        std::span<const byte>                  src_data,
        std::span<byte>                        dst_data
    ) const;

    RENDER_API void FlushDebugMessages() const;
    RENDER_API void WaitIdle();

private:
    RENDER_API BufferRef CreateBuffer(
        std::string_view  name,
        uint32            element_cnt,
        uint32            stride,
        EBufferUsageFlags usage,
        EPixelFormat      format
    );

    RenderDevice() = default;
    UniquePtr<Impl> impl;
    ERHIType        rhi_type;
};

class RENDER_API GPUCapturer {
public:
    virtual ~GPUCapturer() = default;

    virtual void Begin(const std::filesystem::path& outputFilename) = 0;

    virtual void End() = 0;
};

#ifdef PLATFORM_WINDOWS
RENDER_API UniquePtr<GPUCapturer> CreatePIXCapturer(); // call this before create device
#endif
}; // namespace Moer::Render

class RenderThreadTask {
public:
    // All render commands run on the render thread
    static EThread::Type GetPreferredThread() {
        assert(EThread::ERenderThread != EThread::EMainThread);
        return EThread::ERenderThread;
    }
};

template<typename TaskNameType, typename Funtion>
class RenderThreadTaskType : public RenderThreadTask {
public:
    RenderThreadTaskType(Funtion&& func) : funtion(std::forward<Funtion>(func)) {}
    static EThread::Type GetPreferredThread() {
        return EThread::ERenderThread;
    }
    void Fire(EThread::Type thread, const GraphEventRef& my_completion_graph_event) {
        //TODO: profiler here
        funtion();
    }

protected:
    Funtion funtion;
};

struct UndefinedRenderTaskName {
    static const char* Name() {
        return "UndefinedRenderTask";
    }
};
/**
 * @brief Enqueue a render task to render thread,
 *        if current thread is render thread, execute immediately
 *
 * @tparam TaskNameType task name type for statistic profiling
 * @tparam Funtion lambda type
 * @param _func lambda function
 * @return FORCEINLINE
 */
template<typename Funtion, typename TaskNameType = UndefinedRenderTaskName>
FORCEINLINE void EnqueueRenderTask(Funtion&& func) {
    using StoredFunction  = std::decay_t<Funtion>;
    using TRenderTaskType = RenderThreadTaskType<TaskNameType, StoredFunction>;
    if (Moer::IsCurrentlyRenderThread()) {
        TRenderTaskType task(StoredFunction(std::forward<Funtion>(func)));
        task.Fire(EThread::EMainThread, nullptr);
        return;
    }

    GraphTask<TRenderTaskType>::Create(StoredFunction(std::forward<Funtion>(func)))
        .Dispatch(EThread::ERenderThread);
}
#endif
