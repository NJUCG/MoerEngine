#include "config/ConfigManager.h"
#include "misc/Types.h"
#include "rhi/ShaderConstantLayout.h"
#include "serialize/Serializer.h"
#include "shader/ShaderCompiler.h"
#include "shader/ShaderPipeline.h"

#include <filesystem>
#include <iostream>
#include <sstream>

using namespace Moer;
using namespace Moer::Render;

namespace {

class ReservedNameConstant : public ComputePipeline {
public:
    DEFINE_COMPUTE_PIPELINE_CLASS(ReservedNameConstant);
    DEFINE_SHADER_CONSTANT(uint32, bdls_114514);
    DEFINE_SHADER_ARGS(bdls_114514);
};

void Require(bool condition, const char* message) {
    if (!condition)
        throw std::runtime_error(message);
}

template<typename Fn>
void RequireRejected(Fn&& fn) {
    try {
        fn();
    } catch (const std::invalid_argument&) {
        return;
    }
    throw std::runtime_error("Invalid shader reflection was accepted");
}

std::string Serialize(const ReflectParamInfo& parameter) {
    std::ostringstream bytes(std::ios::binary);
    OutputStream       stream(bytes);
    stream << parameter;
    return bytes.str();
}

ReflectParamInfo Deserialize(const std::string& bytes) {
    std::istringstream input(bytes, std::ios::binary);
    InputStream        stream(input);
    ReflectParamInfo   parameter;
    stream >> parameter;
    Require(!input.fail(), "Truncated shader reflection was accepted");
    return parameter;
}

void CheckTypedAccess() {
    ReflectParamInfo parameter;
    auto&            spirv_reflection = parameter.GetSpirvReflection();
    Require(
        spirv_reflection.TryGetResource() != nullptr && spirv_reflection.TryGetConstant() == nullptr &&
            spirv_reflection.TryGetBindlessArray() == nullptr,
        "Default reflection has no valid resource type"
    );
    spirv_reflection.data = ReflectParamInfo::Constant{.size = 4, .custom_flag = {.active = 1}};
    Require(
        spirv_reflection.TryGetConstant() != nullptr && spirv_reflection.TryGetResource() == nullptr &&
            spirv_reflection.TryGetBindlessArray() == nullptr,
        "Constant reflection has the wrong type"
    );
    try {
        spirv_reflection.Get<ReflectParamInfo::Resource>("value", "Resource");
        throw std::runtime_error("Wrong reflection type was accepted");
    } catch (const std::invalid_argument& error) {
        const std::string message = error.what();
        Require(
            message.find("value") != std::string::npos && message.find("Resource") != std::string::npos,
            "Type error did not identify the parameter and expected type"
        );
    }

    ShaderParametersInfoMap reflection;
    reflection.reflect_map.emplace(std::string(ReflectParamInfo::bdls_name), parameter);
    reflection.reflect_map["arbitrary_table_name"].GetSpirvReflection().data =
        ReflectParamInfo::BindlessArray{};
    reflection.reflect_map["ordinary_resource"].GetSpirvReflection().data = ReflectParamInfo::Resource{};
    PipelineShaderInfo info{
        .shaders           = {{.name = "typed", .shader_param_map = &reflection}},
        .argument_metadata = ReservedNameConstant::GetArgumentMetadata()
    };
    Require(ValidatePipelineConstants(info, 128) == 4, "A parameter name was used as its type tag");

    auto copy = reflection;
    copy.reflect_map.at(std::string(ReflectParamInfo::bdls_name)).GetSpirvReflection().data =
        ReflectParamInfo::BindlessArray{};
    info.shaders.front().shader_param_map = &copy;
    RequireRejected([&] {
        ValidatePipelineConstants(info, 128);
    });
    Require(
        reflection.reflect_map.at(std::string(ReflectParamInfo::bdls_name))
                .GetSpirvReflection()
                .TryGetConstant() != nullptr,
        "Copying reflection did not preserve ownership"
    );
}

void CheckBindingVariants() {
    ShaderCompilerInput ordinary{};
    ordinary.target_info               = ShaderTargetInfo(ST_COMPUTE, SP_VULKAN_SM6);
    auto automatic                     = ordinary;
    automatic.environment.binding_mode = ShaderBindingMode::AutomaticBindless;
    Require(automatic != ordinary, "Binding modes share a shader cache key");

    Moer::Render::Shader shader{};
    shader.reflection.resource_indices = {
        {"lights", IndexedResourceKind::StructuredBuffer, 4, {32}},
        {"tlas", IndexedResourceKind::AccelerationStructure, 12},
        {"typed", IndexedResourceKind::TypedBuffer, 16, {.format = PF_R32_UINT}},
        {"cb", IndexedResourceKind::ConstantBuffer, 20, {.constant_size = 32, .constant_copies = {{4, 16, 8}}}}
    };
    std::ostringstream bytes(std::ios::binary);
    OutputStream       output(bytes);
    output << automatic << shader;
    std::istringstream   data(bytes.str(), std::ios::binary);
    InputStream          input(data);
    ShaderCompilerInput  key{};
    Moer::Render::Shader restored{};
    input >> key >> restored;
    Require(!data.fail() && key == automatic && restored.reflection.resource_indices == shader.reflection.resource_indices, "Shader cache lost the binding mode or logical indices");
}

void CheckSerialization() {
    ReflectParamInfo resource{ReflectParamInfo::SpirvParameterReflection{
        17,
        ReflectParamInfo::Resource{
            .set           = 2,
            .binding       = 3,
            .sampled       = 1,
            .desc_type     = 4,
            .resource_type = 5,
            .count         = 6,
            .custom_flag   = {.active = 1},
            .format        = PF_R32_SFLOAT
        }
    }};
    const auto       resource_bytes    = Serialize(resource);
    const auto       restored_resource = Deserialize(resource_bytes);
    const auto&      r                 = *restored_resource.GetSpirvReflection().TryGetResource();
    Require(
        restored_resource.GetSpirvReflection().stage_bits == 17 && r.set == 2 && r.binding == 3 &&
            r.sampled == 1 && r.desc_type == 4 && r.resource_type == 5 && r.count == 6 &&
            r.custom_flag.active && r.format == PF_R32_SFLOAT,
        "Resource cache lost fields"
    );
    Require(
        resource_bytes.size() == 38 && resource_bytes[0] == 0 && resource_bytes[1] == 0,
        "Resource cache does not use its fixed field format"
    );

    ReflectParamInfo constant{ReflectParamInfo::SpirvParameterReflection{
        19,
        ReflectParamInfo::Constant{.offset = 16, .size = 12, .padded_size = 16, .custom_flag = {.active = 1}}
    }};
    const auto       constant_bytes    = Serialize(constant);
    const auto       restored_constant = Deserialize(constant_bytes);
    const auto&      c                 = *restored_constant.GetSpirvReflection().TryGetConstant();
    Require(
        restored_constant.GetSpirvReflection().stage_bits == 19 && c.offset == 16 && c.size == 12 &&
            c.padded_size == 16 && c.custom_flag.active,
        "Constant cache lost fields"
    );
    Require(
        constant_bytes.size() == 22 && constant_bytes[0] == 0 && constant_bytes[1] == 1,
        "Constant cache does not use its fixed field format"
    );

    ReflectParamInfo table{ReflectParamInfo::SpirvParameterReflection{23, ReflectParamInfo::BindlessArray{}}};
    auto&            bindings = std::get<ReflectParamInfo::BindlessArray>(table.GetSpirvReflection().data);
    bindings.array                  = ReflectParamInfo::Bindless{2, 3, 4, 5, 6, 7, {.active = 1}};
    bindings.image                  = ReflectParamInfo::Bindless{8, 9, 10, 11, 12, 13, {.active = 0}};
    bindings.acceleration_structure = ReflectParamInfo::Bindless{14, 15, 16, 17, 18, 19, {.active = 1}};
    const auto  table_bytes         = Serialize(table);
    const auto  restored_table      = Deserialize(table_bytes);
    const auto& b                   = *restored_table.GetSpirvReflection().TryGetBindlessArray();
    Require(
        restored_table.GetSpirvReflection().stage_bits == 23 && b.array && b.image &&
            b.acceleration_structure && !b.buffer && !b.sampler,
        "Bindless cache lost array presence"
    );
    const ReflectParamInfo::Bindless* restored[] = {&*b.array, &*b.image, &*b.acceleration_structure};
    const ReflectParamInfo::Bindless* original[] = {
        &*bindings.array, &*bindings.image, &*bindings.acceleration_structure
    };
    for (size_t index = 0; index < 3; ++index) {
        const auto& lhs = *restored[index];
        const auto& rhs = *original[index];
        Require(
            lhs.set == rhs.set && lhs.binding == rhs.binding && lhs.count == rhs.count &&
                lhs.desc_type == rhs.desc_type && lhs.resource_type == rhs.resource_type &&
                lhs.stage_bits == rhs.stage_bits && lhs.custom_flag.active == rhs.custom_flag.active,
            "Bindless cache lost binding fields"
        );
    }
    Require(table_bytes[0] == 0 && table_bytes[1] == 2, "Bindless cache type tag changed");

    ReflectParamInfo dxil{ReflectParamInfo::DxilParameterReflection{
        .slot = 2, .space = 3, .count = 4, .type = 0xabcd, .byte_size = 0x1234, .byte_offset = 32
    }};
    const auto  dxil_bytes    = Serialize(dxil);
    const auto  restored_dxil = Deserialize(dxil_bytes);
    const auto&      d             = restored_dxil.GetDxilReflection();
    Require(
        d.slot == 2 && d.space == 3 && d.count == 4 && d.type == 0xabcd && d.byte_size == 0x1234 && d.byte_offset == 32,
        "DXIL cache lost fields"
    );
    Require(dxil_bytes.size() == 21 && dxil_bytes[0] == 1, "DXIL cache does not use its fixed field format");
    Require(
        std::get_if<ReflectParamInfo::SpirvParameterReflection>(&restored_dxil.backend_data) == nullptr,
        "DXIL reflection was read as SPIR-V"
    );

    // Exercise the serializer dispatch used by Shader::reflection.reflect_map.
    UnorderedMap<std::string, ReflectParamInfo> parameters{
        {"resource", resource}, {"constant", constant}, {"table", table}, {"dxil", dxil}
    };
    std::stringstream bytes(std::ios::in | std::ios::out | std::ios::binary);
    OutputStream      output(bytes);
    output << parameters;
    InputStream                                 input(bytes);
    UnorderedMap<std::string, ReflectParamInfo> round_trip;
    input >> round_trip;
    Require(!bytes.fail() && round_trip.size() == parameters.size(), "Reflection map cache failed");
    for (const auto& [name, parameter] : parameters) {
        Require(
            Serialize(round_trip.at(name)) == Serialize(parameter), "Reflection map cache changed a parameter"
        );
    }

    for (const auto& valid : {resource_bytes, constant_bytes, table_bytes, dxil_bytes}) {
        for (size_t length = 0; length < valid.size(); ++length) {
            bool rejected = false;
            try {
                Deserialize(valid.substr(0, length));
            } catch (const std::exception&) {
                rejected = true;
            }
            Require(rejected, "Truncated reflection cache was accepted");
        }
    }
    auto invalid = constant_bytes;
    invalid[0]   = char(0xff);
    RequireRejected([&] {
        Deserialize(invalid);
    });
    invalid    = constant_bytes;
    invalid[1] = char(0xff);
    RequireRejected([&] {
        Deserialize(invalid);
    });
    invalid    = table_bytes;
    invalid[6] = 2;
    RequireRejected([&] {
        Deserialize(invalid);
    });
}

void CheckStageBindings() {
    constexpr auto surface  = "pipelines/raster/geometry/TessellatedSurface.hlsl";
    constexpr auto graphics = "test/GraphicsStages.hlsl";
    constexpr struct {
        EShaderType stage;
        const char* source;
        const char* entry;
        const char* parameter;
        uint32      set;
    } stages[] = {
        {ST_VERTEX, surface, "SurfaceVS", "surface_data", 1},
        {ST_HULL, surface, "SurfaceHS", "surface_data", 2},
        {ST_DOMAIN, surface, "SurfaceDS", "surface_data", 3},
        {ST_FRAGMENT, surface, "SurfacePS", "surface_data", 0},
        {ST_HULL, graphics, "HullMain", "work_count", 2},
        {ST_GEOMETRY, graphics, "GeometryMain", "draw_color", 4},
        {ST_AMPLIFICATION, graphics, "TaskMain", "work_count", 2},
        {ST_MESH, graphics, "MeshMain", "draw_color", 1},
    };
    for (const auto& [stage, source, entry, parameter, set] : stages) {
        ShaderCompilerInput input{};
        input.target_info               = {stage, SP_VULKAN_SM6};
        input.entry_point               = entry;
        input.relative_source_file_path = source;
        input.shader_name               = entry;
        const auto spirv = ShaderCompiler::Compile(ShaderCompilerInput(input));
        Require(spirv.b_succeeded, "Failed to compile a Vulkan graphics stage");
        const auto* resource =
            spirv.parameter_map.reflect_map.at(parameter).GetSpirvReflection().TryGetResource();
        Require(resource && resource->set == set && resource->binding == 0 && resource->custom_flag.active,
                "Constant buffer did not get its stage-local Vulkan binding");
#if defined(_WIN32)
        input.target_info.shader_platform = SP_WIN_D3D_SM6;
        const auto dxil = ShaderCompiler::Compile(std::move(input));
        Require(dxil.b_succeeded, "Failed to compile a D3D12 graphics stage");
        const auto& cb = dxil.parameter_map.reflect_map.at(parameter).GetDxilReflection();
        Require(cb.space == 0 && cb.slot == 0, "Vulkan stage numbering leaked into DXIL");
#endif
    }
}

void CheckAutomaticBindless(EShaderPlatform platform) {
    ShaderCompilerInput input{};
    input.target_info               = ShaderTargetInfo(ST_COMPUTE, platform);
    input.entry_point               = "ComputeMain";
    input.relative_source_file_path = "test/AutomaticBindless.hlsl";
    input.environment.binding_mode  = ShaderBindingMode::AutomaticBindless;
    const auto compile              = [&] {
        auto out = ShaderCompiler::Compile(ShaderCompilerInput(input));
        for (const auto& error : out.errors)
            std::cerr << error << '\n';
        Require(out.b_succeeded && out.source_dependencies.size() > 1, "Automatic shader or include tracking failed");
        const auto& map = out.parameter_map.reflect_map;
        Require(
            map.contains("moer_resource_indices") && !map.contains("result"),
            "Incorrect automatic index block or UAV binding"
        );
        if (input.entry_point == "MixedMain") {
            Require(
                (map.contains(std::string(ReflectParamInfo::bdls_name)) == (platform == SP_VULKAN_SM6)) && map.contains("layers"),
                "Manual table or explicit resource array was converted"
            );
            if (platform == SP_VULKAN_SM6) {
                const auto* layers = map.at("layers").GetSpirvReflection().TryGetResource();
                Require(layers && layers->count == 2, "SPIR-V reflection lost the fixed descriptor array length");
            }
        } else {
            Require(
                !map.contains("items") && !map.contains("color") && !map.contains("filter_sampler"),
                "Converted resources still have ordinary slots"
            );
        }
        return out.parameter_map.resource_indices;
    };
    using Kind = IndexedResourceKind;
    const Array<ShaderResourceIndex> expected{
        {"color", Kind::Texture2D, 0}, {"filter_sampler", Kind::Sampler, 4},
        {"raw_input", Kind::ByteAddressBuffer, 12},
        {"items", Kind::StructuredBuffer, 16, {platform == SP_WIN_D3D_SM6 ? 8u : 0u}},
        {"result", Kind::RWStructuredBuffer, 20, {platform == SP_WIN_D3D_SM6 ? 4u : 0u}}
    };
    Require(compile() == expected, "Lost automatic parameter types, reflected offsets, stride or liveness");
    input.entry_point = "UniformView";
    const auto uniform = compile();
    Require(uniform.size() == 2 && uniform.back().name == "uniform_input" &&
                uniform.back().kind == Kind::ConstantBuffer &&
                (platform != SP_WIN_D3D_SM6 || uniform.back().layout.constant_size == 16),
            "Automatic ConstantBuffer did not retain its layout");
    input.entry_point = "NestedUniforms";
    input.environment.SetDefine("TEST_NESTED_UNIFORMS", true);
    const auto nested = compile();
    Require(
        nested.size() == (platform == SP_VULKAN_SM6 ? 2u : 3u) &&
            nested.back().kind == Kind::ConstantBuffer && nested.back().name == "views",
        "Nested constant buffers must preserve field access and avoid shadowing local fields"
    );
    input.entry_point = "TypedViews";
    const auto typed = compile();
    Require(typed.size() == 3 && typed[0].layout.format == PF_R32_UINT && typed[1].layout.format == PF_R32_SFLOAT &&
                typed[2].kind == Kind::RWTypedBuffer && typed[2].layout.format == PF_R32_UINT,
            "Automatic texel buffer formats did not survive reflection");
    input.entry_point = "WriteViews";
    const auto writes = compile();
    Require(writes.size() == 2 && writes[0].kind == Kind::RWByteAddressBuffer &&
                writes[1].kind == Kind::RWTexture2D, "Raw and formatted texture UAVs must be indexed");
    input.entry_point = "TraceMain";
    input.environment.SetDefine("TEST_TLAS", true);
    const Array<ShaderResourceIndex> history{
        {"result", Kind::RWStructuredBuffer, 20, {platform == SP_WIN_D3D_SM6 ? 4u : 0u}},
        {"tlas", Kind::AccelerationStructure, 24}, {"prev_tlas", Kind::AccelerationStructure, 28}
    };
    Require(compile() == history, "Current and previous TLAS were not independently reflected");

    input.entry_point = "MixedMain";
    input.environment.SetDefine("TEST_MIXED", true);
    const Array<ShaderResourceIndex> mixed{
        {"result", Kind::RWStructuredBuffer, 20, {platform == SP_WIN_D3D_SM6 ? 4u : 0u}},
        {"tlas", Kind::AccelerationStructure, 24}
    };
    Require(compile() == mixed, "Manual GPU handles and automatic TLAS indices did not coexist");
}

void CheckPackedParameters() {
    const auto compile = [](EShaderType stage, const char* entry,
                            ShaderBindingMode mode = ShaderBindingMode::AutomaticBindless) {
        ShaderCompilerInput input{};
        input.target_info = ShaderTargetInfo(stage, SP_VULKAN_SM6);
        input.entry_point = entry;
        input.relative_source_file_path = "test/PackedParameters.hlsl";
        auto& env = input.environment;
        env.binding_mode = mode;
        env.SetDefine("MOER_PACKED_CONSTANT_BYTES", 16u);
        env.SetDefine("MOER_INDEX_OFFSET_color_sampler", 16u);
        env.SetDefine("MOER_INDEX_COUNT_color_sampler", 1u);
        env.SetDefine("MOER_INDEX_OFFSET_color", 20u);
        env.SetDefine("MOER_INDEX_COUNT_color", 1u);
        auto result = ShaderCompiler::Compile(std::move(input));
        for (const auto& error : result.errors)
            std::cerr << error << '\n';
        Require(result.b_succeeded, "Failed to compile packed Vulkan parameters");
        return std::move(result.parameter_map);
    };
    const auto check_ordinary = [&](EShaderType stage, const char* entry, uint32 set) {
        const auto parameters = compile(stage, entry, ShaderBindingMode::Ordinary);
        const auto& map = parameters.reflect_map;
        const auto* block = map.at("moer_parameters").GetSpirvReflection().TryGetResource();
        const auto* draw = map.at("draw").GetSpirvReflection().TryGetConstant();
        const auto* color = map.at("color").GetSpirvReflection().TryGetResource();
        Require(parameters.resource_indices.empty() && draw && draw->offset == 0 && draw->size == 16 &&
                    block && block->set == set && block->desc_type == VDT_UNIFORM_BUFFER &&
                    color && color->set == set && color->binding != block->binding,
                "Ordinary resources and constants must share their stage set with distinct bindings");
    };
    check_ordinary(ST_VERTEX, "VertexMain", 1);
    check_ordinary(ST_FRAGMENT, "PixelMain", 0);
    const auto vertex = compile(ST_VERTEX, "VertexMain");
    const auto pixel = compile(ST_FRAGMENT, "PixelMain");
    const auto constants = compile(ST_FRAGMENT, "ConstantsOnly");
    const auto empty = compile(ST_FRAGMENT, "NoParameters");
    for (const auto* parameters : {&vertex, &pixel, &constants}) {
        const auto& map = parameters->reflect_map;
        const auto* block = map.at("moer_parameters").GetSpirvReflection().TryGetResource();
        const auto* draw = map.at("draw").GetSpirvReflection().TryGetConstant();
        Require(block && block->set == 0 && block->binding == 0 && block->desc_type == VDT_UNIFORM_BUFFER &&
                    draw && draw->offset == 0 && draw->size == 16 && !map.contains("moer_resource_indices"),
                "Expected one packed UBO at set 0 binding 0");
    }
    Require(vertex.resource_indices.size() == 1 && vertex.resource_indices[0].byte_offset == 20 &&
                pixel.resource_indices.size() == 2 && pixel.resource_indices[0].byte_offset == 20 &&
                pixel.resource_indices[1].byte_offset == 16, "Packed offsets must follow the pipeline argument layout");
    Require(constants.resource_indices.empty() && empty.resource_indices.empty() &&
                !empty.reflect_map.contains("draw"), "Unused parameters must not require uploads");
}

void CheckCompilerReflection() {
    ConfigManager::GetInstance().Init(std::filesystem::path(MOER_TEST_WORKSPACE));
    ShaderCompiler::Init();
    CheckStageBindings();
    CheckPackedParameters();
    CheckAutomaticBindless(SP_VULKAN_SM6);
#if defined(_WIN32)
    CheckAutomaticBindless(SP_WIN_D3D_SM6);
#endif
    ShaderCompilerInput input{};
    input.target_info.shader_type     = ST_COMPUTE;
    input.target_info.shader_platform = SP_VULKAN_SM6;
    input.entry_point                 = "ComputeMain";
    input.relative_source_file_path   = "test/ShaderParameterReflection.hlsl";
    input.shader_name                 = "typed_reflection";
    const auto output                 = ShaderCompiler::Compile(ShaderCompilerInput(input));
    Require(output.b_succeeded, "Reflection shader did not compile");
    const auto& parameters = output.parameter_map.reflect_map;
    Require(
        parameters.at("result").GetSpirvReflection().TryGetResource() != nullptr &&
            parameters.at("params").GetSpirvReflection().TryGetConstant() != nullptr,
        "Compiler did not assign resource and constant types"
    );
    const auto* bindings =
        parameters.at(std::string(ReflectParamInfo::bdls_name)).GetSpirvReflection().TryGetBindlessArray();
    Require(
        bindings && bindings->array && bindings->buffer && bindings->image && bindings->sampler,
        "Compiler did not aggregate bindless arrays"
    );
    Require(
        bindings->array->custom_flag.active && bindings->buffer->custom_flag.active &&
            bindings->image->custom_flag.active && bindings->sampler->custom_flag.active,
        "Compiler lost bindless array activity"
    );

    input.environment.SetDefine("MOER_TEST_REFLECTION_COLLISION", uint32(1));
    RequireRejected([&] {
        ShaderCompiler::Compile(ShaderCompilerInput(input));
    });
}

} // namespace

int main() {
    try {
        CheckTypedAccess();
        CheckSerialization();
        CheckBindingVariants();
        CheckCompilerReflection();
        std::cout << "Shader parameter types, reflection and cache: success; sizeof(ReflectParamInfo)="
                  << sizeof(ReflectParamInfo) << '\n';
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
