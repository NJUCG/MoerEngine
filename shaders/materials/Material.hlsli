#ifndef FRAMEWORK_MATERIAL_HLSLI
#define FRAMEWORK_MATERIAL_HLSLI

#include "core/common/Bindless.hlsl"
#include "materials/SurfaceFrame.hlsli"

// Base color and emissive use sRGB textures, all factors are linear.
float4 SampleMaterialTexture(uint handle, float2 uv) {
    return int(handle) >= 0 ? TextureHandle(handle).Sample2D<float4>(uv) : 1.0.xxxx;
}

float3 GetNormalFromNormalMap(uint normal_map, float2 uv, float3 normal, float3 tangent, float3 world_position) {
    if (int(normal_map) < 0)
        return normal;

    float3 local = TextureHandle(normal_map).Sample2D<float3>(uv) * 2.0 - 1.0;
    return ApplyTangentNormal(local, normal, tangent, ddx(world_position), ddy(world_position), ddx(uv), ddy(uv));
}

#define Material_Standard_PBR 0

namespace BRDF {

namespace IOR {
static const float Air = 1.0f;
static const float Glass = 1.5f;
static const float Water = 1.33f;
static const float Diamond = 2.42f;
static const float Vaccuum = 1.0f;
static const float Ice = 1.31f;
static const float Quartz = 1.46f;
static const float FusedSilica = 1.46f;
static const float SodiumChloride = 1.54f;
static const float Fluorite = 1.43f;
static const float Pyrex = 1.47f;
static const float Acrylic = 1.49f;
static const float Polystyrene = 1.59f;
static const float Polyethylene = 1.51f;
static const float Polypropylene = 1.49f;
} // namespace IOR

} // namespace BRDF
#endif