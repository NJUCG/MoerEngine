#pragma once

#include "AssetTool.h"
#include "misc/Types.h"
#include "renderer/common/GraphResourceBoundary.h"
#include "rhi/RHIResource.h"

#include <algorithm>
#include <bit>

namespace Moer::Render::Raster {

#define E_SAMPLED_COLOR ETextureUsageFlags::SAMPLED | ETextureUsageFlags::COLOR_ATTACHMENT
#define E_S_DEPTH       ETextureUsageFlags::SAMPLED | ETextureUsageFlags::DEPTH_STENCIL_ATTACHMENT
#define E_S_TRANSFER    ETextureUsageFlags::SAMPLED | ETextureUsageFlags::TRANSFER_DST

// Full-resolution only textures
#define RASTER_TEXTURES_TABLE                                                                       \
    X(base_color, Tex2DTag, TexConfig::Default(PF_R8G8B8A8_SRGB).Usage(E_SAMPLED_COLOR))           \
    X(normal, Tex2DTag, TexConfig::Default(PF_A2B10G10R10_UNORM_PACK32).Usage(E_SAMPLED_COLOR))     \
    X(metal_rough_ao, Tex2DTag, TexConfig::Default(PF_R8G8B8A8_UNORM).Usage(E_SAMPLED_COLOR))       \
    X(emissive, Tex2DTag, TexConfig::Default(PF_B10G11R11_UFLOAT_PACK32).Usage(E_SAMPLED_COLOR))      \
    X(shadow_mask, Tex2DTag, TexConfig::Default(PF_R8_UNORM).Usage(E_SAMPLED_COLOR))                \
    X(lighting_output, Tex2DTag, TexConfig::Default(PF_R16G16B16A16_SFLOAT).Usage(E_SAMPLED_COLOR)) \
    X(ao_output,                                                                                    \
      Tex2DTag,                                                                                     \
      TexConfig::Default(PF_R16G16B16A16_SFLOAT)                                                    \
          .Usage(E_SAMPLED_COLOR | ETextureUsageFlags::UNORDERED_ACCESS))                           \
    X(denoiser_output, Tex2DTag, TexConfig::Default(PF_R16G16B16A16_SFLOAT).Usage(E_SAMPLED_COLOR)) \
    X(indirect_diffuse, Tex2DTag, TexConfig::Default(PF_R16G16B16A16_SFLOAT).Usage(E_SAMPLED_COLOR)) \
    X(ssr_output, Tex2DTag, TexConfig::Default(PF_R16G16B16A16_SFLOAT).Usage(E_SAMPLED_COLOR))      \
    X(aa_texture_1, Tex2DTag, TexConfig::Default(PF_R16G16B16A16_SFLOAT).Usage(E_SAMPLED_COLOR))    \
    X(aa_texture_2, Tex2DTag, TexConfig::Default(PF_R16G16B16A16_SFLOAT).Usage(E_SAMPLED_COLOR))    \
    X(aa_texture_3, Tex2DTag, TexConfig::Default(PF_R16G16B16A16_SFLOAT).Usage(E_SAMPLED_COLOR))    \
    X(aa_texture_4, Tex2DTag, TexConfig::Default(PF_R16G16B16A16_SFLOAT).Usage(E_SAMPLED_COLOR))    \
    X(aa_output, Tex2DTag, TexConfig::Default(PF_R16G16B16A16_SFLOAT).Usage(E_SAMPLED_COLOR))       \
    X(bloom_downsample_chain,                                                                       \
      Tex2DTag,                                                                                     \
      TexConfig::Default(PF_B10G11R11_UFLOAT_PACK32)                                                \
          .Usage(E_SAMPLED_COLOR)                                                                   \
          .Mips(6))                                                                                 \
    X(bloom_upsample_chain,                                                                         \
      Tex2DTag,                                                                                     \
      TexConfig::Default(PF_B10G11R11_UFLOAT_PACK32)                                                \
          .Usage(E_SAMPLED_COLOR)                                                                   \
          .Mips(6))                                                                                 \
    X(tonemapping_output, Tex2DTag, TexConfig::Default(PF_R8G8B8A8_UNORM).Usage(E_SAMPLED_COLOR))   \
    X(output,                                                                                       \
      Tex2DTag,                                                                                     \
      TexConfig::Default(PF_R8G8B8A8_SRGB)                                                          \
          .Usage(E_SAMPLED_COLOR |                                                                  \
                 ETextureUsageFlags::TRANSFER_SRC | ETextureUsageFlags::TRANSFER_DST)               \
          .OutputSize())                                                                            \
    X(noise_tex,                                                                                    \
      Tex2DTag,                                                                                     \
      TexConfig::Asset("noise_256x256.png")                                                         \
          .Format(PF_R8G8B8A8_UNORM)                                                                \
          .Usage(E_S_TRANSFER))                                                                     \
    X(lut_ggx_emu,                                                                                  \
      Tex2DTag,                                                                                     \
      TexConfig::Asset("LUT/GGX_E_LUT.png")                                                         \
          .Format(PF_R8G8B8A8_UNORM)                                                                \
          .Usage(E_S_TRANSFER))                                                                     \
    X(lut_ggx_eavg,                                                                                 \
      Tex2DTag,                                                                                     \
      TexConfig::Asset("LUT/GGX_Eavg_LUT.png")                                                      \
          .Format(PF_R8G8B8A8_UNORM)                                                                \
          .Usage(E_S_TRANSFER))                                                                     \
    X(cubemap_tex,                                                                                  \
      TexCubeTag,                                                                                   \
      TexConfig::Asset("Skybox/WaterScene")                                                         \
          .Format(PF_R8G8B8A8_SRGB)                                                                 \
          .Usage(E_S_TRANSFER))

// Textures that also have a half-resolution (size/2) variant (NAME_half)
// Used for AO half-resolution mode
#define RASTER_TEXTURES_TABLE_DOWNSAMPLED                                             \
    X(ao_indirect, Tex2DTag,                                                          \
      TexConfig::Default(PF_R16G16B16A16_SFLOAT).Usage(E_SAMPLED_COLOR))              \
    X(ao_history_geometry, Tex2DTag,                                                  \
      TexConfig::Default(PF_R32G32B32A32_UINT)                                        \
          .Usage(ETextureUsageFlags::SAMPLED | ETextureUsageFlags::UNORDERED_ACCESS)) \
    X(ao_history_geometry_1, Tex2DTag,                                                \
      TexConfig::Default(PF_R32G32B32A32_UINT)                                        \
          .Usage(ETextureUsageFlags::SAMPLED | ETextureUsageFlags::UNORDERED_ACCESS)) \
    X(ao_output_ambient_only,                                                         \
      Tex2DTag,                                                                       \
      TexConfig::Default(PF_R8_UNORM)                                                 \
          .Usage(E_SAMPLED_COLOR | ETextureUsageFlags::UNORDERED_ACCESS))             \
    X(ao_output_ambient_only_1,                                                       \
      Tex2DTag,                                                                       \
      TexConfig::Default(PF_R8_UNORM)                                                 \
          .Usage(E_SAMPLED_COLOR | ETextureUsageFlags::UNORDERED_ACCESS))             \
    X(ao_noisy, Tex2DTag,                                                             \
      TexConfig::Default(PF_R8_UNORM)                                                 \
          .Usage(E_SAMPLED_COLOR | ETextureUsageFlags::UNORDERED_ACCESS))             \
    X(camera_motion_vector,                                                           \
      Tex2DTag,                                                                       \
      TexConfig::Default(PF_R16G16_SFLOAT)                                            \
          .Usage(E_SAMPLED_COLOR | ETextureUsageFlags::UNORDERED_ACCESS))

struct RasterTextures {
    // Full-resolution textures
#define X(NAME, TEXTYPE, CONFIG) RasterTexture NAME;
    RASTER_TEXTURES_TABLE
    RASTER_TEXTURES_TABLE_DOWNSAMPLED
#undef X

    // Auto-generated half-resolution variants for downsampled textures
#define X(NAME, TEXTYPE, CONFIG) RasterTexture NAME##_half;
    RASTER_TEXTURES_TABLE_DOWNSAMPLED
#undef X

    DepthBufferRef depth;

    // Built once from the static sky. Independent of viewport size and frame history.
    TextureRef sky_diffuse;
    TextureRef sky_specular;
    TextureRef env_brdf;

    Array<RHIColorAttachmentInfo> GBufferAttachments() const {
        return {
            RHIColorAttachmentInfo::Preset(base_color.tex->GetFormat()),
            RHIColorAttachmentInfo::Preset(normal.tex->GetFormat()),
            RHIColorAttachmentInfo::Preset(metal_rough_ao.tex->GetFormat()),
            RHIColorAttachmentInfo::Preset(emissive.tex->GetFormat())
        };
    }

    struct HiZTexture : RasterTexture {
        Array<uint32> mip_handles;
    };
    HiZTexture hiz_current;
    HiZTexture hiz_previous;

    static uint32 GetHiZMipCount(const uint2& size) {
        return std::bit_width(std::max({1u, size.x, size.y}));
    }

    static TexConfig CreateHiZConfig(const uint2& size) {
        return TexConfig::Default(PF_R16_SFLOAT)
            .Usage(ETextureUsageFlags::SAMPLED | ETextureUsageFlags::UNORDERED_ACCESS)
            .Mips(GetHiZMipCount(size));
    }

    void CreateFrameBuffers(
        RenderDevice& device,
        const uint2&  scene_size,
        const uint2&  output_size,
        bool          create_scene_resources = true,
        bool          create_output_resources = true
    ) {
        // Full-resolution textures
#define X(NAME, TEXTYPE, CONFIG)                                                           \
    {                                                                                      \
        TexConfig cfg = (CONFIG);                                                          \
        const bool create_resource =                                                       \
            cfg.b_output_size ? create_output_resources : create_scene_resources;          \
        if (create_resource) {                                                             \
            const uint2& texture_size = cfg.b_output_size ? output_size : scene_size;      \
            AssetTool::CreateRasterResource(this->NAME, device, #NAME, texture_size, cfg); \
        }                                                                                  \
    }
        RASTER_TEXTURES_TABLE
        RASTER_TEXTURES_TABLE_DOWNSAMPLED
#undef X

        // Half-resolution variants
        if (create_scene_resources) {
            uint2 half_size =
                uint2(std::max(1u, scene_size.x / 2), std::max(1u, scene_size.y / 2));
#define X(NAME, TEXTYPE, CONFIG)                                                                   \
    {                                                                                              \
        TexConfig cfg = (CONFIG);                                                                  \
        AssetTool::CreateRasterResource(this->NAME##_half, device, #NAME "_half", half_size, cfg); \
    }
            RASTER_TEXTURES_TABLE_DOWNSAMPLED
#undef X

            // Keep the framebuffer name used by the editor and validation CLI.
            depth = device.CreateDepthBuffer(
                "depth_linear_sampler", Extent2D(scene_size.x, scene_size.y),
                WITH_CUDA ? PF_D32_SFLOAT : PF_D32_SFLOAT_S8_UINT, 1, E_S_DEPTH
            );
            const TexConfig hiz_cfg = CreateHiZConfig(scene_size);
            AssetTool::CreateRasterResource(
                hiz_current, device, "hiz_current", scene_size, hiz_cfg
            );
            AssetTool::CreateRasterResource(
                hiz_previous, device, "hiz_previous", scene_size, hiz_cfg
            );
        }
        Array<TextureRef> initialized;
#define X(NAME, TEXTYPE, CONFIG)                                                                     \
    {                                                                                                \
        const TexConfig cfg = (CONFIG);                                                              \
        if (!cfg.is_asset && (cfg.b_output_size ? create_output_resources : create_scene_resources)) \
            initialized.emplace_back(NAME.tex);                                                      \
    }
        RASTER_TEXTURES_TABLE
        RASTER_TEXTURES_TABLE_DOWNSAMPLED
#undef X
        if (create_scene_resources) {
#define X(NAME, TEXTYPE, CONFIG) initialized.emplace_back(NAME##_half.tex);
            RASTER_TEXTURES_TABLE_DOWNSAMPLED
#undef X
            initialized.emplace_back(depth->GetView().GetTexture());
            initialized.emplace_back(hiz_current.tex);
            initialized.emplace_back(hiz_previous.tex);
        }
        std::erase_if(initialized, [&](const auto& texture) {
            return texture.Get() == output.tex.Get();
        });
        InitializeGraphicsTextures(initialized);
        if (create_output_resources) {
            InitializeGraphicsTexture(output.tex, RenderGraph::TextureAccessType::TransferSource);
        }
    }

    void LoadAndUploadAssets(RenderDevice& device, CommandList& cmd_list) {
#define X(NAME, TEXTYPE, CONFIG)                                                     \
    {                                                                                \
        TexConfig cfg = (CONFIG);                                                    \
        if (cfg.is_asset) {                                                          \
            AssetTool::LoadTexture<TEXTYPE>(device, cmd_list, NAME.tex, cfg, #NAME); \
        }                                                                            \
    }
        RASTER_TEXTURES_TABLE
        RASTER_TEXTURES_TABLE_DOWNSAMPLED
#undef X
    }

    void RegisterHiZMips(CommandList& cmd_list, const BindlessArrayRef& table) {
        for (auto* pyramid : {&hiz_current, &hiz_previous}) {
            pyramid->mip_handles.resize(pyramid->tex->GetNumMips());
            for (uint32 mip = 0; mip < pyramid->mip_handles.size(); ++mip) {
                pyramid->mip_handles[mip] = table->AllocateSampledTexture(
                    pyramid->tex->GetView(static_cast<uint8>(mip), 1), Sampler(SF_NEAREST, SAM_CLAMP_TO_EDGE)
                );
            }
        }
        cmd_list.UpdateBindlessArray(table);
    }

    void FreeFrameBuffers(
        BindlessArrayRef& bindless_array,
        bool              is_free_external_assets,
        bool              free_scene_resources = true,
        bool              free_output_resources = true
    ) {
#define X(NAME, TEXTYPE, CONFIG)                                              \
    {                                                                         \
        TexConfig cfg = (CONFIG);                                             \
        const bool free_resource =                                            \
            cfg.b_output_size ? free_output_resources : free_scene_resources; \
        if (free_resource && (!cfg.is_asset || is_free_external_assets)) {    \
            NAME.tex = nullptr;                                               \
        }                                                                     \
    }
        RASTER_TEXTURES_TABLE
        RASTER_TEXTURES_TABLE_DOWNSAMPLED
#undef X

        // Half-resolution variants
        if (free_scene_resources) {
#define X(NAME, TEXTYPE, CONFIG) NAME##_half.tex = nullptr;
            RASTER_TEXTURES_TABLE_DOWNSAMPLED
#undef X
            depth = nullptr;
            for (auto* pyramid : {&hiz_current, &hiz_previous}) {
                for (uint32 handle : pyramid->mip_handles)
                    bindless_array->UnbindTexture(handle);
                pyramid->mip_handles.clear();
                pyramid->tex = nullptr;
            }
        }
    }

    Array<TextureView> GetDisplayableFrameBuffersView() {
        Array<TextureView> views;
#define X(NAME, TEXTYPE, CONFIG)                                           \
    assert(this->NAME.tex != nullptr && "There is an empty FrameBuffer!"); \
    views.emplace_back(this->NAME.tex->GetView());
        RASTER_TEXTURES_TABLE
        RASTER_TEXTURES_TABLE_DOWNSAMPLED
#undef X
        views.emplace_back(depth->GetView());
        std::erase_if(views, [&](const TextureView& view) {
            return view.GetTexture() == output.tex.Get();
        });
        return views;
    }
};

#undef RASTER_TEXTURES_TABLE
#undef RASTER_TEXTURES_TABLE_DOWNSAMPLED

#undef E_SAMPLED_COLOR
#undef E_S_DEPTH
#undef E_S_TRANSFER

} // namespace Moer::Render::Raster
