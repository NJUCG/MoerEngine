#ifndef MOER_RASTER_GBUFFER_HLSLI
#define MOER_RASTER_GBUFFER_HLSLI

#include "core/common/Common.hlsl"

// All colors in the shading equations are linear. Emission needs its own HDR range.
struct GBufferOutput {
    float4 base_color     : SV_TARGET0;
    float4 normal         : SV_TARGET1;
    float4 metal_rough_ao : SV_TARGET2;
    float3 emissive       : SV_TARGET3;
};

GBufferOutput EncodeGBuffer(float3 base_color, float3 normal, float3 metal_rough_ao, float3 emissive) {
    GBufferOutput result;
    result.base_color     = float4(saturate(base_color), 1.0);
    result.normal         = float4(Raster::PackNormal(normal), 1.0);
    result.metal_rough_ao = float4(saturate(metal_rough_ao), 1.0);
    result.emissive       = max(emissive, 0.0);
    return result;
}

#endif
