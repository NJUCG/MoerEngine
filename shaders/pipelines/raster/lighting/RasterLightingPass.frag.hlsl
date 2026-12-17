#include "core/common/Bindless.hlsl"
#include "core/common/Common.hlsl"
DECLARE_BINDLESS_RESOURCES()
#include "core/math/ScreenSpace.hlsli"

#include "shared/raster/ShaderParameters.h"
#include "pipelines/raster/environment/EnvironmentLighting.hlsli"
#include "pipelines/raster/lighting/DirectLighting.hlsli"
#include "pipelines/raster/shadows/CSM.hlsli"

#include "features/gaussian/ShadowSampling.hlsli"

Texture2D<float4> sky_specular;
Texture2D<float4> env_brdf;
SamplerState surface_sampler;
Texture2D<float4> lut_ggx_emu;
ConstantBuffer<Moer::LightingData> lighting_data;
Texture2D<float4> gbuffer_base_color;
Texture2D<float4> gbuffer_normal;
Texture2D<float4> gbuffer_metal_rough_ao;
Texture2D<float> gbuffer_depth;
Texture2D<float> shadow_mask;
Texture2D<float4> lut_ggx_eavg;
Texture2D<float3> gbuffer_emissive;
Texture2D<float4> sky_diffuse;
ByteAddressBuffer light_buf;
#include "shared/raster/lighting_pass/Constants.h"
DEFINE_SHADER_CONSTANTS(LIGHTING_PASS_CONSTANTS)

struct LightingOutput {
    float4 color : SV_TARGET0;
    float4 indirect_diffuse : SV_TARGET1; // RGB before occlusion, A = material visibility
};

LightingOutput main(float2 in_uv : TEXCOORD0, float4 screen : SV_POSITION) {
    LightingOutput output = (LightingOutput)0;
    int3 pixel = int3(screen.xy, 0);
    float depth = gbuffer_depth.Load(pixel);
    if (depth <= 0.0)
        return output; // Reverse-Z background is filled by the sky pass.

    float3 albedo = gbuffer_base_color.Load(pixel).rgb;
    float3 mra = gbuffer_metal_rough_ao.Load(pixel).rgb;
    float3 emissive = gbuffer_emissive.Load(pixel).rgb;
    float3 N = normalize(Raster::UnpackNormal(gbuffer_normal.Load(pixel).rgb));
    float3 position = WorldPosFromDepth(depth, in_uv, lighting_data.clip2world);
    float3 V = normalize(lighting_data.camera_position - position);
    float NoV = saturate(dot(N, V));

    BRDFContext brdf_ctx;
    brdf_ctx.Init(
        mra.y, albedo, mra.x, N, V,
        lut_ggx_emu.SampleLevel(surface_sampler, float2(NoV, mra.y), 0).rgb,
        lut_ggx_eavg.SampleLevel(surface_sampler, float2(0.0, mra.y), 0).rgb
    );

    brdf_ctx.SetConfig(
        lighting_data.brdf_enable_multi_scatter,
        lighting_data.brdf_NDF_mode,
        lighting_data.brdf_G_mode,
        lighting_data.brdf_G_is_ibl
    );

    // - Shadow
    float shadow = shadow_mask.Load(pixel);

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
        float mesh_visibility = ShadowVisibility(i, lighting_data.shadow_light_index, shadow);
        light_ctx.AccumulateLight(light, mesh_visibility * gs_shadow, lut_ggx_emu, surface_sampler);
    }

    float3 sky = sky_diffuse.SampleLevel(surface_sampler, SkyUV(N), 0).rgb * moer_constants.param.ibl_scale;
    float3 ambient = light_ctx.ambient;
    if (moer_constants.param.enable_extra_ambient)
        ambient += moer_constants.extra_ambient_intensity * moer_constants.param.extra_ambient_color;

    float3 indirect = brdf_ctx.diffuse_color * (sky + ambient);
    float3 specular = 0;
    // With SSR enabled the reflection pass resolves the same lobe once, including misses.
    if (!moer_constants.param.defer_specular) {
        float3 env = PrefilteredSky(sky_specular, surface_sampler, reflect(-V, N), mra.y) *
                     moer_constants.param.ibl_scale;
        specular = env * EnvironmentSpecularWeight(env_brdf, surface_sampler, brdf_ctx.F0, NoV, mra.y, mra.z);
    }

    uint view = moer_constants.param.shading_mode;
    float3 color = 0;
    if (view == Moer::EShadingMode::DEFAULT_PBR || view == Moer::EShadingMode::DIRECT_DIFFUSE)
        color += light_ctx.direct.diffuse;
    if (view == Moer::EShadingMode::DEFAULT_PBR || view == Moer::EShadingMode::DIRECT_SPECULAR)
        color += light_ctx.direct.specular;
    if (view == Moer::EShadingMode::DEFAULT_PBR || view == Moer::EShadingMode::INDIRECT_SPECULAR)
        color += specular;
    if (view == Moer::EShadingMode::DEFAULT_PBR || view == Moer::EShadingMode::EMISSIVE)
        color += emissive;
    if (view != Moer::EShadingMode::DEFAULT_PBR && view != Moer::EShadingMode::INDIRECT_DIFFUSE)
        indirect = 0;

    if (lighting_data.shadow_csm_visualize_cascade != 0 &&
        (lighting_data.shadow_map_mode == Moer::EShadowMapMode::CSM ||
         lighting_data.shadow_map_mode == Moer::EShadowMapMode::CSM_AUTO)) {
        color = get_cascade_visualize_color(lighting_data, position);
        indirect = 0;
    }

    // TensorRT reads the scene color before dynamic AO in a separate graph.
    if (moer_constants.param.unoccluded_output) {
        color += indirect * mra.z;
        indirect = 0;
    }
    output.color = float4(clamp(color, 0, 65504), 1);
    output.indirect_diffuse = float4(clamp(indirect, 0, 65504), mra.z);
    return output;
}
