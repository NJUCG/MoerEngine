#pragma once

#include "RaytracingGraphResources.h"
#include "rhi/plugin/NrdPlugin.h"

namespace Moer::Render::Raytracing {

#if WITH_NRD

/**
 * NRD is an external mutable SDK, but its renderer-facing pass is immutable.
 * Prepare freezes one accepted-history candidate and every TextureRef. The
 * graph callback only appends that packet; SDK state changes happen later at
 * a SerialControl translation frontier.
 */
class NrdDenoisePass {
public:
    struct PreparedCommand {
        SharedPtr<Ext::NRDInterface>         interface{};
        Ext::NRDInterface::PreparedFrameRef  frame{};

        [[nodiscard]] bool IsValid() const {
            return interface && frame && frame->IsValid();
        }
    };

    [[nodiscard]] static PreparedCommand Prepare(
        SharedPtr<Ext::NRDInterface> interface,
        uint32                       frame_index,
        const Vector2ui&             size,
        const Vector2f&              jitter,
        const Matrix4x4f&            view,
        const Matrix4x4f&            projection,
        nrd::Denoiser                denoiser,
        const RTContext&             rt_ctx
    );

    static bool
    AddPasses(RenderGraph& graph, RTGraphFrameResources& graph_resources, const PreparedCommand& command);

    static void Process(
        CommandList&           cmd_list,
        const PreparedCommand& command
    );

};

#endif

} // namespace Moer::Render::Raytracing
