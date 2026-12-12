#pragma once

#include "GpuScene.h"
#include "RenderAPI.h"
#include "gaussian/GaussianGpuScene.h"

#include <functional>

namespace Moer::Render {

class RENDER_API RenderScene {
public:
    explicit RenderScene(BindlessArrayRef bindless_array);
    ~RenderScene();

    RenderScene(const RenderScene&)            = delete;
    RenderScene& operator=(const RenderScene&) = delete;

    // Returns after native submission acceptance. GPU completion is tracked by the RHI.
    void SubmitUpdate(GpuSceneUpdate update, const std::function<void(CommandList&)>& setup_profiling);

    const GpuScene::Res&    GetGpuSceneRes() const;
    const GaussianGpuScene* GetGaussianGpuScene() const {
        return m_gaussian_scene.get();
    }

private:
    BindlessArrayRef            m_bindless_array;
    UniquePtr<GpuScene>         m_gpu_scene;
    UniquePtr<GaussianGpuScene> m_gaussian_scene;
};

} // namespace Moer::Render
