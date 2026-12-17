#include "SkyboxPass.h"

// 实现 Skybox 曝光校正和全屏背景绘制。
#include "RasterResource.h"
#include "RasterTextures.h"
#include "RasterTool.h"

#include <cmath>


namespace Moer::Render::Raster {
SkyboxPass::SkyboxPass(RasterContext& context) {
    RHIDepthStencilStateInfo depth_stencil_info(false, CO_GREATER_OR_EQUAL);

    GfxPsoCreateInfo pipeline_info(
        RHIRasterizeInfo::Preset(),
        {},
        {RHIColorAttachmentInfo::Preset(context.textures.lighting_output.tex->GetFormat())},
        depth_stencil_info,
        context.textures.depth->GetFormat()
    );

    skybox_pipeline = context.manager.Raster()
                          .Vertex("core/utils/FullScreenQuad.hlsl")
                          .Pixel("pipelines/raster/environment/SkyboxPass.frag.hlsl")
                          .Build<SkyboxPipeline>(std::move(pipeline_info));
}

float3 SkyboxPass::RadianceScale(const SceneUpdateBatch& updates, const RasterConfig& config) {
    const auto& sun = updates.main_directional_light;
    if (!sun || !config.skybox_exposure_correct_enabled) {
        return float3(1.f);
    }
    return sun->color * sun->intensity * std::pow(10.f, config.skybox_exposure_correct_factor_log10);
}

SkyboxPass::RecordParameters SkyboxPass::Prepare(
    const RasterContext& context,
    float3               sky_scale,
    const Camera&        camera
) const {
    RecordParameters parameters{};
    auto&            skybox_param = parameters.pass_param;
    skybox_param.exposure_factor = sky_scale;
    skybox_param.camera_pos = camera.GetPosition();
    skybox_param.clip2world = Transpose(camera.GetViewProjectionMatrixInv());

    parameters.cubemap       = context.textures.cubemap_tex.tex;
    parameters.depth_owner   = context.textures.depth;
    parameters.output        = context.textures.lighting_output.tex;
    parameters.render_area   = context.textures.lighting_output.GetRect2D();
    return parameters;
}

void SkyboxPass::Record(CommandList& cmd_list, const RecordParameters& parameters) {
    DepthAttachment depth_attachment(parameters.depth_owner->GetView().GetTexture());
    depth_attachment.action = parameters.clear_depth ? EAttachmentAction::AC_DS_CLEAR_STORE : EAttachmentAction::AC_DS_LOAD_STORE;

    cmd_list.Gfx(skybox_pipeline, parameters.cubemap->GetView(), Sampler(SF_LINEAR, SAM_REPEAT), parameters.pass_param)
        .Draw(
            "Skybox Pass",
            parameters.render_area,
            std::move(RasterTool::GetFullScreenDrawDatas()),
            depth_attachment,
            // 保留上一个延迟光照 Pass 写入的结果。
            ColorAttachment{
                parameters.output, EAttachmentAction::AC_LOAD_STORE, float4(0, 0, 0, 0)
            }
        );
}

} // namespace Moer::Render::Raster
