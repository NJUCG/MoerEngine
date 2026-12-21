#include "NrdDenoisePass.h"

#if WITH_NRD

#include "rhi/RHICommand.h"

namespace Moer::Render::Raytracing {

NrdDenoisePass::PreparedCommand NrdDenoisePass::Prepare(
    SharedPtr<Ext::NRDInterface> interface,
    uint32                       frame_index,
    const Vector2ui&             size,
    const Vector2f&              jitter,
    const Matrix4x4f&            view,
    const Matrix4x4f&            projection,
    nrd::Denoiser                denoiser,
    const RTContext&             rt_ctx
) {
    if (!interface) {
        return {};
    }

    const auto& frame = rt_ctx.frame_rt;
    Ext::NRDInterface::FrameDesc desc{
        .frame_index = frame_index,
        .size         = size,
        .jitter       = jitter,
        .view         = view,
        .projection   = projection,
        .denoiser     = denoiser,
    };
    desc
        .Set(
            Ext::NRDInterface::EResourceSlot::MOTION_VECTOR,
            frame.motion
        )
        .Set(
            Ext::NRDInterface::EResourceSlot::NORMAL_ROUGHNESS,
            frame.normal_roughness
        )
        .Set(
            Ext::NRDInterface::EResourceSlot::VIEW_Z,
            rt_ctx.b_current_frame ?
                frame.view_depth :
                frame.prev_view_depth
        )
        .Set(
            Ext::NRDInterface::EResourceSlot::IN_DIFFUSE,
            frame.diffuse_lighting
        )
        .Set(
            Ext::NRDInterface::EResourceSlot::IN_SPECULAR,
            frame.specular_lighting
        )
        .Set(
            Ext::NRDInterface::EResourceSlot::OUT_DIFFUSE,
            frame.denoised_diffuse_lighting
        )
        .Set(
            Ext::NRDInterface::EResourceSlot::OUT_SPECULAR,
            frame.denoised_specular_lighting
        );

    auto prepared_frame = interface->PrepareFrame(std::move(desc));
    return PreparedCommand{
        .interface        = std::move(interface),
        .frame            = std::move(prepared_frame),
    };
}

bool NrdDenoisePass::AddPasses(
    RenderGraph&           graph,
    RTGraphFrameResources& graph_resources,
    const PreparedCommand& command
) {
    if (!command.IsValid() ||
        !graph_resources.frame_setup.ready.IsValid() ||
        !graph_resources.motion.IsValid() ||
        !graph_resources.normal_roughness.IsValid() ||
        !graph_resources.current_view_depth.IsValid() ||
        !graph_resources.diffuse_lighting.IsValid() ||
        !graph_resources.specular_lighting.IsValid() ||
        !graph_resources.denoised_diffuse_lighting.IsValid() ||
        !graph_resources.denoised_specular_lighting.IsValid()) {
        return false;
    }

    const auto same_texture =
        [&](RenderGraph::TextureHandle graph_texture,
            Ext::NRDInterface::EResourceSlot slot) {
            const TextureRef physical =
                graph.GetPhysicalTexture(graph_texture);
            return physical &&
                   physical.Get() ==
                       command.frame->GetResource(slot).Get();
        };
    if (!same_texture(
            graph_resources.motion,
            Ext::NRDInterface::EResourceSlot::MOTION_VECTOR
        ) ||
        !same_texture(
            graph_resources.normal_roughness,
            Ext::NRDInterface::EResourceSlot::NORMAL_ROUGHNESS
        ) ||
        !same_texture(
            graph_resources.current_view_depth,
            Ext::NRDInterface::EResourceSlot::VIEW_Z
        ) ||
        !same_texture(
            graph_resources.diffuse_lighting,
            Ext::NRDInterface::EResourceSlot::IN_DIFFUSE
        ) ||
        !same_texture(
            graph_resources.specular_lighting,
            Ext::NRDInterface::EResourceSlot::IN_SPECULAR
        ) ||
        !same_texture(
            graph_resources.denoised_diffuse_lighting,
            Ext::NRDInterface::EResourceSlot::OUT_DIFFUSE
        ) ||
        !same_texture(
            graph_resources.denoised_specular_lighting,
            Ext::NRDInterface::EResourceSlot::OUT_SPECULAR
        )) {
        return false;
    }

    graph.SetInitialState(
        graph_resources.denoised_diffuse_lighting,
        RenderGraph::TextureAccessType::Sampled,
        RenderGraph::QueueRole::Graphics,
        RenderGraph::AccessMode::Read
    );
    graph.SetInitialState(
        graph_resources.denoised_specular_lighting,
        RenderGraph::TextureAccessType::Sampled,
        RenderGraph::QueueRole::Graphics,
        RenderGraph::AccessMode::Read
    );

    const auto ready = graph.CreateTransientToken("RT.NRD.ready");
    const auto pass  = graph.AddRecordPass(
        "RT.NRD",
        [=](RenderGraph::PassBuilder& builder) {
            builder
                .ExecuteOn(
                    RenderGraph::QueueRole::Graphics,
                    RenderGraph::GpuWorkType::Compute
                )
                .Read(graph_resources.frame_setup.ready)
                .Read(
                    graph_resources.normal_roughness,
                    RenderGraph::TextureAccessType::Sampled
                )
                .Read(
                    graph_resources.current_view_depth,
                    RenderGraph::TextureAccessType::Sampled
                )
                .Read(
                    graph_resources.diffuse_lighting,
                    RenderGraph::TextureAccessType::Sampled
                )
                .Read(
                    graph_resources.specular_lighting,
                    RenderGraph::TextureAccessType::Sampled
                )
                .ReadWrite(
                    graph_resources.denoised_diffuse_lighting,
                    RenderGraph::TextureAccessType::Storage
                )
                .ReadWrite(
                    graph_resources.denoised_specular_lighting,
                    RenderGraph::TextureAccessType::Storage
                )
                .Write(ready)
                .SideEffect()

                .TranslateSerialControl();
            // REBLUR temporal stabilization writes adjusted motion vectors.
            // Its private transitions remain inside NRD, but the write hazard
            // must be visible to the graph and to subsequent motion readers.
            if (Ext::IsReblurDenoiser(command.frame->GetDenoiser())) {
                builder.ReadWrite(graph_resources.motion, RenderGraph::TextureAccessType::Storage);
            } else {
                builder.Read(graph_resources.motion, RenderGraph::TextureAccessType::Sampled);
            }
        },
        [command](CommandList& cmd_list) {
            ScopedGpuMarker marker(
                cmd_list,
                "Pass: Radiance Denoising",
                GpuMarkerPalette::Pass(),
                EGpuMarkerMode::Timestamp
            );
            Process(cmd_list, command);
        },
        RenderGraph::PassRecordPolicy::ParallelAllowed
    );
    if (!pass.IsValid()) {
        return false;
    }

    graph_resources.nrd_ready = ready;
    graph_resources.nrd_pass  = pass;
    graph.Export(
        graph_resources.denoised_diffuse_lighting,
        RenderGraph::TextureAccessType::Sampled,
        RenderGraph::QueueRole::Graphics,
        RenderGraph::AccessMode::Read
    );
    graph.Export(
        graph_resources.denoised_specular_lighting,
        RenderGraph::TextureAccessType::Sampled,
        RenderGraph::QueueRole::Graphics,
        RenderGraph::AccessMode::Read
    );
    return true;
}

void NrdDenoisePass::Process(
    CommandList&           cmd_list,
    const PreparedCommand& command
) {
    if (!command.IsValid()) {
        throw std::invalid_argument(
            "NRD pass requires a valid immutable prepared command"
        );
    }
    command.interface->Denoise(
        cmd_list,
        command.frame,
        "Radiance Denoising"
    );
}

} // namespace Moer::Render::Raytracing

#endif
