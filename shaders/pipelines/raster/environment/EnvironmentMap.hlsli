#ifndef MOER_RASTER_ENVIRONMENT_MAP
#define MOER_RASTER_ENVIRONMENT_MAP

// Octahedral direction map. Use the same fold on both sides of the bake.
float2 FoldOctahedron(float2 p) {
    return (1.0 - abs(p.yx)) * float2(p.x >= 0 ? 1 : -1, p.y >= 0 ? 1 : -1);
}

float2 SkyUV(float3 direction) {
    float3 n = direction / max(dot(abs(direction), 1.0.xxx), 1e-8);
    return 0.5 + 0.5 * (n.z < 0 ? FoldOctahedron(n.xy) : n.xy);
}

float3 SkyDirection(float2 uv) {
    float2 p = 2.0 * uv - 1.0;
    float3 n = float3(p, 1.0 - abs(p.x) - abs(p.y));
    if (n.z < 0)
        n.xy = FoldOctahedron(n.xy);
    return normalize(n);
}

#endif
