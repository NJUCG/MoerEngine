#pragma once

namespace Moer {

// 窗口直接使用对应字段作为 ImGui 的 p_open。新增窗口时同步登记下方字段和
// EditorUISettings.cpp 中的菜单标题、ini 键名，旧布局恢复也使用同一张表。
struct EditorWindowVisibilitySettings {
    bool loaded          = false;
    bool scene_color     = true;
    bool scene_view      = true;
    bool hierarchy       = true;
    bool inspector       = true;
    bool config          = true;
    bool scene_editing   = true;
    bool console         = false;
    bool profile_capture = false;
    bool profile_viewer  = false;
    bool memory_profiler = false;

    bool operator==(const EditorWindowVisibilitySettings&) const = default;
};

namespace EditorUISettings {

const EditorWindowVisibilitySettings& LoadWindowVisibilitySettings();
void ShowWindowMenuItems(EditorWindowVisibilitySettings& settings);
void StoreWindowVisibilitySettings(const EditorWindowVisibilitySettings& settings);

} // namespace EditorUISettings

} // namespace Moer
