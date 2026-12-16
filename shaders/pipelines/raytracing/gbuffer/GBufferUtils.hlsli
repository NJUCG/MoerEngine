#ifndef MOER_GBUFFER_UTILS_HLSLI
#define MOER_GBUFFER_UTILS_HLSLI
#include "shared/Geometry.h"
#include "shared/ShaderParameters.h"

namespace Moer {

float3 RayIntersectBarycentrics(float3 _ray_origin, float3 _ray_dir, float3 _v0, float3 _v1, float3 _v2) {

    float3 e1 = _v1 - _v0;
    float3 e2 = _v2 - _v0;

    float3 h = cross(_ray_dir, e2);
    float  a = dot(e1, h);
    float  f = 1.f / a;

    float3 s = _ray_origin - _v0;
    float  u = f * dot(s, h);

    float3 q = cross(s, e1);
    float  v = f * dot(_ray_dir, q);

    return float3(1.f - u - v, u, v);
}

RayDesc SetupPrimaryRay(uint2 pixelPosition, Moer::ViewParam _view) {
    float2 uv        = (float2(pixelPosition) + 0.5) * _view.inv_rect;
    float4 clip_pos  = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 1.f / 256.f, 1.f);
    float4 world_pos = mul(_view.clip2world, clip_pos);
    world_pos.xyz /= world_pos.w;

    RayDesc ray;
    ray.Origin    = _view.dir_or_pos.xyz;
    ray.Direction = normalize(world_pos.xyz - ray.Origin);
    ray.TMin      = 0;
    ray.TMax      = 5000;
    return ray;
}

// Get 2.5D motion for denoising
// 用两个 float4x4 矩阵替代旧的 InstanceData
// _model2world:      当前帧的模型→世界变换
// _prev_model2world: 上一帧的模型→世界变换
float3 GetMotion(
    Moer::ViewParam _view,
    Moer::ViewParam _prev_view,
    float4x4        _model2world,
    float4x4        _prev_model2world,
    float3          _model_pos,
    float3          _model_pos_prev,
    out float       _clip_depth,
    out float       _view_depth
) {
    float3 world_pos      = mul(_model2world, float4(_model_pos, 1.0f)).xyz;
    float3 world_pos_prev = mul(_prev_model2world, float4(_model_pos_prev, 1.0f)).xyz;

    float4 clip_pos = mul(_view.world2clip, float4(world_pos, 1.0f));

    float4 clip_pos_prev = mul(_prev_view.world2clip, float4(world_pos_prev, 1.0f));
    clip_pos_prev.xyz /= clip_pos_prev.w;
    clip_pos.xyz /= clip_pos.w;

    _view_depth = clip_pos.w;
    _clip_depth = clip_pos.z;

    if (clip_pos.w <= 0 || clip_pos_prev.w <= 0) {
        return float3(0, 0, 0);
    }

    float3 motion;
    motion.xy = (clip_pos_prev.xy - clip_pos.xy) * _view.clip2window_scale;
    motion.xy += (_view.jitter - _prev_view.jitter);
    motion.z = clip_pos_prev.w - clip_pos.w;

    return motion; // 2.5D motion
}

float2 GetEnvMotion(Moer::ViewParam _view, Moer::ViewParam _prev_view, float2 _pixel_pos) {
    float4 clip_pos;
    clip_pos.xy = _pixel_pos * _view.window2clip_scale + _view.window2clip_bias;
    clip_pos.zw = float2(0, 1);

    float4 world_pos = mul(_view.clip2world, clip_pos);
    world_pos.xyz /= world_pos.w;
    float4 prev_clip_pos = mul(_prev_view.world2clip, float4(world_pos.xyz, 1.0f));
    prev_clip_pos.xyz /= prev_clip_pos.w;

    float2 motion = (prev_clip_pos.xy - clip_pos.xy) * _view.clip2window_scale;
    motion += (_view.jitter - _prev_view.jitter);
    return motion;
}

float3 ViewdepthToWorldPos(Moer::ViewParam _view, int2 _pixel_pos, float _view_depth) {
    float2 uv       = (float2(_pixel_pos) + 0.5f) * _view.inv_rect;
    float4 clip_pos = float4(uv.x * 2.f - 1.f, 1.f - uv.y * 2.f, 0.5f, 1.f);
    float4 view_pos = mul(_view.clip2view, clip_pos);
    view_pos.xy /= view_pos.z;
    view_pos.zw = float2(1.f, 1.f);
    view_pos.xyz *= -_view_depth;
    return mul(_view.view2world, view_pos).xyz;
}

float3
MotionToPixelSpace(int2 _pixel_pos, float3 _motion) {
    float2 cur_center = float2(_pixel_pos) + 0.5f;
    float2 prev_pos   = cur_center + _motion.xy;
    _motion.xy        = prev_pos - cur_center;

    return _motion;
}

float3 GetPrevWorldPos(Moer::ViewParam _prev_view, int2 _pixel_pos, float _view_depth, float3 _motion) {

    float2 prev_pos        = float2(_pixel_pos) + 0.5f + _motion.xy;
    float  prev_view_depth = _view_depth + _motion.z;

    float2 uv       = prev_pos * _prev_view.inv_rect;
    float4 clip_pos = float4(uv.x * 2.f - 1.f, 1.f - uv.y * 2.f, 0.5f, 1.f);

    float4 view_pos = mul(_prev_view.clip2view, clip_pos);
    view_pos.xy /= view_pos.z;
    view_pos.zw = float2(1.f, 1.f);
    view_pos.xyz *= -prev_view_depth;
    return mul(_prev_view.view2world, view_pos).xyz;
}

} // namespace Moer

#endif // MOER_GBUFFER_UTILS_HLSLI
