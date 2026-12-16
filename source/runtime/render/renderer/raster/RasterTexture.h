#pragma once

#include "rhi/RHIResource.h"
#include <algorithm>

namespace Moer::Render::Raster {

struct RasterTexture {
    TextureRef tex;

    uint2 GetSize(uint32 mip = 0) const {
        const auto extent = tex->GetExtent();
        return uint2(std::max(1u, extent.x >> mip), std::max(1u, extent.y >> mip));
    }

    Rect2D GetRect2D(uint32 mip = 0) const {
        const auto size = GetSize(mip);
        return Rect2D(0, 0, size.x, size.y);
    }
};

} // namespace Moer::Render::Raster
