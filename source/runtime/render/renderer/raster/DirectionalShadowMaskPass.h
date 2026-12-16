// 构建延迟光照使用的屏幕空间方向光阴影因子。
#pragma once

#include "misc/Types.h"
#include "shader/ShaderPipeline.h"
#include "shaderheaders/shared/raster/lighting_pass/ShaderParameters.h"

#include "RasterResource.h"
#include "rendergraph/RenderGraph.h"

namespace Moer::Render::Raster {

class DirectionalShadowMaskPassPipeline : public RasterPipeline {
public:
    DEFINE_RASTER_PIPELINE_CLASS(DirectionalShadowMaskPassPipeline);
    static constexpr auto binding_mode = ShaderBindingMode::AutomaticBindless;
    DEFINE_SHADER_TEX(normal_tex);
    DEFINE_SHADER_TEX(depth_tex);
    DEFINE_SHADER_BUFFER(lighting_data);
    DEFINE_SHADER_SAMPLER(surface_sampler);
    DEFINE_SHADER_SAMPLER(depth_sampler);
    DEFINE_SHADER_BINDLESS_ARRAY(bdls);
    DEFINE_SHADER_ARGS(normal_tex, depth_tex, lighting_data, surface_sampler, depth_sampler, bdls);
};

class DirectionalShadowMaskPass {
public:
    struct GraphResources {
        RenderGraph::TextureHandle normal{};
        RenderGraph::TextureHandle depth{};
        RenderGraph::BufferHandle  lighting_data{};
        RenderGraph::TokenHandle   shadow_maps{};
        RenderGraph::TextureHandle shadow_mask{};
    };

    struct RecordParameters {
        TextureRef                                    normal{};
        DepthBufferRef                                depth{};
        StaticArray<DepthBufferRef, CSM_MAX_CASCADES> cascade_shadow_owners{};
        StaticArray<TextureRef, RasterContext::PointShadowData::MAX_POINT_SHADOWS>
            point_shadow_owners{};
        BufferRef        lighting_data{};
        BindlessArrayRef bindless{};
        TextureRef       output{};
        Rect2D           render_area{};
    };

    DirectionalShadowMaskPass(RasterContext& context);

    [[nodiscard]] RecordParameters Prepare(const RasterContext& context) const;
    void Record(CommandList& cmd_list, const RecordParameters& parameters);
    void AddToGraph(
        RenderGraph& graph,
        const RasterContext& context,
        GraphResources resources,
        std::span<const RenderGraph::SetupPassHandle> setup_dependencies = {}
    );

private:
    DirectionalShadowMaskPassPipeline pipeline;
};
} // namespace Moer::Render::Raster
