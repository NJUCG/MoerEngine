#include "RTResource.h"
#include "misc/Types.h"
#include "renderer/common/GraphResourceBoundary.h"

#include "Configs.h"
#include "PixelFormat.h"
#include "PreprocessLightPass.h"
#include "ShaderUtils.h"
#include "math/Function.h"
#include "rhi/RHI.h"
#include "rhi/RHICommand.h"
#include <algorithm>
#include <utility>
#include <vector>

#include "rhi/RHICommon.h"
#include "rhi/RHIResource.h"
#include "scene/Scene.h"
#include "shaderheaders/shared/lighting/ShaderParameters.h"

namespace Moer::Render::Raytracing {

RTContext::RTContext(
    ShaderUtils&               _sd_utils,
    ImportanceSamplingContext& _is_ctx,
    BindlessArrayRef           _bdls_array
) :
    is_ctx(_is_ctx),
    sd_utils(_sd_utils),
    bdls(_bdls_array) {

    RenderDevice& device = RenderDevice::Get();
    neighbor_offset_buf  = device.CreateBuffer<byte>(
        "Raytracing::neighbor_offset_buf",
        is_ctx.GetNeighborOffsetCnt() * 2,
        EBufferUsageFlags::UNORDERED_ACCESS | EBufferUsageFlags::TEXTURE_BUFFER,
        PF_R8G8_SNORM
    );
}

void RTContext::SetBindlessHandles(const GpuScene::Res& gpu_scene_res) {
    bindless_handles.light_buf_hdl          = gpu_scene_res.light_buf.hdl;
    bindless_handles.material_buf_hdl       = gpu_scene_res.material_buf.hdl;
    bindless_handles.primitive_buf_hdl      = gpu_scene_res.primitive_buf.hdl;
    bindless_handles.instance_buf_hdl       = gpu_scene_res.instance_buf.hdl;
    bindless_handles.position_buf_hdl       = gpu_scene_res.position_buf.hdl;
    bindless_handles.packed_normal_buf_hdl  = gpu_scene_res.packed_normal_buf.hdl;
    bindless_handles.packed_tangent_buf_hdl = gpu_scene_res.packed_tangent_buf.hdl;
    bindless_handles.texcoord0_buf_hdl      = gpu_scene_res.texcoord0_buf.hdl;
    bindless_handles.index_buf_hdl          = gpu_scene_res.index_buf.hdl;

    // RT 专用（mesh-level BLAS 方案）
    bindless_handles.rt_instance_buf_hdl        = gpu_scene_res.rt_instance_buf.hdl;
    bindless_handles.rt_primitive_table_buf_hdl = gpu_scene_res.rt_primitive_table_buf.hdl;

    bindless_resources.light_buf              = gpu_scene_res.light_buf.buf;
    bindless_resources.material_buf           = gpu_scene_res.material_buf.buf;
    bindless_resources.primitive_buf          = gpu_scene_res.primitive_buf.buf;
    bindless_resources.instance_buf           = gpu_scene_res.instance_buf.buf;
    bindless_resources.position_buf           = gpu_scene_res.position_buf.buf;
    bindless_resources.packed_normal_buf      = gpu_scene_res.packed_normal_buf.buf;
    bindless_resources.packed_tangent_buf     = gpu_scene_res.packed_tangent_buf.buf;
    bindless_resources.texcoord0_buf          = gpu_scene_res.texcoord0_buf.buf;
    bindless_resources.index_buf              = gpu_scene_res.index_buf.buf;
    bindless_resources.rt_instance_buf        = gpu_scene_res.rt_instance_buf.buf;
    bindless_resources.rt_primitive_table_buf = gpu_scene_res.rt_primitive_table_buf.buf;

    bindless_resources.material_textures.clear();
    bindless_resources.material_textures.reserve(gpu_scene_res.texture_array.size());
    for (const TextureWithHandle& texture : gpu_scene_res.texture_array) {
        if (texture.tex) {
            bindless_resources.material_textures.emplace_back(texture.tex);
        }
    }
}

void RTContext::SetResolution(uint2 resolution) {
    RenderDevice& device = RenderDevice::Get();
    std::vector<TextureRef> initialized;
    const auto create = [&](std::string_view name, EPixelFormat format,
                            ETextureUsageFlags usage = ETextureUsageFlags::UNORDERED_ACCESS) {
        return initialized.emplace_back(
            device.CreateTexture(name, Extent2D(resolution), format, usage | ETextureUsageFlags::SAMPLED)
        );
    };

    frame_rt.view_depth              = create("view_depth", PF_R32_SFLOAT);
    frame_rt.diffuse_albedo          = create("diffuse_albedo", PF_R32_UINT);
    frame_rt.specular_roughness      = create("specular_roughness", PF_R32_UINT);
    frame_rt.normal                  = create("normal", PF_R32_UINT);
    frame_rt.emission                = create("emission", PF_R16G16B16A16_SFLOAT);
    frame_rt.motion                  = create("motion", PF_R16G16B16A16_SFLOAT);
    frame_rt.clip_depth              = create("clip_depth", PF_R32_SFLOAT);
    frame_rt.prev_view_depth         = create("prev_view_depth", PF_R32_SFLOAT);
    frame_rt.prev_diffuse_albedo     = create("prev_diffuse_albedo", PF_R32_UINT);
    frame_rt.prev_specular_roughness = create("prev_specular_roughness", PF_R32_UINT);
    frame_rt.prev_normal             = create("prev_normal", PF_R32_UINT);

    frame_rt.normal_roughness          = create("normal_roughness", PF_R8G8B8A8_UNORM);
    frame_rt.diffuse_lighting          = create("diffuse_lighting", PF_R16G16B16A16_SFLOAT);
    frame_rt.specular_lighting         = create("specular_lighting", PF_R16G16B16A16_SFLOAT);
    frame_rt.denoised_diffuse_lighting = create("denoised_diffuse_lighting", PF_R16G16B16A16_SFLOAT);
    frame_rt.denoised_specular_lighting = create("denoised_specular_lighting", PF_R16G16B16A16_SFLOAT);

    frame_rt.debug_color = create("debug_color", PF_R8G8B8A8_UNORM);
    frame_rt.ldr_color   = create(
        "ldr_color", PF_R8G8B8A8_UNORM, ETextureUsageFlags::COLOR_ATTACHMENT | ETextureUsageFlags::TRANSFER_SRC
    );
    frame_rt.hdr_color           = create("hdr_color", PF_R16G16B16A16_SFLOAT);
    frame_rt.feedback_color_ping = create("feedback_color", PF_R16G16B16A16_SNORM);
    frame_rt.feedback_color_pong = create("rw_feedback_color", PF_R16G16B16A16_SNORM);
    frame_rt.resolved_color      = create(
        "resolved_color", PF_R16G16B16A16_SFLOAT,
        ETextureUsageFlags::UNORDERED_ACCESS | ETextureUsageFlags::TRANSFER_SRC
    );

    InitializeGraphicsTextures(initialized);
    Sampler spl{ESamplerFilter::SF_LINEAR, ESamplerAddressMode::SAM_CLAMP_TO_EDGE};
    AllocateAndFreeBdlsIfNeeded(bindless_handles.gbuffer_depth, frame_rt.view_depth->GetView(), spl);
    AllocateAndFreeBdlsIfNeeded(bindless_handles.gbuffer_normal, frame_rt.normal->GetView(), spl);
    AllocateAndFreeBdlsIfNeeded(
        bindless_handles.gbuffer_diffuse_albedo, frame_rt.diffuse_albedo->GetView(), spl
    );
    AllocateAndFreeBdlsIfNeeded(
        bindless_handles.gbuffer_specular_roughness, frame_rt.specular_roughness->GetView(), spl
    );
    AllocateAndFreeBdlsIfNeeded(bindless_handles.motion, frame_rt.motion->GetView(), spl);

    AllocateAndFreeBdlsIfNeeded(
        bindless_handles.gbuffer_prev_depth, frame_rt.prev_view_depth->GetView(), spl
    );
    AllocateAndFreeBdlsIfNeeded(bindless_handles.gbuffer_prev_normal, frame_rt.prev_normal->GetView(), spl);
    AllocateAndFreeBdlsIfNeeded(
        bindless_handles.gbuffer_prev_diffuse_albedo, frame_rt.prev_diffuse_albedo->GetView(), spl
    );
    AllocateAndFreeBdlsIfNeeded(
        bindless_handles.gbuffer_prev_specular_roughness, frame_rt.prev_specular_roughness->GetView(), spl
    );
    AllocateAndFreeBdlsIfNeeded(
        bindless_handles.denoiser_normal_roughness, frame_rt.normal_roughness->GetView(), spl
    );
    b_current_frame = true;
}

void RTContext::FillLowDiscrepancySequence(CommandList& _cmd_list) {
    GenLowDiscrepancySequenceParam param;
    param.num_dimensions = 2;
    param.num_samples    = is_ctx.GetNeighborOffsetCnt();
    sd_utils.GenerateLowDiscrepancySequence(_cmd_list, param, neighbor_offset_buf->GetView());
}

void RTContext::CreateEnvMapResources(const TextureRef& source, CommandList& commands) {
    RenderDevice& device = RenderDevice::Get();
    env_map = device.CreateTexture(
        source->GetName(),
        Extent3D(source->GetExtent()),
        PF_R16G16B16A16_SFLOAT,
        ETextureUsageFlags::SAMPLED | ETextureUsageFlags::UNORDERED_ACCESS,
        source->GetNumMips()
    );
    InitializeGraphicsTexture(env_map);
    sd_utils.SampleTextureCS(commands, source->GetView(0, 1), env_map->GetView(0, 1));
    AllocateAndFreeBdlsIfNeeded(
        scene_params.env_map_handle,
        env_map->GetView(0, env_map->GetNumMips()),
        Sampler{SF_CUBIC, SAM_REPEAT}
    );

    Array<TextureView> mips;
    for (uint32 mip = 0; mip < env_map->GetNumMips(); ++mip) {
        mips.push_back(env_map->GetView(mip));
    }
    sd_utils.GenerateMips(commands, mips);

    const uint2 extent = env_map->GetExtent().xy;
    // env_pdf_tex 需要完整的 mip 链（SamplePdfMip 从最高 mip 向下采样），
    // 不能使用原始 env map 的 mip 数量（通常只有 1 级）
    uint32 full_mip_count = uint32(std::floor(std::log2(float(std::max(extent.x, extent.y))))) + 1;

    mips.clear();
    env_pdf_tex = device.CreateTexture(
        "env_pdf_tex",
        Extent2D(extent.x, extent.y),
        PF_R16_SFLOAT,
        ETextureUsageFlags::UNORDERED_ACCESS | ETextureUsageFlags::SAMPLED,
        full_mip_count
    );

    for (int i = 0; i < env_pdf_tex->GetNumMips(); ++i) {
        mips.push_back(env_pdf_tex->GetView(i));
    }
    InitializeGraphicsTexture(env_pdf_tex);
    sd_utils.GenerateMipPdf(commands, env_map, mips);

    AllocateAndFreeBdlsIfNeeded(
        bindless_handles.env_pdf,
        env_pdf_tex->GetView(0, env_pdf_tex->GetNumMips()),
        Sampler{ESamplerFilter::SF_LINEAR, ESamplerAddressMode::SAM_CLAMP_TO_EDGE}
    );
    scene_params.enable_env_map = 1;
    scene_params.env_map_scale = 1.f;
    scene_params.env_map_rotation = 0.f;
}

void RTContext::CreateBuffersIfNeeded(
    uint32 _num_emissive_meshes,
    uint32 _num_emissive_triangles,
    uint32 _num_prim_lights,
    uint32 _max_primitives
) {

    RenderDevice& device   = RenderDevice::Get();
    uint32        task_num = Max(1u, _num_emissive_meshes + _num_prim_lights);

    if (!task_buf || task_num > task_buf->GetNumElement()) {
        task_buf = device.CreateBuffer<PrepareLightsTask>(
            "Raytracing::task_buf", task_num, EBufferUsageFlags::UNORDERED_ACCESS
        );
    }

    const uint32 max_local_lights  = Max(1u, _num_emissive_triangles + _num_prim_lights);
    const uint32 light_buf_element = max_local_lights * 2;

    if (!light_mapping_buf || !light_data_buf || light_buf_element > light_mapping_buf->GetNumElement() ||
        light_buf_element > light_data_buf->GetNumElement()) {
        light_mapping_buf = device.CreateBuffer<uint32>(
            "Raytracing::light_mapping_buf", light_buf_element, EBufferUsageFlags::UNORDERED_ACCESS
        );
        light_data_buf = device.CreateBuffer<PolymorphicLightInfo>(
            "Raytracing::light_data_buf", light_buf_element, EBufferUsageFlags::UNORDERED_ACCESS
        );

        AllocateAndFreeBdlsIfNeeded(bindless_handles.light_index, light_mapping_buf->GetView());
        AllocateAndFreeBdlsIfNeeded(bindless_handles.poly_light_data, light_data_buf->GetView());
    }

    const uint32 prim_light_buf_size = Max(1u, _num_prim_lights);
    if (!prim_light_buf || prim_light_buf_size > prim_light_buf->GetNumElement()) {
        prim_light_buf = device.CreateBuffer<PolymorphicLightInfo>(
            "Raytracing::prim_light_buf", prim_light_buf_size, EBufferUsageFlags::UNORDERED_ACCESS
        );
    }

    const uint32 primitive_capacity = Max(1u, _max_primitives);
    if (!primitive_to_light_buf || primitive_capacity > primitive_to_light_buf->GetNumElement()) {
        primitive_to_light_buf = device.CreateBuffer<uint32>(
            "Raytracing::primitive_to_light_buf", primitive_capacity, EBufferUsageFlags::UNORDERED_ACCESS
        );
        AllocateAndFreeBdlsIfNeeded(bindless_handles.primitive_to_light, primitive_to_light_buf->GetView());
    }
    {
        // 计算 texture 尺寸
        uint32 texture_width  = RoundUpToPowerOf2(uint32(ceil(sqrt(double(light_buf_element)))));
        uint32 texture_height = RoundUpToPowerOf2(uint32(ceil(double(light_buf_element) / texture_width)));
        assert(texture_width > 0 && texture_height > 0 && "Texture dimensions must be greater than 0");
        uint32 mips = Max(1u, uint32(log2(Max(texture_width, texture_height))) + 1u);

        if (!local_light_pdf_tex || texture_height != local_light_pdf_tex->GetExtent().y ||
            texture_width != local_light_pdf_tex->GetExtent().x) {
            local_light_pdf_mips.clear();
            local_light_pdf_tex = device.CreateTexture(
                "local_light_pdf_tex",
                Extent2D(texture_width, texture_height),
                PF_R16_SFLOAT,
                ETextureUsageFlags::UNORDERED_ACCESS | ETextureUsageFlags::SAMPLED,
                mips
            );

            for (int i = 0; i < local_light_pdf_tex->GetNumMips(); ++i) {
                local_light_pdf_mips.push_back(local_light_pdf_tex->GetView(i));
            }

            AllocateAndFreeBdlsIfNeeded(
                bindless_handles.local_light_pdf,
                local_light_pdf_tex->GetView(0, local_light_pdf_tex->GetNumMips()),
                Sampler{ESamplerFilter::SF_LINEAR, ESamplerAddressMode::SAM_CLAMP_TO_EDGE}
            );
        }
    }
}

void RTContext::AllocateAndFreeBdlsIfNeeded(uint32& _target, const TextureView& _view, Sampler _sampler) {
    if (_target) {
        bdls->UnbindTexture(_target);
        allocated_bdls_tex.erase(_target);
    }
    _target = bdls->AllocateSampledTexture(_view, _sampler);
    allocated_bdls_tex.insert(_target);
}

void RTContext::AllocateAndFreeBdlsIfNeeded(uint32& _target, const BufferView& _view) {
    if (_target) {
        bdls->UnbindBuffer(_target);
        allocated_bdls_buf.erase(_target);
    }
    _target = bdls->AllocateBuffer(_view);
    allocated_bdls_buf.insert(_target);
}

void RTContext::Tick(Camera& _camera, float2 _jitter) {
    auto& device = RenderDevice::Get();
    prev_view    = main_view;

    float2 delta = 2.f / float2(frame_rt.ldr_color->GetExtent().xy);

    const float4x4 view = _camera.GetViewMatrix();
    const float4x4 jitter = MakeTranslation(_jitter.x * delta.x, -_jitter.y * delta.y, 0.f);
    const float4x4 proj = jitter * _camera.GetProjectionMatrix();
    const float4x4 world_to_clip = proj * view;
    main_view.view2world = Transpose(_camera.GetToWorldMatrix());
    main_view.world2view = Transpose(view);
    main_view.view2clip  = Transpose(proj);
    main_view.clip2view  = Transpose(Inverse(proj));
    main_view.clip2world = Transpose(Inverse(world_to_clip));
    main_view.world2clip = Transpose(world_to_clip);
    main_view.frustum  = _camera.GetFrustum();
    main_view.near_far = float2(_camera.GetNearClip(), _camera.GetFarClip());
    main_view.rect =
        float2(is_ctx.GetReSTIRDIConfig().render_width, is_ctx.GetReSTIRDIConfig().render_height);
    main_view.inv_rect          = float2(1.f / main_view.rect.x, 1.f / main_view.rect.y);
    main_view.dir_or_pos        = float4(_camera.GetPosition(), 1.f);
    main_view.clip2window_scale = float2(0.5f * main_view.rect.x, -0.5f * main_view.rect.y);
    main_view.clip2window_bias  = float2(0.5f * main_view.rect.x, 0.5f * main_view.rect.y);
    main_view.window2clip_scale = float2(2.f / main_view.rect.x, -2.f / main_view.rect.y);
    main_view.window2clip_bias  = float2(-1.f, 1.f);
    main_view.jitter            = _jitter;

    const uint32 reservoir_count =
        is_ctx.GetReSTIRDIRuntimeConfig().reservoir_buffer_params.block_array_pitch *
        s_num_restirdi_reservoir_buffer;
    if (!light_reservoir_buf || reservoir_count > light_reservoir_buf->GetNumElement()) {
        light_reservoir_buf = device.CreateBuffer<DI::PackedReservoir>(
            "Raytracing::light_reservoir_buf", reservoir_count, EBufferUsageFlags::UNORDERED_ACCESS
        );
    }

    const uint32 ris_count = 2 * std::max(is_ctx.GetRISSlotCount(), 1u);
    if (!ris_buf || ris_count > ris_buf->GetNumElement()) {
        ris_buf = device.CreateBuffer<uint32>(
            "Raytracing::ris_buf", ris_count, EBufferUsageFlags::UNORDERED_ACCESS
        );
        ris_light_data_buf = device.CreateBuffer<uint4>(
            "Raytracing::ris_light_data_buf", ris_count, EBufferUsageFlags::UNORDERED_ACCESS
        );
    }
}

void RTContext::AdvanceFrame() {
    b_current_frame = !b_current_frame;
    std::swap(bindless_handles.gbuffer_normal, bindless_handles.gbuffer_prev_normal);
    std::swap(bindless_handles.gbuffer_depth, bindless_handles.gbuffer_prev_depth);
    std::swap(bindless_handles.gbuffer_diffuse_albedo, bindless_handles.gbuffer_prev_diffuse_albedo);
    std::swap(bindless_handles.gbuffer_specular_roughness, bindless_handles.gbuffer_prev_specular_roughness);
}
}; // namespace Moer::Render::Raytracing
