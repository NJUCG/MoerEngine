/**
  * FXAA implementation
  * Reference: https://github.com/YXHXianYu/BJTU-Game-Engine/blob/main/engine/shader/glsl/final_fxaa.frag
  *
  * TODO: An possible optimization, precompute luminance per pixel and store it.
  *       In current implementation, luminance per pixel will be computed multiple times (10x or more!)
  */

#include "core/common/Common.hlsl"

Texture2D<float4> source_tex;
SamplerState source_sampler;

float4 main(float2 in_uv : TEXCOORD0) : SV_TARGET {
    float3 color = source_tex.Sample(source_sampler, in_uv).rgb;

    float luminance = color.r * 0.213 + color.g * 0.715 + color.b * 0.072;

    return float4(color, luminance);
}
