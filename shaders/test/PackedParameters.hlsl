#include "core/common/ShaderAttributes.hlsli"

struct DrawParameters {
    float4 scale;
};

Texture2D<float4> color;
MOER_PUSH_CONSTANT ConstantBuffer<DrawParameters> draw;
SamplerState color_sampler;

float4 VertexMain(uint id : SV_VertexID) : SV_Position {
    return draw.scale * color.Load(int3(id, 0, 0));
}

float4 PixelMain(float4 position : SV_Position) : SV_Target0 {
    return color.SampleLevel(color_sampler, position.xy * draw.scale.xy, 0);
}

float4 ConstantsOnly() : SV_Target0 {
    return draw.scale;
}

float4 NoParameters() : SV_Target0 {
    return 1;
}
