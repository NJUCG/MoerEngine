#ifndef MOER_DRAW_INDICES_HLSLI
#define MOER_DRAW_INDICES_HLSLI

namespace Moer {

// The RHI exposes absolute indices, including offsets from indirect draws.
// DXIL reports the offsets separately from the draw-local IDs.
struct DrawIndices {
    uint vertex_id : SV_VertexID;
    uint instance_id : SV_InstanceID;
#if DXIL
    int  base_vertex : SV_StartVertexLocation;
    uint base_instance : SV_StartInstanceLocation;

    uint VertexIndex()   { return uint(int(vertex_id) + base_vertex); }
    uint InstanceIndex() { return instance_id + base_instance; }
#else
    uint VertexIndex()   { return vertex_id; }
    uint InstanceIndex() { return instance_id; }
#endif
};

} // namespace Moer

#endif
