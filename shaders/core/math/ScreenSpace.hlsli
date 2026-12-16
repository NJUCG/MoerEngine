#ifndef MOER_SCREEN_SPACE_HLSLI
#define MOER_SCREEN_SPACE_HLSLI

float3 WorldPosFromDepth(float depth, float2 screen_uv, float4x4 clip2world) {
  float4 clip    = float4(screen_uv.x * 2.f - 1.f, 1.f - screen_uv.y * 2.f, depth, 1.0);
  float4 world_w = mul(clip2world, clip);
  float3 pos     = world_w.xyz / world_w.w;
  return pos;
}

#endif // MOER_SCREEN_SPACE_HLSLI
