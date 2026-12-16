#include "core/common/ShaderAttributes.hlsli"
#include "features/debug/Cull.hlsl"
struct MeshletCullInput {
  uint counter_buffer_offset;
  uint draw_cmd_buffer_offset;
  float2 hiz_factor;
  float hiz_depth;
  uint recheck_counter_buffer_offset;
};

struct CameraCullData {
  CameraData camera_data;
  float4x4 proj;
  float4 planes[6]; // world space planes
  float near_plane;
  float far_plane;
  float inv_tan_half_fov;
  float aspect_ratio;
};

ConstantBuffer<VirtualView> views;

StructuredBuffer<InstanceData> instance_data;
StructuredBuffer<InstanceMeshletInfo> instance_meshlet_info;

StructuredBuffer<InstanceMeshletCullInfo> instance_meshlet_cull_info;

RWStructuredBuffer<InstanceMeshletCullInfo> recheck_cull_info;

StructuredBuffer<MeshletDesc> meshlet_info_buffer;
StructuredBuffer<MeshletBound> meshlet_bound_buffer;

// 0 for processed instance, 1 for processed meshlet
RWByteAddressBuffer counters_buffer;
RWStructuredBuffer<DrawCommandData> command_buffer;

Texture2D<float> hiz_depth;
SamplerState depth_sampler;

MOER_PUSH_CONSTANT ConstantBuffer<MeshletCullInput> input;

[numthreads(64, 1, 1)] void prepass(uint3 dtid
                                    : SV_DispatchThreadID) {
  // process meshlets
  uint total_meshlet_count =
      counters_buffer.Load<uint>(input.counter_buffer_offset);
  if (dtid.x >= total_meshlet_count) {
    return;
  }
  InstanceMeshletCullInfo cull_info = instance_meshlet_cull_info[dtid.x];

  InstanceData data = instance_data[cull_info.instance_id];
  MeshletBound bound = meshlet_bound_buffer[cull_info.meshlet_id];

  Culler cull;
  cull.Init();
  cull.CullFrustum(views, bound.center, bound.radius, data.model2world,
                   data.scale);

  float4x4 local_2_proj = mul(views.prev_view_proj, data.model2world);
  cull.CullHZB(views, hiz_depth, depth_sampler, bound.center, bound.radius,
               local_2_proj, data.scale, input.hiz_factor, input.hiz_depth);
  bool need_recheck = cull.b_visible && cull.b_occluded;
  uint need_recheck_count = WaveActiveCountBits(need_recheck);
  uint recheck_id_offset = 0;
  if (WaveIsFirstLane()) {
    counters_buffer.InterlockedAdd(input.recheck_counter_buffer_offset,
                                   need_recheck_count, recheck_id_offset);
  }

  uint recheck_lane_offset = WavePrefixCountBits(need_recheck);
  recheck_id_offset =
      WaveReadLaneFirst(recheck_id_offset) + recheck_lane_offset;

  if (need_recheck) {
    recheck_cull_info[recheck_id_offset] = cull_info;
    return;
  }

  bool visible = cull.b_visible && !cull.b_occluded;

  uint wave_meshlet_count = WaveActiveCountBits(visible);
  uint cmd_offset = 0;
  if (WaveIsFirstLane()) {
    counters_buffer.InterlockedAdd(input.draw_cmd_buffer_offset,
                                   wave_meshlet_count, cmd_offset);
  }
  cmd_offset = WaveReadLaneFirst(cmd_offset);
  uint lane_offset = WavePrefixCountBits(visible);
  cmd_offset += lane_offset;

  if (visible) {
    DrawCommandData cmd = (DrawCommandData)0;
    MeshletDesc meshlet_desc = meshlet_info_buffer[cull_info.meshlet_id];
    InstanceMeshletInfo instance_mesh_info =
        instance_meshlet_info[cull_info.instance_id];

    cmd.index_count = meshlet_desc.index_count;
    cmd.instance_count = 1;
    cmd.first_index =
        meshlet_desc.index_offset + instance_mesh_info.index_offset;
    cmd.vertex_offset =
        meshlet_desc.vertex_offset + instance_mesh_info.vertex_offset;
    cmd.first_instance = cull_info.instance_id;
    command_buffer[cmd_offset] = cmd;
  }
}

    [numthreads(64, 1, 1)] void recheck_pass(uint3 dtid
                                             : SV_DispatchThreadID) {

  uint total_count =
      counters_buffer.Load<uint>(input.recheck_counter_buffer_offset);
  if (dtid.x >= total_count) {
    return;
  }

  InstanceMeshletCullInfo cull_info = instance_meshlet_cull_info[dtid.x];
  InstanceData data = instance_data[cull_info.instance_id];

  MeshletBound bound = meshlet_bound_buffer[cull_info.meshlet_id];
  Culler cull;
  cull.Init();
  float4x4 local_2_proj = mul(views.view_proj, data.model2world);
  cull.CullHZB(views, hiz_depth, depth_sampler, bound.center, bound.radius,
               local_2_proj, data.scale, input.hiz_factor, input.hiz_depth);
  bool visible = !cull.b_occluded;

  uint wave_meshlet_count = WaveActiveCountBits(visible);
  uint cmd_offset = 0;
  if (WaveIsFirstLane()) {
    counters_buffer.InterlockedAdd(input.draw_cmd_buffer_offset,
                                   wave_meshlet_count, cmd_offset);
  }

  uint lane_offset = WavePrefixCountBits(visible);
  cmd_offset = WaveReadLaneFirst(cmd_offset) + lane_offset;

  if (visible) {
    DrawCommandData cmd = (DrawCommandData)0;
    MeshletDesc meshlet_desc = meshlet_info_buffer[cull_info.meshlet_id];
    InstanceMeshletInfo instance_mesh_info =
        instance_meshlet_info[cull_info.instance_id];

    cmd.index_count = meshlet_desc.index_count;
    cmd.instance_count = 1;
    cmd.first_index =
        meshlet_desc.index_offset + instance_mesh_info.index_offset;
    cmd.vertex_offset =
        meshlet_desc.vertex_offset + instance_mesh_info.vertex_offset;
    cmd.first_instance = cull_info.instance_id;
    command_buffer[cmd_offset] = cmd;
  }
}