/**
 * 定义 Scene testcase 的全局单例调度器
 */
#pragma once

#include "misc/STL.h"
#include "misc/Types.h"
#include "scene/testcase/SceneTestCase.h"

#include <chrono>
#include <optional>

namespace Moer {

/**
 * SceneTestCaseRunner 是 scene testcase 的全局调度器。
 *
 * 结构:
 * - m_pending_case: 下一次要启动的 case
 * - m_active_case: 当前正在跑的 case
 * - frame/time: 给测试构造上下文
 *
 * 改这里:
 * - 改 testcase 调度节奏: SceneTestCaseRunner.h / .cpp
 * - 改 editor 请求入口: SceneTestCaseDispatcher.* + 相关 UI 入口
 * - 改 testcase 列表: SceneTestCaseRegistry.* + 各具体 testcase 文件
 *
 * 用法:
 * - 外部用 RequestCase() 提交 case
 * - Scene::Tick 前后分别调用 PreTick() / PostTick()
 */
class SceneTestCaseRunner {
public:
    static SceneTestCaseRunner& Get();

    bool RequestCase(UniquePtr<ISceneTestCase> test_case);
    bool HasCase() const {
        return m_pending_case || m_active_case;
    }
    std::optional<SceneTestCaseRunResult> ConsumeCompletedResult();

    // 在 Scene 采样 dirty tag 之前推进 testcase
    void PreTick(Scene& scene);

    // 在 Scene sync 之后推进 testcase
    void PostTick(Scene& scene, const Scene::TickState& tick_state);

private:
    SceneTestCaseRunner() = default;
    SceneTestCaseContext BuildContext();

    // A request becomes active at PreTick, after Reset can access the current scene.
    UniquePtr<ISceneTestCase>             m_pending_case;
    UniquePtr<ISceneTestCase>             m_active_case;
    std::optional<SceneTestCaseRunResult> m_completed_result;
    uint64                                m_frame_index = 0;
    std::chrono::steady_clock::time_point m_start_time{};
};

} // namespace Moer
