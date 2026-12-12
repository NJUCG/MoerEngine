/**
 * Defines a minimal run-all runner that queues Scene testcases on top of SceneTestCaseRunner.
 */
#pragma once

#include "RenderAPI.h"
#include "misc/STL.h"
#include "scene/testcase/SceneTestCase.h"
#include "scene/testcase/SceneTestCaseId.h"

#include <string>

namespace Moer {

class Scene;

struct SceneTestSuiteStatus {
    bool        is_running        = false;
    uint32      total_case_count  = 0;
    uint32      passed_case_count = 0;
    uint32      failed_case_count = 0;
    std::string current_case_name;
    std::string last_failed_case_name;
    std::string last_failed_summary;

    uint32 CompletedCaseCount() const {
        return passed_case_count + failed_case_count;
    }
};

class RENDER_API SceneTestSuiteRunner {
public:
    static SceneTestSuiteRunner& Get();

    SceneTestSuiteRunner(const SceneTestSuiteRunner&)            = delete;
    SceneTestSuiteRunner& operator=(const SceneTestSuiteRunner&) = delete;

    bool RequestRunAll(bool renderable_stress_create_enabled, bool stop_on_failure = true);
    void TickDispatch(Scene& scene);

    bool IsRunning() const {
        return m_status.is_running;
    }
    const SceneTestSuiteStatus& GetStatus() const {
        return m_status;
    }

private:
    SceneTestSuiteRunner() = default;
    void RecordResult(const SceneTestCaseRunResult& result);
    void Finish();

    bool                      m_stop_on_failure                  = true;
    bool                      m_renderable_stress_create_enabled = false;
    bool                      m_has_saved_state_cache            = false;
    DEQueue<ESceneTestCaseId> m_pending_ids;
    SceneTestSuiteStatus      m_status;
};

} // namespace Moer