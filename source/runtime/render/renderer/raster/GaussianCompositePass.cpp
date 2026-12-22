#include "GaussianCompositePass.h"
#include "PixelFormat.h"
#include "RasterTool.h"
#include "RasterGraphResourceAccess.h"
#include "rendergraph/RenderGraphUpload.h"
#include <cmath>
#include "rhi/RHI.h"
#include "shaderheaders/shared/gaussian/GaussianRasterParameters.h"
namespace Moer::Render::Raster {
namespace {
class GaussianCompositePipeline : public ComputePipeline {
public:
    DEFINE_COMPUTE_PIPELINE_CLASS(GaussianCompositePipeline);
    DEFINE_SHADER_CONSTANT(GaussianCompositeParams, param);
    DEFINE_SHADER_TEX(scene_color);
    DEFINE_SHADER_TEX(gaussian_color);
    DEFINE_SHADER_TEX(transmittance);
    DEFINE_SHADER_BUFFER(status);
    DEFINE_SHADER_BUFFER(ranges);
    DEFINE_SHADER_TEX(output_color);
    DEFINE_SHADER_ARGS(param, scene_color, gaussian_color, transmittance, status, ranges, output_color);
};
class GaussianDebugPipeline : public RasterPipeline {
public:
    DEFINE_RASTER_PIPELINE_CLASS(GaussianDebugPipeline);
    DEFINE_SHADER_CONSTANT(GaussianDispatchParams, param);
    DEFINE_SHADER_TEX(transmittance);
    DEFINE_SHADER_BUFFER(status);
    DEFINE_SHADER_BUFFER(ranges);
    DEFINE_SHADER_TEX(debug_color);
    DEFINE_SHADER_ARGS(param, transmittance, status, ranges, debug_color);
};

} // namespace
struct GaussianCompositePass::Impl {
    GaussianCompositePipeline pipeline;
    GaussianDebugPipeline     debug_pipeline;
    RasterTexture             output{};
    std::shared_ptr<QueryFuture> timing{};
    double                    gpu_ms = 0;
    explicit Impl(ShaderManager& manager) {
        pipeline = manager.Compute<GaussianCompositePipeline>("features/gaussian/Composite.comp.hlsl");
        GfxPsoCreateInfo info(
            RHIRasterizeInfo::Preset(), {}, {RHIColorAttachmentInfo::Preset(PF_R8G8B8A8_UNORM)}
        );
        debug_pipeline = manager.Raster()
                             .Vertex("core/utils/FullScreenQuad.hlsl")
                             .Pixel("features/gaussian/Debug.frag.hlsl")
                             .Build<GaussianDebugPipeline>(std::move(info));
    }
};
GaussianCompositePass::GaussianCompositePass(ShaderManager& manager) :
    m_impl(std::make_unique<Impl>(manager)) {}
GaussianCompositePass::~GaussianCompositePass() = default;
double GaussianCompositePass::GetGpuTime() {
    auto& state = *m_impl;
    if (state.timing && state.timing->Valid() && state.timing->Status() != QueryStatus::Pending) {
        const auto result = state.timing->Get();
        if (const auto* value = std::get_if<TimestampQueryResult>(&result.payload))
            state.gpu_ms = value->duration_ns / 1000000.0;
        state.timing = {};
    }
    return state.gpu_ms;
}
const RasterTexture& GaussianCompositePass::GetOutput() const {
    return m_impl->output;
}
GaussianCompositePass::RecordParameters GaussianCompositePass::Prepare(
    RasterTexture        input,
    TextureRef           color,
    TextureRef           transmittance,
    BufferRef            status,
    BufferRef            ranges,
    EGaussianDebugView   debug_view,
    GaussianViewSettings settings
) {
    auto& state = *m_impl;
    if (!state.output.tex || state.output.GetSize() != input.GetSize()) {
        const auto size  = input.GetSize();
        state.output.tex = RenderDevice::Get().CreateTexture(
            "Gaussian scene composite",
            Extent3D(size.x, size.y, 1),
            PF_R32G32B32A32_SFLOAT,
            ETextureUsageFlags::SAMPLED | ETextureUsageFlags::UNORDERED_ACCESS |
                ETextureUsageFlags::TRANSFER_SRC
        );
        InitializeGraphicsTexture(state.output.tex);
    }
    return {
        std::move(input),
        state.output,
        std::move(color),
        std::move(transmittance),
        std::move(status),
        std::move(ranges),
        debug_view,
        settings
    };
}
void GaussianCompositePass::Record(CommandList& commands, const RecordParameters& parameters) {
    RenderGraph graph("Gaussian composite", RenderGraph::DeviceQueueTopology());
    AddToGraph(graph, parameters,
        ImportRasterTexture(graph, "GaussianComposite.input", parameters.input.tex.Get()),
        ImportRasterTexture(graph, "GaussianComposite.color", parameters.color.Get()),
        ImportRasterTexture(graph, "GaussianComposite.transmittance", parameters.transmittance.Get()),
        ImportRasterBuffer(graph, "GaussianComposite.status", parameters.status.Get()),
        ImportRasterBuffer(graph, "GaussianComposite.ranges", parameters.ranges.Get()),
        ImportRasterTexture(graph, "GaussianComposite.output", parameters.output.tex.Get()));
    RecordGraphicsUploadGraph(graph, commands);
}

void GaussianCompositePass::RecordCompositeCommands(CommandList& commands, const RecordParameters& parameters) {
    commands.PushScopeWithTimeScope("Gaussian composite");
    GaussianCompositeParams param{};
    const auto              size = parameters.output.GetSize();
    param.viewport               = uint4(size.x, size.y, (size.x + 15) / 16, uint(parameters.debug_view));
    param.brightness_gain        = std::exp2(parameters.settings.exposure_ev);
    param.is_visibility_debug = uint(parameters.settings.debug_view == EGaussianDebugView::ShadowVisibility);
    commands
        .Compute(
            m_impl->pipeline,
            param,
            parameters.input.tex->GetView(),
            parameters.color->GetView(),
            parameters.transmittance->GetView(),
            parameters.status->GetView(),
            parameters.ranges->GetView(),
            parameters.output.tex->GetView()
        )
        .Dispatch(uint3((size.x + 15) / 16, (size.y + 15) / 16, 1), "Gaussian composite");
    commands.AddCallback([parameters]() {});
    commands.PopScopeWithTimeScope();
}
RenderGraph::PassHandle GaussianCompositePass::AddToGraph(
    RenderGraph&               graph,
    RecordParameters           parameters,
    RenderGraph::TextureHandle input,
    RenderGraph::TextureHandle color,
    RenderGraph::TextureHandle transmittance,
    RenderGraph::BufferHandle  status,
    RenderGraph::BufferHandle  ranges,
    RenderGraph::TextureHandle output
) {
    std::shared_ptr<QueryFuture> timing;
    if (!m_impl->timing || !m_impl->timing->Valid()) {
        timing = std::make_shared<QueryFuture>();
        m_impl->timing = timing;
    }
    return graph.AddRecordPass(
        "GaussianComposite",
        [=](RenderGraph::PassBuilder& builder) {
            builder.ExecuteOn(RenderGraph::QueueRole::Graphics, RenderGraph::GpuWorkType::Compute)
                .Read(input, RenderGraph::TextureAccessType::Sampled)
                .Read(color, RenderGraph::TextureAccessType::Sampled)
                .Read(transmittance, RenderGraph::TextureAccessType::Sampled)
                .Read(status, RenderGraph::BufferAccessType::ShaderRead)
                .Read(ranges, RenderGraph::BufferAccessType::ShaderRead)
                .Write(output, RenderGraph::TextureAccessType::Storage);
        },
        [this, parameters, timing](CommandList& commands) {
            QueryToken query;
            if (timing) {
                query = commands.BeginTimestampQuery("Gaussian composite");
                *timing = query.GetFuture();
            }
            RecordCompositeCommands(commands, parameters);
            if (query.Valid()) commands.EndTimestampQuery(query);
        }
    );
}
void GaussianCompositePass::RecordDebug(
    CommandList&            commands,
    const RecordParameters& parameters,
    TextureRef              output
) {
    GaussianDispatchParams param{};
    const auto             size = parameters.output.GetSize();
    param.info                  = uint4(size.x, size.y, (size.x + 15) / 16, 0);
    param.job = uint4(uint(parameters.debug_view), uint(parameters.is_shadow_depth_valid), 0, 0);
    commands
        .Gfx(
            m_impl->debug_pipeline,
            param,
            parameters.transmittance->GetView(),
            parameters.status->GetView(),
            parameters.ranges->GetView(),
            parameters.color->GetView()
        )
        .Draw(
            "Gaussian debug view",
            parameters.output.GetRect2D(),
            RasterTool::GetFullScreenDrawDatas(),
            ColorAttachment(output)
        );
    commands.AddCallback([parameters, output]() {});
}

} // namespace Moer::Render::Raster
