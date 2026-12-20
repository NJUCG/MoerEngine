#include "RenderScene.h"
#include "misc/Types.h"

#include "Core.h"
#include "log/LogSystem.h"
#include "rhi/RHI.h"
#include "rhi/executor/RHIExecutor.h"

#include <stdexcept>

namespace Moer::Render {
namespace {

void SubmitSceneCommands(CommandList& commands) {
    auto accepted = RenderDevice::Get().CreateFence();
    commands.Signal(accepted, 1);
    const bool profile_legacy =
        !commands.HasGpuScopeRecorder() && !commands.IsLegacyGpuProfilingSuppressedForGeneration();
    auto submit = commands.FinishRecording();
    if (profile_legacy) {
        submit.TickProfiling();
    }

    auto& executor = RHIExecutor::Get();
    executor.Submit(EQueueType::Graphics, std::move(submit), ERHIExecSubmitFlags::FlushGPU);
    executor.Sync(ERHISyncDepth::RHI);
    if (!accepted->WaitSubmitted(1)) {
        throw std::runtime_error("Compiled scene update was rejected before native submission");
    }
}

} // namespace

RenderScene::RenderScene(BindlessArrayRef bindless_array) :
    m_bindless_array(std::move(bindless_array)) {}

RenderScene::~RenderScene() = default;

void RenderScene::SubmitUpdate(
    GpuSceneUpdate                           update,
    const std::function<void(CommandList&)>& setup_profiling
) {
    assert(IsRenderThreadInitialized() ? IsCurrentlyRenderThread() : IsCurrentlyGameThread());
    assert(update.HasWork());

    if (update.full_rebuild) {
        // Device idle only covers work already submitted to Vulkan. Drain the
        // upper submission owner first so no queued translation can retain the
        // scene resources that are about to be replaced.
        RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
        RenderDevice::Get().WaitIdle();
        if (!update.gaussian_update) {
            m_gaussian_scene.reset();
        }
        m_gpu_scene = MakeUnique<GpuScene>(m_bindless_array);
    }

    CommandList commands;
    commands.SetResourceStateOwnership(ERHIResourceStateOwnership::Compiled);
    setup_profiling(commands);

    if (update.HasMeshWork()) {
        LOG_INFO(
            "[Threading] RenderScene update executes on {} Thread; full_rebuild={}, lights={}, "
            "materials={}, meshes={}, raytracing_update={}.",
            IsCurrentlyRenderThread() ? "Render" : "Game",
            update.full_rebuild ? 1 : 0,
            update.update_lights ? 1 : 0,
            update.update_materials ? 1 : 0,
            update.update_meshes ? 1 : 0,
            static_cast<uint32>(update.raytracing_update)
        );

        assert(m_gpu_scene && "The first RenderScene update must be a full rebuild.");
        m_gpu_scene->ApplyUpdate(update, commands);
    }
    if (update.gaussian_update) {
        if (!m_gaussian_scene) {
            m_gaussian_scene = MakeUnique<GaussianGpuScene>();
        }
        m_gaussian_scene->ApplyUpdate(*update.gaussian_update, commands);
    }
    SubmitSceneCommands(commands);
}

const GpuScene::Res& RenderScene::GetGpuSceneRes() const {
    assert(m_gpu_scene && "RenderScene is not ready.");
    return m_gpu_scene->res();
}

} // namespace Moer::Render
