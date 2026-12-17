// 在延迟渲染场景几何体后方绘制环境 cubemap。
#pragma once

#include "shader/ShaderPipeline.h"
#include "shaderheaders/shared/raster/env_and_atmo_pass/ShaderParameters.h"

#include "RasterConfig.h"
#include "RasterResource.h"
#include "rendergraph/RenderGraph.h"

namespace Moer::Render::Raster {

class SkyboxPipeline : public RasterPipeline {
public:
    DEFINE_RASTER_PIPELINE_CLASS(SkyboxPipeline);
    static constexpr auto binding_mode = ShaderBindingMode::AutomaticBindless;
    DEFINE_SHADER_TEX(skybox);
    DEFINE_SHADER_SAMPLER(skybox_sampler);
    DEFINE_SHADER_CONSTANT(SkyboxPassParam, param);
    DEFINE_SHADER_ARGS(skybox, skybox_sampler, param);
};

class SkyboxPass {
public:
    struct GraphResources {
        RenderGraph::TextureHandle depth{};
        RenderGraph::TextureHandle cubemap{};
        RenderGraph::TextureHandle lighting_output{};
    };

    struct RecordParameters {
        bool clear_depth = false;
        SkyboxPassParam         pass_param{};
        TextureRef              cubemap{};
        DepthBufferRef          depth_owner{};
        TextureRef              output{};
        Rect2D                  render_area{};
    };

    SkyboxPass(RasterContext& context);

    [[nodiscard]] static float3 RadianceScale(const SceneUpdateBatch& updates, const RasterConfig& config);
    [[nodiscard]] RecordParameters Prepare(
        const RasterContext& context,
        float3               sky_scale,
        const Camera&        camera
    ) const;
    void Record(CommandList& cmd_list, const RecordParameters& parameters);
    void AddToGraph(
        RenderGraph& graph,
        const RasterContext& context,
        float3 sky_scale,
        const Camera& camera,
        GraphResources resources,
        bool clear_depth = false
    );

private:
    SkyboxPipeline skybox_pipeline;
};
} // namespace Moer::Render::Raster
