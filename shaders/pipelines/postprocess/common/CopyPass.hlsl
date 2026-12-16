Texture2D<float> source_tex;
SamplerState source_sampler;

float main(float2 uv : TEXCOORD0) : SV_TARGET {
    return source_tex.Sample(source_sampler, uv);
}
