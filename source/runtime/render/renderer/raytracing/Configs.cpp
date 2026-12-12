#include "Configs.h"
#include "misc/Types.h"

// 维护帧间 ReSTIR 储层索引与光源采样缓冲区范围。

#include "shaderheaders/shared/ShaderParameters.h"
#include "shaderheaders/shared/lighting/ShaderParameters.h"

namespace Moer::Render {
ImportanceSamplingContext::ImportanceSamplingContext(const ImportanceSamplingParams& _param) :
    di_initial_sample_params(GetDefaultReSTIRDIInitialSampleParams()),
    di_temporal_resample_params(GetDefaultReSTIRDIResampleParams()),
    di_spatial_resample_settings(GetDefaultReSTIRDISpatialResampleParams()),
    di_shading_params(GetDefaultReSTIRDIShadingParams()),
    local_light_ris_buffer_params{},
    env_light_ris_buffer_params{},
    light_buffer_params{},
    grid_config(_param.grid_config) {

    // The grid is the last RIS segment. Only its length can change after initialization.
    const auto& local = _param.local_light_ris_buffer_segment_params;
    const auto& env   = _param.env_light_ris_buffer_segment_params;
    const uint32 env_offset = local.tile_size * local.tile_count;
    local_light_ris_buffer_params = {0, local.tile_size, local.tile_count, 0};
    env_light_ris_buffer_params   = {env_offset, env.tile_size, env.tile_count, 0};
    grid_params.common_params.ris_buffer_offset = env_offset + env.tile_size * env.tile_count;

    restir_di_config.render_width        = _param.render_size.x;
    restir_di_config.render_height       = _param.render_size.y;
    restir_di_config.neighbor_offset_cnt = _param.neighbor_offset_cnt;

    const uint32 render_block_width =
        (restir_di_config.render_width + s_di_reservoir_block_size - 1) / s_di_reservoir_block_size;
    const uint32 render_block_height =
        (restir_di_config.render_height + s_di_reservoir_block_size - 1) / s_di_reservoir_block_size;

    auto& reservoir = restir_di_runtime_config.reservoir_buffer_params;
    reservoir.block_row_pitch   = render_block_width * s_di_reservoir_block_size * s_di_reservoir_block_size;
    reservoir.block_array_pitch = reservoir.block_row_pitch * render_block_height;
    restir_di_runtime_config.common_params.neighbor_offset_mask = _param.neighbor_offset_cnt - 1;

    SetChangeableGridConfig({});
}

void ImportanceSamplingContext::UpdateReSTIRDIBufferIndices() {
    const uint32 previous = di_buffer_indices.shading_input_buff_idx;
    const uint32 initial  = (previous + 1) % s_num_restirdi_reservoir_buffer;
    const uint32 spatial  = (initial + 1) % s_num_restirdi_reservoir_buffer;

    // Temporal resampling updates the initial slice in place. Spatial also reads it on a cold frame.
    di_buffer_indices.initial_sample_output_buff_idx    = initial;
    di_buffer_indices.temperal_resample_input_buff_idx  = previous;
    di_buffer_indices.temperal_resample_output_buff_idx = initial;
    di_buffer_indices.spatial_resample_input_buff_idx   = initial;
    di_buffer_indices.spatial_resample_output_buff_idx  = spatial;
    di_buffer_indices.shading_input_buff_idx            = spatial;
}

DI::LightBufferParams ImportanceSamplingContext::BuildLightBufferParams(
    uint32 frame_offset,
    uint32 num_finite_lights,
    uint32 num_infinite_primitive_lights,
    uint32 num_environment_lights
) {
    DI::LightBufferParams params{};
    params.local_light_region.first_light_idx = frame_offset;
    params.local_light_region.light_cnt       = num_finite_lights;
    params.infinite_light_region.first_light_idx =
        params.local_light_region.first_light_idx + params.local_light_region.light_cnt;
    params.infinite_light_region.light_cnt = num_infinite_primitive_lights;
    params.env_light.light_idx =
        params.infinite_light_region.first_light_idx + params.infinite_light_region.light_cnt;
    params.env_light.light_cnt = num_environment_lights;
    return params;
}

void ImportanceSamplingContext::SetLightBufferParams(
    uint32 _frame_offset,
    uint32 _local_light_region_light_cnt,
    uint32 _infinite_light_region_light_cnt,
    uint32 _env_light_light_cnt
) {
    CommitAcceptedLightBufferParams(BuildLightBufferParams(
        _frame_offset, _local_light_region_light_cnt, _infinite_light_region_light_cnt, _env_light_light_cnt
    ));
}

void ImportanceSamplingContext::TickFrame(uint32 _frame_idx) {
    frame_idx                                 = _frame_idx;
    di_temporal_resample_params.random_number = JenkinsHash(frame_idx);
    UpdateReSTIRDIBufferIndices();

    di_initial_sample_params.env_map_is = light_buffer_params.env_light.light_cnt;
    grid_params.grid_params.cell_x      = grid_config.grid_size.x;
    grid_params.grid_params.cell_y      = grid_config.grid_size.y;
    grid_params.grid_params.cell_z      = grid_config.grid_size.z;

    grid_params.common_params.lights_per_cell = grid_config.GetLightsPerCell();
    grid_params.common_params.local_light_sampling_fallback_mode = s_di_local_light_sample_mode_power_ris;
    grid_params.common_params.local_light_sample_mode            = grid_config.grid_mode;
}

} // namespace Moer::Render
