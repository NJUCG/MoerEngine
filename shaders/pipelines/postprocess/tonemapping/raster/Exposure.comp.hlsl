#include "core/common/ShaderAttributes.hlsli"
#include "core/math/STL.hlsli"
#include "core/math/Math.hlsli"
#include "shared/raster/ShaderParameters.h"

MOER_PUSH_CONSTANT ConstantBuffer<Moer::TonemappingPipelineParam> param;

StructuredBuffer<uint> histogram;
RWBuffer<uint> exposure;

[numthreads(1, 1, 1)] void main() {
    // 1. Calculate CDF

    float cdf = 0.0f;
    uint  i;

    [loop] for (i = 0; i < Moer::TONEMAPPING_HISTOGRAM_BIN_COUNT; i++) {
        cdf += float(histogram[i]) / Moer::TONEMAPPING_HISTOGRAM_POINT_FRAC_MULTIPLIER;
    }
    float low_cdf  = cdf * param.ae.histogram_low_percentile;
    float high_cdf = cdf * param.ae.histogram_high_percentile;

    // 2. Calculate target exposure

    float weight_sum = 0.0f;
    float bin_sum    = 0.0f;
    cdf              = 0.0f;

    [loop] for (i = 0; i < Moer::TONEMAPPING_HISTOGRAM_BIN_COUNT; i++) {
        // bin_val: 像素数量
        float bin_val = float(histogram[i]) / Moer::TONEMAPPING_HISTOGRAM_POINT_FRAC_MULTIPLIER;

        // 下面这个公式，是在判断区间相交。即 [low_cdf, high_cdf] 和 [cdf, cdf + bin_val] 是否相交
        if (low_cdf <= cdf + bin_val && cdf < high_cdf) {

            // x in [0, 1]
            float x = i / (float)Moer::TONEMAPPING_HISTOGRAM_BIN_COUNT;

            // y in [log2lum_min, log2lum_max], e.g. [-10, 16]
            float y = x * param.ae.log2lum_to01_scale_inv + param.ae.log2lum_to01_bias_inv;

            // lum in [2^log2lum_min, 2^log2lum_max], e.g. [0.001, 65536]
            float lum = exp2(y);

            weight_sum += lum * bin_val;
            bin_sum += bin_val;
        }

        cdf += bin_val;
    }

    // 此处
    // cdf = 总像素数
    // bin_sum in [0, cdf]: 有效像素数
    // weight_sum in [0, cdf * 2^log2lum_max]: 有效像素的Luminance加权和

    // target_exposure in [2^log2lum_min, 2^log2lum_max]
    float target_exposure = (bin_sum > 0) ? (weight_sum / bin_sum) : 0.0f;

    // 3. Adapt exposure

    target_exposure = clamp(target_exposure, param.ae.min_adapted_luminance, param.ae.max_adapted_luminance);

    // The first frame of each view has no previous luminance to adapt from.
    if (param.ae.reset_history) {
        exposure[0] = asuint(target_exposure);
        return;
    }

    float previous = asfloat(exposure[0]);
    float log_previous = log2(max(previous, 1e-4));
    float difference = log2(max(target_exposure, 1e-4)) - log_previous;
    if (previous <= 0 || !isfinite(previous) || abs(difference) < param.ae.diff_log2_threshold) {
        exposure[0] = asuint(target_exposure);
        return;
    }

    float speed = difference > 0 ? param.ae.eye_adaptation_speed_up : param.ae.eye_adaptation_speed_down;
    float weight = saturate(param.ae.frame_time * speed);
    exposure[0] = asuint(exp2(log_previous + difference * weight));
}
