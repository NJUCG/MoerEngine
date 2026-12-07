#ifndef MOER_RHI_SHADER_REFLECTION_H
#define MOER_RHI_SHADER_REFLECTION_H

#include "PixelFormat.h"
#include "RenderAPI.h"
#include "misc/STL.h"
#include "misc/Traits.h"
#include "misc/Types.h"

#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>

namespace Moer {
struct InputStream;
struct OutputStream;
} // namespace Moer

class ShaderCompiler;
class DXCompiler;

namespace Moer::Render {

struct ReflectParamInfo {
    struct CustomFlags {
        uint32 active : 1;
        uint32 padding : 31;
    };

    struct Resource {
        uint32       set;
        uint32       binding;
        uint32       sampled;
        uint32       desc_type;
        uint32       resource_type;
        uint32       count;
        CustomFlags  custom_flag;
        EPixelFormat format;
    };

    struct Constant {
        uint32      offset;
        uint32      size;
        uint32      padded_size;
        CustomFlags custom_flag;
    };

    static constexpr std::string_view bdls_name                   = "bdls_114514";
    static constexpr std::string_view constants_name              = "moer_constants";
    static constexpr std::string_view bindless_index_address_name = "moer_bindless_index_address";

    struct Bindless {
        uint32      set;
        uint32      binding;
        uint32      count;
        uint32      desc_type;
        uint32      resource_type;
        uint32      stage_bits = 0;
        CustomFlags custom_flag;
    };

    struct BindlessArray {
        // Vulkan: address of the plain index table in push constants.
        std::optional<Constant> index_table_address;
        // Metal/DXIL: the index table is still a descriptor-backed resource.
        std::optional<Bindless> array;
        std::optional<Bindless> buffer;
        std::optional<Bindless> image;
        std::optional<Bindless> sampler;
        std::optional<Bindless> acceleration_structure;
    };

    struct SpirvParameterReflection {
        uint32                                          stage_bits = 0;
        std::variant<Resource, Constant, BindlessArray> data       = Resource{};

        const Resource* TryGetResource() const {
            return std::get_if<Resource>(&data);
        }
        const Constant* TryGetConstant() const {
            return std::get_if<Constant>(&data);
        }
        const BindlessArray* TryGetBindlessArray() const {
            return std::get_if<BindlessArray>(&data);
        }

        template<typename T>
        const T& Get(std::string_view parameter_name, std::string_view expected_type) const {
            const auto* value = std::get_if<T>(&data);
            if (value == nullptr) {
                throw std::invalid_argument(
                    "Shader parameter type mismatch for '" + std::string(parameter_name) + "': expected " +
                    std::string(expected_type)
                );
            }
            return *value;
        }
    };

    struct DxilParameterReflection {
        uint32 slot;
        uint32 space;
        uint32 count;
        uint32 type : 16;      // for common resource, see EShaderVariableType
        uint32 byte_size : 16; // padded size, size for root constant
        uint32 byte_offset{0}; // logical member offset inside a DXIL constant buffer

        bool IsBindless() const {
            return count == 0;
        }
    };

    std::variant<SpirvParameterReflection, DxilParameterReflection> backend_data = SpirvParameterReflection{};

    SpirvParameterReflection& GetSpirvReflection() {
        return std::get<SpirvParameterReflection>(backend_data);
    }
    const SpirvParameterReflection& GetSpirvReflection() const {
        return std::get<SpirvParameterReflection>(backend_data);
    }
    DxilParameterReflection& GetDxilReflection() {
        return std::get<DxilParameterReflection>(backend_data);
    }
    const DxilParameterReflection& GetDxilReflection() const {
        return std::get<DxilParameterReflection>(backend_data);
    }

    RENDER_API Moer::OutputStream& operator<<(Moer::OutputStream& stream) const;
    RENDER_API Moer::InputStream& operator>>(Moer::InputStream& stream);
};

struct ShaderParametersInfoMap {
    friend class ::ShaderCompiler;
    friend class ::DXCompiler;

public:
    Moer::UnorderedMap<std::string, ReflectParamInfo> reflect_map;
    uint3                                             compute_local_size{0, 0, 0};
};

} // namespace Moer::Render

#endif // MOER_RHI_SHADER_REFLECTION_H
