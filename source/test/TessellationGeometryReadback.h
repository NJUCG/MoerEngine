#pragma once

#include "rhi/RHI.h"
#include "rhi/RHICommand.h"
#include "rhi/executor/RHIExecutor.h"
#include "shader/ShaderResourceManager.h"

#include <chrono>
#include <iostream>
#include <span>
#include <stdexcept>

namespace Moer::Render::Testing {

class TessellationGeometryPipeline : public RasterPipeline {
public:
    DEFINE_RASTER_PIPELINE_CLASS(TessellationGeometryPipeline);
    DEFINE_SHADER_BUFFER(work_count);
    DEFINE_SHADER_BUFFER(draw_color);
    DEFINE_SHADER_ARGS(work_count, draw_color);
};

inline void CheckTessellationGeometryReadback() {
    auto& device = RenderDevice::Get();
    constexpr auto path = "test/GraphicsStages.hlsl";
    GfxPsoCreateInfo info(
        RHIRasterizeInfo::Preset<Rast::CULL_NONE>(), {}, {RHIColorAttachmentInfo::Preset(PF_R8G8B8A8_UNORM)}
    );
    info.primitive_topology = EPrimitiveTopology::PATCH_LIST;
    info.patch_control_points = 3;
    auto pipeline = ShaderManager::Get().Raster()
                        .Vertex(path, "VertexMain")
                        .Hull(path, "HullMain")
                        .Domain(path, "DomainMain")
                        .Geometry(path, "GeometryMain")
                        .Pixel(path, "PixelMain")
                        .Build<TessellationGeometryPipeline>(std::move(info));
    if (!pipeline.handle.IsValid())
        throw std::runtime_error("Cannot create the tessellation and geometry pipeline");

    constexpr auto usage = EBufferUsageFlags::CONSTANT_BUFFER | EBufferUsageFlags::TRANSFER_DST;
    auto count = device.CreateBuffer<float4>("Hull factors", 1, usage);
    auto color = device.CreateBuffer<float4>("Geometry color", 1, usage);
    auto target = device.CreateTexture(
        Extent2D(1, 1), PF_R8G8B8A8_UNORM, ETextureUsageFlags::COLOR_ATTACHMENT | ETextureUsageFlags::TRANSFER_SRC
    );

    CommandList commands;
    commands.SetResourceStateOwnership(ERHIResourceStateOwnership::Compiled);
    const auto upload = [&](BufferView view, const float4& value) {
        commands.CopyFrom(std::span<const byte>(reinterpret_cast<const byte*>(&value), sizeof(value)), view);
    };
    // Aliasing the two slots culls the patch (factor zero) or produces a red pixel.
    upload(count->GetView(), float4(1, 0, 0, 1));
    upload(color->GetView(), float4(0, 1, 0, 1));

    using Stage  = ERHIPipelineStageFlags;
    using Access = ERHIAccessFlags;
    using Layout = ETextureLayout;
    const auto transfer = BarrierState::Buffer(Stage::PS_TRANSFER, Access::TRANSFER_WRITE);
    const auto hull = BarrierState::Buffer(Stage::PS_TESSELLATION_CONTROL_SHADER, Access::UNIFORM_READ);
    const auto geometry = BarrierState::Buffer(Stage::PS_GEOMETRY_SHADER, Access::UNIFORM_READ);
    const auto initial = BarrierState::Texture(Stage::PS_NONE, Access::UNDEFINED, Layout::TEXTURE_LAYOUT_UNDEFINED);
    const auto draw = BarrierState::Texture(
        Stage::PS_COLOR_ATTACHMENT_OUTPUT, Access::COLOR_ATTACHMENT_WRITE, Layout::TEXTURE_LAYOUT_COLOR_ATTACHMENT
    );
    const auto read = BarrierState::Texture(Stage::PS_TRANSFER, Access::TRANSFER_READ, Layout::TEXTURE_LAYOUT_TRANSFER_SRC);
    commands.Barriers({
        BarrierCreateInfo::Transition(count->GetView(), transfer, hull),
        BarrierCreateInfo::Transition(color->GetView(), transfer, geometry),
        BarrierCreateInfo::Transition(target->GetView(), initial, draw, ETextureAspectFlags::COLOR)
    });
    Array<MeshDrawData> draws;
    draws.emplace_back().EmplaceDraw(3, 0, 0);
    commands.Gfx(pipeline, count->GetView(), color->GetView()).Draw(
        Rect2D(0, 0, 1, 1), std::move(draws), ColorAttachment{.target = target.Get(), .action = AC_CLEAR_STORE}
    );
    commands.Barriers({BarrierCreateInfo::Transition(target->GetView(), draw, read, ETextureAspectFlags::COLOR)});
    auto future = commands.Readback(target->GetView());
    RHIExecutor::Get().Submit(EQueueType::Graphics, commands.FinishRecording(), ERHIExecSubmitFlags::FlushGPU);
    if (!future.Valid() || !future.WaitFor(std::chrono::seconds(10)))
        throw std::runtime_error("Tessellation and geometry readback did not complete");
    const auto result = future.Get();
    if (result.status != ReadbackStatus::Ready || result.ByteSize() < 4)
        throw std::runtime_error("Tessellation and geometry readback failed");
    const auto* pixel = reinterpret_cast<const uint8*>(result.Bytes().data());
    if (pixel[0] != 0 || pixel[1] != 255 || pixel[2] != 0 || pixel[3] != 255)
        throw std::runtime_error("Hull and Geometry did not receive independent buffers");
    std::cout << "[PASS] VS + HS + DS + GS + PS read back the expected green pixel\n";
}

} // namespace Moer::Render::Testing
