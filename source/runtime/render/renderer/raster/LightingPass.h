#pragma once

// 对几何缓冲和方向光阴影遮罩应用延迟 PBR 光照。

#include "misc/Types.h"
#include "shader/ShaderPipeline.h"
#include "shaderheaders/shared/raster/lighting_pass/Constants.h"

#include "RasterConfig.h"
#include "RasterResource.h"
#include "RasterTool.h"
#include "rendergraph/RenderGraph.h"

namespace Moer::Render::Raster {

class PbrMaterialShadingPipeline : public RasterPipeline {
public:
    DEFINE_RASTER_PIPELINE_CLASS(PbrMaterialShadingPipeline);
    static constexpr auto binding_mode = ShaderBindingMode::AutomaticBindless;
    DEFINE_SHADER_TEX(gbuffer_base_color);
    DEFINE_SHADER_TEX(gbuffer_normal);
    DEFINE_SHADER_TEX(gbuffer_metal_rough_ao);
    DEFINE_SHADER_TEX(gbuffer_depth);
    DEFINE_SHADER_TEX(shadow_mask);
    DEFINE_SHADER_TEX(lut_ggx_emu);
    DEFINE_SHADER_TEX(lut_ggx_eavg);
    DEFINE_SHADER_BUFFER(light_buf);
    DEFINE_SHADER_BUFFER(lighting_data);
    DEFINE_SHADER_SAMPLER(surface_sampler);
    DEFINE_SHADER_SAMPLER(depth_sampler);
    DEFINE_SHADER_BINDLESS_ARRAY(bdls);
    DEFINE_SHADER_CONSTANTS(LIGHTING_PASS_CONSTANTS);
    DEFINE_SHADER_ARGS(gbuffer_base_color, gbuffer_normal, gbuffer_metal_rough_ao, gbuffer_depth, shadow_mask, lut_ggx_emu, lut_ggx_eavg, light_buf, lighting_data, surface_sampler, depth_sampler, bdls, param, extra_ambient_intensity);
};

class LightingPass {
public:
    struct GraphResources {
        RenderGraph::TextureHandle base_color{};
        RenderGraph::TextureHandle normal{};
        RenderGraph::TextureHandle metal_rough_ao{};
        RenderGraph::TextureHandle depth{};
        RenderGraph::TextureHandle shadow_mask{};
        RenderGraph::BufferHandle  lighting_data{};
        RenderGraph::TokenHandle   probe_volume{};
        RenderGraph::TextureHandle lighting_output{};
        RenderGraph::BufferHandle  scene_lights{};
        Array<TextureRef>          gaussian_shadow_textures{};
        BufferRef                  gaussian_shadow_data{};
    };

    struct RecordParameters {
        LightingPassParam         pass_param{};
        float                     extra_ambient_intensity = 0.0f;
        BufferRef                 lighting_data{};
        BufferRef                 light_buffer{};
        BindlessArrayRef          bindless{};
        TextureRef                base_color{};
        TextureRef                normal{};
        TextureRef                metal_rough_ao{};
        DepthBufferRef            depth{};
        TextureRef                shadow_mask{};
        TextureRef                lut_ggx_emu{};
        TextureRef                lut_ggx_eavg{};
        TextureRef                output{};
        Rect2D                    render_area{};
    };

    LightingPass(RasterContext& context) {
        GfxPsoCreateInfo pipeline_info(
            RHIRasterizeInfo::Preset(),
            {},
            {RHIColorAttachmentInfo::Preset(context.textures.lighting_output.tex->GetFormat())}
        );

        pipeline = context.manager.Raster()
                       .Vertex("core/utils/FullScreenQuad.hlsl")
                       .Pixel("pipelines/raster/deferred/lighting/RasterLightingPass.frag.hlsl")
                       .Build<PbrMaterialShadingPipeline>(std::move(pipeline_info));
    }

    [[nodiscard]] RecordParameters
    Prepare(const RasterContext& context, const RasterConfig& ui_config) const {
        RecordParameters parameters{};
        auto&            pass_param = parameters.pass_param;
        pass_param.extra_ambient_color     = ui_config.shading_extra_ambient_color;
        parameters.extra_ambient_intensity = ui_config.shading_extra_ambient_intensity;
        pass_param.enable_extra_ambient    = ui_config.shading_enable_extra_ambient;


        const auto& gpu_scene_res     = context.GetGpuSceneRes();

        parameters.lighting_data = context.lighting_data_buffer;
        // No light buffer is allocated for an unlit scene. A zero light count skips all reads.
        parameters.light_buffer         = gpu_scene_res.light_buf.buf ? gpu_scene_res.light_buf.buf : gpu_scene_res.instance_buf.buf;
        parameters.lut_ggx_emu          = context.textures.lut_ggx_emu.tex;
        parameters.lut_ggx_eavg         = context.textures.lut_ggx_eavg.tex;
        parameters.bindless             = context.bdls;
        parameters.base_color           = context.textures.base_color.tex;
        parameters.normal               = context.textures.normal.tex;
        parameters.metal_rough_ao       = context.textures.metal_rough_ao.tex;
        parameters.depth                = context.textures.depth;
        parameters.shadow_mask          = context.textures.shadow_mask.tex;
        parameters.output               = context.textures.lighting_output.tex;
        parameters.render_area          = context.textures.lighting_output.GetRect2D();
        return parameters;
    }

    void Record(CommandList& cmd_list, const RecordParameters& parameters) {
        cmd_list
            .Gfx(
                pipeline,
                parameters.base_color,
                parameters.normal,
                parameters.metal_rough_ao,
                parameters.depth->GetView(),
                parameters.shadow_mask,
                parameters.lut_ggx_emu,
                parameters.lut_ggx_eavg,
                parameters.light_buffer,
                parameters.lighting_data,
                Sampler(SF_LINEAR, SAM_REPEAT),
                Sampler(SF_NEAREST, SAM_CLAMP_TO_EDGE),
                parameters.bindless,
                parameters.pass_param,
                parameters.extra_ambient_intensity
            )
            .Draw(
                "Lighting Pass",
                parameters.render_area,
                std::move(RasterTool::GetFullScreenDrawDatas()),
                ColorAttachment(parameters.output)
            );
    }

    void AddToGraph(
        RenderGraph& graph,
        const RasterContext& context,
        const RasterConfig& ui_config,
        GraphResources resources
    );

private:
    PbrMaterialShadingPipeline pipeline;
};

} // namespace Moer::Render::Raster
