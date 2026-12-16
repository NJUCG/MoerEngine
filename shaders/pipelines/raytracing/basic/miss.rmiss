// Copyright 2020 Google LLC

#include "pipelines/raytracing/basic/Payload.hlsli"

cbuffer clearValue {
    float3 color;
}

[shader("miss")]
void main(inout Payload p)
{
    p.hitValue = color;
}
