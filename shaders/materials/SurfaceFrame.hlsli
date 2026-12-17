#ifndef MOER_SURFACE_FRAME
#define MOER_SURFACE_FRAME

// The cofactor matrix is determinant(M) * inverse-transpose(M). Only its
// orientation matters after normalization, including for mirrored instances.
float3 TransformGeometryNormal(float3x3 M, float3 local_normal) {
    float3x3 cofactor = float3x3(cross(M[1], M[2]), cross(M[2], M[0]), cross(M[0], M[1]));
    float3 n = mul(cofactor, local_normal);
    if (dot(M[0], cofactor[0]) < 0)
        n = -n;
    return dot(n, n) > 1e-30 ? normalize(n) : float3(0, 0, 1);
}

// Recover the missing bitangent sign from any two corresponding surface
// and UV differences. Raster supplies pixel gradients, ray hits use triangle edges.
float3 ApplyTangentNormal(
    float3 local, float3 normal, float3 tangent,
    float3 dx, float3 dy, float2 uv_dx, float2 uv_dy
) {
    float orientation = sign(uv_dx.x * uv_dy.y - uv_dx.y * uv_dy.x);
    float3 bitangent = (dy * uv_dx.x - dx * uv_dy.x) * orientation;
    if (dot(tangent, tangent) < 1e-16)
        tangent = (dx * uv_dy.y - dy * uv_dx.y) * orientation;
    tangent -= normal * dot(normal, tangent);
    if (dot(tangent, tangent) < 1e-20)
        return normal;

    tangent = normalize(tangent);
    float3 B = cross(normal, tangent);
    B *= dot(B, bitangent) < 0 ? -1.0 : 1.0;
    float3 world = mul(local, float3x3(tangent, B, normal));
    return dot(world, world) > 1e-8 ? normalize(world) : normal;
}

#endif
