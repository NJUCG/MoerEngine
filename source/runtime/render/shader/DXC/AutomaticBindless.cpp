#include "AutomaticBindless.h"
#include "rhi/ShaderResourceIndex.h"
#include "shader/ShaderCommon.h"

#include <algorithm>
#include <cctype>
#include <format>
#include <map>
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
        {"Texture2DMS", Kind::Texture2D},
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

bool ReadDeclaration(Tokens& tokens, std::string_view& type, std::string_view& name, std::string_view& extent) {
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
    if (name.empty() || (!std::isalpha(static_cast<unsigned char>(name.front())) && name.front() != '_'))
        return false;
    auto next = tokens.Next();
    if (next == "[") {
        extent = tokens.Next();
        if (extent != "]" && tokens.Next() != "]")
            return false;
        next = tokens.Next();
    }
    return next == ";";
}

// The constant type may be declared after a resource. Forward-declare the
// small index getters so we can emit the UBO where the constant type is known.
struct PackedBlock {
    size_t                        position = 0;
    std::string                   constants;
    std::map<uint32, std::string> fields;
    std::string                   declarations;
    std::string                   definitions;
    Array<std::string_view>       arrays;

    void AddIndex(std::string_view name, uint32 offset, uint32 count) {
        const bool array = count > 1;
        const auto args  = array ? "uint i" : "";
        const auto field = std::format("{}{}", resource_index_prefix, name);
        const auto extent = array ? std::format("[{}]", (count + 3) / 4) : "";
        fields.emplace(offset, std::format(
            "{} {}{} : packoffset(c{}.{}); ", array ? "uint4" : "uint", field, extent,
            offset / 16, "xyzw"[(offset % 16) / 4]
        ));
        declarations += std::format("uint moer_slot_{}({}); ", name, args);
        definitions += std::format("uint moer_slot_{}({}) {{ return {}{}; }} ",
                                   name, args, field, array ? "[i / 4][i % 4]" : "");
        if (array)
            arrays.push_back(name);
    }

    std::string Emit(std::string body, bool indexed) const {
        // Ordinary stages let DXC place the UBO alongside that stage's resources.
        // All descriptors for this block point to the same upload.
        std::string block = indexed ? "[[vk::binding(0, 0)]] " : "";
        block += std::format("cbuffer {} {{ {}", ShaderParametersInfoMap::packed_block_name, constants);
        for (const auto& [offset, field] : fields)
            block += field;
        body.insert(position, block + "}; " + definitions + "\n");
        if (!arrays.empty()) {
            Tokens tokens{body};
            std::string rewritten;
            size_t copied = 0;
            std::string_view previous;
            while (true) {
                const auto name = tokens.Next();
                if (name.empty())
                    break;
                const size_t start = tokens.start;
                auto lookahead = tokens;
                if (previous != "." && std::ranges::find(arrays, name) != arrays.end() && lookahead.Next() == "[") {
                    const size_t begin = lookahead.position;
                    int depth = 1;
                    while (depth) {
                        const auto t = lookahead.Next();
                        if (t.empty())
                            throw std::invalid_argument("Unterminated resource array index");
                        depth += (t == "[") - (t == "]");
                    }
                    rewritten.append(body, copied, start - copied);
                    rewritten += std::format("{}{}[moer_slot_{}({})]", resource_table_prefix, name, name,
                                             tokens.source.substr(begin, lookahead.start - begin));
                    copied = lookahead.position;
                    tokens = lookahead;
                }
                previous = name;
            }
            rewritten.append(body, copied);
            body = std::move(rewritten);
        }
        return declarations + "\n" + body;
    }
};

} // namespace

std::string GeneratePipelineHlsl(
    std::string_view            source,
    bool                        spirv,
    const ShaderCompilerEnvironment& environment,
    Array<ShaderResourceIndex>& indices
) {
    const auto& defines = environment.GetDefines();
    const auto constant_bytes = defines.find("MOER_PACKED_CONSTANT_BYTES");
    const bool packed = spirv && constant_bytes != defines.end();
    const bool indexed = environment.binding_mode == ShaderBindingMode::AutomaticBindless;
    PackedBlock parameters;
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
        if (packed && at_start && type == "[" && lookahead.Next() == "[" && lookahead.Next() == "vk" &&
            lookahead.Next() == ":" && lookahead.Next() == ":" && lookahead.Next() == "push_constant" &&
            lookahead.Next() == "]" && lookahead.Next() == "]") {
            // A file may also define entry points with no user constants (e.g. SMAA resolve).
            // Keep the type visible to those unused functions. A live unbound resource is rejected by the PSO.
            if (constant_bytes->second == "0") {
                body.append(source.substr(copied, start - copied));
                tokens = lookahead;
                copied = tokens.position;
                at_start = false;
                continue;
            }
            auto constant = lookahead.Next();
            std::string_view name, extent;
            if (constant != "ConstantBuffer" || !ReadDeclaration(lookahead, constant, name, extent) ||
                !extent.empty() || !parameters.constants.empty())
                throw std::invalid_argument("Expected one ConstantBuffer<T> for Vulkan user constants");
            const size_t first = constant.find('<') + 1;
            const auto value_type = constant.substr(first, constant.rfind('>') - first);
            parameters.constants = std::format("{} {} : packoffset(c0); ", value_type, name);
            body.append(source.substr(copied, start - copied));
            parameters.position = body.size();
            tokens = lookahead;
            copied = tokens.position;
            continue;
        }
        if (!indexed) {
            at_start = type == ";";
            continue;
        }
        lookahead = tokens;
        if (at_start && type == "[" && lookahead.Next() == "[" && lookahead.Next() == "vk" &&
            lookahead.Next() == ":" && lookahead.Next() == ":" && lookahead.Next() == "image_format" &&
            lookahead.Next() == "(" && lookahead.Next().starts_with('"') && lookahead.Next() == ")" &&
            lookahead.Next() == "]" && lookahead.Next() == "]") {
            image_format = source.substr(start, lookahead.position - start);
            type = lookahead.Next();
        }
        const auto kind = at_start ? ResourceKind(type) : std::nullopt;
        at_start = type == ";";
        if (!kind || (!packed && type == "Texture2DMS"))
            continue;

        std::string_view name, extent;
        if (!ReadDeclaration(lookahead, type, name, extent) || (!packed && !extent.empty()))
            continue;
        if (packed) {
            const auto offset = defines.find("MOER_INDEX_OFFSET_" + std::string(name));
            if (offset == defines.end())
                continue; // Other entry points can declare resources this pipeline does not use.
            const uint32 count = std::stoul(defines.at("MOER_INDEX_COUNT_" + std::string(name)));
            if ((count > 1) != !extent.empty() ||
                (!extent.empty() && extent != "]" && extent != std::to_string(count)))
                throw std::invalid_argument("Resource array size mismatch: " + std::string(name));
            parameters.AddIndex(name, std::stoul(offset->second), count);
        }
        // On DXIL the push-constant attribute expands to nothing. The C++
        // argument layout still identifies standalone root constant blocks.
        if (*kind == Kind::ConstantBuffer &&
            (name == ReflectParamInfo::constants_name || defines.contains("MOER_PC_OFFSET_" + std::string(name)) ||
             (spirv && !packed && !CanAliasBlock(lookahead, name))))
            continue;
        tokens   = lookahead;
        at_start = true;
        indices.push_back({std::string(name), *kind, UINT32_MAX});
        if (!packed)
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
        const auto slot = packed ? std::format("moer_slot_{}()", name) : std::format("{}{}", resource_index_prefix, name);
        if (!extent.empty()) {
            // Array subscripts are rewritten after all declarations have been collected.
        } else if (spirv && *kind == Kind::ConstantBuffer) {
            // A local ConstantBuffer<T> can carry a Block decoration into
            // Function storage. Copying T also materializes large nested blocks.
            body += std::format("\n#define {} ({}[{}])\n", name, table, slot);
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
            body += std::format("static const {} {} = {}[{}];", type, name, table, slot);
        }
        copied = tokens.position;
        body.append(std::ranges::count(source.substr(start, copied - start), '\n'), '\n');
    }
    if (indices.empty() && parameters.constants.empty())
        return std::string(source);
    body.append(source.substr(copied));
    if (packed)
        return parameters.Emit(std::move(body), indexed);
    return std::format("cbuffer {} {{ {} }};\n{}", ShaderParametersInfoMap::index_block_name, block, body);
}

} // namespace Moer::Render
