#include "core/common/Bindless.hlsl"
#include "core/common/Common.hlsl"
DECLARE_BINDLESS_RESOURCES()
#include "pipelines/RasterCommon.hlsli"
#include "pipelines/raster/deferred/lighting/shadows/Shadows.hlsli"
#include "shared/raster/ShaderParameters.h"

ConstantBuffer<Moer::LightingData> lighting_data;
Texture2D<float4> normal_tex;
Texture2D<float> depth_tex;
SamplerState surface_sampler;
SamplerState depth_sampler;

float main(float2 in_uv : TEXCOORD0) : SV_TARGET {
    // MARK: GBuffer
    float  depth  = depth_tex.Sample(depth_sampler, in_uv);

    // 天空/背景像素在 Reverse-Z 下 depth == 0，无需 PCSS，直接返回全亮
    if (depth < 1e-6)
        return 1.0;

    float3 normal = normalize(Raster::UnpackNormal(normal_tex.Sample(surface_sampler, in_uv).rgb));
    float3 position = WorldPosFromDepth(depth, in_uv, lighting_data.clip2world);

    float shadow = calculate_shadow(lighting_data, position, in_uv, normal);

    return shadow;
}
