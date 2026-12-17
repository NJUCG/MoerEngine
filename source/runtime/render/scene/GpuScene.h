#pragma once

#include "GpuSceneUpdate.h"
#include "RenderAPI.h"
#include "misc/Types.h"
#include "rhi/RHICommand.h"
#include "rhi/RHIResource.h"

namespace Moer::Render {

// RenderScene owns one GpuScene per full rebuild. Upload commands belong to the caller.
class RENDER_API GpuScene {
public:
    explicit GpuScene(BindlessArrayRef bindless_array);
    ~GpuScene() noexcept;

    GpuScene(const GpuScene&)            = delete;
    GpuScene& operator=(const GpuScene&) = delete;

    void ApplyUpdate(GpuSceneUpdate& update, CommandList& commands);

    struct Res {
        // texture
        Array<TextureWithHandle> texture_array;

        // light
        BufferWithHandle light_buf;

        // material
        BufferWithHandle material_buf;

        // mesh
        BufferWithHandle draw_cmd_buf;
        BufferWithHandle primitive_buf;
        BufferWithHandle instance_buf;

        // mega buffers
        BufferWithHandle position_buf;
        BufferWithHandle packed_normal_buf;
        BufferWithHandle packed_tangent_buf;
        BufferWithHandle texcoord0_buf;

        BufferWithHandle index_buf;

        // raytracing scene
        RaytracingSceneRef rt_scene;

        // Cluster LOD Group buffer
        BufferWithHandle cluster_group_buf; // GClusterGroup[]，LOD 运行时选择数据

        // RT 专用（mesh-level BLAS 方案）
        BufferWithHandle rt_instance_buf;        // GRtInstance[]，per-renderable
        BufferWithHandle rt_primitive_table_buf; // uint[]，GeometryIndex → primitive_id 映射表
    };

    const Res& res() const {
        return m_res;
    }

private:
    void InitializeTextureResources(CommandList& commands, const GpuSceneUpdate& update);
    void ResolveMaterialTextureHandles(
        Array<GMaterial>&                         materials,
        const Array<GpuSceneMaterialTextureRefs>& texture_refs
    ) const;
    void UploadBuffers(CommandList& commands, const GpuSceneUpdate& update);

    // Each live BLAS indexes a contiguous range in the GPU primitive table.
    struct RaytracingMesh {
        RaytracingGeometryRef blas;
        uint32                primitive_table_offset;
    };

    void BuildRaytracingMeshes(CommandList& commands, const Array<GpuSceneRtMeshData>& meshes);
    void UpdateRaytracingInstances(
        CommandList&                         commands,
        const Array<GpuSceneRtInstanceData>& instances,
        bool                                 rebuild
    );

    // A glTF image may be referenced both as color and as linear data.
    struct MaterialTextureHandles {
        uint32 linear;
        uint32 color;
    };
    Res            m_res;
    BindlessArrayRef m_bindless_array;
    UnorderedMap<GpuSceneResourceKey, MaterialTextureHandles> m_material_textures;

    UnorderedMap<GpuSceneResourceKey, RaytracingMesh> m_raytracing_meshes;
    Array<GRtInstance>                                m_rt_instance_cache;
};

} // namespace Moer::Render
