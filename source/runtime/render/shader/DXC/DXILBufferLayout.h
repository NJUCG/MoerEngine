#pragma once

#include "rhi/RHIShaderReflection.h"
#include <d3d12shader.h>

namespace Moer::Render::D3D12 {

// Original declarations are available during DXC lowering for indexed views,
// and at PSO creation for ordinary views. Both paths use the same layout rules.
EPixelFormat TypedBufferFormat(const D3D12_SHADER_INPUT_BIND_DESC& binding);

struct ConstantLayout {
    uint32                    packed_size = 0;
    uint32                    native_size = 0;
    Array<ShaderConstantCopy> copies;
};
ConstantLayout              ReflectConstantLayout(ID3D12ShaderReflectionType*);
ConstantLayout              ReflectBufferLayout(ID3D12ShaderReflectionConstantBuffer*);
ID3D12ShaderReflectionType* FindConstantType(ID3D12ShaderReflection*, std::string_view);

} // namespace Moer::Render::D3D12
