#include "core/common/ShaderAttributes.hlsli"
#include "core/common/Common.hlsl"
#include "shared/raster/ShaderParameters.h"

Texture2D<float4> bloom_tex;
SamplerState      linear_sampler;
MOER_PUSH_CONSTANT ConstantBuffer<Moer::BloomApplyParam> param;

float4 main(float2 uv : TEXCOORD0) : SV_TARGET {
    float3 bloom_color = bloom_tex.Sample(linear_sampler, uv).rgb;
    return float4(bloom_color * param.bloom_intensity, 1.0);
}
