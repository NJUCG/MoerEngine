#include "AntiAliasPass.h"
#include "misc/Types.h"
// 实现时序解析与确定性抖动序列。

#include "rhi/RHIResource.h"
#include "shader/ShaderResourceManager.h"
#include "shaderheaders/shared/postprocess/ShaderParameters.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <random>

namespace Moer::Render::Raytracing {

AntialiasPass::AntialiasPass(RenderDevice& _device, ShaderManager& _manager) {
    auto owner = MakeShared<RecordingOwner>();
    owner->pipeline =
        _manager.Compute<TAAPipeline>("pipelines/raytracing/postprocess/TAAPass.hlsl");
    owner->constants = _device.CreateBuffer<Moer::byte>(
        "PostProcess::TAAConstantBuffer", sizeof(TAAParams), EBufferUsageFlags::CONSTANT_BUFFER
    );
    recording_owner = std::move(owner);
}

void AntialiasPass::ResetHistory() {
    frame_idx = 0;
    jitter    = float2(0.f);
}

AntialiasPass::SetupInput AntialiasPass::CaptureSetupInput(
    Params            params,
    bool              prev_view_valid,
    const TextureRef& input,
    const TextureRef& output
) const {
    return SetupInput{
        .params          = params,
        .input_extent    = uint2(input->GetExtent().x, input->GetExtent().y),
        .output_extent   = uint2(output->GetExtent().x, output->GetExtent().y),
        .pixel_offset    = GetPixelOffset(),
        .prev_view_valid = prev_view_valid,
    };
}

AntialiasPass::PreparedCommand AntialiasPass::Prepare(
    const SetupInput& input
) {
    PreparedCommand command{};
    command.params.in_view_origin = float2(0.f);
    command.params.in_view_size =
        float2(input.input_extent.x, input.input_extent.y);
    command.params.out_view_origin = float2(0.f);
    command.params.out_view_size =
        float2(input.output_extent.x, input.output_extent.y);
    command.params.in_pixel_offset      = input.pixel_offset;
    command.params.out_texture_size_inv = float2(
        1.f / input.output_extent.x,
        1.f / input.output_extent.y
    );
    command.params.input_over_output_size =
        command.params.in_view_size / command.params.out_view_size;
    command.params.output_over_input_size =
        command.params.out_view_size / command.params.in_view_size;
    command.params.clamping_factor =
        input.params.enable_history_clamp ?
            input.params.clamping_factor :
            -1.f;
    command.params.new_frame_weight =
        input.prev_view_valid ? input.params.new_frame_weight : 1.f;
    command.params.pqc =
        std::clamp(input.params.max_radiance, 1e-4f, 1e8f);
    command.params.inv_pqc = 1.f / command.params.pqc;
    command.dispatch_groups = uint3(
        (input.output_extent.x + 15) / 16,
        (input.output_extent.y + 15) / 16,
        1
    );
    return command;
}

void AntialiasPass::RecordConstantsUpload(
    CommandList&           cmd_list,
    const RecordingOwner&  owner,
    const PreparedCommand& command
) {
    Array<Moer::byte> upload_data(sizeof(TAAParams));
    std::memcpy(
        upload_data.data(),
        &command.params,
        sizeof(TAAParams)
    );
    cmd_list.CopyFrom(std::move(upload_data), owner.constants->GetView());
}

void AntialiasPass::RecordTAA(
    CommandList&           cmd_list,
    RecordingOwner&        owner,
    const PreparedCommand& command,
    const RecordResources& resources
) {
    Sampler linear_sampler{ESamplerFilter::SF_LINEAR, ESamplerAddressMode::SAM_CLAMP_TO_EDGE};
    cmd_list
        .Compute(
            owner.pipeline,
            owner.constants,
            resources.input,
            resources.motion,
            resources.feedback_read,
            linear_sampler,
            resources.output,
            resources.feedback_write
        )
        .Dispatch(command.dispatch_groups, "TAAPass");
}

bool AntialiasPass::AddPasses(
    RenderGraph&                 graph,
    const RTGraphFrameResources& graph_resources,
    const FrameResources&        frame,
    Params                       params,
    bool                         prev_view_valid
) {
    const auto owner = recording_owner;
    if (!owner || !owner->constants || !frame.hdr_color || !frame.resolved_color || !frame.motion ||
        !frame.feedback_color_ping || !frame.feedback_color_pong ||
        frame.feedback_color_ping.Get() == frame.feedback_color_pong.Get()) {
        return false;
    }

    // Only accepted TAA frames advance frame_idx. Use the same side for graph accesses and bindings.
    const bool read_ping = (frame_idx & 1u) == 0;
    const RecordResources resources{
        .input          = frame.hdr_color,
        .output         = frame.resolved_color,
        .motion         = frame.motion,
        .feedback_read  = read_ping ? frame.feedback_color_ping : frame.feedback_color_pong,
        .feedback_write = read_ping ? frame.feedback_color_pong : frame.feedback_color_ping,
    };
    SetupInput setup_input = CaptureSetupInput(params, prev_view_valid, resources.input, resources.output);
    const auto feedback_read  = read_ping ? graph_resources.feedback_color_ping : graph_resources.feedback_color_pong;
    const auto feedback_write = read_ping ? graph_resources.feedback_color_pong : graph_resources.feedback_color_ping;
    if (!feedback_read.IsValid() || !feedback_write.IsValid() ||
        feedback_read == feedback_write) {
        return false;
    }

    const auto constants =
        ImportRTGraphBuffer(graph, "RT.AntiAlias.constants", owner->constants);
    graph.SetInitialState(
        constants,
        RenderGraph::BufferAccessType::ShaderRead,
        RenderGraph::QueueRole::Graphics,
        RenderGraph::AccessMode::Read
    );
    graph.SetInitialState(
        graph_resources.resolved_color,
        RenderGraph::TextureAccessType::Sampled,
        RenderGraph::QueueRole::Graphics,
        RenderGraph::AccessMode::Read
    );
    for (const auto feedback : {feedback_read, feedback_write}) {
        // Both histories return to Sampled before the next frame selects the other side.
        graph.SetInitialState(
            feedback,
            RenderGraph::TextureAccessType::Sampled,
            RenderGraph::QueueRole::Graphics,
            RenderGraph::AccessMode::Read
        );
    }

    const auto command = graph.AddSetupPass(
        "RT.AntiAlias.Prepare",
        std::move(setup_input),
        [](const SetupInput& input) { return Prepare(input); }
    );
    if (!command.IsValid()) {
        return false;
    }

    UploadGraphParameters upload_parameters{};
    upload_parameters.constants = constants;
    upload_parameters.owner     = owner;
    upload_parameters.command   = command;
    graph.AddRecordPass(
        "RT.AntiAlias.UploadConstants",
        std::move(upload_parameters),
        [](RenderGraph::PassBuilder& builder) {
            builder.ExecuteOn(
                RenderGraph::QueueRole::Graphics,
                RenderGraph::GpuWorkType::Transfer
            );
        },
        [](CommandList& cmd_list, const UploadGraphParameters& parameters) {
            ScopedGpuMarker marker(
                cmd_list,
                "Pass: RT AntiAlias Constants Upload",
                GpuMarkerPalette::Transfer()
            );
            RecordConstantsUpload(
                cmd_list,
                *parameters.owner,
                parameters.command.Get()
            );
        },
        RenderGraph::PassRecordPolicy::ParallelAllowed
    );

    DispatchGraphParameters dispatch_parameters{};
    dispatch_parameters.constants      = constants;
    dispatch_parameters.hdr_color      = graph_resources.hdr_color;
    dispatch_parameters.motion         = graph_resources.motion;
    dispatch_parameters.feedback_read  = feedback_read;
    dispatch_parameters.resolved_color = graph_resources.resolved_color;
    dispatch_parameters.feedback_write = feedback_write;
    dispatch_parameters.owner          = owner;
    dispatch_parameters.command        = command;
    dispatch_parameters.resources      = resources;
    graph.AddRecordPass(
        "RT.AntiAlias.Dispatch",
        std::move(dispatch_parameters),
        [](RenderGraph::PassBuilder& builder) {
            builder.ExecuteOn(
                RenderGraph::QueueRole::Graphics,
                RenderGraph::GpuWorkType::Compute
            );
        },
        [](CommandList& cmd_list, const DispatchGraphParameters& parameters) {
            ScopedGpuMarker marker(
                cmd_list,
                "AntiAliasPass",
                GpuMarkerPalette::Pass(),
                EGpuMarkerMode::Timestamp
            );
            RecordTAA(
                cmd_list,
                *parameters.owner,
                parameters.command.Get(),
                parameters.resources
            );
        },
        RenderGraph::PassRecordPolicy::ParallelAllowed
    );

    graph.Export(
        graph_resources.resolved_color,
        RenderGraph::TextureAccessType::Sampled,
        RenderGraph::QueueRole::Graphics,
        RenderGraph::AccessMode::Read
    );
    for (const auto feedback : {feedback_read, feedback_write}) {
        graph.Export(
            feedback,
            RenderGraph::TextureAccessType::Sampled,
            RenderGraph::QueueRole::Graphics,
            RenderGraph::AccessMode::Read
        );
    }
    graph.Export(
        constants,
        RenderGraph::BufferAccessType::ShaderRead,
        RenderGraph::QueueRole::Graphics,
        RenderGraph::AccessMode::Read
    );
    return true;
}

void AntialiasPass::CommitAcceptedFrame() {
    frame_idx++;

    if (jitter_mode == EJitter::R2) {
        static constexpr float g  = 1.32471795724474602596f;
        static constexpr float a1 = 1.f / g;
        static constexpr float a2 = 1.f / (g * g);
        jitter[0]                 = std::fmodf(jitter[0] + a1, 1.f);
        jitter[1]                 = std::fmodf(jitter[1] + a2, 1.f);
    }
}

namespace {

float VanderCorput(uint32 _idx, uint32 _base) {
    float v = 0.f;
    float f = 1.f / _base;
    uint32 i = _idx;
    while (i > 0) {
        v += (i % _base) * f;
        i /= _base;
        f /= _base;
    }
    return v;
}

} // namespace

float2 AntialiasPass::GetPixelOffset() const {
    switch (jitter_mode) {

        case EJitter::MSAA: {
            static const float2 offsets[] = {
                float2(0.0625f, -0.1875f),
                float2(-0.0625f, 0.1875f),
                float2(0.3125f, 0.0625f),
                float2(-0.1875f, -0.3125f),
                float2(-0.3125f, 0.3125f),
                float2(-0.4375f, 0.0625f),
                float2(0.1875f, 0.4375f),
                float2(0.4375f, -0.4375f)
            };
            return offsets[frame_idx % 8];
        }
        case EJitter::Halton: {
            const uint32 idx = (frame_idx % 16) + 1;
            return float2(VanderCorput(idx, 2), VanderCorput(idx, 3)) - 0.5f;
        }
        case EJitter::R2: {
            return jitter - 0.5f;
        }
        case EJitter::WhiteNoise: {
            std::mt19937_64                       rng(frame_idx);
            std::uniform_real_distribution<float> dist(-0.5f, 0.5f);
            return float2(dist(rng), dist(rng));
        }
        case EJitter::Num:
            break;
    }
    return float2(0.f);
}

void AntialiasPass::SetJitter(EJitter _jitter_mode) {
    jitter_mode = _jitter_mode;
}

} // namespace Moer::Render::Raytracing
