#ifndef MOER_AO_COMMON_HLSLI
#define MOER_AO_COMMON_HLSLI

#include "shared/raster/ShaderParameters.h"
#include "core/math/ScreenSpace.hlsli"
#include "pipelines/raster/ao/AoGeometry.hlsli"

StructuredBuffer<Moer::CameraMotionVectorData> camera_mv_data;

struct AoOutput {
    float  ambient_only : SV_Target0;
    float2 camera_motion_vector : SV_Target1;
};

// AO entries declare param.clip2world before this header. Motion is current minus previous in NDC.
float2 GetCameraMotionVector(float2 uv) {
    Moer::CameraMotionVectorData camera_mv = camera_mv_data[0];

    AoSurface surface = LoadAoSurface(uv);
    if (!IsAoSurfaceValid(surface)) {
        return float2(0.0, 0.0);
    }

    float3 world_pos_vec3 = WorldPosFromDepth(surface.depth, surface.uv, moer_constants.param.clip2world);
    float4 world_pos      = float4(world_pos_vec3, 1.0);

    float4 clip_pos_prev = mul(camera_mv.world2clip_prev, world_pos);
    if (clip_pos_prev.w <= Epsilon) {
        return float2(4.0, 4.0); // Outside the history image, including points behind the previous camera.
    }

    // calculate in NDC space
    // Motion starts at the AO output pixel, not at its snapped GBuffer texel center.
    float2 output_ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    return output_ndc - (clip_pos_prev.xy / clip_pos_prev.w);
}

#endif // MOER_AO_COMMON_HLSLI
