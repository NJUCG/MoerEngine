#include "core/common/ShaderAttributes.hlsli"
#include "shared/gaussian/GaussianRasterParameters.h"
MOER_PUSH_CONSTANT ConstantBuffer<Moer::GaussianDispatchParams> param;
Texture2D<float4>                            color_input;
Texture2D<float>                             transmittance_input;
StructuredBuffer<uint>                       ranges;
StructuredBuffer<uint4>                      status;
RWTexture2D<float4>                          display_output;
ConstantBuffer<Moer::GGaussianCamera>        camera;
float3                                                             SRGBToLinear(float3 color) {
    return select(color <= 0.04045, color / 12.92, pow((color + 0.055) / 1.055, 2.4));
}
[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= camera.viewport.xy))
        return;
    float  transmittance = transmittance_input[id.xy];
    float3 composite     = max(color_input[id.xy].rgb + transmittance * camera.background.xyz, 0.0);
    float3 display       = SRGBToLinear(saturate(composite));
    if (param.job.x == Moer::EGaussianDisplayMode::Engine) {
        float3 linear_color = SRGBToLinear(composite) * exp2(camera.background.w);
        display             = linear_color / (1 + linear_color);
    }
    if (param.job.y == Moer::EGaussianDebugView::Transmittance)
        display = transmittance.xxx;
    if (param.job.y == Moer::EGaussianDebugView::TileCoverage) {
        uint  tile_id = id.x / 16 + (id.y / 16) * camera.viewport.z;
        float density = saturate(log2(1.0 + float(ranges[tile_id * 2 + 1] - ranges[tile_id * 2])) / 12.0);
        display       = float3(density, density * density, 1 - density);
    }
    if (status[0].y != 0)
        display = float3(1, 0, 1);
    display_output[id.xy] = float4(display, 1);
}
