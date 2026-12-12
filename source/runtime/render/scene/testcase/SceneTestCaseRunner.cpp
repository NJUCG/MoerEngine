/**
 * 实现 Scene testcase 单例调度器，负责请求排队、启动和 Tick 阶段推进
 */
#include "scene/testcase/SceneTestCaseRunner.h"

#include "log/LogSystem.h"
#include <utility>

namespace Moer {

// 返回函数局部静态单例，避免全局初始化顺序问题
SceneTestCaseRunner& SceneTestCaseRunner::Get() {
    static SceneTestCaseRunner s_runner;
    return s_runner;
}

// 将外部构造好的 testcase 转成 pending testcase，已有 active/pending 时拒绝新请求
bool SceneTestCaseRunner::RequestCase(UniquePtr<ISceneTestCase> test_case) {
    if (!test_case) {
        return false;
    }

    const std::string_view requested_name = test_case->Name();

    if (HasCase()) {
        LOG_WARNING(
            "SceneTestCase request '{}' ignored because '{}' is still running or pending.",
            requested_name,
            m_active_case ? m_active_case->Name() : m_pending_case->Name()
        );
        return false;
    }

    m_completed_result.reset();
    m_pending_case = std::move(test_case);
    LOG_INFO("SceneTestCase request queued: {}.", requested_name);
    return true;
}

std::optional<SceneTestCaseRunResult> SceneTestCaseRunner::ConsumeCompletedResult() {
    return std::exchange(m_completed_result, std::nullopt);
}

void SceneTestCaseRunner::PreTick(Scene& scene) {
    if (m_pending_case) {
        m_active_case = std::move(m_pending_case);
        m_start_time  = std::chrono::steady_clock::now();
        m_frame_index = 0;
        m_active_case->Reset(scene);
        LOG_INFO("SceneTestCase started: {}.", m_active_case->Name());
    }
    if (!m_active_case) {
        return;
    }

    m_active_case->PreTick(scene, BuildContext());
}

// 在 Scene sync 后推进 testcase 的验证阶段，并在完成后释放 active case
void SceneTestCaseRunner::PostTick(Scene& scene, const Scene::TickState& tick_state) {
    if (!m_active_case) {
        return;
    }

    m_active_case->PostTick(scene, tick_state);
    if (m_active_case->IsFinished()) {
        m_completed_result = SceneTestCaseRunResult{
            std::string(m_active_case->Name()),
            !m_active_case->HasFailed(),
            std::string(m_active_case->FailureSummary())
        };
        LOG_INFO("SceneTestCase finished: {}.", m_active_case->Name());
        m_active_case.reset();
    }
}

// 构建 testcase 每帧可用的时间和帧号信息
SceneTestCaseContext SceneTestCaseRunner::BuildContext() {
    SceneTestCaseContext context{};
    context.frame_index = m_frame_index++;
    context.elapsed_time_seconds =
        std::chrono::duration<float>(std::chrono::steady_clock::now() - m_start_time).count();
    return context;
}

} // namespace Moer
