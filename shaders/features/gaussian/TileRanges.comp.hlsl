#include "core/common/ShaderAttributes.hlsli"
#include "shared/gaussian/GaussianRasterParameters.h"
MOER_PUSH_CONSTANT ConstantBuffer<Moer::GaussianDispatchParams> param;
StructuredBuffer<uint4> pairs;
StructuredBuffer<uint4> status;
RWStructuredBuffer<uint> ranges;
[numthreads(256,1,1)]
void main(uint3 thread_id : SV_DispatchThreadID) {
    uint value_id = thread_id.x, count = status[0].x;
    if (status[0].y != 0 || value_id >= count) return;
    uint tile_id = pairs[value_id].x;
    if (value_id == 0 || pairs[value_id - 1].x != tile_id) ranges[tile_id * 2] = value_id;
    if (value_id + 1 == count || pairs[value_id + 1].x != tile_id) ranges[tile_id * 2 + 1] = value_id + 1;
}
