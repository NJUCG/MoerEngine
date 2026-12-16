#include "core/common/Bindless.hlsl"
DECLARE_BINDLESS_RESOURCES()

#if MOER_TEST_NO_CONSTANTS
#define TEST_INDEX uint2(1, 1)
#define TEST_SCALE 1.0
#elif MOER_TEST_SINGLE_CONSTANT
DEFINE_SHADER_CONSTANT(uint, index)
#define TEST_INDEX uint2(moer_constants.index, 1)
#define TEST_SCALE 1.0
#else
#define TEST_CONSTANTS(X) X(uint2, index) X(float, scale)
DEFINE_SHADER_CONSTANTS(TEST_CONSTANTS)
#define TEST_INDEX moer_constants.index
#define TEST_SCALE moer_constants.scale
#endif

RWStructuredBuffer<float> result;

float ReadBindless(uint2 index) {
    return float(ArrayBuffer(index.x).Load<uint>(0)) +
        TextureHandle(index.y).SampleLevel<float4>(float2(0.5, 0.5), 0).x;
}

[numthreads(1, 1, 1)]
void ComputeMain(uint3 id : SV_DispatchThreadID) {
    result[id.x] = TEST_SCALE * ReadBindless(TEST_INDEX + id.x);
}

// The selector is itself a GPU buffer. The graph declares all reachable
// candidates; it does not need to know which index the shader will load.
[numthreads(1, 1, 1)]
void IndirectMain() {
    uint2 selected = ArrayBuffer(TEST_INDEX.x).Load<uint2>(0);
    result[0] = TEST_SCALE * ReadBindless(selected);
}

float4 VertexMain(uint id : SV_VertexID) : SV_Position {
    return float4(TEST_SCALE * ReadBindless(TEST_INDEX + id), 0, 0, 1);
}

float4 PixelMain(float4 position : SV_Position) : SV_Target0 {
    return TEST_SCALE * ReadBindless(TEST_INDEX + uint(position.x));
}

[numthreads(1, 1, 1)]
void NoBindlessMain() {
    result[0] = TEST_SCALE + TEST_INDEX.x;
}

#if VULKAN
// Keep the fourth table active for the Vulkan reflection test.
[numthreads(1, 1, 1)]
void AccelerationStructureMain() {
    RayDesc ray = {float3(0, 0, 0), 0.0, float3(0, 0, 1), 1.0};
    RayQuery<RAY_FLAG_FORCE_OPAQUE> query;
    query.TraceRayInline(gaccelg__114514_bdls[TEST_INDEX.x], 0, 0xff, ray);
    while (query.Proceed()) {}
    result[0] = float(query.CommittedStatus());
}
#endif
