#include "core/common/ShaderAttributes.hlsli"
#include "shared/gaussian/GaussianRasterParameters.h"
MOER_PUSH_CONSTANT ConstantBuffer<Moer::GaussianDispatchParams> param;
StructuredBuffer<uint> prefix;
RWStructuredBuffer<uint4> status;
[numthreads(1,1,1)]
void main() {
    uint pair_count = param.info.x == 0 ? 0 : prefix[param.info.x - 1];
    status[0] = uint4(pair_count, pair_count > param.info.y ? 1 : 0, param.info.x, status[0].w);
}
