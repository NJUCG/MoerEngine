#pragma once

#include "RasterTextures.h"

#include <array>

namespace Moer::Render::Raster {

// Selected once for a frame. The final pair has stable physical identities for
// temporal sampling and CUDA imports; write_index advances only on acceptance.
struct AoFrameResources {
    std::array<RasterTexture, 2>     final_ao;
    std::array<RasterTexture, 2>     geometry;
    RasterTexture                    noisy_ao;
    RasterTexture                    camera_motion;
    RasterTexture                    indirect;
    uint32                           write_index{};
    bool                             half_resolution{};
    bool                             denoise{};
    bool                             has_previous_output{};
    bool                             has_denoised_history{};

    const RasterTexture& Output() const {
        return final_ao[write_index];
    }
    const RasterTexture& PreviousOutput() const {
        return final_ao[write_index ^ 1u];
    }
    const RasterTexture& EvaluationOutput() const {
        return denoise ? noisy_ao : Output();
    }
    const RasterTexture& CurrentGeometry() const {
        return geometry[write_index];
    }
    const RasterTexture& PreviousGeometry() const {
        return geometry[write_index ^ 1u];
    }
};

} // namespace Moer::Render::Raster
