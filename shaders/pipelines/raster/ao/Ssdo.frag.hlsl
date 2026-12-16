#include "shared/ShaderConstants.h"
#include "core/common/Common.hlsl"

#include "shared/raster/ShaderParameters.h"

DEFINE_SHADER_CONSTANT(Moer::SsdoPipelineParam, param)

#include "pipelines/raster/ao/AoCommon.hlsli"

Texture2D<float4> input_image;
Texture2D<float4> base_color_tex;
Texture2D<float4> mra_tex;
SamplerState surface_sampler;

#include "materials/MetallicRoughness.hlsli"

float random_1to1(float2 seed) {
    return frac(sin(dot(seed, float2(12.9898, 78.233))) * 43758.5453123);
}

float2 random_2to2(float2 seed) {
    return float2(
        frac(sin(dot(seed, float2(12.9898, 78.233))) * 43758.5453123),
        frac(sin(dot(seed, float2(45.123, 98.456))) * 43758.5453123)
    );
}

float3 apply_view_projection(float3 position) {
    float4 p = mul(moer_constants.param.world2clip, float4(position, 1.0));
    if (p.w <= 0.0) return -1.0;
    p /= p.w;
    return float3(p.x * 0.5 + 0.5, -p.y * 0.5 + 0.5, p.z);
}

bool isUvdValid(float3 uv) {
    return uv.x >= 0.0 && uv.x <= 1.0 && uv.y >= 0.0 && uv.y <= 1.0 && uv.z >= 0.0 && uv.z <= 1.0;
}

float4 GetSsdo(float2 uv) {
    AoSurface surface = LoadAoSurface(uv);
    if (!IsAoSurfaceValid(surface)) {
        return float4(0, 0, 0, 1);
    }
    float3 position = WorldPosFromDepth(surface.depth, surface.uv, moer_constants.param.clip2world);

    float  occlusion           = 0.0;
    float3 indirect_light      = float3(0.0, 0.0, 0.0);
    float  ssdo_sample_count_f = (float)moer_constants.param.ssdo_sample_count;

    for (uint i = 0; i < moer_constants.param.ssdo_sample_count; i++) {
        float2 xi                   = random_2to2(uv + float(i) * 0.1);
        float3 hemisphereSampleVec3 = SampleAoCosineHemisphere(surface.normal, xi);

        // 使用抖动的分层采样来计算采样距离
        float sampleScale = ((float)i + random_1to1(uv - float(i))) / ssdo_sample_count_f;
        sampleScale       = lerp(0.01, 1.0, sampleScale * sampleScale);

        float3 sampleWorldPos = position + hemisphereSampleVec3 * moer_constants.param.ssdo_radius * sampleScale;

        float3 sampleUVD = apply_view_projection(sampleWorldPos);

        if (!isUvdValid(sampleUVD)) {
            continue;
        }

        AoSurface sample_surface = LoadAoSurface(sampleUVD.xy);
        if (!IsAoSurfaceValid(sample_surface)) {
            continue;
        }
        // Reverse Z. A surface behind the sampled point cannot block this direction.
        if (sample_surface.depth <= sampleUVD.z + moer_constants.param.ssdo_depth_bias)
            continue;
        float3 delta = WorldPosFromDepth(sample_surface.depth, sample_surface.uv, moer_constants.param.clip2world) - position;
        float distance = length(delta);
        float radius = moer_constants.param.ssdo_max_distance;
        if (distance <= 1e-5 || distance >= radius || dot(delta, surface.normal) <= 0)
            continue;

        float falloff = 1.0 - smoothstep(0.5 * radius, radius, distance);
        occlusion += falloff;
        // Cosine sampling accounts for the receiver. Only a front-facing blocker
        // can send its outgoing radiance back towards the current surface.
        float facing = saturate(dot(sample_surface.normal, -delta / distance));
        if (facing > 0 && moer_constants.param.ssdo_indirect_intensity > 0)
            indirect_light += input_image.SampleLevel(surface_sampler, sample_surface.uv, 0).rgb * (falloff * facing);
    }

    if (moer_constants.param.ssdo_sample_count > 0) {
        occlusion /= ssdo_sample_count_f;
        indirect_light /= ssdo_sample_count_f;
        float3 base_color = base_color_tex.SampleLevel(surface_sampler, surface.uv, 0).rgb;
        float metallic = mra_tex.SampleLevel(surface_sampler, surface.uv, 0).r;
        indirect_light *= DiffuseReflectance(base_color, metallic);
    }

    return float4(
        indirect_light * moer_constants.param.ssdo_indirect_intensity,
        clamp(1.0 - occlusion * moer_constants.param.ssdo_intensity, 0.0, 1.0)
    );
}

struct SsdoOutput {
    float ambient_only : SV_Target0;
    float2 camera_motion_vector : SV_Target1;
    float4 indirect : SV_Target2;
};

SsdoOutput main(float2 uv : TEXCOORD0) {
    SsdoOutput output;

    output.camera_motion_vector = GetCameraMotionVector(uv);

    float4 ssdo_result  = GetSsdo(uv);
    output.ambient_only = ssdo_result.w;
    output.indirect     = float4(ssdo_result.rgb, 1.0);

    return output;
}
