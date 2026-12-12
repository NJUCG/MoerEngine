#include "Engine.h"
#include "scene/testcase/SceneTestSuiteRunner.h"

#include <algorithm>
#include <iostream>
#include <string_view>

int main(int argc, const char** argv) {
    Moer::Engine engine;
    engine.Init(argc, argv);
    engine.GetEditorConfig()->selected_render_method = Moer::ERenderMethod::Raster;

    // The interactive engine-only launch must leave the user's scene cache untouched.
    const bool                run_suite = std::find(argv, argv + argc, std::string_view("--run-scene-tests")) != argv + argc;
    Moer::Render::EngineHooks hooks{};
    bool                      requested = false;
    int                       exit_code = run_suite ? 2 : 0;
    if (run_suite) {
        hooks.on_tick_test = [&](Moer::Scene& scene) {
            auto& suite = Moer::SceneTestSuiteRunner::Get();
            if (!requested) {
                if (!scene.IsReady()) {
                    return;
                }
                requested = suite.RequestRunAll(false);
                if (!requested) {
                    std::cerr << "Failed to start scene tests.\n";
                    engine.RequestExit();
                }
                return;
            }
            if (suite.IsRunning()) {
                return;
            }

            const auto& status = suite.GetStatus();
            exit_code          = status.passed_case_count == status.total_case_count && !status.failed_case_count ? 0 : 1;
            std::cout << "Scene tests: " << status.passed_case_count << "/" << status.total_case_count
                      << " passed, " << status.failed_case_count << " failed.\n";
            if (status.failed_case_count) {
                std::cerr << status.last_failed_case_name << ": " << status.last_failed_summary << '\n';
            }
            engine.RequestExit();
        };
    }

    engine.Run(hooks);
    engine.ShutDown();
    return exit_code;
}
