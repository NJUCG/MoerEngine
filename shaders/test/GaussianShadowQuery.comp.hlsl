#include "core/common/Bindless.hlsl"
DECLARE_BINDLESS_RESOURCES()
#include "features/gaussian/ShadowSampling.hlsli"
struct QueryParameters {
    uint4 info;
};
DEFINE_SHADER_CONSTANT(QueryParameters, param)
StructuredBuffer<Moer::GaussianShadowData> typed_views;
RWStructuredBuffer<float4>                 output;
StructuredBuffer<float4>                   queries;
[numthreads(1, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= moer_constants.param.info.y)
        return;
    Moer::GaussianShadowData raw   = LoadGaussianShadowData(moer_constants.param.info.x);
    Moer::GaussianShadowData typed = typed_views[0];
    float4                   world = queries[id.x];
    output[id.x * 3]               = mul(raw.world_to_clip[id.x % 6], world);
    output[id.x * 3 + 1]           = mul(raw.world_to_view, world);
    output[id.x * 3 + 2]           = float4(GaussianShadowVisibility(raw, raw.gaussian_maps, world.xyz),
                                            GaussianShadowVisibility(typed, typed.gaussian_maps, world.xyz),
                                            GaussianShadowVisibility(raw, raw.mesh_maps, world.xyz, true),
                                            1);
}
