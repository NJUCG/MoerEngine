struct PSInput {
  float4 position : SV_POSITION;
  float2 uv : TEXCOORD0;
};

Texture2D<float4> src_color;
SamplerState spl;

float4 main(PSInput input) : SV_TARGET {
  return src_color.Sample(spl, input.uv);
}