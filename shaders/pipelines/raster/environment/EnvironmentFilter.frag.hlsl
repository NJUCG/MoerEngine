#include "core/common/Common.hlsl"
#include "shared/ShaderConstants.h"
#include "shared/raster/ShaderParameters.h"
#include "pipelines/raster/environment/EnvironmentMap.hlsli"

DEFINE_SHADER_CONSTANT(Moer::EnvironmentFilterParam, param)
TextureCube<float4> source_sky;
SamplerState sky_sampler;

float2 Hammersley(uint i, uint count) {
    return float2((i + 0.5) / count, reversebits(i) * 2.3283064365386963e-10);
}

float3 Hemisphere(float azimuth, float cos_theta) {
    float phi = 2.0 * PI * azimuth;
    return float3(cos(phi), sin(phi), 0) * sqrt(saturate(1.0 - cos_theta * cos_theta)) +
           float3(0, 0, cos_theta);
}

float3 SampleGGXHalf(float2 xi, float roughness) {
    float alpha = roughness * roughness;
    float cos_theta = sqrt((1.0 - xi.y) / (1.0 - xi.y + alpha * alpha * xi.y));
    return Hemisphere(xi.x, cos_theta);
}

// Integrate the two coefficients of F0 * A + B with the correlated Smith visibility.
float2 IntegrateBRDF(float NoV, float roughness) {
    float3 V = float3(sqrt(saturate(1.0 - NoV * NoV)), 0, NoV);
    float a = roughness * roughness;
    float gv = sqrt(NoV * NoV * (1.0 - a * a) + a * a);
    float2 result = 0;
    const uint count = 256;
    [loop] for (uint i = 0; i < count; ++i) {
        float3 H = SampleGGXHalf(Hammersley(i, count), roughness);
        float VoH = saturate(dot(V, H));
        float NoL = 2.0 * VoH * H.z - NoV;
        if (NoL <= 0) continue;
        float gl = sqrt(NoL * NoL * (1.0 - a * a) + a * a);
        float weight = 2.0 * NoL * VoH / max(H.z * (NoL * gv + NoV * gl), 1e-7);
        float fc = pow(1.0 - VoH, 5.0);
        result += float2(1.0 - fc, fc) * weight;
    }
    return result / count;
}

float4 main(float2 uv : TEXCOORD0) : SV_TARGET {
    if (moer_constants.param.mode == Moer::EEnvironmentFilter::BRDF)
        return float4(IntegrateBRDF(uv.x, uv.y), 0, 1);

    float3 N = SkyDirection(uv);
    bool diffuse = moer_constants.param.mode == Moer::EEnvironmentFilter::DIFFUSE;
    float roughness = moer_constants.param.roughness;
    if (!diffuse && roughness == 0)
        return source_sky.SampleLevel(sky_sampler, N, 0);

    float3 up = abs(N.z) < 0.999 ? float3(0, 0, 1) : float3(1, 0, 0);
    float3 T = normalize(cross(up, N));
    float3 B = cross(N, T);
    float3 sum = 0;
    float total = 0;
    const uint count = 256;
    [loop] for (uint i = 0; i < count; ++i) {
        float2 xi = Hammersley(i, count);
        // Cosine-weighted samples already include the Lambertian 1/pi.
        float3 L = diffuse ? Hemisphere(xi.x, sqrt(1.0 - xi.y)) :
                             reflect(float3(0, 0, -1), SampleGGXHalf(xi, roughness));
        if (L.z <= 0) continue;
        float weight = diffuse ? 1.0 : L.z;
        sum += weight * source_sky.SampleLevel(sky_sampler, L.x * T + L.y * B + L.z * N, 0).rgb;
        total += weight;
    }
    return float4(sum / max(total, 1e-6), 1);
}
