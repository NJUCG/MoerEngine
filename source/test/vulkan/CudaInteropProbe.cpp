#include "misc/Types.h"
#include "renderer/raster/CudaVulkanTools.h"
#include "rhi/RHICommand.h"
#include "rhi/executor/RHIExecutor.h"

#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace Moer;
using namespace Moer::Render;

namespace {
void Check(cudaError_t result) {
    if (result != cudaSuccess)
        throw std::runtime_error(cudaGetErrorString(result));
}

void RoundTrip(EPixelFormat format, ETextureUsageFlags usage, bool cuda_write) {
    auto&          device = RenderDevice::Get();
    constexpr uint32 width = 64, height = 32;
    // Keep a neighbouring allocation live to exercise nonzero VMA offsets.
    auto neighbour = device.CreateTexture("CudaInteropNeighbour", Extent3D(width, height, 1), format, usage);
    auto texture   = device.CreateTexture("CudaInteropReadback", Extent3D(width, height, 1), format, usage);
    Raster::CudaTexture         imported(device, texture);
    Raster::CudaInteropBoundary boundary(device);
    cudaArray_t                 array{};
    Check(cudaGetMipmappedArrayLevel(&array, imported.cudaMipmappedImageArray, 0));
    using Access = RenderGraph::TextureAccessType;
    using Queue  = RenderGraph::QueueRole;
    const auto view = texture->GetView();
    const auto owner = std::this_thread::get_id();
    std::vector<uint32> expected(width * height), actual(width * height);
    for (uint32 iteration = 0; iteration != 3; ++iteration) {
        for (size_t i = 0; i != expected.size(); ++i)
            expected[i] = 0x3e800000u + uint32(i) + iteration;
        RenderGraph graph("CudaRoundTrip", RenderGraph::DeviceQueueTopology());
        const auto image = graph.ImportTexture("Shared", texture, {
            .aspects = format == PF_D32_SFLOAT ? RenderGraph::TextureAspect::Depth :
                                                RenderGraph::TextureAspect::Color
        });
        if (iteration) {
            graph.SetInitialState(image, Access::Sampled, Queue::Graphics, RenderGraph::AccessMode::Read);
        } else {
            graph.SetInitialState(
                image, RenderGraph::TextureBoundary::Undefined, Queue::Ignore, RenderGraph::AccessMode::None
            );
        }
        graph.AddRecordPass(
            "Upload",
            [&](RenderGraph::PassBuilder& pass) {
                pass.ExecuteOn(Queue::Graphics, RenderGraph::GpuWorkType::Transfer)
                    .Write(image, Access::TransferDestination);
            },
            [&](CommandList& commands) {
                commands.CopyFrom(
                    std::span<const Moer::byte>(
                        reinterpret_cast<const Moer::byte*>(expected.data()), expected.size() * sizeof(uint32)
                    ),
                    view
                );
            },
            RenderGraph::PassRecordPolicy::ParallelAllowed
        );
        int launches = 0;
        graph.AddExternalPass(
            "CUDA",
            [&](RenderGraph::PassBuilder& pass) {
                if (cuda_write) pass.ReadWrite(image, Access::External);
                else pass.Read(image, Access::External);
            },
            boundary.MakeExternalPass([&] {
                if (std::this_thread::get_id() != owner || ++launches != 1)
                    throw std::runtime_error("CUDA launch must run once on the graph owner");
                Check(cudaMemcpy2DFromArrayAsync(
                    actual.data(),
                    width * sizeof(uint32),
                    array,
                    0,
                    0,
                    width * sizeof(uint32),
                    height,
                    cudaMemcpyDeviceToHost,
                    boundary.stream_to_run
                ));
                Check(cudaStreamSynchronize(boundary.stream_to_run));
                if (actual != expected)
                    throw std::runtime_error("Vulkan writes are not visible to CUDA");
                if (cuda_write) {
                    for (auto& value : expected)
                        value += 17;
                    Check(cudaMemcpy2DToArrayAsync(
                        array,
                        0,
                        0,
                        expected.data(),
                        width * sizeof(uint32),
                        width * sizeof(uint32),
                        height,
                        cudaMemcpyHostToDevice,
                        boundary.stream_to_run
                    ));
                }
            })
        );
        // Two adjacent external passes still need an ordered acquire and a fresh release.
        if (iteration == 2) {
            graph.AddExternalPass(
                "VerifyCUDA",
                [&](RenderGraph::PassBuilder& pass) { pass.Read(image, Access::External); },
                boundary.MakeExternalPass([&] {
                    if (++launches != 2) throw std::runtime_error("external passes ran out of order");
                    Check(cudaMemcpy2DFromArrayAsync(
                        actual.data(), width * sizeof(uint32), array, 0, 0, width * sizeof(uint32),
                        height, cudaMemcpyDeviceToHost, boundary.stream_to_run
                    ));
                })
            );
        }
        graph.AddRecordPass(
            "Readback",
            [&](RenderGraph::PassBuilder& pass) {
                pass.ExecuteOn(Queue::Graphics, RenderGraph::GpuWorkType::Transfer)
                    .Read(image, Access::TransferSource)
                    .SideEffect();
            },
            [&](CommandList& commands) {
                commands.CopyFrom(
                    view,
                    std::span<Moer::byte>(
                        reinterpret_cast<Moer::byte*>(actual.data()), actual.size() * sizeof(uint32)
                    )
                );
            },
            RenderGraph::PassRecordPolicy::ParallelAllowed
        );
        graph.Export(image, Access::Sampled, Queue::Graphics);
        CommandList commands;
        RenderGraph::GraphicsExecution execution{};
        if (!graph.Compile()) throw std::runtime_error(graph.GetCompileError());
        if (graph.RecordAndMergeFrontendCommands(commands, false) || !commands.IsEmpty() || launches)
            throw std::runtime_error("a record-only graph must reject external work before recording");
        if (!graph.ExecuteGraphicsPlan(commands, execution, iteration != 0))
            throw std::runtime_error(graph.GetCompileError());
        if (launches != (iteration == 2 ? 2 : 1) || !execution.wait.fence)
            throw std::runtime_error("missing external launch or acquire wait");
        if (iteration == 2 && actual != expected)
            throw std::runtime_error("second CUDA pass did not observe the first pass output");
        std::fill(actual.begin(), actual.end(), 0xdeadbeefu);
        RHIExecutor::Get().Submit(execution.FinishRecording(commands), ERHIExecSubmitFlags::FlushGPU);
        RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
        if (actual != expected)
            throw std::runtime_error("Vulkan readback after CUDA ownership does not match");
    }
    // A broken external producer must not leave the host or the Vulkan queue
    // waiting for an unpublished signal. Discard this image after the release.
    RenderGraph broken("MissingExternalSignal", RenderGraph::DeviceQueueTopology());
    const auto shared = broken.ImportTexture("Shared", texture, {
        .aspects = format == PF_D32_SFLOAT ? RenderGraph::TextureAspect::Depth :
                                            RenderGraph::TextureAspect::Color
    });
    broken.SetInitialState(shared, Access::Sampled, Queue::Graphics, RenderGraph::AccessMode::Read);
    auto release = device.CreateFence();
    bool launched = false;
    broken.AddExternalPass(
        "Broken",
        [&](RenderGraph::PassBuilder& pass) { pass.Read(shared, Access::External); },
        {.release = {release, 1}, .acquire = {device.CreateFence(), 1}, .execute = [&] { launched = true; }}
    );
    broken.Export(shared, Access::Sampled, Queue::Graphics);
    CommandList commands;
    RenderGraph::GraphicsExecution execution{};
    if (!broken.Compile() || broken.ExecuteGraphicsPlan(commands, execution, true) ||
        !launched || execution.wait.fence || !release->Wait(1)) {
        throw std::runtime_error("missing external signal was not rejected: " + broken.GetCompileError());
    }
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    std::cout << "[TESTCASE][PASS] CudaVulkanRoundTrip format=" << uint32(format)
              << " cuda_write=" << cuda_write << " iterations=3 pixels=" << width * height
              << " readback=verified\n";
}
} // namespace

namespace Moer::Render::Testing {
RENDER_API void RunCudaInteropReadbacks() {
    const auto usage =
        ETextureUsageFlags::SAMPLED | ETextureUsageFlags::TRANSFER_DST | ETextureUsageFlags::TRANSFER_SRC;
    RoundTrip(PF_R8G8B8A8_UNORM, usage | ETextureUsageFlags::COLOR_ATTACHMENT, true);
    // The denoiser samples depth in CUDA; only the color output is CUDA-written.
    RoundTrip(PF_D32_SFLOAT, usage | ETextureUsageFlags::DEPTH_STENCIL_ATTACHMENT, false);
}
} // namespace Moer::Render::Testing
