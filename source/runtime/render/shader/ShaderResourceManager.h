#ifndef MOERENGINE_SHADER_RESOURCE_MANAGER_H
#define MOERENGINE_SHADER_RESOURCE_MANAGER_H

#include "ShaderPipeline.h"
#include "misc/CountableRef.h"
#include "misc/STL.h"
#include "misc/Types.h"
#include "rhi/RHI.h"
#include "rhi/RHICommon.h"
#include "rhi/RHIResource.h"
#include "serialize/Serializer.h"
#include "shader/ShaderCommon.h"
#include "shader/ShaderMutation.h"
#include <condition_variable>
#include <filesystem>
#include <string_view>
#include <type_traits>

namespace Moer::Render {

struct ShaderInfo {
    std::string               path;
    std::string               entry_name;
    ShaderCompilerEnvironment environment;

    ShaderInfo(
        std::string               _path,
        std::string               _entry_name  = "main",
        ShaderCompilerEnvironment _environment = {}
    ) :
        path(_path),
        entry_name(_entry_name),
        environment(_environment) {}
    ShaderInfo() = default;
    bool Empty() const {
        return path.empty();
    }
};

using ShaderSource = std::variant<ShaderAsset, Shader*>;
struct RasterPipelineConstructor {
    RasterPipelineConstructor(Render::RenderDevice& _device, class ShaderManager&);

    template<typename... Ts>
        requires std::is_constructible<ShaderAsset, Ts...>::value
    RasterPipelineConstructor& Vertex(Ts... _args) {
        vertex_shader_source = ShaderAsset(std::forward<Ts>(_args)...);
        return *this;
    }

    RasterPipelineConstructor& Vertex(Shader& _shader) {
        vertex_shader_source = &_shader;
        return *this;
    }

    template<typename... Ts>
        requires std::is_constructible<ShaderAsset, Ts...>::value
    RasterPipelineConstructor& Pixel(Ts... _args) {
        pixel_shader_source = ShaderAsset(std::forward<Ts>(_args)...);
        return *this;
    }

    RasterPipelineConstructor& Pixel(Shader& _shader) {
        pixel_shader_source = &_shader;
        return *this;
    }

    template<typename... Ts>
        requires std::is_constructible<ShaderAsset, Ts...>::value
    RasterPipelineConstructor& Geometry(Ts... _args) {
        geometry_shader_source = ShaderAsset(std::forward<Ts>(_args)...);
        return *this;
    }
    RasterPipelineConstructor& Geometry(Shader& _shader) {
        geometry_shader_source = &_shader;
        return *this;
    }

    template<typename... Ts>
        requires std::is_constructible<ShaderAsset, Ts...>::value
    RasterPipelineConstructor& Hull(Ts... _args) {
        hull_shader_source = ShaderAsset(std::forward<Ts>(_args)...);
        return *this;
    }
    RasterPipelineConstructor& Hull(Shader& _shader) {
        hull_shader_source = &_shader;
        return *this;
    }

    template<typename... Ts>
        requires std::is_constructible<ShaderAsset, Ts...>::value
    RasterPipelineConstructor& Domain(Ts... _args) {
        domain_shader_source = ShaderAsset(std::forward<Ts>(_args)...);
        return *this;
    }
    RasterPipelineConstructor& Domain(Shader& _shader) {
        domain_shader_source = &_shader;
        return *this;
    }

    template<typename... Ts>
        requires std::is_constructible<ShaderAsset, Ts...>::value
    RasterPipelineConstructor& Mesh(Ts... _args) {
        mesh_shader_source = ShaderAsset(std::forward<Ts>(_args)...);
        return *this;
    }
    RasterPipelineConstructor& Mesh(Shader& _shader) {
        mesh_shader_source = &_shader;
        return *this;
    }

    template<typename... Ts>
        requires std::is_constructible<ShaderAsset, Ts...>::value
    RasterPipelineConstructor& Task(Ts... _args) {
        task_shader_source = ShaderAsset(std::forward<Ts>(_args)...);
        return *this;
    }

    RasterPipelineConstructor& Task(Shader& _shader) {
        task_shader_source = &_shader;
        return *this;
    }

    template<typename TPipeline>
        requires std::is_base_of_v<RasterPipeline, TPipeline>
    TPipeline Build(GfxPsoCreateInfo&& _pso_info) {
        if constexpr (requires { TPipeline::binding_mode; }) {
            for (auto* source : {&vertex_shader_source, &hull_shader_source, &domain_shader_source,
                                 &geometry_shader_source, &task_shader_source, &mesh_shader_source,
                                 &pixel_shader_source}) {
                if (auto* asset = std::get_if<ShaderAsset>(source))
                    asset->environment.binding_mode = TPipeline::binding_mode;
            }
        }
        PipelineHandle handle = CreatePipeline(std::move(_pso_info), TPipeline::GetArgumentMetadata());
        return TPipeline(handle);
    };

private:
    RENDER_API PipelineHandle
    CreatePipeline(GfxPsoCreateInfo&& _pso_info, PipelineArgumentMetadata&& argument_metadata);

    ShaderSource vertex_shader_source;
    ShaderSource pixel_shader_source;
    ShaderSource geometry_shader_source;
    ShaderSource hull_shader_source;
    ShaderSource domain_shader_source;
    ShaderSource mesh_shader_source;
    ShaderSource task_shader_source;

    Render::RenderDevice& device;
    class ShaderManager&  shader_manager;
};
struct ComputeConstructor {
    template<typename TPipeline>
        requires std::is_base_of_v<ComputePipeline, TPipeline>
    TPipeline Build() {
        PipelineHandle handle = CreatePipeline(TPipeline::GetArgumentMetadata());
        return TPipeline(handle);
    };

    RENDER_API ComputeConstructor(RenderDevice&, ShaderAsset&& _asset, ShaderManager& _mgr);

    template<typename TPipeline>
        requires std::is_base_of_v<ComputePipeline, TPipeline>
    PipelineShaderInfo CompileShaderInfo() {
        return CompileShaderInfo(TPipeline::GetArgumentMetadata());
    }

private:
    RENDER_API PipelineHandle CreatePipeline(PipelineArgumentMetadata&& argument_metadata);
    PipelineShaderInfo        CompileShaderInfo(PipelineArgumentMetadata&& argument_metadata);

    ShaderSource          compute_shader_source;
    Render::RenderDevice& device;
    ShaderManager&        shader_manager;
};

struct TypedShaderCache {
    UnorderedMap<ShaderCompilerInput, ShaderEntryKey>    shader_cache_map;
    UnorderedMap<ShaderEntryKey, SharedPtr<ShaderEntry>> shader_entry_cache;
    UnorderedMap<ShaderCompilerInput, SharedPtr<Shader>> shader_cache;

    uint64         key_offset = 0;
    ShaderEntryKey AllocateShaderKey(const ShaderCompilerInput& _input) {
        auto it = shader_cache_map.find(_input);
        if (it != shader_cache_map.end()) {
            return it->second;
        }
        auto key                 = ShaderEntryKey{.hash = key_offset++};
        shader_cache_map[_input] = key;
        return key;
    }

    OutputStream& operator<<(OutputStream& _stream) const {
        _stream << shader_cache_map << shader_entry_cache << shader_cache;
        return _stream;
    }
    InputStream& operator>>(InputStream& _stream) {
        _stream >> shader_cache_map >> shader_entry_cache >> shader_cache;
        return _stream;
    }
};

struct ShaderResourcesCache {
    StaticArray<TypedShaderCache, ST_Num> code_cache;

    Shader& RegisterCache(const ShaderCompilerInput& _input, ShaderCompilerOutput&& _output);

    Shader* TryGetShader(const ShaderCompilerInput& _input) {
        auto& cache = code_cache[_input.target_info.shader_type].shader_cache;
        auto  it    = cache.find(_input);
        if (it != cache.end()) {
            Shader* shader = it->second.get();
            if (shader->source_dependencies.empty() || !ValidateDependencies(*shader)) {
                cache.erase(it);
                return nullptr;
            }
            return shader;
        }
        return nullptr;
    }

    // 检查 shader 的所有源文件依赖的时间戳是否与编译时一致。
    // 任何一个文件被修改过（时间戳不同），则返回 false 表示缓存过期。
    static bool ValidateDependencies(const Shader& shader) {
        for (const auto& dep : shader.source_dependencies) {
            try {
                auto current_ts =
                    std::filesystem::last_write_time(dep.path).time_since_epoch().count();
                if (current_ts != dep.timestamp) {
                    return false;
                }
            } catch (...) {
                return false;
            }
        }
        return true;
    }

    ShaderEntry& GetShaderEntry(const Shader& _shader) {
        assert(code_cache[_shader.type].shader_entry_cache.contains(_shader.shader_key));
        return *code_cache[_shader.type].shader_entry_cache[_shader.shader_key];
    }

    OutputStream& operator<<(OutputStream& _stream) const {
        _stream << code_cache;
        return _stream;
    }

    InputStream& operator>>(InputStream& _stream) {
        _stream >> code_cache;
        return _stream;
    }
};

class RENDER_API ShaderManager {
public:
    friend RasterPipelineConstructor;
    friend ComputeConstructor;

    // Device association and typed pipeline construction.
    ShaderManager(Render::RenderDevice& _device);
    RasterPipelineConstructor Raster();

    template<typename TPipeline>
    TPipeline Compute(ShaderAsset asset) {
        if constexpr (requires { TPipeline::binding_mode; })
            asset.environment.binding_mode = TPipeline::binding_mode;
        return ComputeConstructor(GetDevice(), std::move(asset), *this).Build<TPipeline>();
    }

    template<typename TPipeline>
    TPipeline Compute(std::string_view _path, std::string_view _entry_name = "main") {
        return Compute<TPipeline>(ShaderAsset(_path, _entry_name));
    }

    template<typename TPipeline, is_shader_mutation TMacro>
    TPipeline Compute(std::string_view _path, TMacro _mut, std::string_view _entry_name = "main") {
        return Compute<TPipeline>(ShaderAsset(_path, _entry_name, _mut));
    }

    // Compile shader stages, including vertex-factory permutations.
    template<is_shader_mutation TMacro = TShaderMutationSet<>>
    Shader& CompileShader(
        EShaderType      _type,
        std::string_view _path,
        TMacro           _mut        = {},
        std::string_view _entry_name = "main"
    ) {
        return CompileShader(_type, ShaderAsset(_path, _entry_name, _mut));
    }

    template<is_shader_mutation TMacro = TShaderMutationSet<>>
    Shader& CompileVertexShader(
        std::string_view _path,
        VertexFactory*   _factory,
        TMacro           _mut        = {},
        std::string_view _entry_name = "main"
    ) {
        return CompileShader(ST_VERTEX, {_path, _entry_name, _factory, _mut});
    }

    Shader& CompileVertexShader(
        std::string_view                 _path,
        VertexFactory*                   _factory,
        std::string_view                 _entry_name,
        const ShaderCompilerEnvironment& _base_env,
        uint32                           _mutation_id
    ) {
        ShaderAsset asset(_path, _entry_name, _factory);
        asset.environment.Merge(_base_env);
        asset.mutation_id = _mutation_id;
        return CompileShader(ST_VERTEX, std::move(asset));
    }

    // Access cached bytecode for pipeline creation.
    ShaderEntry& GetShaderEntry(const Shader& _shader) {
        return shader_resources_cache.GetShaderEntry(_shader);
    }

    struct Impl;
    friend Impl;

public:
    // Shared manager lifetime and cache persistence at shutdown.
    static ShaderManager& Get();
    static void           ShutDown();

private:
    // Resolve pipeline sources and compile cache misses.
    Shader& ResolvePipelineShader(
        ShaderSource                    source,
        EShaderType                     shader_type,
        const PipelineArgumentMetadata& argument_metadata
    );
    Shader& CompileShader(EShaderType _type, ShaderAsset&& _asset);

    // Persist compiled shader resources between runs.
    void    DumpCache(std::filesystem::path _path);
    void    LoadCache(std::filesystem::path _path);

private:
    // Device/compiler implementation, owned until ShutDown().
    Render::RenderDevice& GetDevice();
    Impl*                 impl;

    // Compiled shader objects and bytecode share the manager lifetime.
    ShaderResourcesCache  shader_resources_cache;
};
} // namespace Moer::Render
#endif
