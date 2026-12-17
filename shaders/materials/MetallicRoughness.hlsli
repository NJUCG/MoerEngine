#ifndef MOER_METALLIC_ROUGHNESS
#define MOER_METALLIC_ROUGHNESS

static const float DielectricF0 = 0.04;

float3 MaterialF0(float3 base_color, float metallic) {
    return lerp(DielectricF0.xxx, base_color, metallic);
}

float3 DiffuseReflectance(float3 base_color, float metallic) {
    // Only the dielectric fraction transmits light into the diffuse layer.
    return base_color * (1.0 - metallic) * (1.0 - DielectricF0);
}

float2 DecodeMetallicRoughness(float3 texel, float2 factors) {
    // glTF metallicRoughnessTexture stores roughness in G and metalness in B.
    return saturate(texel.bg * factors);
}

#endif
