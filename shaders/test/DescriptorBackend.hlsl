#include "core/common/Bindless.hlsl"
DECLARE_BINDLESS_RESOURCES()
#ifdef TEST_LARGE_CONSTANTS
struct DescriptorPadding { uint4 values[16]; };
#define TEST_CONSTANTS(X) X(uint2, index) X(uint, iteration) X(DescriptorPadding, padding)
#else
#define TEST_CONSTANTS(X) X(uint2, index) X(uint, iteration)
#endif
DEFINE_SHADER_CONSTANTS(TEST_CONSTANTS)

struct TestParameters { uint4 value; };
#ifdef TEST_REORDERED
Texture2D<float> depth_source;
Buffer<uint> typed_source;
#endif
#ifdef TEST_EXPLICIT_SET
[[vk::binding(2, TEST_EXPLICIT_SET)]]
#endif
ConstantBuffer<TestParameters> parameters;
RWStructuredBuffer<uint> result;
Buffer<uint> sources[40];
#ifndef TEST_REORDERED
Buffer<uint> typed_source;
Texture2D<float> depth_source;
#endif

[numthreads(1, 1, 1)]
void BoundMain() {
    result[moer_constants.iteration % 192] = parameters.value.x + moer_constants.iteration + uint(depth_source.Load(int3(0, 0, 0)) * 4);
}

[numthreads(1, 1, 1)]
void BindlessMain() {
    result[moer_constants.iteration % 192] = parameters.value.x + moer_constants.iteration + typed_source[0] + uint(depth_source.Load(int3(0, 0, 0)) * 4) +
        ArrayBuffer(moer_constants.index.x).Load<uint>(0) +
        uint(TextureHandle(moer_constants.index.y).SampleLevel<float4>(float2(0.5, 0.5), 0).x * 255.0 + 0.5);
#ifdef TEST_LARGE_CONSTANTS
    result[moer_constants.iteration % 192] += moer_constants.padding.values[15].x;
#endif
}

[numthreads(1, 1, 1)]
void ArrayMain() {
    result[moer_constants.iteration % 192] = sources[moer_constants.iteration % 40][0] + moer_constants.iteration;
}
