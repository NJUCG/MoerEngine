#pragma once

#include "math/Function.h"
#include "scene/camera/Camera.h"
#include "shader/ShaderPipeline.h"
#include "shaderheaders/shared/raster/post_process/ShaderParameters.h"

#include "RasterConfig.h"
#include "RasterResource.h"
#include "RasterTool.h"
#include "rendergraph/RenderGraph.h"

namespace Moer::Render::Raster {

class SsrPipeline : public RasterPipeline {
public:
    DEFINE_RASTER_PIPELINE_CLASS(SsrPipeline);
    static constexpr auto binding_mode = ShaderBindingMode::AutomaticBindless;
    DEFINE_SHADER_TEX(color_tex);
    DEFINE_SHADER_TEX(normal_tex);
    DEFINE_SHADER_TEX(depth_tex);
    DEFINE_SHADER_TEX(gbuffer_metal_rough_ao);
    DEFINE_SHADER_TEX(gbuffer_base_color);
    DEFINE_SHADER_TEX(sky_specular);
    DEFINE_SHADER_TEX(env_brdf);
    DEFINE_SHADER_SAMPLER(surface_sampler);
    DEFINE_SHADER_SAMPLER(depth_sampler);
    DEFINE_SHADER_CONSTANT(SsrPipelineParam, param);
    DEFINE_SHADER_ARGS(
        color_tex, normal_tex, depth_tex, gbuffer_metal_rough_ao, gbuffer_base_color,
        sky_specular, env_brdf, surface_sampler, depth_sampler, param
    );
};

// A trace is attempted above the metallic threshold and below the roughness
// threshold. All surfaces resolve the same environment lobe on a miss.
class SsrPass {
public:
    struct GraphResources {
        RenderGraph::TextureHandle input{};
        RenderGraph::TextureHandle normal{};
        RenderGraph::TextureHandle depth{};
        RenderGraph::TextureHandle metal_rough_ao{};
        RenderGraph::TextureHandle base_color{};
        RenderGraph::TextureHandle ssr_output{};
    };

    struct RecordParameters {
        SsrPipelineParam             shader{};
        TextureRef                   base_color;
        TextureRef                   sky_specular;
        TextureRef                   env_brdf;
        TextureRef                   normal;
        TextureRef                   metal_rough_ao;
        DepthBufferRef               depth;
        RasterTexture                input{};
        RasterTexture                output{};
    };

    SsrPass(RasterContext& context) {
        GfxPsoCreateInfo pso_full_screen_info(
            RHIRasterizeInfo::Preset(),
            {},
            {RHIColorAttachmentInfo::Preset(context.textures.ssr_output.tex->GetFormat())}
        );

        ssr_pipeline = context.manager.Raster()
                           .Vertex("core/utils/FullScreenQuad.hlsl")
                           .Pixel("pipelines/raster/reflections/Ssr.frag.hlsl")
                           .Build<SsrPipeline>(std::move(pso_full_screen_info));
    }

    [[nodiscard]] RecordParameters Prepare(
        const RasterContext& context,
        const RasterConfig&  ui_config,
        float3               ibl_scale,
        const Camera&        camera,
        RasterTexture        input_image
    ) const {
        RecordParameters parameters{};
        parameters.input        = std::move(input_image);
        parameters.output       = context.textures.ssr_output;
        parameters.base_color   = context.textures.base_color.tex;
        parameters.sky_specular = context.textures.sky_specular;
        parameters.env_brdf     = context.textures.env_brdf;
        parameters.normal                    = context.textures.normal.tex;
        parameters.metal_rough_ao            = context.textures.metal_rough_ao.tex;
        parameters.depth                     = context.textures.depth;
        auto& param = parameters.shader;
        param.ibl_scale                      = ibl_scale;
        param.clip2world                     = Transpose(camera.GetViewProjectionMatrixInv());
        param.world2clip                     = Transpose(camera.GetViewProjectionMatrix());
        param.camera_position                = camera.GetPosition();
        param.near_clip                      = camera.GetNearClip();
        param.resolution                     = float2(parameters.output.GetSize());
        param.far_clip                       = camera.GetFarClip();
        param.ssr_roughness_threshold        = ui_config.ssr_roughness_threshold;
        param.ssr_metallic_threshold         = ui_config.ssr_metallic_threshold;
        param.ssr_step_base                  = ui_config.ssr_step_base;
        param.ssr_sample_count               = ui_config.ssr_sample_count;
        param.ssr_is_enable_jitter           = ui_config.ssr_is_enable_jitter;
        param.ssr_is_force_ground_enable_ssr = ui_config.ssr_is_force_ground_enable_ssr;
        return parameters;
    }

    void Record(CommandList& cmd_list, const RecordParameters& parameters) {
        cmd_list
            .Gfx(
                ssr_pipeline,
                parameters.input.tex,
                parameters.normal,
                parameters.depth->GetView(),
                parameters.metal_rough_ao,
                parameters.base_color,
                parameters.sky_specular->GetView(0, parameters.sky_specular->GetNumMips()),
                parameters.env_brdf,
                Sampler(SF_LINEAR, SAM_CLAMP_TO_EDGE),
                Sampler(SF_NEAREST, SAM_CLAMP_TO_EDGE),
                parameters.shader
            )
            .Draw(
                "SSR Pass",
                parameters.output.GetRect2D(),
                RasterTool::GetFullScreenDrawDatas(),
                ColorAttachment(parameters.output.tex)
            );
    }

    void AddToGraph(
        RenderGraph&         graph,
        const RasterContext& context,
        const RasterConfig&  ui_config,
        float3               ibl_scale,
        const Camera&        camera,
        RasterTexture        input_image,
        GraphResources       resources
    );

private:
    SsrPipeline ssr_pipeline;
};

} // namespace Moer::Render::Raster
