#ifndef MOER_RHI_COMMAND_BASE_H
#define MOER_RHI_COMMAND_BASE_H

#include "math/Base.h"
#include "misc/Traits.h"
#include "misc/Types.h"
#include "rhi/RHIQueueTopology.h"

#include <array>
#include <string>
#include <string_view>

namespace Moer::Render {

struct ProfileSection {
    // Non-"Other" names must be unique across timestamped scopes and dispatches
    // within one profiled submission because each name owns one query pair.
    std::string_view name;
    explicit ProfileSection(const char* _name) : name(_name) {}
};

// RenderDoc/PIX marker colors are kept in one palette so frame captures use a
// stable visual language across renderers and passes.
namespace GpuMarkerPalette {
inline float4 Frame() noexcept {
    return {0.18f, 0.42f, 0.90f, 1.0f};
}
inline float4 Renderer() noexcept {
    return {0.20f, 0.65f, 0.90f, 1.0f};
}
inline float4 RenderGraph() noexcept {
    return {0.58f, 0.36f, 0.88f, 1.0f};
}
inline float4 Pass() noexcept {
    return {0.18f, 0.72f, 0.52f, 1.0f};
}
inline float4 Subpass() noexcept {
    return {0.42f, 0.78f, 0.34f, 1.0f};
}
inline float4 Ui() noexcept {
    return {0.95f, 0.52f, 0.18f, 1.0f};
}
inline float4 Transfer() noexcept {
    return {0.90f, 0.72f, 0.18f, 1.0f};
}
inline float4 Scope() noexcept {
    return {0.35f, 0.75f, 0.45f, 1.0f};
}
} // namespace GpuMarkerPalette

enum class EGpuMarkerMode : uint8 {
    Label,
    Timestamp,
};

struct Command {
public:
    enum class EType : uint8 {
        UploadBuffer,
        CopyBackBuffer,
        BufferToBuffer,
        BufferToTexture,
        TextureToBuffer,
        UploadTexture,
        TextureToTexture,
        CopyBackTexture,
        ShaderDispatch,
        BuildAccel,
        BuildTLAS,
        TraceRay,
        Barrier,
        QueueTransfer,
        SetDrawState,
        MultiDraw,
        UpdateBindlessArray,
        ClearResource,
        Query,
        Scope,
        Custom,
        ResourceAccessScope,
        Count
    };

    static constexpr std::array<std::string_view, static_cast<size_t>(EType::Count)> typenames = {
        "UploadBuffer",
        "CopyBackBuffer",
        "BufferToBuffer",
        "BufferToTexture",
        "TextureToBuffer",
        "UploadTexture",
        "TextureToTexture",
        "CopyBackTexture",
        "ShaderDispatch",
        "BuildAccel",
        "BuildTLAS",
        "TraceRay",
        "Barrier",
        "QueueTransfer",
        "SetDrawState",
        "MultiDraw",
        "UpdateBindlessArray",
        "ClearResource",
        "Query",
        "Scope",
        "Custom",
        "ResourceAccessScope"
    };

private:
    EType type;

public:
    explicit Command(EType _type) : type(_type), name(typenames[static_cast<size_t>(_type)]) {}
    explicit Command(EType _type, std::string_view _name) : type(_type), name(_name) {}
    virtual ~Command()                      = default;
    virtual EQueueType GetQueueType() const = 0;

    // Frontend CommandLists own independent cached-argument arrays. Commands
    // which retain an ArrayArgReference must validate and rebase that index
    // before their stream is appended to another CommandList.
    [[nodiscard]] virtual bool CachedArgumentReferencesAreValid(size_t) const noexcept {
        return true;
    }
    virtual void RebaseCachedArgumentReferences(uint32) noexcept {}

public:
    EType Type() const {
        return type;
    }
    std::string name;
};

struct WaitEvent {
    uint64 timeline_handle;
    uint64 value;
};

struct SignalEvent {
    uint64 timeline_handle;
    uint64 value;
};

} // namespace Moer::Render

#endif // MOER_RHI_COMMAND_BASE_H
