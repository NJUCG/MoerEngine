#ifndef MOER_RASTER_SSR_TRACE_HLSLI
#define MOER_RASTER_SSR_TRACE_HLSLI

#include "shared/ShaderConstants.h"
#include "shared/raster/ShaderParameters.h"

DEFINE_SHADER_CONSTANT(Moer::SsrPipelineParam, param)

float LinearizeSsrDepth(float depth) {
    const float near_clip = moer_constants.param.near_clip;
    const float far_clip = moer_constants.param.far_clip;
    return near_clip * far_clip / (far_clip + (1.0 - depth) * (near_clip - far_clip));
}

float SampleSsrViewDepth(Texture2D<float> depth_tex, SamplerState depth_sampler, float2 uv) {
    return LinearizeSsrDepth(depth_tex.SampleLevel(depth_sampler, uv, 0));
}

bool TryProjectSsrPointToScreen(float3 position, out float3 uvd) {
    uvd = 0.f;
    float4 p = mul(moer_constants.param.world2clip, float4(position, 1.0));
    if (!all(isfinite(p)) || p.w <= 0.f) {
        return false;
    }
    p /= p.w;
    // Reverse-Z depth already occupies [0,1]; only xy need the viewport transform.
    uvd = float3(p.x * 0.5 + 0.5, -p.y * 0.5 + 0.5, p.z);
    return all(isfinite(uvd)) && all(uvd >= 0.f) && all(uvd <= 1.f);
}

bool TraceScreenSpaceReflection(
    Texture2D<float> depth_tex,
    SamplerState depth_sampler,
    float3 test_point,
    float3 direction,
    float jitter,
    out float2 hit_uv
) {
    hit_uv = 0.f;
    float3 uvd;

    for (uint i = 0; i < moer_constants.param.ssr_sample_count; i++) {
        float3 last_point = test_point;
        test_point += direction * pow(float(i + 1) + jitter, 1.46); // 使得每次采样步长增加
        // uvd <=> test point in clip space <=> uv + depth
        if (!TryProjectSsrPointToScreen(test_point, uvd)) {
            return false;
        }

        float sample_depth = SampleSsrViewDepth(depth_tex, depth_sampler, uvd.xy);
        float test_depth = LinearizeSsrDepth(uvd.z);

        bool within_depth_thickness = (test_depth - sample_depth) < 0.001 * (1.0 + test_depth * 200.0 + float(i)); // 去除锯齿/波纹

        if (sample_depth < test_depth && within_depth_thickness) {
            direction = test_point - last_point;
            test_point = last_point;
            float s = 1.0;

            // use binary search instead
            // TODO: use HiZ to accelerate
            for (uint j = 0; j < 4; j++) {
                direction *= 0.5;
                test_point += direction * s;
                if (!TryProjectSsrPointToScreen(test_point, uvd)) {
                    return false;
                }
                sample_depth = SampleSsrViewDepth(depth_tex, depth_sampler, uvd.xy);
                test_depth = LinearizeSsrDepth(uvd.z);
                s = (sample_depth < test_depth) ? -1.0 : 1.0;
            }

            hit_uv = uvd.xy;
            return true;
        }
    }

    // Exhausting the sample budget does not establish an intersection.
    return false;
}

#endif // MOER_RASTER_SSR_TRACE_HLSLI
