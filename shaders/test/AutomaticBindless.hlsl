#include "core/common/ShaderAttributes.hlsli"

#if TEST_MIXED
#include "core/common/Bindless.hlsl"
DECLARE_BINDLESS_RESOURCES()
DEFINE_SHADER_BINDLESS_CONSTANTS()
Texture2D<float4> layers[2];
#endif

struct Item {
    uint value;
    uint extra;
};
#define TEST_TEXTURE Texture2D<float4>
TEST_TEXTURE color;
SamplerState filter_sampler;
Texture2D<float4> unused_color;
ByteAddressBuffer raw_input;
StructuredBuffer<Item> items;
RWStructuredBuffer<uint> result;

float4 SampleColor(Texture2D<float4> tex, SamplerState s) {
    return tex.SampleLevel(s, float2(0.5, 0.5), 0);
}

[numthreads(1, 1, 1)]
void ComputeMain() {
    const uint red = uint(round(255.0 * SampleColor(color, filter_sampler).r));
    result[0] = red + raw_input.Load(0) + items[1].extra;
}

[numthreads(1, 1, 1)]
void PageMain() {
    result[0] = raw_input.Load(0);
}

#if TEST_TLAS
RaytracingAccelerationStructure tlas;
RaytracingAccelerationStructure prev_tlas;

uint Intersect(RaytracingAccelerationStructure scene) {
    RayDesc ray;
    ray.Origin = float3(0, 0, 0);
    ray.Direction = float3(0, 0, 1);
    ray.TMin = 0.01;
    ray.TMax = 10;
    RayQuery<RAY_FLAG_FORCE_OPAQUE> query;
    query.TraceRayInline(scene, 0, 0xff, ray);
    while (query.Proceed()) {}
    return query.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? 1 : 0;
}

[numthreads(1, 1, 1)]
void TraceMain() {
    result[0] = Intersect(tlas) + 2 * Intersect(prev_tlas);
}

#if TEST_MIXED
[numthreads(1, 1, 1)]
void MixedMain() {
    result[0] = Intersect(tlas) + ArrayBuffer(1).Load<uint>(0) +
                uint(layers[1].Load(int3(0, 0, 0)).r);
}
#endif
#endif

#if TEST_GRAPHICS
struct VertexOutput {
    float4 position : SV_Position;
    float red : COLOR;
};

VertexOutput VertexMain(uint id : SV_VertexID) {
    VertexOutput vertex;
    vertex.position = float4(id == 1 ? 3 : -1, id == 2 ? 3 : -1, 0.5, 1);
    vertex.red = color.Load(int3(0, 0, 0)).r;
    return vertex;
}

float4 PixelMain(VertexOutput vertex) : SV_Target0 {
    return float4(vertex.red, SampleColor(color, filter_sampler).r, 0, 1);
}
#endif

RWByteAddressBuffer writable_bytes;
MOER_IMAGE_FORMAT("rgba16f") RWTexture2D<float4> writable_color;

[numthreads(1, 1, 1)]
void WriteViews() {
    writable_bytes.Store(0, 37u);
    writable_color[uint2(0, 0)] = float4(1.5, 0, 0, 1);
}

[numthreads(1, 1, 1)]
void ReadViews() {
    result[0] = raw_input.Load(0) + uint(color.Load(int3(0, 0, 0)).r * 10);
}

Buffer<uint> as_uint;
Buffer<float> as_float;
RWBuffer<uint> typed_output;

[numthreads(1, 1, 1)]
void TypedViews() {
    typed_output[0] = (as_uint[0] >> 23) + uint(as_float[0] * 8.0);
}

struct UniformParams {
    uint4 values;
};
ConstantBuffer<UniformParams> uniform_input;

[numthreads(1, 1, 1)]
void UniformView() {
    result[0] = uniform_input.values.x + uniform_input.values.z;
}

#if TEST_NESTED_UNIFORMS
struct ViewData {
    float4x4 matrices[6];
    float2 extent;
};
struct ViewPair {
    ViewData current;
    ViewData previous;
};
ConstantBuffer<ViewPair> views;

// A field and an application constant buffer can legally share a name.
struct LocalData {
    uint uniform_input;
};
float ReadView(ViewData view) {
    return view.matrices[uniform_input.values.x][0][1] + view.extent.x;
}
[numthreads(1, 1, 1)]
void NestedUniforms() {
    LocalData local;
    local.uniform_input = uint(ReadView(views.current));
    result[0] = local.uniform_input + uint(ReadView(views.previous));
}
#endif
