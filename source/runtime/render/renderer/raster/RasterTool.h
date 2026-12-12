// 提供 Raster 共用绘制数据、profiling 标签和限频日志。
#pragma once

#include "RasterCompileTimeConstants.h"
#include "RenderAPI.h"
#include "misc/STL.h"
#include "misc/Types.h"
#include "rhi/RHICommandDrawData.h"

#include <source_location>
#include <string_view>

namespace Moer::Render::Raster {

class RENDER_API RasterTool {
public:
    static Array<SingleDrawParam> GetFullScreenDrawDatas();

    static std::string_view GetShadowDepthPassProfileScopeName();

    static std::string_view GetGeometryPassProfileScopeName();

    static std::string_view GetGeometryCullingProfileScopeName();

    static std::string_view GetGeometryDrawProfileScopeName();

    static std::string_view GetCsmShadowCascadeMarkerName(uint32 cascade_index);

    static std::string_view GetCsmShadowCullingProfileScopeName(uint32 cascade_index);

    static std::string_view GetCsmShadowDrawProfileScopeName(uint32 cascade_index);

    static std::string_view GetPointShadowFaceMarkerName(uint32 face);

    static std::string_view GetPointShadowCullingProfileScopeName(uint32 face);

    static std::string_view GetPointShadowDrawProfileScopeName(uint32 face);

    [[nodiscard]] static bool ShouldLogDebugEverySeconds(
        double                seconds,
        std::source_location  location = std::source_location::current()
    );
};

} // namespace Moer::Render::Raster
