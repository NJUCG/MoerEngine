#include "core/common/Bindless.hlsl"
DECLARE_BINDLESS_RESOURCES()

ByteAddressBuffer raw_input;
RWByteAddressBuffer result;
Texture2D<float4> color;
SamplerState filter_sampler;
DEFINE_SHADER_CONSTANT(uint4, handles)

[numthreads(1, 1, 1)]
void SharedMain() {
    const uint4 handles = moer_constants.handles;
    const float2 uv = float2(1.25, 0.5);
    result.Store(0, ArrayBuffer(handles.x).Load<uint>(0));
    result.Store(4, raw_input.Load(0));
    result.Store(8, uint(round(255.0 * TextureHandle(handles.y).SampleLevel<float4>(uv, 0).r)));
    result.Store(12, uint(round(255.0 * TextureHandle(handles.z).SampleLevel<float4>(uv, 0).r)));
    result.Store(16, uint(round(255.0 * color.SampleLevel(filter_sampler, uv, 0).r)));
#if CHECK_GENERATED_INDICES
    // Test the generated values themselves, even when duplicate descriptors
    // would have produced identical resource reads.
    result.Store(20, moer_index_raw_input);
    result.Store(24, MoerSampledTexture(moer_index_color, moer_index_filter_sampler));
#else
    result.Store(20, handles.x);
    result.Store(24, handles.z);
#endif
}
