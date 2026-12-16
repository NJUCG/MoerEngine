#include "core/common/Bindless.hlsl"
#include "core/common/Common.hlsl"
DECLARE_BINDLESS_RESOURCES()
#include "pipelines/RasterCommon.hlsli"

#include "materials/Brdf.hlsli"
#include "pipelines/raster/deferred/lighting/Lighting.hlsli"
#include "pipelines/raster/deferred/lighting/ProbeGI.hlsli"
#include "pipelines/raster/deferred/lighting/shadows/CSM.hlsli"

#include "shared/raster/ShaderParameters.h"
#include "features/gaussian/ShadowSampling.hlsli"

ConstantBuffer<Moer::LightingData> lighting_data;
Texture2D<float4> gbuffer_base_color;
Texture2D<float4> gbuffer_normal;
Texture2D<float4> gbuffer_metal_rough_ao;
Texture2D<float> gbuffer_depth;
Texture2D<float> shadow_mask;
Texture2D<float4> lut_ggx_eavg;
SamplerState depth_sampler;
ByteAddressBuffer light_buf;
#include "shared/raster/lighting_pass/Constants.h"
DEFINE_SHADER_CONSTANTS(LIGHTING_PASS_CONSTANTS)

float4 main(float2 in_uv : TEXCOORD0) : SV_TARGET {
    // MARK: GBuffer
    float3 albedo = gbuffer_base_color.Sample(surface_sampler, in_uv).rgb;
    float3 metal_rough_ao = gbuffer_metal_rough_ao.Sample(surface_sampler, in_uv).rgb;
    float  depth = gbuffer_depth.Sample(depth_sampler, in_uv);
    float3 N = normalize(
        Raster::UnpackNormal(gbuffer_normal.Sample(surface_sampler, in_uv).rgb)
    ); // 因为法线mipmap不满足线性关系，所以这里需要normalize
    float3 position = WorldPosFromDepth(depth, in_uv, lighting_data.clip2world);
    float metallic = metal_rough_ao.x;
    float roughness = metal_rough_ao.y;

    // - Lights

    // MARK: Skybox(Deprecated)
    if (depth == 0.0) {
        return float4(1.0, 0.0, 0.0, 1.0);
    }
    float3 V   = normalize(lighting_data.camera_position - position.xyz);
    float  NoV = saturate(dot(N, V));

    BRDFContext brdf_ctx;
    brdf_ctx.Init(
        roughness,
        albedo,
        metallic,
        N,
        V,
        lut_ggx_emu.Sample(surface_sampler, float2(NoV, roughness)).rgb,
        lut_ggx_eavg.Sample(surface_sampler, float2(0.0, roughness)).rgb
    );

    brdf_ctx.SetConfig(
        lighting_data.brdf_enable_multi_scatter,
        lighting_data.brdf_NDF_mode,
        lighting_data.brdf_G_mode,
        lighting_data.brdf_G_is_ibl
    );

    // - Shadow
    float shadow = shadow_mask.Sample(surface_sampler, in_uv);

    // MARK: Shading
    LightContext light_ctx;
    light_ctx.Init(brdf_ctx, position);

    float gaussian_visibility = 1;
    Moer::GaussianShadowData gaussian_shadow = (Moer::GaussianShadowData)0;
    if (lighting_data.gaussian_shadow.y != 0) {
        gaussian_shadow = LoadGaussianShadowData(lighting_data.gaussian_shadow.x);
        gaussian_visibility = GaussianShadowVisibility(gaussian_shadow, gaussian_shadow.gaussian_maps, position);
    }
    for (uint i = 0; i < lighting_data.light_count; i++) {
        Moer::GLight light = light_buf.Load<Moer::GLight>(i * sizeof(Moer::GLight));

        float gs_shadow = 1;
        if (light.type == Moer::ELightType::Directional) {
            if (i == gaussian_shadow.light_indices.x && gaussian_shadow.config.x == 1)
                gs_shadow = gaussian_visibility;
        } else if (light.type == Moer::ELightType::Point) {
            if (i == gaussian_shadow.light_indices.y && gaussian_shadow.config.x == 2)
                gs_shadow = gaussian_visibility;
        }
        light_ctx.AccumulateLight(light, shadow, gs_shadow);
    }

    float3 color = light_ctx.GetResult();

    float3 probe_gi = ProbeGIEvaluateDiffuse(lighting_data, position, N, brdf_ctx.albedo, metallic, shadow);
    color += probe_gi;

    if (moer_constants.param.enable_extra_ambient) {
        color += moer_constants.extra_ambient_intensity * moer_constants.param.extra_ambient_color * brdf_ctx.albedo;
    }

    color = max(color, 0.0);

    if (
        lighting_data.shadow_csm_visualize_cascade != 0
        && (lighting_data.shadow_map_mode == Moer::EShadowMapMode::CSM
            || lighting_data.shadow_map_mode == Moer::EShadowMapMode::CSM_AUTO)
    ) {
        color = get_cascade_visualize_color(lighting_data, position);
    }

    if (lighting_data.probe_system_config.y == 3 && ProbeGIIsEnabled(lighting_data)) {
        color = probe_gi * lighting_data.probe_system_debug.x;
    } else if (lighting_data.probe_system_config.y != 0 && ProbeGIIsEnabled(lighting_data)) {
        color = ProbeGIGetDebugColor(lighting_data, position, N);
    }

    return float4(color, 1.0);
}
