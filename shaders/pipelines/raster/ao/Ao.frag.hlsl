/**
  * SSAO implementation
  * Reference: GAMES202
  */

#include "shared/ShaderConstants.h"
#include "core/common/Common.hlsl"
#include "shared/raster/ShaderParameters.h"

DEFINE_SHADER_CONSTANT(Moer::AoPipelineParam, param)

#include "pipelines/raster/ao/AoCommon.hlsli"

SamplerState surface_sampler;
SamplerState depth_sampler;
float3 WorldPosition(float2 uv) {
    return WorldPosFromDepth(depth_tex.SampleLevel(depth_sampler, uv, 0), uv, moer_constants.param.clip2world);
}

// Per-pixel hash: 以整数像素坐标为输入，保证相邻像素得到不同的随机值，
// 不依赖 noise texture，彻底避免 UV 采样粒度导致的 screen-fixed pattern。
float2 hash22(float2 pixel, uint sample_idx) {
    float2 p = pixel + float2(float(sample_idx) * 17.0, float(sample_idx) * 31.0);
    p        = frac(p * float2(443.8975, 397.2973));
    p += dot(p.xy, p.yx + 19.19);
    return frac(float2(p.x * p.y, p.x + p.y));
}

// reference: games202 & https://www.shadertoy.com/view/Ms33WB
float CalculateSsao(float2 uv) {
    if (depth_tex.SampleLevel(depth_sampler, uv, 0) <= 0 ||
        moer_constants.param.ssao_sample_count == 0 || moer_constants.param.ssao_max_distance <= 0)
        return 1.0;
    float3 normal   = normalize(Raster::UnpackNormal(normal_tex.SampleLevel(surface_sampler, uv, 0).rgb));
    float3 position = WorldPosition(uv);

    float  ao               = 0.0;
    float2 sample_radius_uv = moer_constants.param.ssao_radius * moer_constants.param.inv_resolution;
    float2 pixel            = floor(uv / moer_constants.param.inv_resolution); // 整数像素坐标

    for (uint i = 0; i < moer_constants.param.ssao_sample_count; i++) {
        float2 offset = hash22(pixel, i) * 2.0 - 1.0;
        float2 sample_uv = uv + offset * sample_radius_uv;
        if (any(sample_uv < 0) || any(sample_uv > 1)) continue;
        float depth = depth_tex.SampleLevel(depth_sampler, sample_uv, 0);
        if (depth <= 0) continue;
        float3 sample_position = WorldPosFromDepth(depth, sample_uv, moer_constants.param.clip2world);

        float3 sample_displacement = sample_position - position;
        float  sample_distance     = length(sample_displacement);
        if (sample_distance <= 1e-6) continue;
        float3 sample_direction    = sample_displacement / sample_distance;

        float radius = moer_constants.param.ssao_max_distance;
        ao += max(0.0, dot(normal, sample_direction) - 0.05) *
              (1.0 - smoothstep(0.5 * radius, radius, sample_distance));
    }
    ao = clamp(1.0 - ao / moer_constants.param.ssao_sample_count * moer_constants.param.ssao_intensity, 0.0, 1.0);

    return ao;
}

AoOutput main(float2 uv : TEXCOORD0) {
    AoOutput output;

    if (moer_constants.param.ao_mode == Moer::EAoMode::SSAO || moer_constants.param.ao_mode == Moer::EAoMode::SSAO_AO_ONLY) {
        output.ambient_only = CalculateSsao(uv);
    } else {
        output.ambient_only = 1.0;
    }

    output.camera_motion_vector = GetCameraMotionVector(uv);
    return output;
}
