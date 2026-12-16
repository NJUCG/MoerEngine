// Both paths consume two independent buffers, each at binding 0 in its own stage.
struct Parameters {
    float4 value;
};

struct ControlPoint {
    float2 xy : TEXCOORD0;
};

struct Vertex {
    float4 position : SV_Position;
};

struct PixelInput {
    float4 position : SV_Position;
    float4 color : COLOR0;
};

struct Payload {
    uint count;
};

float2 Corner(uint index) {
    return float2((index << 1) & 2, index & 2) * 2.0 - 1.0;
}

ControlPoint VertexMain(uint index : SV_VertexID) {
    ControlPoint cp;
    cp.xy = Corner(index);
    return cp;
}

struct PatchFactors {
    float edges[3] : SV_TessFactor;
    float inside : SV_InsideTessFactor;
};

[domain("tri")]
Vertex DomainMain(PatchFactors factors, float3 uvw : SV_DomainLocation, const OutputPatch<ControlPoint, 3> patch) {
    Vertex vertex;
    vertex.position = float4(patch[0].xy * uvw.x + patch[1].xy * uvw.y + patch[2].xy * uvw.z, 0.5, 1);
    return vertex;
}

// DXC preserves even inactive declarations in SPIR-V. Expose just one buffer per stage.
#if __SHADER_TARGET_STAGE == __SHADER_STAGE_HULL || __SHADER_TARGET_STAGE == __SHADER_STAGE_AMPLIFICATION
ConstantBuffer<Parameters> work_count;

PatchFactors Factors(InputPatch<ControlPoint, 3> patch) {
    PatchFactors factors;
    factors.edges[0] = factors.edges[1] = factors.edges[2] = factors.inside = work_count.value.x;
    return factors;
}

[domain("tri")]
[partitioning("integer")]
[outputtopology("triangle_cw")]
[outputcontrolpoints(3)]
[patchconstantfunc("Factors")]
ControlPoint HullMain(InputPatch<ControlPoint, 3> patch, uint id : SV_OutputControlPointID) {
    return patch[id];
}

groupshared Payload mesh_payload;

[numthreads(1, 1, 1)]
void TaskMain() {
    mesh_payload.count = uint(work_count.value.x);
    DispatchMesh(1, 1, 1, mesh_payload);
}
#elif __SHADER_TARGET_STAGE == __SHADER_STAGE_GEOMETRY || __SHADER_TARGET_STAGE == __SHADER_STAGE_MESH
ConstantBuffer<Parameters> draw_color;

[maxvertexcount(3)]
void GeometryMain(triangle Vertex input[3], inout TriangleStream<PixelInput> stream) {
    for (uint i = 0; i < 3; ++i) {
        PixelInput vertex;
        vertex.position = input[i].position;
        vertex.color = draw_color.value;
        stream.Append(vertex);
    }
}

[outputtopology("triangle")]
[numthreads(1, 1, 1)]
void MeshMain(in payload Payload data, out vertices PixelInput verts[3], out indices uint3 triangles[1]) {
    SetMeshOutputCounts(3, data.count);
    for (uint i = 0; i < 3; ++i) {
        verts[i].position = float4(Corner(i), 0.5, 1);
        verts[i].color = draw_color.value;
    }
    triangles[0] = uint3(0, 1, 2);
}
#endif

float4 PixelMain(PixelInput input) : SV_Target0 {
    return input.color;
}
