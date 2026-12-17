#ifndef MOER_RASTER_DIRECT_LIGHTING_HLSLI
#define MOER_RASTER_DIRECT_LIGHTING_HLSLI

#include "materials/Brdf.hlsli"
#include "shared/scene/SharedSceneStruct.h"

float ShadowVisibility(uint light_index, uint shadow_light_index, float mask) {
    return light_index == shadow_light_index ? mask : 1.0;
}

struct LightContext {
    BRDFContext brdf;
    float3 position;
    DirectLighting direct;
    float3 ambient;

    void Init(BRDFContext material, float3 world_pos) {
        brdf = material;
        position = world_pos;
        direct = (DirectLighting)0;
        ambient = 0;
    }

    void AccumulateLight(
        Moer::GLight light, float visibility, Texture2D<float4> lut_ggx_emu, SamplerState surface_sampler
    ) {
        float3 radiance = max(light.color * light.intensity, 0);
        float3 L;
        if (light.type == Moer::ELightType::Directional) {
            L = -light.direction;
        } else if (light.type == Moer::ELightType::Point || light.type == Moer::ELightType::Spot) {
            L = light.position - position;
            radiance /= 4.0 * PI * max(dot(L, L), 1e-6);
        } else {
            if (light.type == Moer::ELightType::Ambient || light.type == Moer::ELightType::Environment)
                ambient += radiance;
            return;
        }

        if (visibility <= 0 || dot(L, L) <= 1e-12 || dot(brdf.N, L) <= 0)
            return;
        L = normalize(L);
        if (light.type == Moer::ELightType::Spot) {
            float cos_theta = dot(-L, normalize(light.direction));
            float cone = saturate((cos_theta - light.info.y) / max(light.info.x - light.info.y, 1e-5));
            radiance *= cone * cone;
        }

        float NoL = saturate(dot(brdf.N, L));
        brdf.UpdatePerLight(L, lut_ggx_emu.SampleLevel(surface_sampler, float2(NoL, brdf.roughness), 0).rgb);
        DirectLighting contribution = brdf.Evaluate(radiance * visibility);
        direct.diffuse += contribution.diffuse;
        direct.specular += contribution.specular;
    }
};

#endif
