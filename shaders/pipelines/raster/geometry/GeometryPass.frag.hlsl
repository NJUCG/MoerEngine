#ifndef SHADOW_DEPTH_PASS
#define SHADOW_DEPTH_PASS 0
#endif

#include "core/common/Bindless.hlsl"
#include "core/common/Common.hlsl"
DECLARE_BINDLESS_RESOURCES()
#include "shared/Geometry.h"
#include "shared/raster/ShaderParameters.h"
#include "shared/scene/SharedSceneStruct.h"

#include "materials/Material.hlsli"
#include "pipelines/raster/geometry/GeometryPassCommon.hlsli"

DEFINE_SHADER_CONSTANT(Moer::GeometryPassParam, param)
StructuredBuffer<Moer::GMaterial> material_buf;

void DiscardByAlphaTest(uint material_id, float2 uv) {
    if (moer_constants.param.enable_alpha_test == 0)
        return;

    Moer::GMaterial mat = material_buf[material_id];
    if (mat.alpha_mode == Moer::EAlphaMode::Mask || mat.alpha_mode == Moer::EAlphaMode::Blend) {
        float cutoff = mat.alpha_mode == Moer::EAlphaMode::Mask ?
            mat.alpha_cutoff : moer_constants.param.alpha_test_blend_pixel_cutoff;
        clip(SampleMaterialTexture(mat.albedo_map_hdl, uv).a * mat.albedo_factor.a - cutoff);
    }
}

#if SHADOW_DEPTH_PASS // MARK: ShadowDepthPass

void main(VsOutput input) : SV_TARGET {

    DiscardByAlphaTest(input.material_id, input.texcoord0); // 此处有可能触发discard，直接终止shader
}

#else // MARK: GeometryPass

#include "materials/MetallicRoughness.hlsli"
#include "pipelines/raster/geometry/GBuffer.hlsli"

// Wang hash + HSV 三维散列：将整数 ID 映射为视觉上高对比度且唯一性强的 RGB 颜色
// 使用 H/S/V 三个维度独立变化，比仅变化色相的方案区分度高数十倍
float3 ClusterIdToColor(uint id) {
    uint h = id;
    h = (h ^ 61u) ^ (h >> 16u);
    h = h * 9u;
    h = h ^ (h >> 4u);
    h = h * 0x27d4eb2du;
    h = h ^ (h >> 15u);

    float hue = frac(float(h & 0xFFFFu) / 65535.0);
    float sat = 0.55 + 0.45 * frac(float((h >> 16u) & 0xFFu) / 255.0); // [0.55, 1.0]
    float val = 0.65 + 0.35 * frac(float((h >> 24u) & 0xFFu) / 255.0); // [0.65, 1.0]

    float3 rgb = saturate(abs(frac(hue + float3(0.0, 2.0/3.0, 1.0/3.0)) * 6.0 - 3.0) - 1.0);
    return lerp(float3(1,1,1), rgb, sat) * val;
}

GBufferOutput main(VsOutput input) {

    DiscardByAlphaTest(input.material_id, input.texcoord0); // 此处有可能触发discard，直接终止shader

    // Debug 可视化模式（debug_visualization_mode: 0=off, 1=Cluster ID, 2=frac(UV), 3=顶点法线）
    if (moer_constants.param.debug_visualization_mode > 0) {
        float3 N = normalize(input.normal);
        float3 color = moer_constants.param.debug_visualization_mode == 1 ? ClusterIdToColor(input.primitive_id) :
                       moer_constants.param.debug_visualization_mode == 2 ? float3(frac(input.texcoord0), 0.0) :
                       N * 0.5 + 0.5;
        return EncodeGBuffer(color, N, float3(0, 0.5, 1), 0);
    }

    Moer::GMaterial mat = material_buf[input.material_id];
    float2 uv = input.texcoord0;
    float3 base_color = SampleMaterialTexture(mat.albedo_map_hdl, uv).rgb * mat.albedo_factor.rgb;
    float2 mr = DecodeMetallicRoughness(
        SampleMaterialTexture(mat.metallic_roughness_map_hdl, uv).rgb,
        float2(mat.metallic_factor, mat.roughness_factor)
    );
    float ao = SampleMaterialTexture(mat.ao_map_hdl, uv).r;
    float3 emissive = SampleMaterialTexture(mat.emissive_map_hdl, uv).rgb * mat.emissive_factor;
    float3 N = GetNormalFromNormalMap(
        mat.normal_map_hdl, uv, normalize(input.normal), input.tangent, input.world_position
    );
    return EncodeGBuffer(base_color, N, float3(mr, ao), emissive);
}

#endif // SHADOW_DEPTH_PASS
