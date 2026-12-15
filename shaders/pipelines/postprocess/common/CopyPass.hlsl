#include "core/common/Bindless.hlsl"
#include "core/common/Common.hlsl"
DECLARE_BINDLESS_RESOURCES()
#include "shared/raster/ShaderParameters.h"

DEFINE_SHADER_CONSTANT(Moer::CopyPassBindlessParam, param)

float main(float2 uv : TEXCOORD0) : SV_TARGET {
    return TextureHandle(moer_constants.param.input_image).Sample2D<float>(uv);
}
