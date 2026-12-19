#ifndef VULKAN_DEVICE_H
#define VULKAN_DEVICE_H

#include "VulkanCommon.h"
#include "VulkanDescriptor.h"
#include "VulkanDeviceFeature.h"
#include "VulkanDeviceProperty.h"
#include "VulkanFault.h"
#include "VulkanMemoryAllocator.h"
#include "VulkanTypeDefs.h"
#include "misc/Types.h"
#include "VulkanDeviceInitialization.h"

#include "misc/LockFree.h"
#include "misc/STL.h"
#include "rhi/RHIDeviceImpl.h"
#include "rhi/RHIMultiview.h"

#include <array>
#include <atomic>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>

namespace Moer::Render {

enum class EVulkanTimestampQueryResetMode : uint8;

class VulkanCommandQueue;
class VulkanCopyQueue;
class VulkanBindlessTables;
class VulkanCommandRecorder;
namespace Ext {
class VulkanNrdPlugin;
}

class VulkanDevice : public RenderDevice::Impl {
public:
    // Lifecycle.
    VulkanDevice();
    ~VulkanDevice() override;

    // Shared resource limits.
    static constexpr uint32 bindless_sampler_count = 256;

    // RHI resource creation.
    TextureRef CreateTexture(std::string_view name, const TextureInfo& info) override;

    BufferRef CreateBuffer(
        std::string_view  name,
        uint32            element_cnt,
        uint32            byte_stride,
        EBufferUsageFlags usage,
        EPixelFormat      format
    ) override;

    BindlessArrayRef      CreateBindlessArray(uint32 max_size) override;
    FenceRef         CreateFence() override;
    RaytracingGeometryRef CreateRaytracingGeometry(const RaytracingGeometryInfo& init) override;

    RaytracingSceneRef CreateRaytracingScene() override;
    SwapchainRef CreateSwapchain(const SwapchainCreateInfo& info) override;

    // RHI pipeline creation.
    PipelineHandle CreatePipeline(GfxPsoCreateInfo&& pso_info, PipelineShaderInfo&& shaders) override;
    PipelineHandle CreatePipeline(PipelineShaderInfo&& shaders) override;

    // RHI queues and synchronization.
    CommandQueue& GetCommandQueue(EQueueType type) override;

    CopyQueue& GetCopyQueue() override;

    VulkanCommandRecorder& GetCommandRecorder(EQueueType type);
    std::unique_ptr<RHIRecordedCommands> TryTranslateGraphicsRange(
        std::span<const UniquePtr<Command>> commands, const TCachedArgArray& arguments
    ) override;

    RHIQueueTopology GetQueueTopology() const override;
    void WaitIdle() override;

    // RHI capabilities and extensions.
    bool SupportsTessellation() const override {
        return device_info.core_features.GetCore10Features().tessellationShader == VK_TRUE;
    }

    uint32 GetMaxTessellationFactor() const override {
        return SupportsTessellation() ?
                   device_info.core_properties.core_1_0.limits.maxTessellationGenerationLevel :
                   0;
    }

    bool SupportsMultiview(uint32 view_count) const override {
        return Multiview::SupportsViewCount(
            device_info.core_features.GetCore11Features().multiview == VK_TRUE,
            device_info.core_properties.core_1_1.maxMultiviewViewCount,
            view_count
        );
    }

    ShaderBindingMode ResolveShaderBindingMode(ShaderBindingMode) const override {
        return shader_binding_mode;
    }

    bool SupportsAutomaticBindless(IndexedResourceKind kind) const override;
    bool SupportsRaytracingAccelerationStructures() const override {
        return true;
    }

    bool                            IsExtensionCooperativeEnabled() const override;
    const CooperativeExtensionInfo& GetCooperativeExtensionInfo() const override;
    bool                            TryConvertCooperativeVectorMatrix(
        const CooperativeVectorConversionDesc& desc,
        std::span<const byte>                  src_data,
        std::span<byte>                        dst_data
    ) const override;

    void FlushDebugMessages() const override;
    RuntimePlugin* LoadPlugin(std::string_view name) override;

    // Native Vulkan handles.
    VkPhysicalDevice GetGpu() const {
        return gpu;
    }
    VkInstance GetInstance() const {
        return instance;
    }
    VkDevice GetDevice() const {
        return device;
    }

    // Device properties and extension queries.
    const VulkanDeviceCapabilities& GetCapabilities() const {
        return device_info.capabilities;
    }
    const VulkanDeviceFeatures& GetCoreFeatures() const {
        return device_info.core_features;
    }
    const VulkanCoreDeviceProperties& GetCoreProperties() const {
        return device_info.core_properties;
    }
    const VulkanOptionalDeviceProperties& GetOptionalProperties() const {
        return device_info.optional_properties;
    }
    QueueFamilyIndices GetQueueFamilyIndices() const {
        return device_info.queue_family_indices;
    }
    // 查询当前设备是否启用了指定的 device extension（基于已启用扩展列表）
    bool HasDeviceExtension(std::string_view ext_name) const;

    // Native queues and timestamp queries.
    // Read the family selected for an engine queue role during initialization.
    uint32 GetQueueFamilyIndex(EQueueType queue_type) const;

    VkQueue GetGraphicsQueue() const {
        return graphics_queue_handle;
    }
    VkQueue GetComputeQueue() const {
        return compute_queue_handle;
    }
    VkQueue GetTransferQueue() const {
        return transfer_queue_handle;
    }

    [[nodiscard]] RENDER_API uint32 GetTimestampValidBits(
        EQueueType queue_type
    ) const;
    [[nodiscard]] RENDER_API VkQueueFlags GetQueueFamilyFlags(
        EQueueType queue_type
    ) const;
    [[nodiscard]] RENDER_API EVulkanTimestampQueryResetMode
    GetTimestampQueryResetMode(
        EQueueType queue_type,
        uint32     effective_valid_bits
    ) const;
    [[nodiscard]] RENDER_API EVulkanTimestampQueryResetMode
    GetTimestampQueryResetMode(
        EQueueType queue_type
    ) const;

    VulkanDescriptorMode GetDescriptorMode() const {
        return descriptor_mode;
    }
    const VulkanDescriptorCapabilities& GetDescriptorCapabilities() const {
        return descriptor_caps;
    }
    const VulkanDescriptorHeapFunctions& GetDescriptorHeapFunctions() const {
        return descriptor_heap_functions;
    }
    const VkSamplerCreateInfo& GetSamplerCreateInfo(uint32 index) const {
        return immutable_sampler_infos[index];
    }

    // Shared backend resources.
    DeviceInternalShaders& GetInternalShaders() {
        return *internal_shaders;
    }
    VulkanBindlessTables& GetBindlessTables() { return *bindless_tables; }
    VulkanDescriptorHeap& GetGlobalDescriptorHeap() {
        return global_descriptor_heap.value();
    }
    const VulkanDescriptorHeap& GetGlobalDescriptorHeap() const {
        return global_descriptor_heap.value();
    }
    VmaAllocator GetVmaAllocator() const {
        return allocator;
    }

    constexpr uint32 ImmutableSamplerCount() const {
        return immutable_sampler_count;
    }
    const VkSampler* GetImmutableSamplers() const {
        return immutable_samplers.data();
    }
    VkSampler GetSampler(Sampler sampler) const;
    uint32    GetSamplerIndex(Sampler sampler) const {
        return SamplerIndex(sampler);
    }
    void CopyData(const BufferView& dst, const void* data, uint64 size);
    void CopyData(void* dst, const BufferView& src, uint64 size);
    void           EnqueueDeferredRelease(RHIResource* object);
    void           FlushDeferredReleases();

    // Native queue operations and admission.
    VulkanOperationResult SubmitOnQueue(
        VkQueue                       queue,
        const VkSubmitInfo2&          submit_info,
        VkFence                       fence,
        const VulkanOperationContext& context
    );
    VulkanOperationResult PresentOnQueue(
        VkQueue                       queue,
        const VkPresentInfoKHR&       present_info,
        const VulkanOperationContext& context
    );
    VulkanOperationResult AcquireNextImage(
        VkSwapchainKHR                swapchain,
        uint64                        timeout,
        VkSemaphore                   semaphore,
        VkFence                       fence,
        uint32*                       image_index,
        const VulkanOperationContext& context
    );
    VkResult ResetCommandPool(VkCommandPool pool, const VulkanOperationContext& context);
    using FaultAdmissionLock = std::unique_lock<std::shared_mutex>;
    [[nodiscard]] FaultAdmissionLock AcquireFaultAdmission() {
        return FaultAdmissionLock(native_queue_gate);
    }

    // Fault handling and diagnostics.
    bool TryLatchFirstFault(
        const VulkanOperationContext& context,
        VkResult                      result,
        bool                          injected = false,
        bool                          predrained = false,
        bool                          force_terminal = false
    );
    [[nodiscard]] bool IsFaulted() const;
    [[nodiscard]] bool IsDeviceLost() const;
    [[nodiscard]] VkResult GetFirstFaultResult() const;
    [[noreturn]] void EmergencyExitWithoutVulkanCleanup(
        const VulkanOperationContext& context, VkResult result
    );
    void RecordRejectedSubmit();
    void RecordRejectedPresent();
    void RecordAllocatorQuarantine();
    void RecordSkippedCommandPoolReset();
    void RecordQueueSyncComplete();
    void SetResourceName(uint64 object, VkObjectType object_type, const std::string_view name);

private:
    friend class VulkanResourceStateValidator;
    std::array<std::array<uint64, 3>, 3> accepted_queue_clocks{};
    friend VulkanCommandQueue;
    friend VulkanCommandRecorder;
    friend class VulkanNativeQueue;
#if MOER_VULKAN_TEST_SUPPORT
    friend struct VulkanFaultInjection;
#endif

    // Initialization and shutdown.
    void             InitVulkanInstance();
    VkPhysicalDevice SelectGpu();
    void             InitGpu();
    void             LogGpuEnvironment() const;
    void             CreateDevice();
    void             CreateMemoryAllocator();
    void             CreateDescriptorHeap();
    void             DestroyDescriptorHeap();
    void             CreateInternalResources();
    void             DestroyInternalResources();
    void             CreateImmutableSamplers();
    void             DestroyImmutableSamplers();
    void             PostInit() override;

    void CreateInternalShaders();
    void DestroyInternalShaders();

    void Destroy();
    void LogFaultSummary() const;

    static Set<std::string> GetGpuExtensions(VkPhysicalDevice gpu, const char* layer_name = nullptr);
    static TQueueFamilyPropertiesArray GetQueueFamilyProperties(VkPhysicalDevice gpu);

    QueueFamilyIndices SelectQueueFamilyIndices(VkPhysicalDevice gpu) const;
    void PopulateDebugMessengerCreateInfo(VkDebugUtilsMessengerCreateInfoEXT& create_info);
    void SetupDebugUtilsMessengerEXT();

    // Native synchronization and fault publication.
    // Publishing closes admission before the first fault record is fully written.
    enum class EVulkanFaultPublishState : uint8 {
        Healthy,
        Publishing,
        Faulted
    };

    std::mutex& GetQueueHostMutex(VkQueue queue);
    Array<std::mutex*> GetUniqueQueueHostMutexes();
    bool TryBeginFirstFault(VkResult result);
    void PublishFirstFaultLocked(
        const VulkanOperationContext& context,
        VkResult                      result,
        bool                          injected,
        bool                          predrained
    );

#if WITH_NRD
    UniquePtr<Ext::VulkanNrdPlugin> nrd_plugin;
#endif

    // Cooperative capability metadata.
    CooperativeExtensionInfo cooperative_extension_info{};

    // Native device and queue handles.
    VkInstance            instance                  = VK_NULL_HANDLE;
    VkPhysicalDevice      gpu                       = VK_NULL_HANDLE;
    VkDevice              device                    = VK_NULL_HANDLE;
    VkQueue               graphics_queue_handle     = VK_NULL_HANDLE;
    VkQueue               present_queue_handle      = VK_NULL_HANDLE;
    VkQueue               compute_queue_handle      = VK_NULL_HANDLE;
    VkQueue               transfer_queue_handle     = VK_NULL_HANDLE;

    // Device properties.
    VulkanDeviceInfo device_info{};

    // Validation diagnostics.
    VkDebugUtilsMessengerEXT debug_utils_messenger    = VK_NULL_HANDLE;
    bool                     validation_layer_requested = false;
    bool                     validation_layer_available = false;
    bool                     validation_layer_enabled   = false;

    // Shared resources and command queues.
    VmaAllocator allocator = VK_NULL_HANDLE;
    // Construct after the device and samplers; reset before destroying VMA.
    ShaderBindingMode                                       shader_binding_mode = ShaderBindingMode::AutomaticBindless;
    VulkanDescriptorMode                                    descriptor_mode = VulkanDescriptorMode::Sets;
    VulkanDescriptorCapabilities                            descriptor_caps;
    VulkanDescriptorHeapFunctions                           descriptor_heap_functions;
    std::array<VkSamplerCreateInfo, bindless_sampler_count> immutable_sampler_infos{};
    std::optional<VulkanDescriptorHeap> global_descriptor_heap;
    std::unique_ptr<VulkanBindlessTables> bindless_tables;
    // Recording workspaces outlive queues, whose Completion workers return contexts.
    UniquePtr<VulkanCommandRecorder> graphics_command_recorder{};
    UniquePtr<VulkanCommandRecorder> compute_command_recorder{};
    UniquePtr<VulkanCommandRecorder> copy_command_recorder{};
    UniquePtr<VulkanCommandQueue> graphics_command_queue{};
    UniquePtr<VulkanCommandQueue> compute_command_queue{};
    UniquePtr<VulkanCopyQueue>    copy_queue{};

    // Fault publication and diagnostics.
    std::atomic<EVulkanFaultPublishState> fault_state{EVulkanFaultPublishState::Healthy};
    std::atomic_bool                      device_lost_observed{false};
    VulkanFaultRecord                     first_fault{};
    std::atomic<uint32>                   first_fault_count{0};
    std::atomic<uint64>                   native_submit_call_count{0};
    std::atomic<uint64>                   native_present_call_count{0};
    std::atomic<uint64>                   fault_submit_call_snapshot{0};
    std::atomic<uint64>                   fault_present_call_snapshot{0};
    std::atomic<uint64>                   rejected_submit_count{0};
    std::atomic<uint64>                   rejected_present_count{0};
    std::atomic<uint64>                   allocator_quarantine_count{0};
    std::atomic<uint64>                   skipped_command_pool_reset_count{0};
    std::atomic<uint64>                   queue_sync_complete_count{0};
    std::atomic_bool                      shutdown_sync_completed{false};
    std::atomic_bool                      emergency_exit_started{false};
    // Shared access covers native calls; fault publication takes exclusive access.
    std::shared_mutex native_queue_gate;
    // Every host call operating on the same VkQueue must use the same mutex.
    std::mutex graphics_queue_mutex;
    std::mutex present_queue_mutex;
    std::mutex compute_queue_mutex;
    std::mutex transfer_queue_mutex;

    // Deferred release and immutable samplers.
    LockFreeQueueBase<RHIResource, false, 64> deferred_release_queue{};

    static constexpr uint32 immutable_sampler_count = uint32(SF_Num) * uint32(SAM_Num) * uint32(SCF_Num);

    StaticArray<VkSampler, immutable_sampler_count> immutable_samplers{};

    // Internal shader ownership.
    UniquePtr<DeviceInternalShaders> internal_shaders;
};
} // namespace Moer::Render
#endif // VULKAN_DEVICE_H
