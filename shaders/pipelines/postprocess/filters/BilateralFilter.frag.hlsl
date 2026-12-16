#include "shared/ShaderConstants.h"
#include "core/common/Common.hlsl"
#include "shared/raster/ShaderParameters.h"

Texture2D<float4> source_tex;
SamplerState source_sampler;
DEFINE_SHADER_CONSTANT(Moer::BilateralFilterDenoiserPipelineParam, param)

static const float3 LUMINANCE_WEIGHT = float3(0.299, 0.587, 0.114);

// 双边滤波
float4 main(float2 uv : TEXCOORD0) : SV_TARGET {
    float3 color = source_tex.Sample(source_sampler, uv).rgb;
    float  centerLuminance = dot(color, LUMINANCE_WEIGHT);

    float3 finalColor = float3(0.0f, 0.0f, 0.0f);
    float  totalWeight = 0.0f;

    int mn = -moer_constants.param.kernel_radius;
    int mx = moer_constants.param.kernel_radius;

    for (int y = mn; y <= mx; ++y) {
        for (int x = mn; x <= mx; ++x) {
            float2 uv1 = uv + float2(x, y) * moer_constants.param.inv_resolution;
            if (uv1.x < 0.0 || uv1.x > 1.0 || uv1.y < 0.0 || uv1.y > 1.0) continue;

            float3 sampleColor = source_tex.Sample(source_sampler, uv1).rgb;
            float  sampleLuminance = dot(sampleColor, LUMINANCE_WEIGHT);

            // 空间域权�?(高斯分布)
            float distSq = (float)(x * x + y * y);
            float spatialWeight = exp(-distSq / moer_constants.param.spatial_sigma_square);

            // 强度域权�?(高斯分布)
            // 使用亮度差异，你也可以使用颜色差异（例如 RGB 各自的差异平方和�?
            float colorDiffSq = (sampleLuminance - centerLuminance) * (sampleLuminance - centerLuminance);
            // float3 colorDiff = sampleColor - color;
            // float colorDiffSq = dot(colorDiff, colorDiff); // 如果想使用RGB颜色�?

            float rangeWeight = exp(-colorDiffSq / moer_constants.param.range_sigma_square);

            float weight = spatialWeight * rangeWeight;

            finalColor += sampleColor * weight;
            totalWeight += weight;
        }
    }

    // if (uv.x <= moer_constants.param.inv_resolution.x && uv.y <= moer_constants.param.inv_resolution.y) {
    //     printf(
    //         "finalColor: %f, %f, %f; totalWeight: %f; moer_constants.param.kernel_radius: %u\n",
    //         finalColor.x, finalColor.y, finalColor.z, totalWeight, moer_constants.param.kernel_radius
    //     );
    // }

    color = finalColor / totalWeight; // 正常输出
    // color = 0.5 * finalColor / totalWeight + 0.5 * color; // debug
    
    return float4(color, 1.0);
}