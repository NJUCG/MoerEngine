/**
 * 请统一Include如下文件，不要Include当前文件
 * CPP:
 *     #include "shaderheaders/shared/raster/ShaderParameters.h"
 * HLSL:
 *     #include "shared/raster/ShaderParameters.h"
 */
#pragma once

#ifdef CONST
#undef CONST
#endif

#ifdef __cplusplus
#include "misc/Traits.h"
namespace Moer::Render {
#else
namespace Moer {
#endif

// MARK: Main Content Begin

#ifdef __cplusplus
static constexpr uint RASTER_CSM_GIZMO_DRAW_SPLIT_FRUSTUM = 1u << 0u;
static constexpr uint RASTER_CSM_GIZMO_DRAW_BOUNDING_SPHERE = 1u << 1u;
#else
static const uint RASTER_CSM_GIZMO_DRAW_SPLIT_FRUSTUM = 1u << 0u;
static const uint RASTER_CSM_GIZMO_DRAW_BOUNDING_SPHERE = 1u << 1u;
#endif

struct CameraGizmoParam {
    float4x4 world2clip;
    float4   camera_position_near;       // xyz = main camera position, w = near visualization distance
    float4   camera_right_tan_half_fov;  // xyz = main camera right, w = tan(fov_y / 2)
    float4   camera_up_aspect;           // xyz = main camera up, w = aspect ratio
    float4   camera_front_far;           // xyz = main camera front, w = far visualization distance
};

struct CsmGizmoCascadeData {
    float4 color;
    float4 sphere_center_radius;
    float4 frustum_corners[8];
};

struct CsmGizmoParam {
    float4x4 world2clip;
    uint     cascade_count;
    uint     draw_flags;
    float4   camera_position_thickness; // xyz = scene camera position, w = world-space line thickness
};

struct EnvironmentFilterParam {
    uint  mode;
    float roughness;
};

struct LightingPassParam {
    float3 extra_ambient_color;
    uint   enable_extra_ambient;
    float3 ibl_scale;
    uint   shading_mode;
    uint   defer_specular;
    uint   unoccluded_output;
};

// UBO (ConstantBuffer)，需要遵循std140
struct LightingData {
    float4x4 world2shadow_clip[4]; // 4层CSM
    float4x4 world2view;
    float4x4 clip2world;

    float4 scale_data[4];

    float4 cascade_split_ratios;       // [0..3]，因为std140才写成float4
    float4 cascade_blend_start_ratios; // [0..3]，因为std140才写成float4
    uint4  cascade_shadow_map;         // [0..3]，因为std140才写成uint4，存放CSM的纹理句柄
    // HLSL支持通过[x]访问float4和uint4，所以HLSL不需要再修改

    float3 camera_position;
    uint   light_count;

    float3 main_light_direction;
    uint   shadow_map_mode;

    float3 light_pos;
    float  light_radius;

    uint shadow_sampling_mode;
    uint shadow_csm_num_of_cascades;
    uint shadow_csm_sm_size;
    uint shadow_csm_visualize_cascade;

    uint  point_shadow_map; //handle
    uint  pcss_enabled;
    float light_size_world; //assumed light size for soft shadow calculation
    float near_clip;

    float far_clip;
    uint  is_csm_blend_enabled;
    uint  shadow_light_index; // GLight owning the screen-space visibility, ~0u if absent
    uint  shadow_padding;

    uint brdf_enable_multi_scatter; // kulla-conty approximation
    uint brdf_NDF_mode;             // NDF Mode
    uint brdf_G_mode;               // 用 Vis_SmithJointGGX 来代替 G_Smith
    uint brdf_G_is_ibl;             // 是否使用IBL的Fresnel近似

    uint4 gaussian_shadow; // shadow data buffer handle, cast enabled, reserved
};

#ifdef __cplusplus
static_assert(sizeof(CameraGizmoParam) <= 128);
static_assert(sizeof(CsmGizmoParam) <= 128);
static_assert(sizeof(CsmGizmoCascadeData) % 16 == 0);
static_assert(sizeof(LightingData) % 16 == 0);
#endif

// MARK: Main Content End

#ifdef __cplusplus
}
#else
}
#endif
//#undef CONST
