#pragma once

#include "RenderAPI.h"
#include "rhi/RHIQueueTopology.h"
#include "misc/NumericLimits.h"
#include "misc/Types.h"

#include <compare>
#include <concepts>
#include <type_traits>
#include <variant>

namespace Moer::Render {

class RenderGraphCompiler;
class RenderGraphLowering;
class RGParameterAccessCollector;
class RenderGraphAsyncSetupTestAccess;
template<typename T>
class RGPreparedValue;

template<typename Input, typename Prepare>
using RGSetupResult =
    std::remove_cvref_t<std::invoke_result_t<std::decay_t<Prepare>&, const std::decay_t<Input>&>>;

template<typename Input, typename Prepare>
concept RGSetupCallable =
    std::invocable<std::decay_t<Prepare>&, const std::decay_t<Input>&> &&
    (!std::is_void_v<RGSetupResult<Input, Prepare>>) &&
    (!std::is_reference_v<std::invoke_result_t<std::decay_t<Prepare>&, const std::decay_t<Input>&>>) &&
    std::move_constructible<RGSetupResult<Input, Prepare>> &&
    std::constructible_from<std::decay_t<Input>, Input&&> &&
    std::constructible_from<std::decay_t<Prepare>, Prepare&&>;

template<typename T>
concept RGParameterAccessProvider =
    requires(const std::remove_cvref_t<T>& value, RGParameterAccessCollector& collector) {
        value.DeclareRGAccess(collector);
    };

namespace Detail {

template<typename Fn>
[[nodiscard]] bool IsNullCallable(const Fn& fn) noexcept {
    using FnType = std::decay_t<Fn>;
    if constexpr (std::is_pointer_v<FnType>) {
        return fn == nullptr;
    } else if constexpr (requires(const FnType& candidate) {
                             { candidate.operator bool() } -> std::same_as<bool>;
                         }) {
        return !fn.operator bool();
    } else {
        return false;
    }
}

} // namespace Detail

enum class RGTextureAspect : uint8 {
    None    = 0,
    Color   = 1 << 0,
    Depth   = 1 << 1,
    Stencil = 1 << 2,
    All     = (1 << 0) | (1 << 1) | (1 << 2),
};

constexpr RGTextureAspect operator|(RGTextureAspect lhs, RGTextureAspect rhs) {
    return static_cast<RGTextureAspect>(static_cast<uint8>(lhs) | static_cast<uint8>(rhs));
}

constexpr RGTextureAspect operator&(RGTextureAspect lhs, RGTextureAspect rhs) {
    return static_cast<RGTextureAspect>(static_cast<uint8>(lhs) & static_cast<uint8>(rhs));
}

struct RGTextureRange {
    RGTextureAspect aspects     = RGTextureAspect::All;
    uint32          mip_first   = 0;
    uint32          mip_count   = MaxValue<uint32>;
    uint32          layer_first = 0;
    uint32          layer_count = MaxValue<uint32>;

    [[nodiscard]] static constexpr RGTextureRange Mips(uint32 first, uint32 count) {
        RGTextureRange range{};
        range.mip_first = first;
        range.mip_count = count;
        return range;
    }

    [[nodiscard]] static constexpr RGTextureRange Layers(uint32 first, uint32 count) {
        RGTextureRange range{};
        range.layer_first = first;
        range.layer_count = count;
        return range;
    }

    friend auto operator<=>(const RGTextureRange&, const RGTextureRange&) = default;
};

struct RGBufferRange {
    uint64 offset = 0;
    uint64 size   = MaxValue<uint64>;

    friend auto operator<=>(const RGBufferRange&, const RGBufferRange&) = default;
};

namespace RenderGraphTypes {

inline constexpr uint32 InvalidIndex          = MaxValue<uint32>;
inline constexpr uint64 InvalidGraphId        = MaxValue<uint64>;
inline constexpr uint32 RemainingTextureRange = MaxValue<uint32>;
inline constexpr uint64 RemainingBufferRange  = MaxValue<uint64>;
inline constexpr uint32 InvalidVersion        = InvalidIndex;

enum class ResourceKind : uint8 {
    Texture,
    Buffer,
    Token,
};

using TextureAspect = RGTextureAspect;
using TextureRange  = RGTextureRange;
using BufferRange   = RGBufferRange;

enum class SharingMode : uint8 {
    Exclusive,
    Concurrent,
};

struct TextureDesc {
    uint32        mip_count    = 1;
    uint32        layer_count  = 1;
    TextureAspect aspects      = TextureAspect::Color;
    SharingMode   sharing_mode = SharingMode::Exclusive;

    friend bool operator==(const TextureDesc&, const TextureDesc&) = default;
};

struct BufferDesc {
    uint64      byte_size    = 0;
    SharingMode sharing_mode = SharingMode::Exclusive;

    friend bool operator==(const BufferDesc&, const BufferDesc&) = default;
};

// A token has no subranges; its monostate is also the default range.
using ResourceRange = std::variant<std::monostate, TextureRange, BufferRange>;

[[nodiscard]] constexpr ResourceKind GetRangeKind(const ResourceRange& range) {
    if (std::holds_alternative<TextureRange>(range)) {
        return ResourceKind::Texture;
    }
    if (std::holds_alternative<BufferRange>(range)) {
        return ResourceKind::Buffer;
    }
    return ResourceKind::Token;
}

[[nodiscard]] constexpr ResourceRange WholeResourceRange(ResourceKind kind) {
    switch (kind) {
        case ResourceKind::Texture:
            return TextureRange{};
        case ResourceKind::Buffer:
            return BufferRange{};
        case ResourceKind::Token:
            return std::monostate{};
    }
    return std::monostate{};
}

struct ResourceHandle {
    uint32 resource_id = InvalidIndex;
    uint64 graph_id    = InvalidGraphId;

    [[nodiscard]] bool IsValid() const {
        return resource_id != InvalidIndex && graph_id != InvalidGraphId;
    }

    friend bool operator==(const ResourceHandle&, const ResourceHandle&) = default;
};

template<ResourceKind Kind>
struct TypedResourceHandle {
    ResourceHandle handle;

    [[nodiscard]] bool IsValid() const {
        return handle.IsValid();
    }

    [[nodiscard]] ResourceHandle Untyped() const {
        return handle;
    }

    friend bool operator==(const TypedResourceHandle&, const TypedResourceHandle&) = default;
};

using TextureHandle = TypedResourceHandle<ResourceKind::Texture>;
using BufferHandle  = TypedResourceHandle<ResourceKind::Buffer>;
using TokenHandle   = TypedResourceHandle<ResourceKind::Token>;

struct PassHandle {
    uint32 pass_id  = InvalidIndex;
    uint64 graph_id = InvalidGraphId;

    [[nodiscard]] bool IsValid() const {
        return pass_id != InvalidIndex && graph_id != InvalidGraphId;
    }

    friend bool operator==(const PassHandle&, const PassHandle&) = default;
};

/** Stable identity for one graph-owned CPU setup task. */
struct SetupPassHandle {
    uint32 setup_pass_id = InvalidIndex;
    uint64 graph_id      = InvalidGraphId;

    [[nodiscard]] bool IsValid() const {
        return setup_pass_id != InvalidIndex && graph_id != InvalidGraphId;
    }

    friend bool operator==(const SetupPassHandle&, const SetupPassHandle&) = default;
};

enum class SetupPassSafety : uint8 {
    Restricted,
    Unsafe,
};

enum class AccessMode : uint8 {
    Unknown,
    None,
    Read,
    Write,
    ReadWrite,
};

using QueueRole = EQueueType;

/**
 * GPU work category used to validate pass resource declarations and derive
 * shader access stage scopes. Transfer stages come from resource states.
 */
enum class GpuWorkType : uint8 {
    None,
    Graphics,
    Compute,
    RayTracing,
    Transfer,
    External,
};

using QueueBinding  = RHIQueueBinding;
using QueueTopology = RHIQueueTopology;

struct ExecutionDomain {
    QueueRole   queue = QueueRole::Graphics;
    GpuWorkType work  = GpuWorkType::Graphics;

    friend bool operator==(const ExecutionDomain&, const ExecutionDomain&) = default;
};

/** CPU recording policy; independent of GPU dependencies and native translation. */
enum class PassRecordPolicy : uint8 {
    /** Join earlier recording in compiled order, run on the caller, then allow the next group. */
    Serial,
    /** May record concurrently into an exclusively owned CommandList. */
    ParallelAllowed,
};

/** Per-access purpose, independent of creation capabilities and read/write mode. */
enum class TextureAccessType : uint8 {
    /** Logical-only declarations may omit a type; physical lowering rejects it. */
    Unspecified,
    TransferSource,
    TransferDestination,
    Sampled,
    Storage,
    External,
    ColorAttachment,
    DepthStencilAttachment,
};

enum class BufferAccessType : uint8 {
    Unspecified,
    TransferSource,
    TransferDestination,
    VertexBuffer,
    IndexBuffer,
    IndirectArgument,
    ShaderRead,
    Storage,
    AccelerationStructureBuildInput,
    AccelerationStructureRead,
    AccelerationStructureWrite,
};

/** Special graph boundaries, never ordinary pass accesses. */
enum class TextureBoundary : uint8 {
    Undefined,
};

enum class BufferBoundary : uint8 {
    Undefined,
};

using TextureBoundaryState = std::variant<TextureAccessType, TextureBoundary>;
using BufferBoundaryState  = std::variant<BufferAccessType, BufferBoundary>;

// A token has no GPU state; monostate is also the default state.
using ResourceState =
    std::variant<std::monostate, TextureAccessType, BufferAccessType, TextureBoundary, BufferBoundary>;

[[nodiscard]] constexpr ResourceKind GetStateKind(const ResourceState& state) {
    if (std::holds_alternative<TextureAccessType>(state) ||
        std::holds_alternative<TextureBoundary>(state)) {
        return ResourceKind::Texture;
    }
    if (std::holds_alternative<BufferAccessType>(state) ||
        std::holds_alternative<BufferBoundary>(state)) {
        return ResourceKind::Buffer;
    }
    return ResourceKind::Token;
}

[[nodiscard]] constexpr ResourceState UnspecifiedResourceState(ResourceKind kind) {
    switch (kind) {
        case ResourceKind::Texture:
            return TextureAccessType::Unspecified;
        case ResourceKind::Buffer:
            return BufferAccessType::Unspecified;
        case ResourceKind::Token:
            return std::monostate{};
    }
    return std::monostate{};
}

[[nodiscard]] constexpr bool IsUnspecified(const ResourceState& state) {
    if (const auto* texture = std::get_if<TextureAccessType>(&state)) {
        return *texture == TextureAccessType::Unspecified;
    }
    if (const auto* buffer = std::get_if<BufferAccessType>(&state)) {
        return *buffer == BufferAccessType::Unspecified;
    }
    // Tokens have no explicit GPU state; special boundaries do.
    return std::holds_alternative<std::monostate>(state);
}

[[nodiscard]] constexpr bool IsUndefined(const ResourceState& state) {
    if (const auto* texture = std::get_if<TextureBoundary>(&state)) {
        return *texture == TextureBoundary::Undefined;
    }
    if (const auto* buffer = std::get_if<BufferBoundary>(&state)) {
        return *buffer == BufferBoundary::Undefined;
    }
    return false;
}

} // namespace RenderGraphTypes

} // namespace Moer::Render
