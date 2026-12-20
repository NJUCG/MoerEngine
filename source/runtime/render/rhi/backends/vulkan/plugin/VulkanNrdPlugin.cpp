#include "rhi/backends/vulkan/VulkanEnumTranslator.h"
#include "VulkanNrdPlugin.h"

#if WITH_NRD

#include <algorithm>
#include <array>

#include "../../vulkan/VulkanCustomCommand.h"
#include "../../vulkan/VulkanDescriptor.h"
#include "../../vulkan/VulkanDevice.h"
#include "../../vulkan/VulkanRHIResource.h"

namespace Moer::Render::Ext {

class VkNRDInterface final : public NRDInterface {
    friend class VkNrdDenoiseCmd;

public:
    VkNRDInterface(
        VulkanDevice* device,
        uint8         max_frame_in_flight,
        uint16        frame_width,
        uint16        frame_height
    ) {
        //=======================================================================================================
        // INITIALIZATION - INITIALIZE NRI, WRAP NATIVE DEVICE
        //=======================================================================================================
        auto& nri_entry = nrd.nri;

        {
            nri::DeviceCreationVKDesc device_desc{};

            device_desc.vkInstance       = device->GetInstance();
            device_desc.vkDevice         = device->GetDevice();
            device_desc.vkPhysicalDevice = device->GetGpu();

            std::array queue_family_indices = {
                device->GetQueueFamilyIndices().graphics.value(),
                device->GetQueueFamilyIndices().present.value(),
                device->GetQueueFamilyIndices().compute.value(),
                device->GetQueueFamilyIndices().transfer.value(),
            };

            std::ranges::sort(queue_family_indices);
            const auto unique_end = std::unique(queue_family_indices.begin(), queue_family_indices.end());
            device_desc.queueFamilyIndices = queue_family_indices.data();
            device_desc.queueFamilyIndexNum = static_cast<uint32>(unique_end - queue_family_indices.begin());
            device_desc.minorVersion = VK_VERSION_MINOR(device->GetCoreProperties().core_1_0.apiVersion);
            device_desc.enableNRIValidation = false;

            CHECK_ASSERT(
                nri::nriCreateDeviceFromVkDevice(device_desc, nri_entry.device) == nri::Result::SUCCESS,
                "Failed to create NRI device"
            );

            // Get core functionality
            CHECK_ASSERT(
                nri::nriGetInterface(
                    *nri_entry.device, NRI_INTERFACE(nri::CoreInterface), (nri::CoreInterface*)&nri_entry.rhi
                ) == nri::Result::SUCCESS,
                "Failed to get NRI Core Interface"
            );

            CHECK_ASSERT(
                nri::nriGetInterface(
                    *nri_entry.device,
                    NRI_INTERFACE(nri::HelperInterface),
                    (nri::HelperInterface*)&nri_entry.rhi
                ) == nri::Result::SUCCESS,
                "Failed to get NRI Helper Interface"
            );

            // Get appropriate "wrapper" extension (XXX - can be D3D11, D3D12 or VULKAN)
            CHECK_ASSERT(
                nri::nriGetInterface(
                    *nri_entry.device,
                    NRI_INTERFACE(nri::WrapperVKInterface),
                    (nri::WrapperVKInterface*)&nri_entry.rhi
                ) == nri::Result::SUCCESS,
                "Failed to get NRI WrapperVK Interface"
            );

            LOG_INFO("[NRD]: NRI device created");
        }

        //=======================================================================================================
        // INITIALIZATION - INITIALIZE NRD && RESOURCES && SETTINGS
        //=======================================================================================================
        {
            nrd.frame_width         = frame_width;
            nrd.frame_height        = frame_height;
            nrd.max_frame_in_flight = max_frame_in_flight;

            nrd::IntegrationCreationDesc integration_desc = {};
            integration_desc.name                         = "NRD Integration for MoerEngine VkBackend";
            integration_desc.resourceWidth                = frame_width;
            integration_desc.resourceHeight               = frame_height;
            integration_desc.bufferedFramesNum            = max_frame_in_flight;

#define NRD_ID(x) nrd::Identifier(nrd::Denoiser::x)
            // Denoisers
            // NRD sample doesn't use several instances of the same denoiser in one NRD instance (like REBLUR_DIFFUSE x 3),
            // thus we can use fields of "nrd::Denoiser" enum as unique identifiers
            const Array<nrd::DenoiserDesc> denoiser_descs = {
                // REBLUR
                // {NRD_ID(REBLUR_DIFFUSE_SPECULAR_SH), nrd::Denoiser::REBLUR_DIFFUSE_SPECULAR_SH},
                // {NRD_ID(REBLUR_DIFFUSE_SH), nrd::Denoiser::REBLUR_DIFFUSE_SH},
                // {NRD_ID(REBLUR_SPECULAR_SH), nrd::Denoiser::REBLUR_SPECULAR_SH},
                // {NRD_ID(REBLUR_DIFFUSE_SPECULAR_OCCLUSION), nrd::Denoiser::REBLUR_DIFFUSE_SPECULAR_OCCLUSION},
                // {NRD_ID(REBLUR_DIFFUSE_OCCLUSION), nrd::Denoiser::REBLUR_DIFFUSE_OCCLUSION},
                // {NRD_ID(REBLUR_SPECULAR_OCCLUSION), nrd::Denoiser::REBLUR_SPECULAR_OCCLUSION},
                // {NRD_ID(REBLUR_DIFFUSE_DIRECTIONAL_OCCLUSION), nrd::Denoiser::REBLUR_DIFFUSE_DIRECTIONAL_OCCLUSION},
                {NRD_ID(REBLUR_DIFFUSE_SPECULAR), nrd::Denoiser::REBLUR_DIFFUSE_SPECULAR},
                {NRD_ID(REBLUR_DIFFUSE), nrd::Denoiser::REBLUR_DIFFUSE},
                {NRD_ID(REBLUR_SPECULAR), nrd::Denoiser::REBLUR_SPECULAR},
                // RELAX
                // {NRD_ID(RELAX_DIFFUSE_SPECULAR_SH), nrd::Denoiser::RELAX_DIFFUSE_SPECULAR_SH},
                // {NRD_ID(RELAX_DIFFUSE_SH), nrd::Denoiser::RELAX_DIFFUSE_SH},
                // {NRD_ID(RELAX_SPECULAR_SH), nrd::Denoiser::RELAX_SPECULAR_SH},
                {NRD_ID(RELAX_DIFFUSE_SPECULAR), nrd::Denoiser::RELAX_DIFFUSE_SPECULAR},
                {NRD_ID(RELAX_DIFFUSE), nrd::Denoiser::RELAX_DIFFUSE},
                {NRD_ID(RELAX_SPECULAR), nrd::Denoiser::RELAX_SPECULAR},
                // SIGMA
                {NRD_ID(SIGMA_SHADOW_TRANSLUCENCY), nrd::Denoiser::SIGMA_SHADOW_TRANSLUCENCY},
                {NRD_ID(SIGMA_SHADOW), nrd::Denoiser::SIGMA_SHADOW},
                // REFERENCE
                // {NRD_ID(REFERENCE), nrd::Denoiser::REFERENCE},
            };

            nrd::InstanceCreationDesc instance_desc = {};
            instance_desc.denoisers                 = denoiser_descs.data();
            instance_desc.denoisersNum              = denoiser_descs.size();

            // NRD itself is flexible and supports any kind of dynamic resolution scaling, but NRD INTEGRATION pre-
            // allocates resources with statically defined dimensions. DRS is only supported by adjusting the viewport
            // via "CommonSettings::rectSize"
            CHECK_ASSERT(
                nrd.integration.Initialize(
                    integration_desc, instance_desc, *nri_entry.device, nri_entry.rhi, nri_entry.rhi
                ),
                "Failed to initialize NRD Integration"
            );

            LOG_INFO("[NRD]: NRD Integration created.");
        }

        {
            SetDefaultCommonSettings(frame_width, frame_height);
            SetDefaultDenoiserSettings(NRD_ID(REBLUR_DIFFUSE_SPECULAR));
            SetDefaultDenoiserSettings(NRD_ID(REBLUR_DIFFUSE));
            SetDefaultDenoiserSettings(NRD_ID(REBLUR_SPECULAR));
            SetDefaultDenoiserSettings(NRD_ID(RELAX_DIFFUSE_SPECULAR));
            SetDefaultDenoiserSettings(NRD_ID(RELAX_DIFFUSE));
            SetDefaultDenoiserSettings(NRD_ID(RELAX_SPECULAR));
            SetDefaultDenoiserSettings(NRD_ID(SIGMA_SHADOW_TRANSLUCENCY));
            SetDefaultDenoiserSettings(NRD_ID(SIGMA_SHADOW));
        }
#undef NRD_ID
    }

    void Denoise(
        CommandList&     cmd_list,
        PreparedFrameRef frame,
        std::string_view name
    ) override;

private:
    void SetInput(nrd::UserPool& user_pool, EResourceSlot index, const TextureRef& texture) {
        assert(index < EResourceSlot::OUT_DIFFUSE && "Invalid resource slot index");
        SetResource(
            user_pool, index, texture,
            {nri::AccessBits::SHADER_RESOURCE, nri::Layout::SHADER_RESOURCE, nri::StageBits::COMPUTE_SHADER}
        );
    }

    void SetOutput(nrd::UserPool& user_pool, EResourceSlot index, const TextureRef& texture) {
        assert(index >= EResourceSlot::OUT_DIFFUSE && "Output resource index is invalid");
        SetResource(
            user_pool, index, texture,
            {nri::AccessBits::SHADER_RESOURCE_STORAGE, nri::Layout::SHADER_RESOURCE_STORAGE, nri::StageBits::COMPUTE_SHADER}
        );
    }

    void SetResource(
        nrd::UserPool&         user_pool,
        EResourceSlot          index,
        const TextureRef&      texture,
        nri::AccessLayoutStage initial_state
    ) {
        auto* vk_tex           = ResourceCast(texture);
        auto [entry, inserted] = texture_barrier_descs[uint8(index)].try_emplace(uint64(vk_tex->GetHandle()));
        auto& barrier          = entry->second;
        if (inserted) {
            nri::TextureVKDesc tex_desc = {};

            tex_desc.vkImage  = uint64(vk_tex->GetHandle());
            tex_desc.vkFormat = Moer::Render::VulkanEnumTranslator::METoVKFormat(vk_tex->GetFormat());
            tex_desc.vkImageType =
                Moer::Render::VulkanEnumTranslator::METoVKImageType(vk_tex->GetDimension());
            tex_desc.width     = vk_tex->GetWidth();
            tex_desc.height    = vk_tex->GetHeight();
            tex_desc.depth     = vk_tex->GetDepth();
            tex_desc.mipNum    = vk_tex->GetNumMips();
            tex_desc.layerNum  = vk_tex->GetNumArray();
            tex_desc.sampleNum = 1; // 1x texture sampling
            CHECK_ASSERT(
                nrd.nri.rhi.CreateTextureVK(*nrd.nri.device, tex_desc, (nri::Texture*&)barrier.texture) == nri::Result::SUCCESS,
                "Failed to wrap an NRD texture"
            );
            // NRD updates cached states while denoising; initialize only a new wrapper.
            barrier.before      = initial_state;
            barrier.after       = initial_state;
            barrier.mipOffset   = 0;
            barrier.mipNum      = vk_tex->GetNumMips();
            barrier.layerOffset = 0;
            barrier.layerNum    = vk_tex->GetNumArray();
            barrier.planes      = nri::PlaneBits::COLOR;
        }
        nrd::Integration_SetResource(user_pool, ResourceSlot(index), &barrier);
    }

private:
    constexpr nrd::ResourceType ResourceSlot(const EResourceSlot index) {
        switch (index) {
            case EResourceSlot::MOTION_VECTOR:
                return nrd::ResourceType::IN_MV;
            case EResourceSlot::NORMAL_ROUGHNESS:
                return nrd::ResourceType::IN_NORMAL_ROUGHNESS;
            case EResourceSlot::VIEW_Z:
                return nrd::ResourceType::IN_VIEWZ;
            case EResourceSlot::BASECOLOR_METALNESS:
                return nrd::ResourceType::IN_BASECOLOR_METALNESS;
            case EResourceSlot::IN_DIFFUSE:
                return nrd::ResourceType::IN_DIFF_RADIANCE_HITDIST;
            case EResourceSlot::IN_SPECULAR:
                return nrd::ResourceType::IN_SPEC_RADIANCE_HITDIST;
            case EResourceSlot::IN_PENUMBRA:
                return nrd::ResourceType::IN_PENUMBRA;
            case EResourceSlot::IN_TRANSLUCENCY:
                return nrd::ResourceType::IN_TRANSLUCENCY;
            case EResourceSlot::OUT_DIFFUSE:
                return nrd::ResourceType::OUT_DIFF_RADIANCE_HITDIST;
            case EResourceSlot::OUT_SPECULAR:
                return nrd::ResourceType::OUT_SPEC_RADIANCE_HITDIST;
            case EResourceSlot::OUT_SHADOW_TRANSLUCENCY:
                return nrd::ResourceType::OUT_SHADOW_TRANSLUCENCY;
            default:
                return nrd::ResourceType::MAX_NUM;
        }
    }
};

SharedPtr<NRDInterface>
VulkanNrdPlugin::CreateInterface(uint8 max_frame_in_flight, uint16 frame_width, uint16 frame_height) {
    return MakeShared<VkNRDInterface>(
        device,
        max_frame_in_flight,
        frame_width,
        frame_height
    );
}

SharedPtr<NRDInterface> VulkanNrdPlugin::RecreateInterface(
    SharedPtr<NRDInterface> _interface,
    uint16                  frame_width,
    uint16                  frame_height
) {
    const uint8 max_frame_in_flight =
        _interface ? _interface->GetMaxFrameInFlight() : 0;
    // A published custom command owns the previous shared interface until
    // completion. Resize therefore creates a new backend generation instead
    // of mutating Integration/resources that may still be translating.
    return CreateInterface(
        max_frame_in_flight,
        frame_width,
        frame_height
    );
}

class VkNrdDenoiseCmd final : public VulkanCustomDispatchCmd {
private:
    std::span<const ResourceUsage> GetResourceUsages() const override {
        return resource_usages;
    }

private:
    SharedPtr<VkNRDInterface>        nrd_interface;
    NRDInterface::PreparedFrameRef   frame;
    Array<ResourceUsage>             resource_usages{};

    nri::AccessLayoutStage PublicState(NRDInterface::EResourceSlot slot) const {
        const bool writable =
            slot >= NRDInterface::EResourceSlot::OUT_DIFFUSE ||
            (slot == NRDInterface::EResourceSlot::MOTION_VECTOR && IsReblurDenoiser(frame->GetDenoiser()));
        return writable ?
                   nri::AccessLayoutStage{
                       nri::AccessBits::SHADER_RESOURCE_STORAGE,
                       nri::Layout::SHADER_RESOURCE_STORAGE,
                       nri::StageBits::COMPUTE_SHADER
                   } :
                   nri::AccessLayoutStage{
                       nri::AccessBits::SHADER_RESOURCE,
                       nri::Layout::SHADER_RESOURCE,
                       nri::StageBits::COMPUTE_SHADER
                   };
    }

public:
    VkNrdDenoiseCmd(
        SharedPtr<VkNRDInterface>      _nrd,
        NRDInterface::PreparedFrameRef _frame
    ) :
        nrd_interface(std::move(_nrd)),
        frame(std::move(_frame)) {
        for (uint8 index = 0;
             index < NRDInterface::resource_slot_count;
             ++index) {
            const auto slot =
                static_cast<NRDInterface::EResourceSlot>(index);
            const TextureRef& texture = frame->GetResource(slot);
            if (!texture) {
                continue;
            }

            const bool is_input = PublicState(slot).layout == nri::Layout::SHADER_RESOURCE;
            resource_usages.emplace_back(
                texture,
                VulkanArgumentInfo{
                    .stages         = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                    .resource_type  = is_input ? SRT_SRV : SRT_UAV,
                    .image_sampling = is_input ? VulkanImageSampling::Sampled : VulkanImageSampling::Storage
                }
            );
        }
    }

    bool PreservesCompiledResourceStates() const override { return true; }

    // The renderer owns this NRD instance and advances it only after the
    // previous frame's submission decision. Never call NewFrame speculatively.
    bool CanRecordAtSeal() const noexcept override { return true; }

    EQueueType GetQueueType() const override {
        return EQueueType::Graphics;
    }

    void Execute(const VulkanDispatchContext& context) const override {
        auto& nrd_integration = nrd_interface->nrd.integration;
        auto& nri             = nrd_interface->nrd.nri;
        nrd::UserPool user_pool{};

        nrd_integration.NewFrame();
        CHECK_ASSERT(
            nrd_integration.SetCommonSettings(frame->GetCommonSettings()),
            "Failed to apply immutable NRD common settings"
        );
        for (uint8 index = 0;
             index < uint8(NRDInterface::EResourceSlot::OUT_DIFFUSE);
             ++index) {
            const auto slot =
                static_cast<NRDInterface::EResourceSlot>(index);
            const TextureRef& texture = frame->GetResource(slot);
            if (texture) {
                nrd_interface->SetInput(user_pool, slot, texture);
            }
        }
        for (uint8 index =
                 uint8(NRDInterface::EResourceSlot::OUT_DIFFUSE);
             index < NRDInterface::resource_slot_count;
             ++index) {
            const auto slot =
                static_cast<NRDInterface::EResourceSlot>(index);
            const TextureRef& texture = frame->GetResource(slot);
            if (texture) {
                nrd_interface->SetOutput(user_pool, slot, texture);
            }
        }
        // RDG establishes these entry states on every invocation. Cached NRI
        // wrappers must not carry the previous denoiser's public boundary into
        // a new graph (RELAX reads motion; REBLUR may also write it).
        for (uint8 index = 0; index < NRDInterface::resource_slot_count; ++index) {
            const auto        slot    = static_cast<NRDInterface::EResourceSlot>(index);
            const TextureRef& texture = frame->GetResource(slot);
            if (texture) {
                auto& state =
                    nrd_interface->texture_barrier_descs[index].at(uint64(ResourceCast(texture)->GetHandle())
                    );
                state.before = state.after = PublicState(slot);
            }
        }
        //=======================================================================================================
        // RENDER - DENOISE
        //=======================================================================================================
        // Wrap a command buffer
        if (nrd_interface->cmd_lists_on_use.contains(uint64(context.cmd_list))) {
            nri.cmd_list =
                nrd_interface->cmd_lists_on_use[uint64(context.cmd_list)];
        } else {
            nri::CommandBufferVKDesc cmd_buffer_desc = {};
            cmd_buffer_desc.commandQueueType         = nri::CommandQueueType::GRAPHICS;
            cmd_buffer_desc.vkCommandBuffer          = context.cmd_list;
            CHECK_ASSERT(
                nri.rhi.CreateCommandBufferVK(
                    *nri.device, cmd_buffer_desc, nri.cmd_list
                ) == nri::Result::SUCCESS,
                "Failed to wrap the Vulkan command buffer for NRD"
            );
            nrd_interface->cmd_lists_on_use[uint64(context.cmd_list)] =
                nri.cmd_list;
        }

        const nrd::Denoiser denoiser = frame->GetDenoiser();
        const nrd::Identifier denoiser_id = nrd::Identifier(denoiser);
        nrd_integration.Denoise(
            &denoiser_id,
            1,
            *nri.cmd_list,
            user_pool
        );

        // NRD owns all internal transitions. Restore every public resource to
        // the declared pass state using NRD's actual final state, including
        // configurations which skip REBLUR temporal stabilization.
        std::array<nri::TextureBarrierDesc, NRDInterface::resource_slot_count> restores{};
        nri::BarrierGroupDesc                                                  barriers{};
        barriers.textures = restores.data();
        for (uint8 index = 0; index < NRDInterface::resource_slot_count; ++index) {
            const auto        slot    = static_cast<NRDInterface::EResourceSlot>(index);
            const TextureRef& texture = frame->GetResource(slot);
            if (!texture) {
                continue;
            }
            auto& state =
                nrd_interface->texture_barrier_descs[index].at(uint64(ResourceCast(texture)->GetHandle()));
            const auto declared = PublicState(slot);
            if (state.after.access != declared.access || state.after.layout != declared.layout ||
                state.after.stages != declared.stages) {
                restores[barriers.textureNum++] = nri::TextureBarrierFromState(state, declared);
            }
        }
        if (barriers.textureNum != 0) {
            nri.rhi.CmdBarrier(*nri.cmd_list, barriers);
        }
        // IMPORTANT: NRD integration binds own descriptor pool, don't forget to re-bind back your pool (heap)
    }
};

void VkNRDInterface::Denoise(
    CommandList&     cmd_list,
    PreparedFrameRef frame,
    std::string_view name
) {
    if (!frame || !frame->IsValid()) {
        throw std::invalid_argument(
            "NRD denoise requires a valid immutable prepared frame"
        );
    }
    if (!OwnsPreparedFrame(frame)) {
        throw std::invalid_argument(
            "NRD denoise prepared frame belongs to another interface generation"
        );
    }
    // The external NRD/NRI integration owns mutable descriptor and native
    // command-buffer wrapper caches. Make SerialControl a backend invariant
    // for every caller; the graph policy is
    // retained as a declarative compiler contract.
    cmd_list.SetTranslateExecutionClass(
        ERHITranslateExecutionClass::SerialControl
    );
    auto owner = std::static_pointer_cast<VkNRDInterface>(
        shared_from_this()
    );
    cmd_list.AddCustomCommand(
        MakeUnique<VkNrdDenoiseCmd>(
            std::move(owner),
            std::move(frame)
        ),
        name
    );
}

} // namespace Moer::Render::Ext

#endif
