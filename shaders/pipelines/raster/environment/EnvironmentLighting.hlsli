#ifndef MOER_RASTER_ENVIRONMENT_LIGHTING
#define MOER_RASTER_ENVIRONMENT_LIGHTING

#include "pipelines/raster/environment/EnvironmentMap.hlsli"

float3 PrefilteredSky(Texture2D<float4> sky_specular, SamplerState surface_sampler, float3 R, float roughness) {
    uint width, height, mips;
    sky_specular.GetDimensions(0, width, height, mips);
    return sky_specular.SampleLevel(surface_sampler, SkyUV(R), roughness * (mips - 1)).rgb;
}

float3 EnvironmentSpecularWeight(
    Texture2D<float4> env_brdf, SamplerState surface_sampler, float3 F0, float NoV, float roughness, float material_ao
) {
    float2 ab = env_brdf.SampleLevel(surface_sampler, float2(NoV, roughness), 0).rg;
    // The rough lobe sees more of the local hemisphere than a mirror reflection.
    float visibility = lerp(1.0, material_ao, roughness * roughness);
    return saturate(F0 * ab.x + ab.y) * visibility;
}

#endif
