#include "EditorUISettings.h"

#include <imgui.h>

#include <cstdlib>
#include <iostream>
#include <string_view>

namespace {

using namespace Moer;

[[noreturn]] void Fail(const char* message) {
    std::cerr << "EditorUISettingsContract failed: " << message << '\n';
    std::exit(1);
}

void Expect(bool condition, const char* message) {
    if (!condition) {
        Fail(message);
    }
}

} // namespace

int main() {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();

    constexpr std::string_view legacy_ini = R"ini(
[Window][Scene Color]
Pos=100,100
Size=600,400

[Window][Hierarchy]
Pos=0,0
Size=100,200
)ini";
    ImGui::LoadIniSettingsFromMemory(legacy_ini.data(), legacy_ini.size());
    const auto legacy = EditorUISettings::LoadWindowVisibilitySettings();
    Expect(
        !legacy.loaded && legacy.scene_color && legacy.hierarchy && !legacy.scene_view,
        "Legacy window names were not restored correctly"
    );

    constexpr std::string_view ini = R"ini(
[EditorWindowVisibility][Main]
SceneColor=1
SceneView=1
Hierarchy=1
Inspector=1
Configs=1
SceneEditing=1
Console=1
ProfileCapture=0
ProfileViewer=0
MemoryProfiler=1
)ini";
    ImGui::LoadIniSettingsFromMemory(ini.data(), ini.size());

    const EditorWindowVisibilitySettings& loaded = EditorUISettings::LoadWindowVisibilitySettings();
    Expect(
        loaded.loaded && loaded.console && loaded.memory_profiler,
        "Saved window visibility was not restored from the custom ini section"
    );

    EditorWindowVisibilitySettings stored = loaded;
    stored.console                        = false;
    EditorUISettings::StoreWindowVisibilitySettings(stored);

    std::size_t            output_size = 0;
    const char*            output      = ImGui::SaveIniSettingsToMemory(&output_size);
    const std::string_view saved(output, output_size);
    Expect(
        saved.find("[EditorWindowVisibility][Main]") != std::string_view::npos &&
            saved.find("Console=0") != std::string_view::npos &&
            saved.find("MemoryProfiler=1") != std::string_view::npos,
        "Changing Console visibility must preserve the Memory Profiler preference"
    );

    ImGui::DestroyContext();
    std::cout << "EditorUISettingsContract passed\n";
    return 0;
}
