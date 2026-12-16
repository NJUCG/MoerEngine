#pragma once

// 延迟光照分别输出不受 AO 影响的颜色和间接漫反射。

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
    DEFINE_SHADER_TEX(gbuffer_emissive);
    DEFINE_SHADER_TEX(gbuffer_depth);
    DEFINE_SHADER_TEX(sky_diffuse);
    DEFINE_SHADER_TEX(sky_specular);
    DEFINE_SHADER_TEX(env_brdf);
    DEFINE_SHADER_TEX(shadow_mask);
    DEFINE_SHADER_TEX(lut_ggx_emu);
    DEFINE_SHADER_TEX(lut_ggx_eavg);
    DEFINE_SHADER_BUFFER(light_buf);
    DEFINE_SHADER_BUFFER(lighting_data);
    DEFINE_SHADER_SAMPLER(surface_sampler);
    DEFINE_SHADER_BINDLESS_ARRAY(bdls);
    DEFINE_SHADER_CONSTANTS(LIGHTING_PASS_CONSTANTS);
    DEFINE_SHADER_ARGS(
        gbuffer_base_color, gbuffer_normal, gbuffer_metal_rough_ao, gbuffer_emissive, gbuffer_depth,
        shadow_mask, lut_ggx_emu, lut_ggx_eavg, sky_diffuse, sky_specular, env_brdf,
        light_buf, lighting_data, surface_sampler, bdls, param, extra_ambient_intensity
    );
};

class LightingPass {
public:
    struct GraphResources {
        RenderGraph::TextureHandle base_color{};
        RenderGraph::TextureHandle normal{};
        RenderGraph::TextureHandle metal_rough_ao{};
        RenderGraph::TextureHandle emissive{};
        RenderGraph::TextureHandle depth{};
        RenderGraph::TextureHandle shadow_mask{};
        RenderGraph::BufferHandle  lighting_data{};
        RenderGraph::TextureHandle lighting_output{};
        RenderGraph::TextureHandle indirect_diffuse{};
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
        TextureRef                emissive{};
        DepthBufferRef            depth{};
        TextureRef                shadow_mask{};
        TextureRef                lut_ggx_emu{};
        TextureRef                lut_ggx_eavg{};
        TextureRef                sky_diffuse{};
        TextureRef                sky_specular{};
        TextureRef                env_brdf{};
        TextureRef                output{};
        TextureRef                indirect_diffuse{};
        Rect2D                    render_area{};
    };

    explicit LightingPass(RasterContext& context);

    [[nodiscard]] RecordParameters
    Prepare(const RasterContext& context, const RasterConfig& ui_config, float3 ibl_scale) const {
        RecordParameters parameters{};
        auto&            pass_param = parameters.pass_param;
        pass_param.extra_ambient_color     = ui_config.shading_extra_ambient_color;
        parameters.extra_ambient_intensity = ui_config.shading_extra_ambient_intensity;
        pass_param.enable_extra_ambient    = ui_config.shading_enable_extra_ambient;
        pass_param.ibl_scale               = ibl_scale;
        const auto view = ui_config.IsSsdoDiffuseView() ? EShadingMode::DEFAULT_PBR : ui_config.shading_mode;
        pass_param.shading_mode            = static_cast<uint32>(view);
        pass_param.defer_specular          = ui_config.UseScreenSpaceReflections();
        pass_param.unoccluded_output       = ui_config.ai_is_cuda_enabled;

        const auto& lights              = context.GetGpuSceneRes().light_buf.buf;
        parameters.lighting_data        = context.lighting_data_buffer;
        // A zero light count skips all loads. Bind an existing declared read even for procedural scenes.
        parameters.light_buffer         = lights ? lights : parameters.lighting_data;
        parameters.lut_ggx_emu          = context.textures.lut_ggx_emu.tex;
        parameters.lut_ggx_eavg         = context.textures.lut_ggx_eavg.tex;
        parameters.bindless             = context.bdls;
        parameters.base_color           = context.textures.base_color.tex;
        parameters.normal               = context.textures.normal.tex;
        parameters.metal_rough_ao       = context.textures.metal_rough_ao.tex;
        parameters.emissive             = context.textures.emissive.tex;
        parameters.sky_diffuse          = context.textures.sky_diffuse;
        parameters.sky_specular         = context.textures.sky_specular;
        parameters.env_brdf             = context.textures.env_brdf;
        parameters.indirect_diffuse     = context.textures.indirect_diffuse.tex;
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
                parameters.emissive,
                parameters.depth->GetView(),
                parameters.shadow_mask,
                parameters.lut_ggx_emu,
                parameters.lut_ggx_eavg,
                parameters.sky_diffuse,
                parameters.sky_specular->GetView(0, parameters.sky_specular->GetNumMips()),
                parameters.env_brdf,
                parameters.light_buffer,
                parameters.lighting_data,
                Sampler(SF_LINEAR, SAM_CLAMP_TO_EDGE),
                parameters.bindless,
                parameters.pass_param,
                parameters.extra_ambient_intensity
            )
            .Draw(
                "Lighting Pass",
                parameters.render_area,
                RasterTool::GetFullScreenDrawDatas(),
                ColorAttachment(parameters.output),
                ColorAttachment(parameters.indirect_diffuse)
            );
    }

    void AddUploadToGraph(
        RenderGraph&            graph,
        const RasterContext&    context,
        const SceneUpdateBatch& updates,
        const RasterConfig&     config,
        const Camera&           camera,
        RenderGraph::BufferHandle output
    ) const;

    void AddToGraph(
        RenderGraph& graph,
        const RasterContext& context,
        const RasterConfig& ui_config,
        float3 ibl_scale,
        GraphResources resources
    );

private:
    PbrMaterialShadingPipeline pipeline;
};

} // namespace Moer::Render::Raster
