// 负责调用 DXC 编译 Shader，并从 DXIL/SPIR-V 结果中提取资源绑定信息。

#include "shader/ShaderCompiler.h"
#include "config/ConfigManager.h"
#include "misc/Hash.h"
#include "misc/STL.h"
#include "misc/Types.h"
#include "rhi/RHIResource.h"
#include "shader/ShaderResourceManager.h"
#include "spirv.hpp"
#include "spirv_common.hpp"
#include <algorithm>
#include <cassert>
#include <optional>
#include <stdexcept>
#include <variant>
#if defined(_WIN32)
#include <winerror.h>
#include <wrl/client.h>
#include "DXILBufferLayout.h"
#endif
#if PLATFORM_WINDOWS
#ifndef NOMINMAX
#define NOMINMAX 1
#endif
#endif

#include "rhi/RHI.h"
#include "AutomaticBindless.h"
#include "rhi/ShaderResourceIndex.h"
#include "DXCUtils.h"
#include "log/LogSystem.h"
#include "rhi/RHICommon.h"
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <stdint.h>
#include <string>
#include <string_view>

#include "dxcapi.h"
#include "spirv_cross.hpp"
#if defined(__APPLE__)
#include "spirv_msl.hpp"
#endif
#if defined(_WIN32)
using Microsoft::WRL::ComPtr;
#else
template<typename T>
using ComPtr = CComPtr<T>;
#endif
using ShaderParametersInfoMap   = Moer::Render::ShaderParametersInfoMap;
using ShaderCompilerEnvironment = Moer::Render::ShaderCompilerEnvironment;
using ShaderFileDependency      = Moer::Render::ShaderFileDependency;
using ReflectParamInfo          = Moer::Render::ReflectParamInfo;

namespace {
// The mesh path replaces the vertex, tessellation and geometry stages.
// Mesh and Task can therefore reuse the Vertex and Hull sets respectively.
constexpr Moer::uint32 VulkanStageSet(EShaderType stage) {
    switch (stage) {
        case ST_VERTEX:
        case ST_MESH:
        case ST_RAY_MISS:
            return 1;
        case ST_HULL:
        case ST_AMPLIFICATION:
        case ST_RAY_CLOSESTHIT:
            return 2;
        case ST_DOMAIN:
            return 3;
        case ST_GEOMETRY:
            return 4;
        default:
            return 0; // Pixel and compute, and the default space for library profiles.
    }
}

#if defined(__APPLE__)
struct MetalShaderSource {
    std::string code;
    std::string entry_point;
};

MetalShaderSource TranslateToMetal(
    IDxcResult* result, EShaderType shader_type, bool vertex_for_tessellation
) {
    ComPtr<IDxcBlob> spirv;
    if (FAILED(result->GetResult(&spirv)) || !spirv || spirv->GetBufferSize() % sizeof(Moer::uint32) != 0) {
        throw std::runtime_error("DXC did not produce valid SPIR-V for Metal translation");
    }

    spirv_cross::CompilerMSL compiler(
        static_cast<const Moer::uint32*>(spirv->GetBufferPointer()),
        spirv->GetBufferSize() / sizeof(Moer::uint32)
    );
    auto options = compiler.get_msl_options();
    // The shared bindless texture binding aliases typed HLSL texture arrays.
    // SPIRV-Cross requires MSL 3.0 for mutable argument-buffer aliasing.
    options.set_msl_version(3, 0);
    options.argument_buffers = true;
    options.argument_buffers_tier = spirv_cross::CompilerMSL::Options::ArgumentBuffersTier::Tier2;
    options.vertex_for_tessellation = vertex_for_tessellation;
    options.multi_patch_workgroup = shader_type == ST_HULL;
    options.raw_buffer_tese_input = shader_type == ST_DOMAIN;
    compiler.set_msl_options(options);
    if (shader_type == ST_DOMAIN) {
        // DXC omits OutputVertices from the domain stage's SPIR-V. Metal's raw
        // patch input still needs the control point count for per-patch offsets.
        // The current Metal RHI supports triangle patches with three points.
        compiler.set_execution_mode(spv::ExecutionModeOutputVertices, 3);
    }

    const auto resources = compiler.get_shader_resources();
    const auto mark_runtime_array_set = [&compiler](const auto& resource_list) {
        for (const auto& resource : resource_list) {
            const auto& type = compiler.get_type(resource.type_id);
            if (std::find(type.array.begin(), type.array.end(), 0) != type.array.end()) {
                const Moer::uint32 set = compiler.get_decoration(resource.id, spv::DecorationDescriptorSet);
                compiler.set_argument_buffer_device_address_space(set, true);
            }
        }
    };
    mark_runtime_array_set(resources.separate_images);
    mark_runtime_array_set(resources.storage_images);
    mark_runtime_array_set(resources.separate_samplers);
    mark_runtime_array_set(resources.storage_buffers);
    mark_runtime_array_set(resources.acceleration_structures);
    // Metal does not accept an acceleration-structure pointer as an argument-
    // buffer member. Keep the descriptor set containing a scalar TLAS on the
    // direct resource binding path; bindless runtime-array sets stay indirect.
    for (const auto& resource : resources.acceleration_structures) {
        const auto& type = compiler.get_type(resource.type_id);
        if (std::find(type.array.begin(), type.array.end(), 0) == type.array.end()) {
            compiler.add_discrete_descriptor_set(
                compiler.get_decoration(resource.id, spv::DecorationDescriptorSet)
            );
        }
    }

    const auto entry_points = compiler.get_entry_points_and_stages();
    if (entry_points.size() != 1) {
        throw std::runtime_error("Metal translation currently requires exactly one shader entry point");
    }
    MetalShaderSource source;
    source.code = compiler.compile();
    if (vertex_for_tessellation) {
        // SPIRV-Cross emits [[grid_size]] for the vertex capture output stride.
        // On Metal this value is zero for our compute dispatch, so pass the
        // actual grid extent explicitly at a reserved buffer slot.
        constexpr std::string_view original = "uint3 spvStageInputSize [[grid_size]]";
        constexpr std::string_view replacement =
            "constant uint3& spvStageInputSize [[buffer(30)]]";
        const size_t position = source.code.find(original);
        if (position == std::string::npos) {
            throw std::runtime_error("Metal tessellation vertex grid size binding was not found");
        }
        source.code.replace(position, original.size(), replacement);
    }
    source.entry_point = compiler.get_cleansed_entry_point_name(
        entry_points.front().name, entry_points.front().execution_model
    );
    return source;
}
#endif
} // namespace

// 包装默认 IDxcIncludeHandler，在每次 LoadSource 时记录被 include 文件的路径和时间戳。
// 用于构建 shader cache 的依赖列表，以便后续判断缓存是否因源文件变更而过期。
class TrackingIncludeHandler final : public IDxcIncludeHandler {
public:
    explicit TrackingIncludeHandler(IDxcIncludeHandler* wrapped) : m_wrapped(wrapped) {
        if (m_wrapped) m_wrapped->AddRef();
    }
    ~TrackingIncludeHandler() {
        if (m_wrapped) m_wrapped->Release();
    }

    HRESULT STDMETHODCALLTYPE LoadSource(LPCWSTR pFilename, IDxcBlob** ppIncludeSource) override {
        HRESULT hr = m_wrapped->LoadSource(pFilename, ppIncludeSource);
        if (SUCCEEDED(hr) && pFilename) {
            std::filesystem::path fpath(pFilename);
            ShaderFileDependency dep;
            try {
                auto canonical = std::filesystem::canonical(fpath);
                dep.path      = canonical.generic_string();
                dep.timestamp = std::filesystem::last_write_time(canonical).time_since_epoch().count();
            } catch (...) {
                dep.path      = fpath.generic_string();
                dep.timestamp = 0;
            }
            m_included_files.push_back(std::move(dep));
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDxcIncludeHandler)) {
            *ppvObject = static_cast<IDxcIncludeHandler*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_ref_count; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG ref = --m_ref_count;
        if (ref == 0) delete this;
        return ref;
    }

    Moer::Array<ShaderFileDependency> TakeIncludedFiles() { return std::move(m_included_files); }

private:
    IDxcIncludeHandler*               m_wrapped = nullptr;
    ULONG                             m_ref_count = 1;
    Moer::Array<ShaderFileDependency> m_included_files;
};

class DXCompiler final {
public:
    static DXCompiler& GetInstance() {
        static DXCompiler instance;
        return instance;
    }

    void Compile(const ShaderCompilerInput& input, ShaderCompilerOutput& output);

private:
    DXCompiler();

    ComPtr<IDxcCompiler3>      compiler;
    ComPtr<IDxcLibrary>        library;
    ComPtr<IDxcIncludeHandler> include_handler;
    ComPtr<IDxcUtils>          utils;

    void ReflectSPIRV(ComPtr<IDxcResult> result, ShaderParametersInfoMap& _param_map);
#if defined(_WIN32)
    void ReflectDXIL(
        ComPtr<IDxcResult>         result,
        const ShaderCompilerInput& _input,
        ShaderParametersInfoMap&   _param_map
    );
#endif
};

DXCompiler::DXCompiler() {
    // Library 提供 include handler，Compiler 与 Utils 分别负责编译和结果处理。
    HRESULT hres = DxcCreateInstance(CLSID_DxcLibrary, IID_PPV_ARGS(&library));
    if (FAILED(hres)) {
        LOG_ERROR("dxcompiler library load fail.");
        return;
    }
    library->CreateIncludeHandler(&include_handler);

    hres = DxcCreateInstance(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler));
    if (FAILED(hres)) {
        LOG_ERROR("Could not init DXC Compiler");
        return;
    }

    hres = DxcCreateInstance(CLSID_DxcUtils, IID_PPV_ARGS(&utils));
    if (FAILED(hres)) {
        LOG_ERROR("Could not init DXC Utiliy");
        return;
    }
}

void DXCompiler::Compile(const ShaderCompilerInput& _input, ShaderCompilerOutput& _output) {
    const auto dxc_header_path = std::filesystem::path(MOER_DXC_SHADER_INCLUDE_DIR);
    const auto dxc_hlsl_header_path = dxc_header_path / "hlsl";

    auto push_back_error_message = [&_output](std::string message) {
        _output.errors.push_back(std::move(message));
        _output.b_succeeded = false;
    };

    auto add_dx_arg = [](Moer::Array<std::wstring>& arguments) {
        arguments.push_back(L"-DDXIL=1");

        arguments.push_back(DXC_ARG_DEBUG);
        arguments.push_back(L"-Qembed_debug");
    };

    auto add_vk_arg = [](Moer::Array<std::wstring>& arguments, EShaderType stage) {
        arguments.push_back(L"-spirv");
        arguments.push_back(L"-fspv-target-env=vulkan1.3");
        arguments.push_back(L"-fvk-use-dx-position-w");
        arguments.push_back(L"-fvk-use-dx-layout");
        arguments.push_back(L"-auto-binding-space");
        arguments.push_back(std::to_wstring(VulkanStageSet(stage)));
        arguments.push_back(L"-fspv-preserve-interface");
        arguments.push_back(L"-DVULKAN=1");
        // 新版 DXC 的 SPIR-V ResourceDescriptorHeap 仍受上游问题 #7181 影响；
        // 在对应版本稳定前，DX 平台继续输出 DXIL，Vulkan 平台继续使用当前 SPIR-V 参数组合。
    };

    auto add_metal_arg = [](Moer::Array<std::wstring>& arguments) {
        // DXC emits SPIR-V as an intermediate; SPIRV-Cross then emits MSL.
        arguments.push_back(L"-spirv");
        arguments.push_back(L"-fspv-target-env=vulkan1.3");
        arguments.push_back(L"-fvk-use-dx-layout");
        arguments.push_back(L"-fvk-auto-shift-bindings");
        arguments.push_back(L"-fspv-preserve-interface");
        arguments.push_back(L"-DMETAL=1");
        arguments.push_back(L"-DMOER_SPIRV_BINDLESS=1");
        arguments.push_back(L"-DMOER_UNIFIED_RW_BINDING=1");
    };

    auto set_default_args = [add_dx_arg, add_vk_arg, add_metal_arg, dxc_header_path, dxc_hlsl_header_path](
                                Moer::Array<std::wstring>& arguments,
                                EShaderPlatform            _platform,
                                EShaderType                _type,
                                std::string_view           _entry_point
                            ) {
        arguments.push_back(L"-T");

        arguments.push_back(GetPlatform(_type, _platform));
        arguments.push_back(L"-E");
        arguments.emplace_back(std::wstring(_entry_point.begin(), _entry_point.end()));
        arguments.push_back(L"-I");
        arguments.push_back(Moer::ConfigManager::GetInstance().GetEngineShaderPath().generic_wstring());
        arguments.push_back(L"-I");
        arguments.push_back(Moer::ConfigManager::GetInstance().GetEngineShaderSharedPath().generic_wstring());
        // 允许 Shader 引用随仓库提供的 DXC 标准头，例如 cooperative_matrix.h。
        arguments.push_back(L"-I");
        arguments.push_back(dxc_header_path.generic_wstring());
        if (std::filesystem::is_directory(dxc_hlsl_header_path)) {
            arguments.push_back(L"-I");
            arguments.push_back(dxc_hlsl_header_path.generic_wstring());
        }
        if (_platform == SP_WIN_D3D_SM6)
            add_dx_arg(arguments);
        else if (_platform == SP_VULKAN_SM6)
            add_vk_arg(arguments, _type);
        else if (_platform == SP_METAL_MSL)
            add_metal_arg(arguments);
    };
    auto add_debug_arg = [](Moer::Array<std::wstring>& arguments) {
        arguments.push_back(DXC_ARG_ALL_RESOURCES_BOUND);
        arguments.push_back(DXC_ARG_OPTIMIZATION_LEVEL3);
        arguments.push_back(DXC_ARG_DEBUG_NAME_FOR_BINARY);
    };

    auto add_define_arg = [](Moer::Array<std::wstring>&                          arguments,
                             const Moer::UnorderedMap<std::string, std::string>& _defines) {
        Moer::Array<DxcDefine> defines(_defines.size());

        for (const auto& define : _defines) {
            std::basic_string<wchar_t, std::char_traits<wchar_t>, m_defualt_allocator<wchar_t>> temp_first(
                define.first.begin(), define.first.end()
            );
            std::basic_string<wchar_t, std::char_traits<wchar_t>, m_defualt_allocator<wchar_t>> temp_second(
                define.second.begin(), define.second.end()
            );
            arguments.push_back(std::format(L"-D{}={}", temp_first, temp_second));
        }
    };

    auto add_compile_arg = [](Moer::Array<std::wstring>&                     arguments,
                              decltype(_input.environment.GetCompilerArgs()) _compile_args) {
        for (const auto& arg : _compile_args) {
            std::basic_string<wchar_t, std::char_traits<wchar_t>, m_defualt_allocator<wchar_t>> temp_first(
                arg.first.begin(), arg.first.end()
            );
            auto temp_second = ShaderCompilerEnvironment::GetVariantWStr(arg.second);
            arguments.push_back(std::format(L"-D{}={}", temp_first, temp_second));
        }
    };

    auto root_path = Moer::ConfigManager::GetInstance().GetEngineShaderPath();

    std::filesystem::path file_path;
    try {
        file_path = std::filesystem::canonical(root_path / _input.relative_source_file_path);
    } catch (const std::filesystem::filesystem_error& e) {
        LOG_ERROR(
            "Shader file not found: {}; Error info: {}",
            (root_path / _input.relative_source_file_path).string(),
            e.what()
        );
        // 此处没有足够上下文恢复，交由上层统一决定是否终止 Shader 编译流程。
        throw;
    }

    auto last_write_time = std::filesystem::last_write_time(file_path);

    Moer::Array<std::wstring> arguments = {file_path.generic_wstring().c_str()};

    set_default_args(
        arguments,
        (EShaderPlatform)_input.target_info.shader_platform,
        (EShaderType)_input.target_info.shader_type,
        _input.entry_point
    );
#if _DEBUG
    add_debug_arg(arguments);
#endif
    add_compile_arg(arguments, _input.environment.GetCompilerArgs());
    add_define_arg(arguments, _input.environment.GetDefines());

    {
        auto read_data_from_file = [](const std::filesystem::path& _file_path) -> std::string {
            std::ifstream     file_stream(_file_path);
            std::stringstream file_source_stream;
            file_source_stream << file_stream.rdbuf();
            file_stream.close();
            return file_source_stream.str();
        };
        auto                 file_data = read_data_from_file(file_path);
        Moer::Array<LPCWSTR> options;
        for (const auto& argument : arguments)
            options.push_back(argument.c_str());

        ComPtr<TrackingIncludeHandler> tracker;
#if defined(_WIN32)
        auto* tracking_handler = new TrackingIncludeHandler(include_handler.Get());
#else
        auto* tracking_handler = new TrackingIncludeHandler(include_handler.p);
#endif
        tracker.Attach(tracking_handler);
        const auto compile = [&](std::string_view text, ComPtr<IDxcResult>& result) {
            DxcBuffer     buffer{text.data(), text.size(), DXC_CP_UTF8};
            const HRESULT hr = compiler->Compile(
                &buffer, options.data(), static_cast<Moer::uint32>(options.size()), tracking_handler, IID_PPV_ARGS(&result)
            );
            HRESULT status = E_FAIL;
            if (SUCCEEDED(hr) && result && SUCCEEDED(result->GetStatus(&status)) && SUCCEEDED(status))
                return true;
            ComPtr<IDxcBlobEncoding> errors;
            if (result)
                result->GetErrorBuffer(&errors);
            push_back_error_message(errors ? static_cast<const char*>(errors->GetBufferPointer()) : "DXC failed without diagnostics");
            return false;
        };

        auto&            indices = _output.parameter_map.resource_indices;
        std::string      generated;
        std::string_view source = file_data;
        if (_input.environment.binding_mode == Moer::Render::ShaderBindingMode::AutomaticBindless &&
            _input.target_info.shader_platform != SP_METAL_MSL) {
            ComPtr<IDxcResult> preprocessed;
            options.push_back(L"-P");
            if (!compile(source, preprocessed))
                return;
            options.pop_back();
            // Includes and user defines have already been expanded. In particular,
            // a command-line macro may have been undefined partway through a file.
            std::erase_if(options, [](LPCWSTR arg) { return std::wstring_view(arg).starts_with(L"-D"); });
            ComPtr<IDxcBlobUtf8> hlsl;
            if (FAILED(preprocessed->GetOutput(DXC_OUT_HLSL, IID_PPV_ARGS(&hlsl), nullptr)) || !hlsl) {
                push_back_error_message("DXC produced no preprocessed HLSL");
                return;
            }
            const bool             spirv = _input.target_info.shader_platform == SP_VULKAN_SM6;
            const std::string_view expanded{hlsl->GetStringPointer(), hlsl->GetStringLength()};
            generated = Moer::Render::GenerateBindlessHlsl(
                expanded, spirv, _input.environment, indices
            );
#if defined(_WIN32)
            // Direct heap lookups do not retain a named DXIL resource. Reflect
            // the original declaration once for all views needing layout data.
            using Kind = Moer::Render::IndexedResourceKind;
            const auto needs_layout = [](const auto& index) {
                return index.kind == Kind::StructuredBuffer || index.kind == Kind::RWStructuredBuffer ||
                       index.kind == Kind::TypedBuffer || index.kind == Kind::RWTypedBuffer || index.kind == Kind::ConstantBuffer;
            };
            if (!spirv && std::ranges::any_of(indices, needs_layout)) {
                ComPtr<IDxcResult> layout;
                if (!compile(expanded, layout))
                    return;
                ComPtr<IDxcBlob>               data;
                ComPtr<ID3D12ShaderReflection> reflection;
                if (FAILED(layout->GetOutput(DXC_OUT_REFLECTION, IID_PPV_ARGS(&data), nullptr)) || !data)
                    throw std::invalid_argument("DXC returned no original buffer layout");
                DxcBuffer bytes{data->GetBufferPointer(), data->GetBufferSize(), 0};
                if (FAILED(utils->CreateReflection(&bytes, IID_PPV_ARGS(&reflection))))
                    throw std::invalid_argument("DXC buffer reflection failed");
                for (auto& index : indices) {
                    if (!needs_layout(index))
                        continue;
                    D3D12_SHADER_INPUT_BIND_DESC binding{};
                    if (FAILED(reflection->GetResourceBindingDescByName(index.name.c_str(), &binding)))
                        continue; // An unused declaration has no descriptor.
                    if (index.kind == Kind::TypedBuffer || index.kind == Kind::RWTypedBuffer) {
                        index.layout.format = Moer::Render::D3D12::TypedBufferFormat(binding);
                        continue;
                    }
                    D3D12_SHADER_BUFFER_DESC desc{};
                    auto*                    block = reflection->GetConstantBufferByName(index.name.c_str());
                    if (index.kind == Kind::ConstantBuffer) {
                        auto layout = Moer::Render::D3D12::ReflectBufferLayout(block);
                        index.layout.constant_size = layout.native_size;
                        index.layout.constant_copies = std::move(layout.copies);
                    } else if (block && SUCCEEDED(block->GetDesc(&desc))) {
                        index.layout.structure_stride = desc.Size;
                    }
                }
            }
#endif
            source = generated;
        }

        ComPtr<IDxcResult> result;
        if (!compile(source, result))
            return;
        Moer::uint64     result_hash[2] = {};
        ComPtr<IDxcBlob> hash;
        result->GetOutput(DXC_OUT_SHADER_HASH, IID_PPV_ARGS(&hash), nullptr);
        ComPtr<IDxcBlob> code;
        if (FAILED(result->GetResult(&code)) || !code) {
            push_back_error_message("DXC produced no shader object");
            return;
        }
        if (hash) {
            memcpy(result_hash, static_cast<const DxcShaderHash*>(hash->GetBufferPointer())->HashDigest, sizeof(result_hash));
        } else {
            const std::string_view bytes{static_cast<const char*>(code->GetBufferPointer()), code->GetBufferSize()};
            result_hash[0] = GetHash(bytes.substr(0, bytes.size() / 2));
            result_hash[1] = GetHash(bytes.substr(bytes.size() / 2));
        }

        if (_input.target_info.shader_platform == SP_VULKAN_SM6 ||
            _input.target_info.shader_platform == SP_METAL_MSL) {
            ReflectSPIRV(result, _output.parameter_map);
        } else {
#if defined(_WIN32)
            // D3D12 使用 DXIL 反射，Vulkan 使用 SPIR-V 反射。
            ReflectDXIL(result, _input, _output.parameter_map);
#else
            push_back_error_message("DXIL shader reflection is only supported on Windows");
            return;
#endif
        }

        std::erase_if(indices, [](const auto& index) {
            return index.byte_offset == UINT32_MAX;
        });

        const auto* data = static_cast<const Moer::uint8*>(code->GetBufferPointer());
        const auto  size = code->GetBufferSize();
        _output.shader_code.resize(size);
        std::copy(data, data + size, _output.shader_code.begin());

        _output.b_succeeded                 = true;
        _output.shader_name_hash            = _input.shader_name_hash;
        _output.compiled_hash1              = result_hash[0];
        _output.compiled_hash2              = result_hash[1];
        _output.mutation_id                 = _input.mutation_id;
        _output.target_info                 = _input.target_info;
        _output.cached                      = false;
        _output.source_file_last_write_time = last_write_time.time_since_epoch().count();

        // 收集主文件 + include 文件的依赖信息
        _output.source_dependencies.clear();
        _output.source_dependencies.push_back(ShaderFileDependency{
            .path      = file_path.generic_string(),
            .timestamp = static_cast<long long>(last_write_time.time_since_epoch().count()),
        });
        auto included = tracking_handler->TakeIncludedFiles();
        for (auto& dep : included) {
            _output.source_dependencies.push_back(std::move(dep));
        }
#if defined(__APPLE__)
        if (_input.target_info.shader_platform == SP_METAL_MSL) {
            try {
                const bool vertex_for_tessellation =
                    _input.environment.GetDefines().contains("MOER_METAL_TESS_VS_CAPTURE");
                MetalShaderSource metal_source = TranslateToMetal(
                    result.p, static_cast<EShaderType>(_input.target_info.shader_type),
                    vertex_for_tessellation
                );
                _output.shader_code.assign(metal_source.code.begin(), metal_source.code.end());
                _output.compiled_entry_name = std::move(metal_source.entry_point);
            } catch (const std::exception& error) {
                push_back_error_message(std::string("Metal shader translation failed: ") + error.what());
            }
        }
#endif
    }
}

void ShaderCompiler::Init() {
    static_cast<void>(DXCompiler::GetInstance());
}

ShaderCompilerOutput* ShaderCompiler::Compile(const ShaderCompilerInput& input) {
    auto* output = MoerNew(ShaderCompilerOutput)();
    DXCompiler::GetInstance().Compile(input, *output);
    return output;
}

ShaderCompilerOutput ShaderCompiler::Compile(ShaderCompilerInput&& input) {
    ShaderCompilerOutput output;
    DXCompiler::GetInstance().Compile(input, output);
    return output;
}

namespace {
void RecordResourceIndex(ShaderParametersInfoMap& parameters, std::string_view member, Moer::uint32 offset) {
    if (!member.starts_with(Moer::Render::resource_index_prefix))
        throw std::invalid_argument("Unexpected field in the automatic resource index block");
    member.remove_prefix(Moer::Render::resource_index_prefix.size());
    auto& indices = parameters.resource_indices;
    auto  index   = std::ranges::find(indices, member, &Moer::Render::ShaderResourceIndex::name);
    if (index == indices.end() || offset % sizeof(Moer::uint32))
        throw std::invalid_argument("Invalid resource index member: " + std::string(member));
    index->byte_offset = offset;
}
} // namespace

void DXCompiler::ReflectSPIRV(ComPtr<IDxcResult> _result, ShaderParametersInfoMap& _param_map) {
    ComPtr<IDxcBlob> code;
    _result->GetResult(&code);
    const Moer::uint8* data = (Moer::uint8*)code->GetBufferPointer();
    Moer::uint32       size = code->GetBufferSize();

    using namespace Moer;

    constexpr std::string_view bdles_suffix      = "_114514_bdls";
    constexpr std::string_view bdls_array_suffix = "_array_114514_bdls";
    auto                       is_bdls           = [&](const std::string& _name) {
        return _name.ends_with(bdles_suffix);
    };
    auto get_real_name = [](const std::string& _name) {
        return _name.substr(0, _name.find_first_of("__"));
    };
    auto is_bdls_array = [&](const std::string& _name) {
        return _name.ends_with(bdls_array_suffix);
    };
#define SetZeroIfEmpty(_param) \
    if (!_param.has_value())   \
        _param = ReflectParamInfo::Bindless();

    Moer::UnorderedMap<std::string, ReflectParamInfo> reflect_map;

    {
        std::span<Moer::uint32>      spirv_code_span((Moer::uint32*)data, size / sizeof(Moer::uint32));
        spirv_cross::Compiler        comp(spirv_code_span.data(), spirv_code_span.size());
        const auto                   stage_bits = uint32(ToPipelineStageFlag(comp.get_execution_model()));
        if (comp.get_execution_model() == spv::ExecutionModelGLCompute) {
            _param_map.compute_local_size = uint3{
                comp.get_execution_mode_argument(spv::ExecutionModeLocalSize, 0),
                comp.get_execution_mode_argument(spv::ExecutionModeLocalSize, 1),
                comp.get_execution_mode_argument(spv::ExecutionModeLocalSize, 2)
            };
        }
        spirv_cross::ShaderResources resources = comp.get_shader_resources();

        auto active     = comp.get_active_interface_variables();
        auto active_res = comp.get_shader_resources(active);

        Moer::UnorderedSet<std::string> active_res_names;
        for (auto& res : active_res.separate_images) {
            active_res_names.insert(comp.get_name(res.id));
        }
        for (auto& res : active_res.storage_images) {
            active_res_names.insert(comp.get_name(res.id));
        }
        for (auto& res : active_res.storage_buffers) {
            active_res_names.insert(comp.get_name(res.id));
        }
        for (auto& res : active_res.uniform_buffers) {
            active_res_names.insert(comp.get_name(res.id));
        }
        for (auto& res : active_res.push_constant_buffers) {
            active_res_names.insert(comp.get_name(res.id));
        }
        for (auto& res : active_res.acceleration_structures) {
            active_res_names.insert(comp.get_name(res.id));
        }
        for (auto& res : active_res.separate_samplers) {
            active_res_names.insert(comp.get_name(res.id));
        }

        auto res_is_active = [&](spirv_cross::Resource& _res) {
            auto name = comp.get_name(_res.id);
            return active_res_names.contains(name);
        };

#define GET_RESOURCE_DEFAULT_INFOS(resource)                                         \
    auto set       = comp.get_decoration(resource.id, spv::DecorationDescriptorSet); \
    auto binding   = comp.get_decoration(resource.id, spv::DecorationBinding);       \
    auto name      = comp.get_name(resource.id);                                     \
    auto type      = comp.get_type(resource.base_type_id);                           \
    auto count     = type.array.size() > 0 ? type.array[0] : 1;                      \
    auto is_active = res_is_active(resource)

        auto handle_bdls_res_tex =
            [&](spirv_cross::Resource& _res, EVulkanDescriptorType _desc_type, EShaderResourceType _srt) {
                GET_RESOURCE_DEFAULT_INFOS(_res);
                const auto [entry, inserted] = reflect_map.try_emplace(
                    std::string(ReflectParamInfo::bdls_name),
                    ReflectParamInfo{ReflectParamInfo::SpirvParameterReflection{
                        stage_bits, ReflectParamInfo::BindlessArray{}
                    }}
                );
                auto& spirv_reflection = entry->second.GetSpirvReflection();
                if (spirv_reflection.TryGetBindlessArray() == nullptr) {
                    throw std::invalid_argument("Conflicting reflected bindless parameter: " + entry->first);
                }
                auto& bdls_param = std::get<ReflectParamInfo::BindlessArray>(spirv_reflection.data);
                ReflectParamInfo::Bindless*       target     = nullptr;

                if (_desc_type == VDT_STORAGE_BUFFER) {
                    if (is_bdls_array(name)) {
                        SetZeroIfEmpty(bdls_param.array);
                        target = &bdls_param.array.value();
                    } else {
                        SetZeroIfEmpty(bdls_param.buffer);
                        target = &bdls_param.buffer.value();
                    }
                } else if (_desc_type == VDT_SAMPLED_IMAGE) {
                    SetZeroIfEmpty(bdls_param.image);
                    target = &bdls_param.image.value();

                } else if (_desc_type == VDT_SAMPLER) {
                    SetZeroIfEmpty(bdls_param.sampler);
                    target = &bdls_param.sampler.value();
                } else if (_desc_type == VDT_ACCELERATION_STRUCTURE) {
                    SetZeroIfEmpty(bdls_param.acceleration_structure);
                    target = &bdls_param.acceleration_structure.value();
                } else {
                    LOG_INFO("unknown bindless type {}", uint32(_desc_type));
                    assert(false && "unknown bindless type");
                }
                target->set           = set;
                target->binding       = binding;
                target->count         = count;
                target->desc_type     = _desc_type;
                target->resource_type = _srt;
                target->stage_bits    = stage_bits;
                target->custom_flag.active |= is_active;
            };

        auto handle_res =
            [&](spirv_cross::Resource& _res, EVulkanDescriptorType _desc_type, EShaderResourceType _srt) {
                GET_RESOURCE_DEFAULT_INFOS(_res);
                ReflectParamInfo::Resource res{};
                res.set                    = set;
                res.binding                = binding;
                res.sampled                = type.image.sampled;
                res.desc_type              = _desc_type;
                res.resource_type          = _srt;
                res.count                  = count;
                res.format                 = ToPixelFormat(type.image.format);
                res.custom_flag.active     = is_active;
                if (!reflect_map
                         .try_emplace(
                             name,
                             ReflectParamInfo{ReflectParamInfo::SpirvParameterReflection{stage_bits, res}}
                         )
                         .second) {
                    throw std::invalid_argument("Duplicate reflected shader parameter: " + name);
                }
            };

        auto handle_all_res =
            [&](spirv_cross::Resource& _res, EVulkanDescriptorType _desc_type, EShaderResourceType _srt) {
                const auto name = comp.get_name(_res.id);
                if (!_param_map.resource_indices.empty() && name.starts_with(Moer::Render::resource_table_prefix)) {
                    auto& indices = _param_map.resource_indices;
                    const auto  index   = std::ranges::find(indices, name.substr(Moer::Render::resource_table_prefix.size()), &Moer::Render::ShaderResourceIndex::name);
                    if (index == indices.end() || comp.get_decoration(_res.id, spv::DecorationBinding) != 0 ||
                        comp.get_decoration(_res.id, spv::DecorationDescriptorSet) != Moer::Render::ResourceInfo(index->kind).set)
                        throw std::invalid_argument("Unexpected automatic resource table: " + name);
                    if (_desc_type == VDT_UNIFORM_TEXEL_BUFFER || _desc_type == VDT_STORAGE_TEXEL_BUFFER)
                        index->layout.format = ToPixelFormat(comp.get_type(_res.base_type_id).image.format);
                    return;
                }
                if (is_bdls(_res.name)) {
                    handle_bdls_res_tex(_res, _desc_type, _srt);
                } else {
                    handle_res(_res, _desc_type, _srt);
                }
            };

        for (auto& resource : resources.storage_images) {
            auto name = comp.get_name(resource.id);
            auto type = comp.get_type(resource.base_type_id);

            if (type.image.dim == spv::DimBuffer) {
                handle_all_res(resource, VDT_STORAGE_TEXEL_BUFFER, EShaderResourceType::SRT_UAV);

            } else {
                handle_all_res(resource, VDT_STORAGE_IMAGE, EShaderResourceType::SRT_UAV);
            }
        }

        for (auto& resource : resources.separate_images) {
            auto type = comp.get_type(resource.base_type_id);
            if (type.image.dim == spv::DimBuffer) {
                handle_all_res(resource, VDT_UNIFORM_TEXEL_BUFFER, EShaderResourceType::SRT_SRV);
            } else {
                handle_all_res(resource, VDT_SAMPLED_IMAGE, EShaderResourceType::SRT_SRV);
            }
        }

        for (auto& resource : resources.separate_samplers) {
            handle_all_res(resource, VDT_SAMPLER, EShaderResourceType::SRT_SAMPLER);
        }

        for (auto& resource : resources.storage_buffers) {
            spirv_cross::Bitset buffer_flags = comp.get_buffer_block_flags(resource.id);
            handle_all_res(
                resource,
                VDT_STORAGE_BUFFER,
                buffer_flags.get(spv::DecorationNonWritable) ? EShaderResourceType::SRT_SRV :
                                                               EShaderResourceType::SRT_UAV
            );
        }

        for (auto& resource : resources.uniform_buffers) {
            if (!_param_map.resource_indices.empty() &&
                comp.get_name(resource.id) == ShaderParametersInfoMap::index_block_name) {
                const auto& type = comp.get_type(resource.base_type_id);
                for (const auto& range : comp.get_active_buffer_ranges(resource.id))
                    RecordResourceIndex(_param_map, comp.get_member_name(type.self, range.index),
                                        comp.type_struct_member_offset(type, range.index));
            }
            handle_all_res(resource, VDT_UNIFORM_BUFFER, EShaderResourceType::SRT_CBV);
        }

        for (auto& resource : resources.push_constant_buffers) {
            GET_RESOURCE_DEFAULT_INFOS(resource);
            const auto record_constant = [&](const std::string& argument_name,
                                             uint32             offset,
                                             uint32             size,
                                             bool               active) {
                ReflectParamInfo::Constant constant{};
                constant.size = constant.padded_size = size;
                constant.offset = offset;
                constant.custom_flag.active = active;
                if (argument_name == ReflectParamInfo::bindless_index_address_name) {
                    // Keep the declared extent even when this entry point does not read
                    // the address. Pipeline layouts must cover the whole SPIR-V block.
                    auto [entry, inserted] = reflect_map.try_emplace(
                        std::string(ReflectParamInfo::bdls_name),
                        ReflectParamInfo{ReflectParamInfo::SpirvParameterReflection{
                            stage_bits, ReflectParamInfo::BindlessArray{}
                        }}
                    );
                    auto& bindings = std::get<ReflectParamInfo::BindlessArray>(
                        entry->second.GetSpirvReflection().data
                    );
                    if (bindings.index_table_address) {
                        throw std::invalid_argument("Duplicate bindless index-table address");
                    }
                    bindings.index_table_address = constant;
                    return;
                }
                if (!reflect_map
                         .try_emplace(
                             argument_name,
                             ReflectParamInfo{ReflectParamInfo::SpirvParameterReflection{stage_bits, constant}
                             }
                         )
                         .second) {
                    throw std::invalid_argument("Duplicate reflected shader parameter: " + argument_name);
                }
            };
            if (name == ReflectParamInfo::constants_name) {
                const auto ranges = comp.get_active_buffer_ranges(resource.id);
                for (uint32 member = 0; member < type.member_types.size(); ++member) {
                    const auto member_name = comp.get_member_name(type.self, member);
                    const bool active = is_active && std::any_of(ranges.begin(), ranges.end(),
                        [member](const auto& range) { return range.index == member; });
                    record_constant(member_name, comp.type_struct_member_offset(type, member), static_cast<uint32>(comp.get_declared_struct_member_size(type, member)), active);
                }
            } else {
                // Legacy single-argument shaders keep their block name and start at byte zero.
                record_constant(name, 0, static_cast<uint32>(comp.get_declared_struct_size(type)), is_active);
            }
        }

        for (auto& resource : resources.acceleration_structures) {
            handle_all_res(resource, VDT_ACCELERATION_STRUCTURE, SRT_SRV);
        }
    }
#undef SetZeroIfEmpty

#undef GET_RESOURCE_DEFAULT_INFOS

    _param_map.reflect_map.swap(reflect_map);
}

#define DX_CHECK_HRESULT(hr)                                         \
    do {                                                             \
        HRESULT _hr = (hr);                                          \
        if (_hr < 0) {                                               \
            LOG_CRITICAL("ERROR: hresult={:#x}", (unsigned int)_hr); \
            std::terminate();                                        \
        }                                                            \
    } while (0)

#if defined(_WIN32)
void DXCompiler::ReflectDXIL(
    ComPtr<IDxcResult>         result,
    const ShaderCompilerInput& _input,
    ShaderParametersInfoMap&   _param_map
) {
    using Moer::uint32;

    // DXC 将反射数据作为独立输出返回，不能直接复用编译后的 Shader Blob。
    ComPtr<IDxcBlob> reflectionBlob{};
    DX_CHECK_HRESULT(result->GetOutput(DXC_OUT_REFLECTION, IID_PPV_ARGS(&reflectionBlob), nullptr));

    const DxcBuffer reflectionBuffer{
        .Ptr      = reflectionBlob->GetBufferPointer(),
        .Size     = reflectionBlob->GetBufferSize(),
        .Encoding = 0,
    };

    ComPtr<ID3D12ShaderReflection> shaderReflection{};
    utils->CreateReflection(&reflectionBuffer, IID_PPV_ARGS(&shaderReflection));
    D3D12_SHADER_DESC shaderDesc{};
    shaderReflection->GetDesc(&shaderDesc);

    Moer::UnorderedMap<std::string, ReflectParamInfo> reflect_map;

    constexpr std::string_view bdls_array_suffix = "_array_114514_bdls";
    auto                       is_bdls_array     = [&](const std::string& _name) {
        return _name.ends_with(bdls_array_suffix);
    };

    for (int i = 0; i < shaderDesc.BoundResources; ++i) {
        D3D12_SHADER_INPUT_BIND_DESC shaderInputBindDesc{};
        DX_CHECK_HRESULT(shaderReflection->GetResourceBindingDesc(i, &shaderInputBindDesc));

        std::string name = shaderInputBindDesc.Name;
        if (is_bdls_array(name)) {
            name = ReflectParamInfo::bdls_name; // Bindless 数组统一映射到内部保留名称。
        }
        ReflectParamInfo::DxilParameterReflection param_info{};
        param_info.slot  = shaderInputBindDesc.BindPoint;
        param_info.space = shaderInputBindDesc.Space;
        param_info.count = shaderInputBindDesc.BindCount;

        switch (shaderInputBindDesc.Type) {
            case D3D_SIT_CBUFFER: {
                // 当前统一按 ConstantBuffer 反射；如需 RootConstant，应在参数模型层单独设计。
                param_info.type = Moer::uint32(ED3D12ShaderVariableType::ConstantBuffer);
                auto* cb        = shaderReflection->GetConstantBufferByName(shaderInputBindDesc.Name);
                assert(cb);
                D3D12_SHADER_BUFFER_DESC desc{};
                DX_CHECK_HRESULT(cb->GetDesc(&desc));
                param_info.byte_size = desc.Size;
                if (!_param_map.resource_indices.empty() && name == ShaderParametersInfoMap::index_block_name) {
                    for (uint32 i = 0; i < desc.Variables; ++i) {
                        D3D12_SHADER_VARIABLE_DESC variable{};
                        DX_CHECK_HRESULT(cb->GetVariableByIndex(i)->GetDesc(&variable));
                        if (variable.uFlags & D3D_SVF_USED)
                            RecordResourceIndex(_param_map, variable.Name, variable.StartOffset);
                    }
                }
                if (name == ReflectParamInfo::constants_name && desc.Variables == 1) {
                    // DXIL cbuffer packing may insert gaps between logical
                    // arguments. Preserve reflected offsets for backend upload.
                    auto*                  type = cb->GetVariableByIndex(0)->GetType();
                    D3D12_SHADER_TYPE_DESC type_desc{};
                    DX_CHECK_HRESULT(type->GetDesc(&type_desc));
                    for (uint32 member = 0; member < type_desc.Members; ++member) {
                        D3D12_SHADER_TYPE_DESC member_desc{};
                        DX_CHECK_HRESULT(type->GetMemberTypeByIndex(member)->GetDesc(&member_desc));
                        auto logical = param_info;
                        logical.byte_offset = member_desc.Offset;
                        reflect_map.emplace(type->GetMemberTypeName(member), ReflectParamInfo{logical});
                    }
                }
                assert(shaderInputBindDesc.BindCount == 1); // ? array of constant buffer
            } break;
            case D3D_SIT_TEXTURE: {
                const auto dim = shaderInputBindDesc.Dimension;
                switch (dim) {
                    case D3D_SRV_DIMENSION_BUFFER:
                        param_info.type = Moer::uint32(ED3D12ShaderVariableType::TypedBuffer);
                        break;
                    case D3D_SRV_DIMENSION_TEXTURE1D:
                        param_info.type = Moer::uint32(ED3D12ShaderVariableType::Texture1D);
                        break;
                    case D3D_SRV_DIMENSION_TEXTURE1DARRAY:
                        param_info.type = Moer::uint32(ED3D12ShaderVariableType::Texture1DArray);
                        break;
                    case D3D_SRV_DIMENSION_TEXTURE2D:
                        param_info.type = Moer::uint32(ED3D12ShaderVariableType::Texture2D);
                        break;
                    case D3D_SRV_DIMENSION_TEXTURE2DARRAY:
                        param_info.type = Moer::uint32(ED3D12ShaderVariableType::Texture2DArray);
                        break;
                    case D3D_SRV_DIMENSION_TEXTURE2DMS:
                        param_info.type = Moer::uint32(ED3D12ShaderVariableType::Texture2DMS);
                        break;
                    case D3D_SRV_DIMENSION_TEXTURE2DMSARRAY:
                        param_info.type = Moer::uint32(ED3D12ShaderVariableType::Texture2DMSArray);
                        break;
                    case D3D_SRV_DIMENSION_TEXTURE3D:
                        param_info.type = Moer::uint32(ED3D12ShaderVariableType::Texture3D);
                        break;
                    case D3D_SRV_DIMENSION_TEXTURECUBE:
                        param_info.type = Moer::uint32(ED3D12ShaderVariableType::TextureCube);
                        break;
                    case D3D_SRV_DIMENSION_TEXTURECUBEARRAY:
                        param_info.type = Moer::uint32(ED3D12ShaderVariableType::TextureCubeArray);
                        break;
                    default:
                        LOG_WARNING(
                            "unsupported shader varibale '{}' dimension: '{}' in shader '{}'",
                            shaderInputBindDesc.Name,
                            Moer::uint32(shaderInputBindDesc.Type),
                            _input.shader_name
                        );
                        assert(false && "unsupported type");
                        break;
                }
            } break;
            case D3D_SIT_SAMPLER:
                param_info.type = Moer::uint32(ED3D12ShaderVariableType::Sampler);
                break;
            case D3D_SIT_UAV_RWTYPED: {
                // Shader Model 6.7 才引入可写多重采样纹理；当前枚举仅覆盖现有编译目标使用的类型。
                const auto dim = shaderInputBindDesc.Dimension;
                switch (dim) {
                    case D3D_SRV_DIMENSION_BUFFER:
                        param_info.type = Moer::uint32(ED3D12ShaderVariableType::RWTypedBuffer);
                        break;
                    case D3D_SRV_DIMENSION_TEXTURE1D:
                        param_info.type = Moer::uint32(ED3D12ShaderVariableType::RWTexture1D);
                        break;
                    case D3D_SRV_DIMENSION_TEXTURE1DARRAY:
                        param_info.type = Moer::uint32(ED3D12ShaderVariableType::RWTexture1DArray);
                        break;
                    case D3D_SRV_DIMENSION_TEXTURE2D:
                        param_info.type = Moer::uint32(ED3D12ShaderVariableType::RWTexture2D);
                        break;
                    case D3D_SRV_DIMENSION_TEXTURE2DARRAY:
                        param_info.type = Moer::uint32(ED3D12ShaderVariableType::RWTexture2DArray);
                        break;
                    case D3D_SRV_DIMENSION_TEXTURE3D:
                        param_info.type = Moer::uint32(ED3D12ShaderVariableType::RWTexture3D);
                        break;
                    default:
                        LOG_WARNING(
                            "unsupported shader varibale '{}' rw dimension: '{}' in shader '{}'",
                            shaderInputBindDesc.Name,
                            Moer::uint32(shaderInputBindDesc.Type),
                            _input.shader_name
                        );
                        assert(false && "unsupported type");
                        break;
                }
            } break;
            case D3D_SIT_STRUCTURED:
                param_info.type =
                    Moer::uint32(ED3D12ShaderVariableType::StructuredBuffer); // todo 32_tstruct size/stride)?
                break;
            case D3D_SIT_UAV_RWSTRUCTURED:
                param_info.type = Moer::uint32(ED3D12ShaderVariableType::RWStructuredBuffer);
                break;
            case D3D_SIT_BYTEADDRESS:
                param_info.type = Moer::uint32(ED3D12ShaderVariableType::ByteAddressBuffer);
                break;
            case D3D_SIT_UAV_RWBYTEADDRESS:
                param_info.type = Moer::uint32(ED3D12ShaderVariableType::RWByteAddressBuffer);
                break;
            case D3D_SIT_RTACCELERATIONSTRUCTURE:
                param_info.type = Moer::uint32(ED3D12ShaderVariableType::RaytracingAccelerationStructure);
                break;
            case D3D_SIT_UAV_APPEND_STRUCTURED:
            case D3D_SIT_UAV_CONSUME_STRUCTURED:
            case D3D_SIT_UAV_RWSTRUCTURED_WITH_COUNTER:
            case D3D_SIT_TBUFFER:
            case D3D_SIT_UAV_FEEDBACKTEXTURE:
                LOG_WARNING(
                    "unsupported shader varibale '{}' type: '{}' in shader '{}'",
                    shaderInputBindDesc.Name,
                    Moer::uint32(shaderInputBindDesc.Type),
                    _input.shader_name
                );
                assert(false && "unsupported type");
                break;
        }
        if (!reflect_map.try_emplace(name, ReflectParamInfo{param_info}).second) {
            throw std::invalid_argument("Duplicate reflected shader parameter: " + name);
        }
    }
    _param_map.reflect_map.swap(reflect_map);
}
#endif
