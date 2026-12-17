/**
  * Screen-space reflections
  * Reference: GAMES202
  */

#include "core/common/Common.hlsl"
#include "core/math/ScreenSpace.hlsli"
#include "materials/MetallicRoughness.hlsli"
#include "pipelines/raster/environment/EnvironmentLighting.hlsli"
#include "pipelines/raster/reflections/SsrTrace.hlsli"

Texture2D<float4> color_tex;
Texture2D<float4> normal_tex;
Texture2D<float> depth_tex;
Texture2D<float4> gbuffer_metal_rough_ao;
Texture2D<float4> gbuffer_base_color;
Texture2D<float4> sky_specular;
Texture2D<float4> env_brdf;
SamplerState surface_sampler;
SamplerState depth_sampler;

bool should_apply_ssr(float3 normal, float2 mr) {
    if (moer_constants.param.ssr_is_force_ground_enable_ssr && normal.y >= 0.999)
        return true;
    return mr.x >= moer_constants.param.ssr_metallic_threshold &&
           mr.y <= moer_constants.param.ssr_roughness_threshold;
}

// to approximate sqrt(x) when x is in [0, 1]
float sqrt1(float x) {
    return x * (2.0 - x);
}

float4 ssr_sample_color(float2 uv) {
    return float4(
        color_tex.SampleLevel(surface_sampler, uv, 0).rgb,
        sqrt1(1.0 - max(abs(uv.x - 0.5), abs(uv.y - 0.5)) * 2.0) // this term will fade ssr effect around the screen
    );
}

float4 main(float2 uv : TEXCOORD0, float4 screen : SV_POSITION) : SV_TARGET {
    int3 pixel = int3(screen.xy, 0);
    float3 color = color_tex.Load(pixel).rgb;
    float depth = depth_tex.Load(pixel);
    if (depth <= 0)
        return float4(color, 1);

    float3 N = normalize(Raster::UnpackNormal(normal_tex.Load(pixel).rgb));
    float3 mra = gbuffer_metal_rough_ao.Load(pixel).rgb;
    float3 F0 = MaterialF0(gbuffer_base_color.Load(pixel).rgb, mra.x);
    float3 position = WorldPosFromDepth(depth, uv, moer_constants.param.clip2world);
    float3 V = normalize(moer_constants.param.camera_position - position);
    float3 R = reflect(-V, N);

    float3 incoming = PrefilteredSky(sky_specular, surface_sampler, R, mra.y) * moer_constants.param.ibl_scale;
    if (should_apply_ssr(N, mra.xy)) {
        float jitter = moer_constants.param.ssr_is_enable_jitter ?
            fmod(uv.x * moer_constants.param.resolution.x + uv.y * moer_constants.param.resolution.y, 4.0) * 0.25 : 0;
        float2 hit_uv;
        if (TraceScreenSpaceReflection(
                depth_tex, depth_sampler,
                position + N * 0.1, R * moer_constants.param.ssr_step_base, jitter, hit_uv
            )) {
            float4 hit = ssr_sample_color(hit_uv);
            incoming = lerp(incoming, hit.rgb, hit.a * (1.0 - mra.y * mra.y));
        }
    }
    float3 specular = incoming *
        EnvironmentSpecularWeight(env_brdf, surface_sampler, F0, saturate(dot(N, V)), mra.y, mra.z);
    return float4(min(color + specular, 65504.0), 1.0);
}
