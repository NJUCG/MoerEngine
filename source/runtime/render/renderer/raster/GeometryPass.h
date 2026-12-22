// 对场景实例执行可见性剔除，并写入延迟渲染几何缓冲。
#pragma once

#include "math/Function.h"
#include "misc/STL.h"
#include "misc/Types.h"
#include "profile/ProfileScope.h"
#include "rendergraph/RenderGraph.h"
#include "rhi/RHICommon.h"
#include "rhi/RHIResource.h"
#include "scene/camera/Camera.h"
#include "shader/ShaderCommon.h"
#include "shader/ShaderMutation.h"
#include "shader/ShaderPipeline.h"
#include "shader/ShaderResourceManager.h"
#include "shaderheaders/shared/raster/geometry_pass/ShaderParameters.h"

#include "CullingPass.h"
#include "CullingReadbackState.h"
#include "RasterFrameStatus.h"
#include "RasterConfig.h"
#include "RasterResource.h"
#include "RasterTool.h"

#include <memory>

namespace Moer::Render::Raster {

// The attribute mask prevents reads of absent streams. Both binding modes still
// need a valid buffer view, so reuse the position allocation for those streams.
struct GeometryBuffers {
    BufferRef positions;
    BufferRef texcoords;
    BufferRef materials;

    GeometryBuffers() = default;
    explicit GeometryBuffers(const GpuScene::Res& scene) :
        positions(scene.position_buf.buf),
        texcoords(scene.texcoord0_buf.buf ? scene.texcoord0_buf.buf : positions),
        materials(scene.material_buf.buf) {}
};

class GeometryPassPipeline : public RasterPipeline {
public:
    DEFINE_RASTER_PIPELINE_CLASS(GeometryPassPipeline);
    static constexpr auto binding_mode = ShaderBindingMode::AutomaticBindless;
    DEFINE_SHADER_BUFFER(instance_buf);
    DEFINE_SHADER_BUFFER(visible_instance_id_buf);
    DEFINE_SHADER_BUFFER(primitive_buf);
    DEFINE_SHADER_BUFFER(position_buf);
    DEFINE_SHADER_BUFFER(texcoord0_buf);
    DEFINE_SHADER_BUFFER(material_buf);
    DEFINE_SHADER_BUFFER(packed_normal_buf);
    DEFINE_SHADER_BUFFER(packed_tangent_buf);
    DEFINE_SHADER_BINDLESS_ARRAY(bdls);
    DEFINE_SHADER_CONSTANT(GeometryPassParam, param);
    DEFINE_SHADER_ARGS(instance_buf, visible_instance_id_buf, primitive_buf, position_buf, texcoord0_buf, material_buf, packed_normal_buf, packed_tangent_buf, bdls, param);

    MUTATION_BOOL(SHADOW_DEPTH_PASS);
    MUTATION_SET(MutationSet, SHADOW_DEPTH_PASS);
};

class GeometryPass {
public:
    struct GraphResources {
        RenderGraph::TextureHandle hiz_previous{};
        RenderGraph::TextureHandle base_color{};
        RenderGraph::TextureHandle normal{};
        RenderGraph::TextureHandle metal_rough_ao{};
        RenderGraph::TextureHandle emissive{};
        RenderGraph::TextureHandle depth{};
    };

    struct RecordParameters {
        CullingPass::RecordParameters culling{};
        GeometryPassParam              shader{};
        GeometryBuffers                geometry;
        BufferRef                      normals;
        BufferRef                      tangents;
        BindlessArrayRef               bindless{};
        BufferView                     index_buffer{};
        BufferView                     draw_commands{};
        BufferView                     draw_count{};
        uint32                         draw_command_stride = 0;
        uint32                         max_draw_count      = 0;
        Rect2D                         render_area{};
        DepthBufferRef                 depth{};
        TextureRef                     base_color{};
        TextureRef                     normal{};
        TextureRef                     metal_rough_ao{};
        TextureRef                     emissive{};
    };

    GeometryPass(RasterContext& context) : culling_pass(context) {
        RHIDepthStencilStateInfo depth_stencil_info =
            RHIDepthStencilStateInfo::Preset<DepthStencil::DEPTH_WRITE_GREATER>();

        GfxPsoCreateInfo pipeline_info(
            RHIRasterizeInfo::Preset(),
            {},
            context.textures.GBufferAttachments(),
            depth_stencil_info,
            context.textures.depth->GetFormat()
        );

        GeometryPassPipeline::MutationSet mutation_set{};
        mutation_set.SetMutation<GeometryPassPipeline::SHADOW_DEPTH_PASS>(false);

        pipeline = context.manager.Raster()
                       .Vertex("pipelines/raster/geometry/GeometryPass.vert.hlsl", "main", mutation_set)
                       .Pixel("pipelines/raster/geometry/GeometryPass.frag.hlsl", "main", mutation_set)
                       .Build<GeometryPassPipeline>(std::move(pipeline_info));
    }

    [[nodiscard]] RecordParameters Prepare(
        RasterContext&      context,
        const RasterConfig& raster_config,
        const Camera&       camera
    ) {
        MOER_PROFILE_SCOPE("Raster.Prepare.Geometry");
        const auto& gpu_scene_res = context.GetGpuSceneRes();

        const bool use_occlusion_culling = raster_config.enable_occlusion_culling &&
                                           context.hiz_data.previous_valid &&
                                           context.textures.hiz_previous.tex != nullptr &&
                                           context.hiz_data.mip_count > 0;

        // 剔除阶段始终运行以选择 LOD；视锥和 Hi-Z 剔除仍可配置。
        CullingPass::CullingOptions culling_options{
            raster_config.enable_frustum_culling,
            use_occlusion_culling,
            raster_config.cluster_lod_error_threshold,
            raster_config.force_lod_level
        };

        auto culling = culling_pass.Prepare(
            context,
            camera,
            gpu_scene_res,
            context.gpu_culling_buffers.geometry,
            RasterTool::GetGeometryCullingProfileScopeName(),
            culling_options
        );

        GeometryPassParam param{};
        param.world2clip = Transpose(camera.GetViewProjectionMatrix());

        param.enable_alpha_test = raster_config.geometry_enable_alpha_test ? 1 : 0;
        param.alpha_test_blend_pixel_cutoff =
            raster_config.geometry_alpha_test_blend_pixel_cutoff;
        param.debug_visualization_mode =
            static_cast<uint32>(raster_config.geometry_debug_visualization);

        const auto render_area = context.textures.base_color.GetRect2D();
        assert(
            render_area == context.textures.normal.GetRect2D() &&
            render_area == context.textures.metal_rough_ao.GetRect2D()
        );

        const auto& visibility = context.gpu_culling_buffers.geometry;
        return RecordParameters{
            .culling             = std::move(culling),
            .shader              = param,
            .geometry            = GeometryBuffers(gpu_scene_res),
            .normals             = gpu_scene_res.packed_normal_buf.buf ? gpu_scene_res.packed_normal_buf.buf : gpu_scene_res.position_buf.buf,
            .tangents            = gpu_scene_res.packed_tangent_buf.buf ? gpu_scene_res.packed_tangent_buf.buf : gpu_scene_res.position_buf.buf,
            .bindless            = context.bdls,
            .index_buffer        = gpu_scene_res.index_buf.buf->GetView(),
            .draw_commands       = visibility.draw_cmd_buf->GetView(),
            .draw_count          = visibility.GetDrawCountView(),
            .draw_command_stride = visibility.draw_cmd_buf->GetStride(),
            .max_draw_count      = visibility.max_draw_count,
            .render_area         = render_area,
            .depth               = context.textures.depth,
            .base_color          = context.textures.base_color.tex,
            .normal              = context.textures.normal.tex,
            .metal_rough_ao      = context.textures.metal_rough_ao.tex,
            .emissive            = context.textures.emissive.tex
        };
    }

    void RecordDraw(CommandList& cmd_list, const RecordParameters& parameters) {
        cmd_list.PushScopeWithTimeScope(RasterTool::GetGeometryDrawProfileScopeName());
        auto draw_command = cmd_list.Gfx(
            pipeline,
            parameters.culling.instances,
            parameters.culling.visible_instance_ids,
            parameters.culling.primitives,
            parameters.geometry.positions,
            parameters.geometry.texcoords,
            parameters.geometry.materials,
            parameters.normals,
            parameters.tangents,
            parameters.bindless,
            parameters.shader
        );
        draw_command.DrawIndirect(
            "Geometry Pass",
            parameters.render_area,
            {},
            IndexBuffer{parameters.index_buffer, EIndexElementType::IET_UINT32},
            parameters.draw_commands,
            parameters.draw_count,
            parameters.draw_command_stride,
            parameters.max_draw_count,
            DepthAttachment(parameters.depth->GetView().GetTexture()),
            ColorAttachment(parameters.base_color),
            ColorAttachment(parameters.normal),
            ColorAttachment(parameters.metal_rough_ao),
            ColorAttachment(parameters.emissive)
        );
        cmd_list.PopScopeWithTimeScope();
    }

    RenderGraph::PassHandle AddToGraph(
        RenderGraph&        graph,
        RasterContext&      context,
        const RasterConfig& raster_config,
        const Camera&       camera,
        GraphResources      resources,
        CullingStats&       out_stats
    );

private:
    // Converts the raw GPU counters into UI-facing culling statistics.
    static CullingStats ToStatistics(const GpuCullingCounterData& counters) {
        CullingStats stats{};
        stats.total_instances_before     = counters.total_instances_before;
        stats.total_instances_after      = counters.total_instances_after;
        stats.visible_draws              = counters.visible_draws;
        stats.total_draws                = counters.total_draws;
        stats.frustum_culled_instances   = counters.frustum_culled_instances;
        stats.occlusion_culled_instances = counters.occlusion_culled_instances;
        stats.lod_culled_instances       = counters.lod_culled_instances;
        return stats;
    }

    void AddCounterReadback(RenderGraph& graph, BufferView counters, CullingStats& out_stats);

    GpuCullingCounterData                           last_counters{};
    std::shared_ptr<Detail::CullingCounterReadback> pending_readback{};
    GeometryPassPipeline pipeline;
    CullingPass          culling_pass;
};

} // namespace Moer::Render::Raster
