/**
 * 请统一Include如下文件，不要Include当前文件
 * CPP:
 *     #include "shaderheaders/shared/raster/ShaderParameters.h"
 * HLSL:
 *     #include "shared/raster/ShaderParameters.h"
 */
#pragma once

#ifdef CONST
#undef CONST
#endif

#ifdef __cplusplus
//#define CONST constexpr
#include "misc/Traits.h"
namespace Moer::Render {
#else
//#define CONST const
namespace Moer {
#endif

// MARK: Main Content Begin

struct GeometryPassParam {
    float4x4 world2clip;

    // about material & alpha test
    uint  enable_alpha_test;
    float alpha_test_blend_pixel_cutoff;

    // debug visualization mode: 0=off, 1=cluster ID, 2=frac(UV), 3=vertex normal
    uint  debug_visualization_mode;
};

// Six transposed world-to-clip matrices used by Vulkan point-shadow multiview.
// Matrices have a 64-byte stride in both C++ and HLSL constant-buffer layouts.
struct PointShadowViewMatrices {
    float4x4 world2clip[6];
};

#ifdef __cplusplus
static_assert(sizeof(PointShadowViewMatrices) == sizeof(float4x4) * 6);
#endif

// MARK: Main Content End

#ifdef __cplusplus
}
#else
}
#endif
