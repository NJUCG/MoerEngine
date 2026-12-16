#include "core/common/Common.hlsl"
#include "materials/SurfaceFrame.hlsli"
#include "pipelines/raster/geometry/GBuffer.hlsli"
#include "pipelines/raster/environment/EnvironmentMap.hlsli"
#include "pipelines/raster/lighting/DirectLighting.hlsli"

struct RegressionOutput {
    float4 material : SV_Target0;
    float4 direct : SV_Target1;
    float4 visibility : SV_Target2;
    float4 geometry : SV_Target3;
    float4 tangent_frame : SV_Target4;
    float4 gbuffer : SV_Target5;
};

DirectLighting NormalIncidence(float3 base_color, float metallic, float roughness) {
    float3 n = float3(0, 0, 1);
    BRDFContext brdf;
    brdf.Init(roughness, base_color, metallic, n, n, 1.0.xxx, 1.0.xxx);
    brdf.SetConfig(1, Moer::EBrdfNdfMode::GGX, Moer::EBrdfGMode::VIS_UE4, 0);
    brdf.UpdatePerLight(n, 1.0.xxx);
    return brdf.Evaluate(1.0.xxx);
}

RegressionOutput main() {
    RegressionOutput output;
    float3 base = float3(0.8, 0.2, 0.1);
    float2 mr = DecodeMetallicRoughness(float3(0.1, 0.6, 0.8), float2(0.5, 0.25));
    output.material = float4(
        abs(mr.x - 0.4) < 1e-5,
        abs(mr.y - 0.15) < 1e-5,
        all(abs(MaterialF0(base, 0) - 0.04) < 1e-5),
        all(abs(MaterialF0(base, 1) - base) < 1e-5)
    );

    DirectLighting dielectric = NormalIncidence(base, 0, 1);
    DirectLighting metal = NormalIncidence(base, 1, 1);
    DirectLighting smooth = NormalIncidence(base, 0, 0);
    output.direct = float4(
        all(abs(dielectric.diffuse * PI - 0.96 * base) < 1e-5) &&
            all(abs(NormalIncidence(base, 0.5, 1).diffuse - 0.5 * dielectric.diffuse) < 1e-5),
        all(abs(metal.diffuse) < 1e-5),
        all(abs(metal.specular * (4.0 * PI) - base) < 1e-5),
        all(smooth.specular > 0) && all(smooth.specular < 65504)
    );

    float3 ray = normalize(float3(-1, 2, -3));
    output.visibility = float4(
        ShadowVisibility(3, 3, 0.25) == 0.25,
        ShadowVisibility(2, 3, 0.25) == 1,
        ShadowVisibility(0, ~0u, 0) == 1,
        dot(ray, SkyDirection(SkyUV(ray))) > 0.9999
    );
    float3x3 model = float3x3(-2, 0, 0, 0, 1, 0, 0, 0, 3);
    float3 n = TransformGeometryNormal(model, normalize(float3(1, 1, 0)));
    float3 tangent = mul(model, float3(1, -1, 0));
    output.geometry = float4(
        abs(dot(n, tangent)) < 1e-5,
        n.x < 0 && n.y > 0,
        abs(dot(n, n) - 1.0) < 1e-5,
        dot(SkyDirection(SkyUV(n)), n) > 0.9999
    );
    float3 x = float3(1, 0, 0), y = float3(0, 1, 0), z = float3(0, 0, 1);
    output.tangent_frame = float4(
        dot(ApplyTangentNormal(y, z, x, x, y, x.xy, y.xy), y) > 0.9999,
        dot(ApplyTangentNormal(y, z, x, x, y, x.xy, -y.xy), -y) > 0.9999,
        dot(ApplyTangentNormal(x, z, 0, x, y, -x.xy, y.xy), -x) > 0.9999,
        dot(ApplyTangentNormal(x, z, 0, x, y, 0, 0), z) > 0.9999
    );
    GBufferOutput g = EncodeGBuffer(base, n, float3(mr, 0.3), float3(5, 0, 3));
    output.gbuffer = float4(
        all(abs(g.base_color.rgb - base) < 1e-5),
        dot(Raster::UnpackNormal(g.normal.rgb), n) > 0.9999,
        all(abs(g.metal_rough_ao.rgb - float3(0.4, 0.15, 0.3)) < 1e-5),
        all(g.emissive == float3(5, 0, 3))
    );
    return output;
}
