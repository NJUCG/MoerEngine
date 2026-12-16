#pragma once

#include "math/Function.h"
#include "misc/Types.h"
#include "scene/camera/Camera.h"
#include "shader/ShaderPipeline.h"
#include "shaderheaders/shared/raster/ShaderParameters.h"
#include "shaderheaders/shared/raster/post_process/ShaderParameters.h"

#include "AoFrameResources.h"
#include "RasterConfig.h"
#include "RasterResource.h"
#include "RasterTool.h"
#include "rendergraph/RenderGraph.h"

namespace Moer::Render::Raster {

class RtaoDenoiserPassPipeline : public RasterPipeline {
public:
    DEFINE_RASTER_PIPELINE_CLASS(RtaoDenoiserPassPipeline);
    static constexpr auto binding_mode = ShaderBindingMode::AutomaticBindless;
    DEFINE_SHADER_TEX(history_ao_tex);
    DEFINE_SHADER_TEX(curr_ao_tex);
    DEFINE_SHADER_TEX(motion_vector_tex);
    DEFINE_SHADER_TEX(current_geometry_tex);
    DEFINE_SHADER_TEX(history_geometry_tex);
    DEFINE_SHADER_SAMPLER(ao_sampler);
    DEFINE_SHADER_CONSTANT(RtaoDenoiserPassParam, param);
    DEFINE_SHADER_ARGS(history_ao_tex, curr_ao_tex, motion_vector_tex, current_geometry_tex, history_geometry_tex, ao_sampler, param);
};

// Reads noisy AO and the last accepted final output, then writes this frame's
// final output directly. AoPass owns temporal acceptance and resource selection.
class RtaoDenoiserPass {
public:
    struct GraphResources {
        RenderGraph::TextureHandle camera_motion_vector{};
        RenderGraph::TextureHandle ao_only{};
        RenderGraph::TextureHandle history_read{};
        RenderGraph::TextureHandle history_write{};
        RenderGraph::TextureHandle current_geometry{};
        RenderGraph::TextureHandle history_geometry{};
    };

    struct RecordParameters {
        AoFrameResources frame{};
        RtaoDenoiserPassParam denoise{};
    };

    RtaoDenoiserPass(RasterContext& context) {
        GfxPsoCreateInfo info(
            RHIRasterizeInfo::Preset(), {}, {RHIColorAttachmentInfo::Preset(context.textures.ao_output_ambient_only.tex->GetFormat())}
        );
        rtao_denoiser_pso = context.manager.Raster()
                                .Vertex("core/utils/FullScreenQuad.hlsl")
                                .Pixel("pipelines/postprocess/denoise/RtaoDenoiser.hlsl")
                                .Build<RtaoDenoiserPassPipeline>(std::move(info));
    }

    [[nodiscard]] RecordParameters Prepare(
        const RasterConfig&     config,
        const Camera&           camera,
        const AoFrameResources& frame
    ) const {
        RecordParameters parameters{};
        parameters.frame = frame;
        auto& param                      = parameters.denoise;
        param.camera_position            = camera.GetPosition();
        param.inv_resolution             = float2(1.0f) / float2(frame.Output().GetSize());
        param.history_ratio              = frame.has_denoised_history ? config.rtao_denoiser_history_ratio : 0.f;
        param.valid_position_threshold   = config.rtao_denoiser_valid_position_threshold;
        param.valid_normal_threshold     = config.rtao_denoiser_valid_normal_threshold;
        param.is_reprojection_enable     = config.rtao_denoiser_reprojection_enable;
        param.is_validation_enable       = config.rtao_denoiser_validation_enable;
        param.is_history_clamp_enable    = config.rtao_denoiser_history_clamp_enable;
        param.is_motion_weighting_enable = config.rtao_denoiser_motion_weighting_enable;
        return parameters;
    }

    void RecordDenoise(CommandList& cmd_list, const RecordParameters& parameters) {
        const auto& frame = parameters.frame;
        cmd_list.Gfx(
                rtao_denoiser_pso, frame.PreviousOutput().tex, frame.EvaluationOutput().tex, frame.camera_motion.tex,
                frame.CurrentGeometry().tex, frame.PreviousGeometry().tex,
                Sampler(SF_LINEAR, frame.half_resolution ? SAM_CLAMP_TO_EDGE : SAM_REPEAT), parameters.denoise
            )
            .Draw(
                "RtaoDenoiser Pass",
                frame.Output().GetRect2D(),
                std::move(RasterTool::GetFullScreenDrawDatas()),
                ColorAttachment(frame.Output().tex)
            );
    }

    void AddToGraph(
        RenderGraph&        graph,
        RasterContext&      context,
        const RasterConfig& ui_config,
        const Camera&       camera,
        AoFrameResources    frame,
        GraphResources      resources
    );

private:
    RtaoDenoiserPassPipeline rtao_denoiser_pso;
};

} // namespace Moer::Render::Raster
