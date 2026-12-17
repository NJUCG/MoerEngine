#include "GpuScene.h"
#include "misc/Types.h"
#include "rendergraph/RenderGraphUpload.h"
#include "rhi/RHIDeviceImpl.h"

#include "Core.h"
#include "log/LogSystem.h"
#include "rhi/RHI.h"
#include "rhi/RHICommand.h"
#include "rhi/RHICommon.h"

#include <algorithm>
#include <cassert>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>

namespace Moer::Render {
namespace {

// Only indirect draws use a structured stride. Other scene buffers are byte-addressed.
// Return true when the caller needs to publish a new bindless handle.
template<typename T>
bool UploadSceneBuffer(
    CommandList&            commands,
    const BindlessArrayRef& bindless,
    BufferWithHandle&       target,
    std::string_view        name,
    const Array<T>&         values,
    EBufferUsageFlags       usage = EBufferUsageFlags::NONE
) {
    if (values.empty()) {
        return false;
    }

    const auto bytes  = std::as_bytes(std::span(values));
    const bool resize = !target.buf || target.buf->GetByteSize() < bytes.size();
    if (resize) {
        constexpr uint32 stride = std::is_same_v<T, DrawIndexedCmdData> ? sizeof(T) : 1;
        const BufferInfo info{bytes.size() / stride, stride, usage | EBufferUsageFlags::UNORDERED_ACCESS};
        auto             buffer = RenderDevice::Get().CreateBuffer(name, info);
        if (target.hdl != 0) {
            bindless->UnbindBuffer(target.hdl);
            target.hdl = 0;
        }
        target.buf = std::move(buffer);
        target.hdl = bindless->AllocateBuffer(target.buf->GetView());
    }

    RecordGraphicsBufferUpload(commands, bytes, target.buf->GetView(), name);
    return resize;
}

RenderGraph::BufferHandle
ImportSceneBuffer(RenderGraph& graph, const BufferRef& buffer, RenderGraph::BufferAccessType boundary) {
    const auto handle = graph.ImportBuffer(
        std::format("Resource.{}", reinterpret_cast<uintptr_t>(buffer.Get())),
        buffer,
        {.byte_size = buffer->GetByteSize()}
    );
    graph.SetInitialState(handle, boundary, RenderGraph::QueueRole::Graphics, RenderGraph::AccessMode::Read);
    graph.Export(handle, boundary, RenderGraph::QueueRole::Graphics, RenderGraph::AccessMode::Read);
    return handle;
}

void RecordSceneBlasBuild(CommandList& commands, Array<AccelerationStructureBuildParam> params) {
    RenderGraph                      graph("Scene.BuildBLAS", RenderGraph::QueueTopology::FromRHI());
    Array<RenderGraph::BufferHandle> inputs, outputs;
    for (const auto& param : params) {
        outputs.push_back(ImportSceneBuffer(
            graph,
            BufferRef(param.geometry->GetUnderlyingBuffer()),
            RenderGraph::BufferAccessType::AccelerationStructureRead
        ));
        for (const auto& segment : param.geometry->GetInfo().segments) {
            if (segment.vertex_buffer) {
                inputs.push_back(
                    ImportSceneBuffer(graph, segment.vertex_buffer, RenderGraph::BufferAccessType::ShaderRead)
                );
            }
            if (segment.index_buffer) {
                inputs.push_back(
                    ImportSceneBuffer(graph, segment.index_buffer, RenderGraph::BufferAccessType::ShaderRead)
                );
            }
        }
    }
    graph.AddRecordPass(
        "Build",
        [=](RenderGraph::PassBuilder& builder) {
            builder.ExecuteOn(RenderGraph::QueueRole::Graphics, RenderGraph::GpuWorkType::Compute)
                .TranslateSerialControl();
            for (auto input : inputs) {
                builder.Read(input, RenderGraph::BufferAccessType::AccelerationStructureBuildInput);
            }
            for (auto output : outputs) {
                builder.Write(output, RenderGraph::BufferAccessType::AccelerationStructureWrite)
                    .TranslateSerialControl();
            }
        },
        [params = std::move(params)](CommandList& list) mutable {
            list.BuildAccelerationStructures(std::move(params));
        },
        RenderGraph::PassRecordPolicy::ParallelAllowed
    );
    RecordGraphicsUploadGraph(graph, commands);
}

void RecordSceneTlasBuild(CommandList& commands, const RaytracingSceneRef& scene) {
    auto command = scene->UpdateScene();
    if (!command) {
        return;
    }
    auto*       build = static_cast<const UpdateRaytracingSceneCmd*>(command.get());
    RenderGraph graph("Scene.BuildTLAS", RenderGraph::QueueTopology::FromRHI());
    const auto  output = ImportSceneBuffer(
        graph,
        BufferRef(build->Tlas()->GetUnderlyingBuffer()),
        RenderGraph::BufferAccessType::AccelerationStructureRead
    );
    Array<RenderGraph::BufferHandle> inputs;
    for (const auto& geometry : build->GeometryRefs()) {
        inputs.push_back(ImportSceneBuffer(
            graph,
            BufferRef(geometry->GetUnderlyingBuffer()),
            RenderGraph::BufferAccessType::AccelerationStructureRead
        ));
    }
    graph.AddRecordPass(
        "Build",
        [=](RenderGraph::PassBuilder& builder) {
            builder.ExecuteOn(RenderGraph::QueueRole::Graphics, RenderGraph::GpuWorkType::Compute)
                .Write(output, RenderGraph::BufferAccessType::AccelerationStructureWrite)
                .TranslateSerialControl();
            for (auto input : inputs) {
                builder.Read(input, RenderGraph::BufferAccessType::AccelerationStructureBuildInput);
            }
        },
        // Recording finishes inside RecordGraphicsUploadGraph. The list retains the scene and its buffers.
        [&command](CommandList& list) { list.UpdateRaytracingScene(std::move(command)); },
        RenderGraph::PassRecordPolicy::ParallelAllowed
    );
    RecordGraphicsUploadGraph(graph, commands);
}

static constexpr std::string_view s_rt_scene_build_blas_scope_name  = "RTScene BuildBLAS";
static constexpr std::string_view s_rt_scene_build_tlas_scope_name  = "RTScene BuildTLAS";
static constexpr std::string_view s_rt_scene_update_tlas_scope_name = "RTScene UpdateTLAS";

} // namespace

GpuScene::GpuScene(BindlessArrayRef bindless_array) :
    m_bindless_array(std::move(bindless_array)) {}

void GpuScene::ApplyUpdate(GpuSceneUpdate& update, CommandList& commands) {
    // CopyFrom snapshots the bytes during recording. The submission owns its GPU resources.
    std::optional<ScopedGpuMarker> profile_root;
    if (commands.HasGpuScopeRecorder() || commands.IsLegacyGpuProfilingSuppressedForGeneration()) {
        profile_root.emplace(
            commands,
            update.full_rebuild ? "GpuScene Initial Graphics Update" : "GpuScene Graphics Update",
            GpuMarkerPalette::Renderer(),
            commands.HasGpuScopeRecorder() ? EGpuMarkerMode::Timestamp : EGpuMarkerMode::Label
        );
    }

    if (update.full_rebuild) {
        InitializeTextureResources(commands, update);
    }
    if (update.update_materials) {
        ResolveMaterialTextureHandles(update.materials, update.material_texture_refs);
    }
    UploadBuffers(commands, update);

    using RtUpdate = EGpuSceneRaytracingUpdate;
    if (update.raytracing_update == RtUpdate::None ||
        !RenderDevice::Get().SupportsRaytracingAccelerationStructures()) {
        return;
    }
    if (update.raytracing_update == RtUpdate::RebuildBlas) {
        BuildRaytracingMeshes(commands, update.rt_meshes);
    } else if (update.raytracing_update == RtUpdate::RebuildTlas && m_raytracing_meshes.empty()) {
        LOG_WARNING("Cannot rebuild TLAS because RenderScene has no BLAS cache.");
        return;
    }
    UpdateRaytracingInstances(commands, update.rt_instances, update.raytracing_update != RtUpdate::UpdateInstances);
}

void GpuScene::ResolveMaterialTextureHandles(
    Array<GMaterial>&                         materials,
    const Array<GpuSceneMaterialTextureRefs>& texture_refs
) const {
    assert(materials.size() == texture_refs.size());

    auto resolve = [&](GpuSceneResourceKey key, bool color = false) -> uint32 {
        if (key == k_invalid_gpu_scene_resource_key) {
            return ~0u;
        }
        const auto it = m_material_textures.find(key);
        if (it == m_material_textures.end()) {
            LOG_WARNING("GpuScene material references unknown texture key {}.", key);
            return ~0u;
        }
        return color ? it->second.color : it->second.linear;
    };

    for (size_t index = 0; index < materials.size(); ++index) {
        auto&       material                = materials[index];
        const auto& refs                    = texture_refs[index];
        material.normal_map_hdl             = resolve(refs.normal);
        material.ao_map_hdl                 = resolve(refs.ao);
        material.albedo_map_hdl             = resolve(refs.albedo, true);
        material.emissive_map_hdl           = resolve(refs.emissive, true);
        material.metallic_roughness_map_hdl = resolve(refs.metallic_roughness);
    }
}

void GpuScene::InitializeTextureResources(CommandList& commands, const GpuSceneUpdate& update) {
    auto& device = RenderDevice::Get();
    const Sampler default_sampler(SF_LINEAR, SAM_REPEAT);
    m_res.texture_array.reserve(update.textures.size());

    // PNG/JPEG bytes arrive as UNORM, including on scene-cache hits. Decode RGB before
    // filtering via the image format. Alpha and all normal/ORM channels stay linear.
    struct Usage {
        bool color  = false;
        bool linear = false;
    };
    UnorderedMap<GpuSceneResourceKey, Usage> usage;
    for (const auto& refs : update.material_texture_refs) {
        for (auto key : {refs.albedo, refs.emissive}) {
            if (key != k_invalid_gpu_scene_resource_key) usage[key].color = true;
        }
        for (auto key : {refs.normal, refs.ao, refs.metallic_roughness}) {
            if (key != k_invalid_gpu_scene_resource_key) usage[key].linear = true;
        }
    }

    const auto upload = [&](const GpuSceneTextureData& texture, EPixelFormat format) {
        TextureWithHandle gpu_texture{};
        gpu_texture.tex = device.CreateTexture(
            texture.name,
            Extent2D{texture.width, texture.height},
            format,
            ETextureUsageFlags::SAMPLED | ETextureUsageFlags::TRANSFER_DST,
            texture.mip_level_count,
            texture.array_layer_count
        );

        uint64 offset = 0;
        for (uint32 subresource = 0;
             subresource < texture.mip_level_count * texture.array_layer_count;
             ++subresource) {
            const uint32 mip           = subresource % texture.mip_level_count;
            const uint32 layer         = subresource / texture.mip_level_count;
            const uint32 mip_byte_size = gpu_texture.tex->GetMipByteSize(mip);
            assert(offset + mip_byte_size <= texture.data.size());
            RecordNewGraphicsTextureUpload(
                commands,
                std::as_bytes(std::span(texture.data)).subspan(offset, mip_byte_size),
                gpu_texture.tex->GetView(mip, 1).Slice(layer)
            );
            offset += mip_byte_size;
        }

        gpu_texture.hdl = m_bindless_array->AllocateSampledTexture(
            gpu_texture.tex->GetView(0, gpu_texture.tex->GetNumMips()), default_sampler
        );
        m_res.texture_array.push_back(std::move(gpu_texture));
        return m_res.texture_array.back().hdl;
    };

    for (const auto& texture : update.textures) {
        const auto roles = usage[texture.key];
        const bool rgba8 = texture.format == PF_R8G8B8A8_UNORM || texture.format == PF_R8G8B8A8_SRGB;
        const auto linear_format = rgba8 ? PF_R8G8B8A8_UNORM : texture.format;
        const auto color_format  = rgba8 ? PF_R8G8B8A8_SRGB : texture.format;
        const auto handle = upload(texture, roles.color ? color_format : linear_format);
        const auto linear = roles.color && roles.linear && color_format != linear_format ?
                                upload(texture, linear_format) : handle;
        m_material_textures.emplace(texture.key, MaterialTextureHandles{linear, handle});
    }
}

void GpuScene::UploadBuffers(CommandList& commands, const GpuSceneUpdate& update) {
    using Usage           = EBufferUsageFlags;
    bool bindings_changed = update.full_rebuild;
    const auto upload = [&](BufferWithHandle& buffer, std::string_view name, const auto& data, Usage usage = Usage::NONE) {
        bindings_changed |= UploadSceneBuffer(commands, m_bindless_array, buffer, name, data, usage);
    };

    // CpuScene copies only changed arrays into the update. Empty arrays require no upload.
    upload(m_res.light_buf, "GpuScene::LightBuffer", update.lights);
    upload(m_res.material_buf, "GpuScene::MaterialBuffer", update.materials);
    upload(m_res.draw_cmd_buf, "GpuScene::DrawCmdBuffer", update.draw_commands, Usage::INDIRECT_BUFFER);
    upload(m_res.primitive_buf, "GpuScene::PrimitiveBuffer", update.primitives);
    upload(m_res.instance_buf, "GpuScene::InstanceBuffer", update.instances);
    upload(m_res.cluster_group_buf, "GpuScene::ClusterGroupBuffer", update.cluster_groups);
    upload(m_res.position_buf, "GpuScene::PositionMegaBuffer", update.positions, Usage::VERTEX_BUFFER);
    upload(m_res.packed_normal_buf, "GpuScene::NormalMegaBuffer", update.packed_normals, Usage::VERTEX_BUFFER);
    upload(m_res.packed_tangent_buf, "GpuScene::TangentMegaBuffer", update.packed_tangents, Usage::VERTEX_BUFFER);
    upload(m_res.texcoord0_buf, "GpuScene::Texcoord0MegaBuffer", update.texcoords0, Usage::VERTEX_BUFFER);
    upload(m_res.index_buf, "GpuScene::IndexMegaBuffer", update.indices, Usage::INDEX_BUFFER);
    if (bindings_changed) {
        commands.UpdateBindlessArray(m_bindless_array);
    }
}

GpuScene::~GpuScene() noexcept {
    assert(IsCurrentlyGameThread() || IsCurrentlyRenderThread());
    if (!m_bindless_array) {
        return;
    }

    for (const TextureWithHandle& texture : m_res.texture_array) {
        if (texture.hdl != 0) {
            m_bindless_array->UnbindTexture(texture.hdl);
        }
    }

    BufferWithHandle* buffers[] = {
        &m_res.light_buf,
        &m_res.material_buf,
        &m_res.draw_cmd_buf,
        &m_res.primitive_buf,
        &m_res.instance_buf,
        &m_res.cluster_group_buf,
        &m_res.position_buf,
        &m_res.packed_normal_buf,
        &m_res.packed_tangent_buf,
        &m_res.texcoord0_buf,
        &m_res.index_buf,
        &m_res.rt_instance_buf,
        &m_res.rt_primitive_table_buf,
    };
    for (const BufferWithHandle* buffer : buffers) {
        if (buffer->hdl != 0) {
            m_bindless_array->UnbindBuffer(buffer->hdl);
        }
    }
}

void GpuScene::BuildRaytracingMeshes(CommandList& commands, const Array<GpuSceneRtMeshData>& meshes) {
    auto& device = RenderDevice::Get();
    m_raytracing_meshes.clear();

    Array<uint32>                          primitive_table;
    Array<AccelerationStructureBuildParam> build_params;
    for (const GpuSceneRtMeshData& mesh : meshes) {
        RaytracingGeometryInfo geometry_info{};
        geometry_info.build_flags =
            ERayTracingAccelerationStructureBuildFlags::PREFER_FAST_TRACE;
        geometry_info.vertex_format = EVertexFormat::Float3;
        geometry_info.index_type    = IET_UINT32;

        const auto offset = static_cast<uint32>(primitive_table.size());
        for (const GpuSceneRtGeometryData& geometry : mesh.geometries) {
            geometry_info.segments.emplace_back(
                0,
                0,
                geometry.vertex_offset,
                geometry.vertex_count,
                sizeof(float3),
                geometry.index_offset / 3,
                geometry.index_count / 3,
                m_res.position_buf.buf,
                m_res.index_buf.buf,
                RTGT_TRIANGLES,
                ERayTracingGeometryFlags::GEOMETRY_OPAQUE,
                false,
                false,
                false
            );
            primitive_table.push_back(geometry.primitive_id);
        }

        if (!geometry_info.segments.empty()) {
            RaytracingGeometryRef blas = device.CreateRaytracingGeometry(geometry_info);
            m_raytracing_meshes.emplace(mesh.key, RaytracingMesh{blas, offset});
            build_params.push_back({blas, ERaytracingBuildMode::BUILD});
        }
    }

    if (UploadSceneBuffer(
            commands, m_bindless_array, m_res.rt_primitive_table_buf, "GpuScene::RtPrimitiveTableBuffer", primitive_table
        )) {
        commands.UpdateBindlessArray(m_bindless_array);
    }
    if (!build_params.empty()) {
        commands.PushScopeWithTimeScope(s_rt_scene_build_blas_scope_name);
        RecordSceneBlasBuild(commands, std::move(build_params));
        commands.PopScopeWithTimeScope();
    }
}

void GpuScene::UpdateRaytracingInstances(
    CommandList&                         commands,
    const Array<GpuSceneRtInstanceData>& instances,
    bool                                 rebuild
) {
    if (!rebuild) {
        if (!m_res.rt_scene) {
            LOG_WARNING("Cannot update TLAS because RenderScene has no ray tracing scene.");
            return;
        }
        const auto count = std::ranges::count_if(instances, [&](const auto& source) {
            return m_raytracing_meshes.contains(source.mesh_key);
        });
        rebuild          = static_cast<uint32>(count) != m_res.rt_scene->GetInstanceCount();
    }

    if (rebuild) {
        m_res.rt_scene = RenderDevice::Get().CreateRaytracingScene();
        m_rt_instance_cache.clear();
        m_rt_instance_cache.reserve(instances.size());
    }

    uint32 index = 0;
    for (const auto& source : instances) {
        const auto mesh = m_raytracing_meshes.find(source.mesh_key);
        if (mesh == m_raytracing_meshes.end()) {
            continue;
        }

        auto& instance = rebuild ? m_res.rt_scene->AddInstance() : m_res.rt_scene->GetInstance(index);
        if (rebuild) {
            instance.geom             = mesh->second.blas;
            instance.flag.need_create = true;
            instance.custom_index     = index;
            instance.visible_mask     = RTVM_ALL;

            auto& gpu_instance                  = m_rt_instance_cache.emplace_back();
            gpu_instance.primitive_table_offset = mesh->second.primitive_table_offset;
            gpu_instance.primitive_count        = source.primitive_count;
            gpu_instance.first_primitive_id     = source.first_primitive_id;
        }
        instance.transform = source.world_transform.ToTransposedMatrix3x4f();
        m_res.rt_scene->MarkModified(instance.instance_id);
        m_rt_instance_cache[index++].world_transform = source.world_transform;
    }

    if (UploadSceneBuffer(
            commands, m_bindless_array, m_res.rt_instance_buf, "GpuScene::RtInstanceBuffer", m_rt_instance_cache
        )) {
        commands.UpdateBindlessArray(m_bindless_array);
    }
    commands.PushScopeWithTimeScope(rebuild ? s_rt_scene_build_tlas_scope_name : s_rt_scene_update_tlas_scope_name);
    RecordSceneTlasBuild(commands, m_res.rt_scene);
    commands.PopScopeWithTimeScope();
}

} // namespace Moer::Render
