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
    DEFINE_SHADER_SAMPLER(surface_sampler);
    DEFINE_SHADER_SAMPLER(depth_sampler);
    DEFINE_SHADER_CONSTANT(SsrPipelineParam, param);
    DEFINE_SHADER_ARGS(color_tex, normal_tex, depth_tex, gbuffer_metal_rough_ao, surface_sampler, depth_sampler, param);
};

/**
 * MARK: SSR Pass
 * 
 * GUI Help:
 *   You can set `Roughness Threshold` and `Metallic Threshold` to control which material will be reflected.
 *   If you want all materials to be reflected, set `Roughness Threshold` to 0.0 and `Metallic Threshold` to 1.0.
 *   `Force Ground Enable SSR` will force the ground to be reflected, which is useful for testing.
 *   TODO: move the above text to gui
 * 
 * TODO: use HiZ buffer to accelerate SSR (now, a simple heuristic and binary search is used for SSR)
 * TODO: glossy ssr
 * TODO: performance optimization
 * TODO: fix some artifacts (jitter)
 */
class SsrPass {
public:
    struct GraphResources {
        RenderGraph::TextureHandle input{};
        RenderGraph::TextureHandle normal{};
        RenderGraph::TextureHandle depth{};
        RenderGraph::TextureHandle metal_rough_ao{};
        RenderGraph::TextureHandle ssr_output{};
    };

    struct RecordParameters {
        bool                         enabled{false};
        SsrPipelineParam             shader{};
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
                           .Pixel("pipelines/postprocess/lighting_effects/Ssr.hlsl")
                           .Build<SsrPipeline>(std::move(pso_full_screen_info));
    }

    [[nodiscard]] RecordParameters Prepare(
        const RasterContext& context,
        const RasterConfig&  ui_config,
        const Camera&        camera,
        RasterTexture        input_image
    ) const {
        RecordParameters parameters{};
        parameters.enabled  = ui_config.ssr_is_ssr_enabled != 0;
        parameters.input    = std::move(input_image);
        parameters.output = parameters.enabled ? context.textures.ssr_output : parameters.input;
        if (!parameters.enabled) {
            return parameters;
        }

        parameters.normal                    = context.textures.normal.tex;
        parameters.metal_rough_ao            = context.textures.metal_rough_ao.tex;
        parameters.depth                     = context.textures.depth;
        auto& param = parameters.shader;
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
        if (!parameters.enabled) {
            return;
        }
        cmd_list.Gfx(
                    ssr_pipeline, parameters.input.tex, parameters.normal, parameters.depth->GetView(), parameters.metal_rough_ao, Sampler(SF_LINEAR, SAM_REPEAT), Sampler(SF_LINEAR, SAM_CLAMP_TO_EDGE), parameters.shader
        )
            .Draw(
                "SSR Pass",
                parameters.output.GetRect2D(),
                std::move(RasterTool::GetFullScreenDrawDatas()),
                ColorAttachment(parameters.output.tex)
            );
    }

    void AddToGraph(
        RenderGraph&         graph,
        const RasterContext& context,
        const RasterConfig&  ui_config,
        const Camera&        camera,
        RasterTexture        input_image,
        GraphResources       resources
    );

private:
    SsrPipeline ssr_pipeline;
};

} // namespace Moer::Render::Raster
