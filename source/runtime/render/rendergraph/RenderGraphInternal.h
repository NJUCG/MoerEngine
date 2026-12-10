#pragma once

#include "misc/Types.h"
#include "rendergraph/RenderGraph.h"
#include "rendergraph/RenderGraphLowering.h"

#include <ostream>
#include <string_view>

namespace Moer::Render::RenderGraphDetail {

[[nodiscard]] inline EQueueType ToRHIQueue(RenderGraph::QueueRole queue) noexcept {
    switch (queue) {
        case RenderGraph::QueueRole::Graphics:
            return EQueueType::Graphics;
        case RenderGraph::QueueRole::Compute:
            return EQueueType::Compute;
        case RenderGraph::QueueRole::Copy:
            return EQueueType::Copy;
        case RenderGraph::QueueRole::None:
            return EQueueType::Ignore;
    }
    return EQueueType::Ignore;
}

[[nodiscard]] inline RHIQueueBinding ToRHIQueueBinding(
    const RenderGraph::QueueBinding& binding
) noexcept {
    return RHIQueueBinding{
        .queue           = ToRHIQueue(binding.role),
        .native_queue_id = binding.native_queue_id,
        .family_id       = binding.family_id,
        .available       = binding.available,
    };
}

[[nodiscard]] inline RenderGraph::TextureAspect
RaiseTextureAspects(ETextureAspectFlags aspects) noexcept {
    RenderGraph::TextureAspect result = RenderGraph::TextureAspect::None;
    const uint32               mask   = static_cast<uint32>(aspects);
    if ((mask & static_cast<uint32>(ETextureAspectFlags::COLOR)) != 0) {
        result = result | RenderGraph::TextureAspect::Color;
    }
    if ((mask & static_cast<uint32>(ETextureAspectFlags::DEPTH_SLICE)) != 0) {
        result = result | RenderGraph::TextureAspect::Depth;
    }
    if ((mask & static_cast<uint32>(ETextureAspectFlags::STENCIL_SLICE)) != 0) {
        result = result | RenderGraph::TextureAspect::Stencil;
    }
    return result;
}

[[nodiscard]] inline BarrierState
ToBarrierState(const RenderGraphLowering::Scope& scope, bool texture) {
    return texture ? BarrierState::Texture(scope.stages, scope.access, scope.layout) :
                     BarrierState::Buffer(scope.stages, scope.access);
}

template<typename Range, typename FormatItem>
void AppendJoined(
    std::ostream&    stream,
    const Range&     items,
    std::string_view separator,
    FormatItem&&     format_item
) {
    bool first = true;
    for (const auto& item : items) {
        if (!first) {
            stream << separator;
        }
        first = false;
        format_item(stream, item);
    }
}

template<typename Range>
void AppendJoined(
    std::ostream&    stream,
    const Range&     items,
    std::string_view separator = ","
) {
    AppendJoined(stream, items, separator, [](std::ostream& out, const auto& item) {
        out << item;
    });
}

} // namespace Moer::Render::RenderGraphDetail
