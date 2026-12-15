// Copyright 2020 Google LLC

#include "pipelines/raytracing/basic/Payload.hlsli"

struct Attributes
{
  float2 bary;
};

[shader("closesthit")]
void main(inout Payload p, in Attributes attribs)
{
  const float3 barycentricCoords = float3(1.0f - attribs.bary.x - attribs.bary.y, attribs.bary.x, attribs.bary.y);
  p.hitValue = barycentricCoords;
}
