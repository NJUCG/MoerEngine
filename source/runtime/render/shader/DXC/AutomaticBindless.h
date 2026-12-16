#pragma once

#include "rhi/RHIShaderReflection.h"

namespace Moer::Render {

struct ShaderCompilerEnvironment;

inline constexpr std::string_view resource_index_prefix = "moer_index_";
inline constexpr std::string_view resource_table_prefix = "moer_table_";

// Offsets and liveness come from the compiled block, not source order.
std::string GenerateBindlessHlsl(
    std::string_view            source,
    bool                        spirv,
    const ShaderCompilerEnvironment& environment,
    Array<ShaderResourceIndex>& indices
);

} // namespace Moer::Render
