#include "core/common/ShaderAttributes.hlsli"
#include "shared/gaussian/GaussianRasterParameters.h"
#include "features/gaussian/GaussianTileCull.hlsli"
MOER_PUSH_CONSTANT ConstantBuffer<Moer::GaussianDispatchParams> param;
StructuredBuffer<Moer::GProjectedGaussian> projected;
StructuredBuffer<uint> prefix;
StructuredBuffer<uint4> status;
RWStructuredBuffer<uint4> pairs;
[numthreads(256,1,1)]
void main(uint3 thread_id : SV_DispatchThreadID) {
    uint value_id = thread_id.x;
    if (value_id >= param.info.x || status[0].y != 0) return;
    uint offset = value_id == 0 ? 0 : prefix[value_id - 1];
    Moer::GProjectedGaussian gaussian = projected[value_id];
    for (uint tile_y = gaussian.tile_rect.y; tile_y < gaussian.tile_rect.w; ++tile_y)
        for (uint tile_x = gaussian.tile_rect.x; tile_x < gaussian.tile_rect.z; ++tile_x)
            if (GaussianTileMayContribute(gaussian.center_depth.xy, gaussian.conic_opacity.xyz,
                    gaussian.center_depth.w, uint2(tile_x, tile_y), param.job.xy))
                pairs[offset++] = uint4(tile_x + tile_y * param.info.z, asuint(gaussian.center_depth.z), value_id, 0);
}
