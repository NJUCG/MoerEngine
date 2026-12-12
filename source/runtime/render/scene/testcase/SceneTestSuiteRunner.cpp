/**
 * Implements a minimal batch runner that requests Scene testcases one by one.
 */
#include "scene/testcase/SceneTestSuiteRunner.h"

#include "log/LogSystem.h"
#include "scene/Scene.h"
#include "scene/testcase/SceneTestCaseRegistry.h"
#include "scene/testcase/SceneTestCaseRunner.h"

namespace Moer {

SceneTestSuiteRunner& SceneTestSuiteRunner::Get() {
    static SceneTestSuiteRunner s_runner;
    return s_runner;
}

bool SceneTestSuiteRunner::RequestRunAll(bool renderable_stress_create_enabled, bool stop_on_failure) {
    auto& case_runner = SceneTestCaseRunner::Get();
    if (IsRunning() || case_runner.HasCase()) {
        LOG_WARNING("SceneTestSuite request ignored because another testcase or suite is already running.");
        return false;
    }

    const auto& all_case_ids = GetAllSceneTestCaseIds();
    if (all_case_ids.empty()) {
        LOG_WARNING("SceneTestSuite request ignored because there are no registered Scene testcases.");
        return false;
    }

    case_runner.ConsumeCompletedResult();

    m_stop_on_failure                  = stop_on_failure;
    m_renderable_stress_create_enabled = renderable_stress_create_enabled;
    m_has_saved_state_cache            = false;
    m_pending_ids.assign(all_case_ids.begin(), all_case_ids.end());
    m_status                  = {};
    m_status.is_running       = true;
    m_status.total_case_count = static_cast<uint32>(m_pending_ids.size());

    LOG_INFO("SceneTestSuite started: {} cases queued.", m_status.total_case_count);
    return true;
}

void SceneTestSuiteRunner::Finish() {
    m_pending_ids.clear();
    m_status.is_running = false;
    m_status.current_case_name.clear();
    LOG_INFO(
        "SceneTestSuite finished: {}/{} passed, {} failed.",
        m_status.passed_case_count,
        m_status.total_case_count,
        m_status.failed_case_count
    );
}

void SceneTestSuiteRunner::RecordResult(const SceneTestCaseRunResult& result) {
    m_status.current_case_name.clear();
    if (result.passed) {
        ++m_status.passed_case_count;
        return;
    }

    ++m_status.failed_case_count;
    m_status.last_failed_case_name = result.case_name;
    m_status.last_failed_summary   = result.failure_summary;
    LOG_WARNING("SceneTestSuite failed: case='{}', summary='{}'.", result.case_name, result.failure_summary);
    if (m_stop_on_failure) {
        m_pending_ids.clear();
        if (m_has_saved_state_cache) {
            m_pending_ids.push_back(ESceneTestCaseId::SuiteLoadStateCache);
        }
    }
}

void SceneTestSuiteRunner::TickDispatch(Scene& scene) {
    auto& runner = SceneTestCaseRunner::Get();
    if (!IsRunning() || runner.HasCase()) {
        return;
    }
    if (const auto result = runner.ConsumeCompletedResult()) {
        RecordResult(*result);
    }
    if (m_pending_ids.empty()) {
        Finish();
        return;
    }

    const auto id = m_pending_ids.front();
    m_pending_ids.pop_front();
    const std::string name(GetSceneTestCaseName(id));

    if (id == ESceneTestCaseId::SuiteSaveStateCache) {
        m_has_saved_state_cache = scene.SaveStateCache();
        RecordResult({name, m_has_saved_state_cache, "Scene::SaveStateCache returned false."});
        return;
    }

    if (id == ESceneTestCaseId::SuiteLoadStateCache) {
        const auto path = scene.GetSourceFilePath();
        if (!m_has_saved_state_cache) {
            RecordResult({name, false, "No saved suite state cache is available."});
        } else if (path.empty()) {
            m_has_saved_state_cache = false;
            RecordResult({name, false, "Scene source file path is empty."});
        } else {
            m_has_saved_state_cache = false;
            scene.LoadSceneFromFile(path);
            RecordResult({name, scene.IsReady(), "Scene::LoadSceneFromFile failed to restore the saved state cache."});
        }
        Finish();
        return;
    }

    auto test_case = CreateSceneTestCase({id, m_renderable_stress_create_enabled});
    if (!test_case) {
        RecordResult({name, false, "CreateSceneTestCase returned nullptr."});
    } else if (runner.RequestCase(std::move(test_case))) {
        m_status.current_case_name = name;
    } else {
        m_pending_ids.push_front(id);
    }
}

} // namespace Moer
