#pragma once

#include "rhi/RHIShaderReflection.h"

namespace Moer::Render {

inline constexpr std::string_view resource_index_prefix = "moer_index_";
inline constexpr std::string_view resource_table_prefix = "moer_table_";

constexpr uint32 ResourceTableSet(IndexedResourceKind kind) {
    switch (kind) {
        case IndexedResourceKind::ByteAddressBuffer:
        case IndexedResourceKind::StructuredBuffer:
            return 5;
        case IndexedResourceKind::Sampler:
            return 7;
        case IndexedResourceKind::AccelerationStructure:
            return 8;
        default:
            return 6;
    }
}

// Offsets and liveness come from the compiled block, not source order.
std::string GenerateBindlessHlsl(
    std::string_view            source,
    bool                        spirv,
    bool                        manual_tables,
    Array<ShaderResourceIndex>& indices
);

} // namespace Moer::Render
