#pragma once

#include "RenderGraph.h"
#include "misc/STL.h"

#include <functional>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace Moer::Render {

namespace Detail {

template<RenderGraph::AccessMode Mode>
inline constexpr bool IsRGDeclarableAccessMode =
    Mode == RenderGraph::AccessMode::Read || Mode == RenderGraph::AccessMode::Write ||
    Mode == RenderGraph::AccessMode::ReadWrite;

template<RenderGraph::ResourceKind Kind>
struct RGResourceAccessTraits;

template<>
struct RGResourceAccessTraits<RenderGraph::ResourceKind::Texture> {
    using Handle = RenderGraph::TextureHandle;
    using Range  = RenderGraph::TextureRange;
    using Type   = RenderGraph::TextureAccessType;
    static constexpr Type k_default_type = RenderGraph::TextureAccessType::Unspecified;
};

template<>
struct RGResourceAccessTraits<RenderGraph::ResourceKind::Buffer> {
    using Handle = RenderGraph::BufferHandle;
    using Range  = RenderGraph::BufferRange;
    using Type   = RenderGraph::BufferAccessType;
    static constexpr Type k_default_type = RenderGraph::BufferAccessType::Unspecified;
};

} // namespace Detail

/** A required typed texture or buffer access. Invalid handles deliberately fail closed. */
template<
    RenderGraph::ResourceKind                          Kind,
    RenderGraph::AccessMode                            Mode,
    typename Detail::RGResourceAccessTraits<Kind>::Type Type =
        Detail::RGResourceAccessTraits<Kind>::k_default_type>
struct RGResourceAccess {
    static_assert(
        Detail::IsRGDeclarableAccessMode<Mode>,
        "RG resource access mode must be Read, Write, or ReadWrite"
    );

    using Handle = typename Detail::RGResourceAccessTraits<Kind>::Handle;
    using Range  = typename Detail::RGResourceAccessTraits<Kind>::Range;

    Handle resource{};
    Range  range{};

    RGResourceAccess() = default;
    RGResourceAccess(Handle handle, Range access_range = {}) : resource(handle), range(access_range) {}

    RGResourceAccess& operator=(Handle handle) {
        resource = handle;
        return *this;
    }
};

template<
    RenderGraph::AccessMode        Mode,
    RenderGraph::TextureAccessType Type = RenderGraph::TextureAccessType::Unspecified>
using RGTextureAccess = RGResourceAccess<RenderGraph::ResourceKind::Texture, Mode, Type>;

template<
    RenderGraph::AccessMode       Mode,
    RenderGraph::BufferAccessType Type = RenderGraph::BufferAccessType::Unspecified>
using RGBufferAccess = RGResourceAccess<RenderGraph::ResourceKind::Buffer, Mode, Type>;

/** A required typed token access. */
template<RenderGraph::AccessMode Mode>
struct RGTokenAccess {
    static_assert(
        Detail::IsRGDeclarableAccessMode<Mode>,
        "RG token access mode must be Read, Write, or ReadWrite"
    );

    RenderGraph::TokenHandle resource{};

    RGTokenAccess() = default;
    RGTokenAccess(RenderGraph::TokenHandle handle) : resource(handle) {}

    RGTokenAccess& operator=(RenderGraph::TokenHandle handle) {
        resource = handle;
        return *this;
    }
};

/** Explicitly optional access. A disengaged value is the only skipped access. */
template<typename Access>
using RGOptionalAccess = std::optional<Access>;

/** Owning dynamic access list; no caller-owned pointer lifetime is retained. */
template<typename Access>
using RGAccessArray = std::vector<Access>;

/** One heterogeneous resource-array element with explicit mode and type. */
template<RenderGraph::ResourceKind Kind>
class RGResourceAccessElement {
public:
    using Traits     = Detail::RGResourceAccessTraits<Kind>;
    using HandleType = typename Traits::Handle;
    using AccessType = typename Traits::Type;
    using RangeType  = typename Traits::Range;

    [[nodiscard]] static RGResourceAccessElement
    Read(HandleType handle, AccessType type = Traits::k_default_type, RangeType range = {}) {
        return RGResourceAccessElement(handle, RenderGraph::AccessMode::Read, type, range);
    }

    [[nodiscard]] static RGResourceAccessElement
    Write(HandleType handle, AccessType type = Traits::k_default_type, RangeType range = {}) {
        return RGResourceAccessElement(handle, RenderGraph::AccessMode::Write, type, range);
    }

    [[nodiscard]] static RGResourceAccessElement
    ReadWrite(HandleType handle, AccessType type = Traits::k_default_type, RangeType range = {}) {
        return RGResourceAccessElement(handle, RenderGraph::AccessMode::ReadWrite, type, range);
    }

    [[nodiscard]] HandleType Resource() const {
        return resource;
    }
    [[nodiscard]] RenderGraph::AccessMode Mode() const {
        return mode;
    }
    [[nodiscard]] AccessType Type() const {
        return type;
    }
    [[nodiscard]] RangeType Range() const {
        return range;
    }

private:
    RGResourceAccessElement(HandleType handle, RenderGraph::AccessMode mode, AccessType type, RangeType range) :
        resource(handle),
        mode(mode),
        type(type),
        range(range) {}

    HandleType              resource{};
    RenderGraph::AccessMode mode = RenderGraph::AccessMode::None;
    AccessType              type = Traits::k_default_type;
    RangeType               range{};
};

using RGTextureAccessElement = RGResourceAccessElement<RenderGraph::ResourceKind::Texture>;
using RGBufferAccessElement  = RGResourceAccessElement<RenderGraph::ResourceKind::Buffer>;
using RGTextureAccessArray   = RGAccessArray<RGTextureAccessElement>;
using RGBufferAccessArray    = RGAccessArray<RGBufferAccessElement>;

/**
 * Adapts parameter declarations to the existing typed PassBuilder API. It
 * intentionally owns no compiler type and performs no access inference.
 */
class RGParameterAccessCollector {
public:
    explicit RGParameterAccessCollector(RenderGraph::PassBuilder& builder) : builder(builder) {}

    template<RenderGraph::ResourceKind Kind, RenderGraph::AccessMode Mode, auto Type>
    void Add(const RGResourceAccess<Kind, Mode, Type>& access) {
        AddTypedResource<Kind>(access.resource, Mode, Type, access.range);
    }

    template<RenderGraph::ResourceKind Kind>
    void Add(const RGResourceAccessElement<Kind>& access) {
        AddTypedResource<Kind>(access.Resource(), access.Mode(), access.Type(), access.Range());
    }

    template<RenderGraph::AccessMode Mode>
    void Add(const RGTokenAccess<Mode>& access) {
        if constexpr (Mode == RenderGraph::AccessMode::Read) {
            builder.Read(access.resource);
        } else if constexpr (Mode == RenderGraph::AccessMode::Write) {
            builder.Write(access.resource);
        } else {
            builder.ReadWrite(access.resource);
        }
    }

    template<RGParameterAccessProvider Parameters>
    void Add(const Parameters& parameters) {
        parameters.DeclareRGAccess(*this);
    }

    template<typename Access>
    void Add(const std::optional<Access>& access) {
        if (access.has_value()) {
            Add(*access);
        }
    }

    template<typename Access, typename Allocator>
    void Add(const std::vector<Access, Allocator>& accesses) {
        for (const Access& access : accesses) {
            Add(access);
        }
    }

private:
    template<RenderGraph::ResourceKind Kind>
    void AddTypedResource(
        typename Detail::RGResourceAccessTraits<Kind>::Handle handle,
        RenderGraph::AccessMode                               mode,
        typename Detail::RGResourceAccessTraits<Kind>::Type   type,
        typename Detail::RGResourceAccessTraits<Kind>::Range  range
    ) {
        using Traits = Detail::RGResourceAccessTraits<Kind>;
        switch (mode) {
            case RenderGraph::AccessMode::Read:
                if (type == Traits::k_default_type) {
                    builder.Read(handle, range);
                } else {
                    builder.Read(handle, type, range);
                }
                return;
            case RenderGraph::AccessMode::Write:
                if (type == Traits::k_default_type) {
                    builder.Write(handle, range);
                } else {
                    builder.Write(handle, type, range);
                }
                return;
            case RenderGraph::AccessMode::ReadWrite:
                if (type == Traits::k_default_type) {
                    builder.ReadWrite(handle, range);
                } else {
                    builder.ReadWrite(handle, type, range);
                }
                return;
            case RenderGraph::AccessMode::Unknown:
            case RenderGraph::AccessMode::None:
                builder.Read(typename Traits::Handle{}, range);
                return;
        }
    }

    RenderGraph::PassBuilder& builder;
};

template<typename... Accesses>
void CollectRGParameterAccess(RGParameterAccessCollector& collector, const Accesses&... accesses) {
    (collector.Add(accesses), ...);
}

template<RGParameterAccessProvider Parameters, typename Record>
    requires std::invocable<Record&, CommandList&, const std::remove_cvref_t<Parameters>&>
RenderGraph::PassHandle RenderGraph::AddRecordPass(
    std::string_view name,
    Parameters&&     parameters,
    SetupCallback    policy_setup,
    Record&&         record,
    PassRecordPolicy policy
) {
    using ParameterType = std::remove_cvref_t<Parameters>;
    using RecordType    = std::decay_t<Record>;

    if (Detail::IsNullCallable(record)) {
        return AddRecordPass(name, policy_setup, RecordCallback{}, policy);
    }

    SharedPtr<const ParameterType> parameter_owner =
        MakeShared<ParameterType>(std::forward<Parameters>(parameters));
    auto record_owner = MakeShared<RecordType>(std::forward<Record>(record));

    return AddRecordPass(
        name,
        [parameter_owner, policy_setup = std::move(policy_setup)](PassBuilder& builder) {
            if (policy_setup) {
                policy_setup(builder);
            }
            RGParameterAccessCollector collector(builder);
            parameter_owner->DeclareRGAccess(collector);
        },
        [parameter_owner, record_owner](CommandList& command_list) {
            std::invoke(*record_owner, command_list, *parameter_owner);
        },
        policy
    );
}

} // namespace Moer::Render

#define DEFINE_RG_TEXTURE_ACCESS(name, mode, type) \
    ::Moer::Render::RGTextureAccess<mode, type> name {}

#define DEFINE_RG_BUFFER_ACCESS(name, mode, type) \
    ::Moer::Render::RGBufferAccess<mode, type> name {}

#define DEFINE_RG_TOKEN_ACCESS(name, mode) ::Moer::Render::RGTokenAccess<mode> name {}

#define DEFINE_RG_NESTED_PARAMETER(type, name) type name {}

#define DEFINE_RG_TEXTURE_ACCESS_ARRAY(name) ::Moer::Render::RGTextureAccessArray name {}

#define DEFINE_RG_BUFFER_ACCESS_ARRAY(name) ::Moer::Render::RGBufferAccessArray name {}

#define DEFINE_RG_OPTIONAL_TEXTURE_ACCESS(name, mode, type) \
    ::Moer::Render::RGOptionalAccess<::Moer::Render::RGTextureAccess<mode, type>> name {}

#define DEFINE_RG_OPTIONAL_BUFFER_ACCESS(name, mode, type) \
    ::Moer::Render::RGOptionalAccess<::Moer::Render::RGBufferAccess<mode, type>> name {}

#define DEFINE_RG_OPTIONAL_TOKEN_ACCESS(name, mode) \
    ::Moer::Render::RGOptionalAccess<::Moer::Render::RGTokenAccess<mode>> name {}

#define DEFINE_RG_PARAMETER_ACCESS(...)                                                   \
    void DeclareRGAccess(::Moer::Render::RGParameterAccessCollector& collector) const {   \
        ::Moer::Render::CollectRGParameterAccess(collector __VA_OPT__(, ) __VA_ARGS__);   \
    }
