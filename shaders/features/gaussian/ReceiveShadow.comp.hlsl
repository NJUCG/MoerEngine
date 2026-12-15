#include "core/common/Bindless.hlsl"
DECLARE_BINDLESS_RESOURCES()
#include "shared/gaussian/GaussianRasterParameters.h"
#include "features/gaussian/ShadowSampling.hlsli"
DEFINE_SHADER_CONSTANT(Moer::GaussianDispatchParams, param)
RWStructuredBuffer<Moer::GProjectedGaussian> projected;
StructuredBuffer<Moer::GGaussian>            gaussians;
StructuredBuffer<Moer::GGaussianInstance>    instances;
StructuredBuffer<Moer::GaussianShadowData>   shadow_views;
[numthreads(256, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= moer_constants.param.job.w)
        return;
    Moer::GGaussianInstance instance = instances[moer_constants.param.job.y];
    float3 world = mul(instance.world_transform, float4(gaussians[moer_constants.param.job.x + id.x].position.xyz, 1)).xyz;
    Moer::GaussianShadowData data         = shadow_views[0];
    float                    visibility   = GaussianShadowVisibility(data, data.mesh_maps, world, true);
    projected[moer_constants.param.job.z + id.x].color.w = visibility;
}
