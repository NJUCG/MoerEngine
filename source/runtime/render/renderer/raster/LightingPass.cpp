#include "LightingPass.h"

#include "RasterGraphResourceAccess.h"
#include "rendergraph/RenderGraphUpload.h"
#include "scene/Scene.h"

namespace Moer::Render::Raster {
namespace {

class EnvironmentFilterPipeline : public RasterPipeline {
public:
    DEFINE_RASTER_PIPELINE_CLASS(EnvironmentFilterPipeline);
    static constexpr auto binding_mode = ShaderBindingMode::AutomaticBindless;
    DEFINE_SHADER_TEX(source_sky);
    DEFINE_SHADER_SAMPLER(sky_sampler);
    DEFINE_SHADER_CONSTANT(EnvironmentFilterParam, param);
    DEFINE_SHADER_ARGS(source_sky, sky_sampler, param);
};

// The sky asset is immutable. Bake once into octahedral maps, using the existing
// initialization submission so the first frame sees all mip levels as sampled.
void FilterEnvironment(RasterContext& context) {
    constexpr auto format = PF_R16G16B16A16_SFLOAT;
    constexpr auto usage  = ETextureUsageFlags::SAMPLED | ETextureUsageFlags::COLOR_ATTACHMENT;
    auto& textures = context.textures;
    GfxPsoCreateInfo info(RHIRasterizeInfo::Preset(), {}, {RHIColorAttachmentInfo::Preset(format)});
    auto pipeline = context.manager.Raster()
                        .Vertex("core/utils/FullScreenQuad.hlsl")
                        .Pixel("pipelines/raster/environment/EnvironmentFilter.frag.hlsl")
                        .Build<EnvironmentFilterPipeline>(std::move(info));

    RenderGraph graph("FilterEnvironment", RenderGraph::QueueTopology::FromRHI());
    const auto sky = ImportRasterTexture(graph, "Sky", textures.cubemap_tex.tex.Get());
    const auto bake = [&](std::string_view name, EEnvironmentFilter mode, uint32 size, uint32 mips) {
        auto target = context.device.CreateTexture(name, Extent2D(size, size), format, usage, mips);
        auto handle = graph.ImportTexture(name, target, {.mip_count = mips});
        graph.SetInitialState(handle, RenderGraph::TextureBoundary::Undefined,
                              RenderGraph::QueueRole::None, RenderGraph::AccessMode::None);
        graph.Export(handle, RenderGraph::TextureAccessType::Sampled,
                     RenderGraph::QueueRole::Graphics, RenderGraph::AccessMode::Read);
        for (uint32 mip = 0; mip < mips; ++mip) {
            const EnvironmentFilterParam param{
                .mode = static_cast<uint32>(mode),
                .roughness = mips > 1 ? float(mip) / float(mips - 1) : 0.f
            };
            graph.AddRecordPass(
                std::format("{}.Mip{}", name, mip),
                [=](RenderGraph::PassBuilder& builder) {
                    builder.Read(sky, RenderGraph::TextureAccessType::Sampled)
                        .Write(handle, RenderGraph::TextureAccessType::ColorAttachment,
                               RenderGraph::TextureRange::Mips(mip, 1));
                },
                [source = textures.cubemap_tex.tex, target, mip, param, &pipeline](CommandList& commands) {
                    commands.Gfx(pipeline, source->GetView(), Sampler(SF_LINEAR, SAM_CLAMP_TO_EDGE), param)
                        .Draw("Filter environment", RasterTexture{target}.GetRect2D(mip),
                              RasterTool::GetFullScreenDrawDatas(),
                              ColorAttachment{target, AC_CLEAR_STORE, float4(0.f), mip});
                },
                RenderGraph::PassRecordPolicy::ParallelAllowed
            );
        }
        return target;
    };
    textures.sky_diffuse  = bake("SkyDiffuse", EEnvironmentFilter::DIFFUSE, 64, 1);
    textures.sky_specular = bake("SkySpecular", EEnvironmentFilter::SPECULAR, 256, 7);
    textures.env_brdf     = bake("EnvBRDF", EEnvironmentFilter::BRDF, 128, 1);
    RecordGraphicsUploadGraph(graph, context.cmd_list);
}

struct LightingUploadRecordParameters {
    LightingData data{};
    BufferRef    output{};
};

[[nodiscard]] LightingUploadRecordParameters PrepareGlobalLightingData(
    const RasterContext&    context,
    const SceneUpdateBatch& updates,
    const RasterConfig&     ui_config,
    const Camera&           camera
) {
    const uint32 cascade_count = ui_config.shadow_csm_num_of_cascades;
    LightingData lighting_data = context.lighting_data;

    lighting_data.clip2world      = Transpose(camera.GetViewProjectionMatrixInv());
    lighting_data.light_count     = updates.light_count;
    lighting_data.camera_position = camera.GetPosition();

    // Shadow Parameters
    const auto mode = ui_config.shadow_map_mode;
    const bool point = mode == EShadowMapMode::POINT_CUBE;
    const bool has_light = point ? updates.main_point_light.has_value() : updates.main_directional_light.has_value();
    const uint32 index = point ? updates.main_point_light_index : updates.main_directional_light_index;
    const bool valid_shadow = mode != EShadowMapMode::NONE && has_light && index < updates.light_count;
    lighting_data.shadow_light_index           = valid_shadow ? index : ~0u;
    lighting_data.shadow_map_mode              = static_cast<uint32>(valid_shadow ? mode : EShadowMapMode::NONE);
    lighting_data.shadow_sampling_mode         = ui_config.shadow_sampling_mode;
    lighting_data.shadow_csm_num_of_cascades   = cascade_count;
    lighting_data.shadow_csm_sm_size           = ui_config.shadow_csm_sm_size;
    lighting_data.shadow_csm_visualize_cascade = ui_config.shadow_csm_visualize_cascade;

    // The mask samples exactly one light. Do not read stale or unallocated
    // shadow resources from the other mode.
    if (valid_shadow && point) {
        const auto& cube = context.point_shadow_data.shadow_cubes[0];
        lighting_data.point_shadow_map = cube.handle;
        lighting_data.light_pos        = cube.light_pos;
        lighting_data.light_radius     = cube.far_plane;
    } else if (valid_shadow) {
        for (uint32 i = 0; i < cascade_count; ++i) {
            lighting_data.cascade_shadow_map[i] = context.csm_data.shadow_map_textures[i].hdl;
            lighting_data.world2shadow_clip[i]  = Transpose(lighting_data.world2shadow_clip[i]);
        }
    }
    lighting_data.world2view = Transpose(camera.GetViewMatrix());
    lighting_data.near_clip  = camera.GetNearClip();
    lighting_data.far_clip   = camera.GetFarClip();

    lighting_data.is_csm_blend_enabled = ui_config.shadow_csm_blend_option ? 1 : 0;

    // PCSS
    lighting_data.light_size_world = ui_config.shadow_pcss_light_size_world;
    lighting_data.pcss_enabled     = ui_config.shadow_pcss_enabled ? 1 : 0;

    // BRDF
    lighting_data.brdf_enable_multi_scatter = ui_config.shading_brdf_enable_multi_scatter ? 1 : 0;
    lighting_data.brdf_NDF_mode             = static_cast<uint32>(ui_config.shading_brdf_NDF_mode);
    lighting_data.brdf_G_mode               = static_cast<uint32>(ui_config.shading_brdf_G_mode);
    lighting_data.brdf_G_is_ibl             = ui_config.shading_brdf_G_is_ibl ? 1 : 0;

    return LightingUploadRecordParameters{
        .data = std::move(lighting_data),
        .output = context.lighting_data_buffer
    };
}

void RecordGlobalLightingData(
    CommandList& cmd_list,
    const LightingUploadRecordParameters& parameters
) {
    cmd_list.CopyFrom(
        std::span<const byte>(
            reinterpret_cast<const byte*>(&parameters.data), sizeof(LightingData)
        ),
        parameters.output->GetView()
    );
}

} // namespace

void LightingPass::AddUploadToGraph(
    RenderGraph&            graph,
    const RasterContext&    context,
    const SceneUpdateBatch& updates,
    const RasterConfig&     config,
    const Camera&           camera,
    RenderGraph::BufferHandle output
) const {
    auto prepared = graph.AddSetupPass(
        "UploadLightingData.Prepare",
        uint8{0},
        [&context, &updates, &config, &camera](const uint8&) {
            return PrepareGlobalLightingData(context, updates, config, camera);
        }
    );
    if (!prepared.IsValid()) {
        return;
    }
    graph.AddRecordPass(
        "UploadLightingData",
        [output](RenderGraph::PassBuilder& builder) {
            builder.ExecuteOn(RenderGraph::QueueRole::Graphics, RenderGraph::GpuWorkType::Transfer)
                .Write(output, RenderGraph::BufferAccessType::TransferDestination);
        },
        [prepared](CommandList& cmd_list) {
            ScopedGpuMarker marker(cmd_list, "Pass: UploadLightingData", GpuMarkerPalette::Pass());
            RecordGlobalLightingData(cmd_list, prepared.Get());
        },
        RenderGraph::PassRecordPolicy::ParallelAllowed
    );
}

LightingPass::LightingPass(RasterContext& context) {
    FilterEnvironment(context);
    GfxPsoCreateInfo info(
        RHIRasterizeInfo::Preset(), {},
        {RHIColorAttachmentInfo::Preset(context.textures.lighting_output.tex->GetFormat()),
         RHIColorAttachmentInfo::Preset(context.textures.indirect_diffuse.tex->GetFormat())}
    );
    pipeline = context.manager.Raster()
                   .Vertex("core/utils/FullScreenQuad.hlsl")
                   .Pixel("pipelines/raster/lighting/RasterLightingPass.frag.hlsl")
                   .Build<PbrMaterialShadingPipeline>(std::move(info));
}

} // namespace Moer::Render::Raster
