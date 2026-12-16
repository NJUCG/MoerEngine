#include "AutomaticBindless.h"
#include "rhi/ShaderResourceIndex.h"
#include "shader/ShaderCommon.h"

#include <algorithm>
#include <cctype>
#include <format>
#include <optional>
#include <ranges>

namespace Moer::Render {
namespace {

using Kind = IndexedResourceKind;

std::optional<Kind> ResourceKind(std::string_view type) {
    static constexpr std::pair<std::string_view, Kind> kinds[] = {
        {"ConstantBuffer", Kind::ConstantBuffer},
        {"Buffer", Kind::TypedBuffer},
        {"RWBuffer", Kind::RWTypedBuffer},
        {"ByteAddressBuffer", Kind::ByteAddressBuffer},
        {"StructuredBuffer", Kind::StructuredBuffer},
        {"RWByteAddressBuffer", Kind::RWByteAddressBuffer},
        {"RWStructuredBuffer", Kind::RWStructuredBuffer},
        {"RWTexture2D", Kind::RWTexture2D},
        {"RWTexture2DArray", Kind::RWTexture2DArray},
        {"RWTexture3D", Kind::RWTexture3D},
        {"Texture2D", Kind::Texture2D},
        {"Texture2DArray", Kind::Texture2DArray},
        {"Texture3D", Kind::Texture3D},
        {"TextureCube", Kind::TextureCube},
        {"TextureCubeArray", Kind::TextureCubeArray},
        {"SamplerState", Kind::Sampler},
        {"RaytracingAccelerationStructure", Kind::AccelerationStructure}
    };
    for (const auto& [name, kind] : kinds)
        if (name == type)
            return kind;
    return std::nullopt;
}

// DXC has expanded macros and includes. Keep byte ranges into its text so
// diagnostics still point into the original #line regions.
class Tokens {
public:
    std::string_view source;
    size_t           position = 0;
    size_t           start    = 0;

    std::string_view Next() {
        while (position < source.size()) {
            start        = position;
            const char c = source[position++];
            if (std::isspace(static_cast<unsigned char>(c)))
                continue;
            if (c == '#' || source.substr(start, 2) == "//") {
                position = std::min(source.find('\n', position), source.size());
                continue;
            }
            if (source.substr(start, 2) == "/*") {
                auto end = source.find("*/", position + 1);
                position = end == source.npos ? source.size() : end + 2;
                continue;
            }
            if (c == '"' || c == '\'') {
                while (position < source.size()) {
                    char ch = source[position++];
                    if (ch == c)
                        break;
                    if (ch == '\\' && position < source.size())
                        ++position;
                }
            } else if (std::isalnum(static_cast<unsigned char>(c)) || c == '_') {
                while (position < source.size() &&
                       (std::isalnum(static_cast<unsigned char>(source[position])) || source[position] == '_'))
                    ++position;
            }
            return source.substr(start, position - start);
        }
        return {};
    }
};

// SPIR-V needs direct access to the indexed block. Only introduce a macro
// when it cannot capture a later field, parameter or local of the same name.
bool CanAliasBlock(Tokens tokens, std::string_view name) {
    std::string_view previous;
    while (true) {
        const auto token = tokens.Next();
        if (token.empty())
            return true;
        if (token == name && !previous.empty()) {
            const bool identifier = std::isalnum(static_cast<unsigned char>(previous.front())) || previous.front() == '_';
            if (previous == "." || previous == ":" || previous == ">" || (identifier && previous != "return"))
                return false;
            if (previous == ",") {
                auto lookahead = tokens;
                const auto next = lookahead.Next();
                if (next == ";" || next == "=" || next == "[" || next == ",")
                    return false;
            }
        }
        previous = token;
    }
}

// Accept exactly "ResourceType[<...>] name;". An attribute, register,
// initializer, array, function, or comma-separated declaration stays ordinary.
bool ReadDeclaration(Tokens& tokens, std::string_view& type, std::string_view& name) {
    const size_t start = tokens.start;
    name               = tokens.Next();
    if (name == "<") {
        int depth = 1;
        while (depth) {
            const auto token = tokens.Next();
            if (token.empty() || token == ";" || token == "{")
                return false;
            depth += (token == "<") - (token == ">");
        }
        type = tokens.source.substr(start, tokens.position - start);
        name = tokens.Next();
    }
    return !name.empty() && (std::isalpha(static_cast<unsigned char>(name.front())) || name.front() == '_') &&
           tokens.Next() == ";";
}

} // namespace

std::string GenerateBindlessHlsl(
    std::string_view            source,
    bool                        spirv,
    const ShaderCompilerEnvironment& environment,
    Array<ShaderResourceIndex>& indices
) {
    const auto& defines = environment.GetDefines();
    const bool manual_tables = spirv && defines.contains("MOER_MANUAL_BINDLESS_TABLES");
    Tokens      tokens{source};
    int         depth    = 0;
    bool        at_start = true;
    size_t      copied   = 0;
    std::string block;
    std::string body;
    while (true) {
        auto type = tokens.Next();
        if (type.empty())
            break;
        if (type == "{") {
            ++depth;
            continue;
        }
        if (type == "}") {
            at_start = --depth == 0;
            continue;
        }
        if (depth)
            continue;
        const size_t start = tokens.start;
        auto lookahead = tokens;
        std::string_view image_format;
        // Preserve only the storage image format. Other attributes (especially
        // explicit bindings and push constants) still belong to their declarations.
        if (at_start && type == "[" && lookahead.Next() == "[" && lookahead.Next() == "vk" &&
            lookahead.Next() == ":" && lookahead.Next() == ":" && lookahead.Next() == "image_format" &&
            lookahead.Next() == "(" && lookahead.Next().starts_with('"') && lookahead.Next() == ")" &&
            lookahead.Next() == "]" && lookahead.Next() == "]") {
            image_format = source.substr(start, lookahead.position - start);
            type = lookahead.Next();
        }
        const auto kind = at_start ? ResourceKind(type) : std::nullopt;
        at_start = type == ";";
        if (!kind || (manual_tables && ResourceInfo(*kind).set <= 7))
            continue;

        std::string_view name;
        // DXIL's manual index table is itself a scalar StructuredBuffer.
        // Rewriting it would recursively require an automatic index to read handles.
        if (!ReadDeclaration(lookahead, type, name) || name.ends_with("_114514_bdls"))
            continue;
        // On DXIL the push-constant attribute expands to nothing. The C++
        // argument layout still identifies standalone root constant blocks.
        if (*kind == Kind::ConstantBuffer &&
            (name == ReflectParamInfo::constants_name || defines.contains("MOER_PC_OFFSET_" + std::string(name)) ||
             (spirv && !CanAliasBlock(lookahead, name))))
            continue;
        tokens   = lookahead;
        at_start = true;
        indices.push_back({std::string(name), *kind, UINT32_MAX});
        block += std::format("uint {}{}; ", resource_index_prefix, name);
        body.append(source.substr(copied, start - copied));
        std::string single_line_type(type);
        std::ranges::replace(single_line_type, '\n', ' ');
        type = single_line_type;
        std::string table;
        if (spirv) {
            table = std::format("{}{}", resource_table_prefix, name);
            body.append(image_format);
            body += std::format("[[vk::binding(0, {})]] {} {}[]; ", ResourceInfo(*kind).set, type, table);
        } else {
            table = *kind == Kind::Sampler ? "SamplerDescriptorHeap" : "ResourceDescriptorHeap";
        }
        if (spirv && *kind == Kind::ConstantBuffer) {
            // A local ConstantBuffer<T> can carry a Block decoration into
            // Function storage. Copying T also materializes large nested blocks.
            body += std::format("\n#define {} ({}[{}{}])\n", name, table, resource_index_prefix, name);
        } else if (*kind == Kind::ConstantBuffer) {
            // DXIL requires a typed heap lookup. Let DXC perform the implicit
            // conversion to T when the shader passes the value to a function.
            const size_t first = type.find('<') + 1;
            const auto value_type = type.substr(first, type.rfind('>') - first);
            body += std::format(
                "{0} moer_load_{1}() {{ {0} cb = ResourceDescriptorHeap[{2}{1}]; return cb; }} "
                "static const {3} {1} = moer_load_{1}();",
                type, name, resource_index_prefix, value_type
            );
        } else {
            body += std::format("static const {} {} = {}[{}{}];", type, name, table, resource_index_prefix, name);
        }
        copied = tokens.position;
        body.append(std::ranges::count(source.substr(start, copied - start), '\n'), '\n');
    }
    if (indices.empty())
        return std::string(source);
    body.append(source.substr(copied));
    return std::format("cbuffer {} {{ {} }};\n{}", ShaderParametersInfoMap::index_block_name, block, body);
}

} // namespace Moer::Render
