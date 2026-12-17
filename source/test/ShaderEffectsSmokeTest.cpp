#include "Engine.h"

#include <array>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string_view>

using namespace Moer;
using namespace Moer::Render;

// Exercise the render graph across AO history changes, AA modes and filter inputs.
// Numerical shader regression probes are separate; this checks integration/lifetime.
int main(int argc, const char** argv) {
    struct Phase {
        const char* name;
        EAoMode     ao;
        bool        half_resolution;
        bool        denoise;
        float       indirect_intensity;
        uint32      ssr_samples;
        EAaMode     aa = EAaMode::SMAA_1X;
        EDenoiserMode filter = EDenoiserMode::NONE;
        EShadowMapMode shadows = EShadowMapMode::CSM;
        EShadingMode view = EShadingMode::DEFAULT_PBR;
        bool ssr = true;
    };
    constexpr std::array phases{
        Phase{"rtao_full", EAoMode::RTAO, false, true, 1.f, 32},
        Phase{"rtao_half", EAoMode::RTAO, true, true, 1.f, 32},
        Phase{"rtao_history_disabled", EAoMode::RTAO, true, false, 1.f, 32},
        Phase{"rtao_history_reenabled", EAoMode::RTAO, true, true, 1.f, 32},
        Phase{"ssdo_full_indirect_off", EAoMode::SSDO, false, true, 0.f, 32, EAaMode::FXAA_SIMPLIFIED},
        Phase{"ssdo_full_indirect_on", EAoMode::SSDO, false, true, 2.f, 32, EAaMode::FXAA_QUALITY},
        Phase{"ssdo_half", EAoMode::SSDO, true, true, 2.f, 32, EAaMode::SMAA_T2X},
        Phase{"ssdo_ao_only", EAoMode::SSDO_AO_ONLY, true, true, 2.f, 32},
        Phase{"ssao", EAoMode::SSAO, true, true, 1.f, 32, EAaMode::NONE, EDenoiserMode::BILATERAL_FILTER},
        Phase{"rtao_after_mode_switch", EAoMode::RTAO, true, true, 1.f, 32},
        Phase{"ssr_budget_exhausted", EAoMode::RTAO, false, true, 1.f, 1},
        Phase{"point_cube", EAoMode::NONE, false, false, 0.f, 16, EAaMode::NONE, EDenoiserMode::NONE,
              EShadowMapMode::POINT_CUBE},
        Phase{"no_shadow_diffuse", EAoMode::SSAO, true, false, 0.f, 16, EAaMode::NONE, EDenoiserMode::NONE,
              EShadowMapMode::NONE, EShadingMode::DIRECT_DIFFUSE},
        Phase{"environment_diffuse", EAoMode::RTAO, true, true, 0.f, 16, EAaMode::NONE, EDenoiserMode::NONE,
              EShadowMapMode::CSM, EShadingMode::INDIRECT_DIFFUSE},
        Phase{"environment_specular", EAoMode::NONE, false, false, 0.f, 16, EAaMode::NONE, EDenoiserMode::NONE,
              EShadowMapMode::CSM, EShadingMode::INDIRECT_SPECULAR},
        Phase{"direct_specular", EAoMode::RTAO, true, true, 0.f, 16, EAaMode::NONE, EDenoiserMode::NONE,
              EShadowMapMode::CSM, EShadingMode::DIRECT_SPECULAR},
        Phase{"emissive", EAoMode::SSDO, false, false, 1.f, 16, EAaMode::NONE, EDenoiserMode::NONE,
              EShadowMapMode::NONE, EShadingMode::EMISSIVE},
        Phase{"ssdo_bounce_view", EAoMode::SSDO, false, false, 1.f, 16, EAaMode::NONE, EDenoiserMode::NONE,
              EShadowMapMode::CSM, EShadingMode::INDIRECT_DIFFUSE},
        Phase{"pbr_without_ssr", EAoMode::NONE, false, false, 0.f, 16, EAaMode::NONE, EDenoiserMode::NONE,
              EShadowMapMode::CSM, EShadingMode::DEFAULT_PBR, false},
    };
    constexpr uint32 frames_per_phase = 24;
    Engine engine;
    try {
        engine.Init(argc, argv, false);
        auto config = engine.GetEditorConfig();
        config->selected_render_method = ERenderMethod::Raster;
        config->active_viewport_mode = EEditorViewportMode::Game;
        auto& raster = config->raster_config;
        // Exercise one C++ buffer bound through four different stage sets on supported devices.
        raster.tessellated_surface_enabled = true;
        raster.shadow_pcss_enabled = true;
        raster.tonemapping_ae.enabled = true;
        // Opt in when TensorRT models and CUDA are available. The same mode
        // transitions then also exercise stable AO imports and missing history.
        if (const char* cuda_smoke = std::getenv("MOER_SHADER_SMOKE_CUDA");
            cuda_smoke && std::string_view(cuda_smoke) == "1") {
#if WITH_CUDA
            raster.ai_is_cuda_enabled = true;
            std::cout << "[ShaderEffectsSmoke] CUDA inference enabled" << std::endl;
#else
            throw std::runtime_error("CUDA smoke requested without CUDA support");
#endif
        }
        uint32 ready_frames = 0;
        engine.Run(EngineHooks{.on_tick_test = [&](Scene& scene) {
            if (!scene.IsReady()) {
                return;
            }
            const size_t phase_index = ready_frames / frames_per_phase;
            if (phase_index == phases.size()) {
                engine.RequestExit();
                return;
            }
            const auto& phase = phases[phase_index];
            if (ready_frames % frames_per_phase == 0) {
                raster.ssr_is_ssr_enabled = phase.ssr;
                raster.shadow_map_mode = phase.shadows;
                raster.shading_mode = phase.view;
                raster.ao_mode = phase.ao;
                raster.aa_mode = phase.aa;
                raster.denoiser_mode = phase.filter;
                raster.ao_half_resolution = phase.half_resolution;
                raster.rtao_denoiser_enable = phase.denoise;
                raster.ssdo_indirect_intensity = phase.indirect_intensity;
                raster.ssr_sample_count = phase.ssr_samples;
                std::cout << "[ShaderEffectsSmoke] " << phase.name << std::endl;
            }
            ++ready_frames;
        }, .on_capture_window_input = [&] {
            // Use the normal frame-input path; no native input injection is needed.
            WindowInputFrameSnapshot input{};
            input.delta_time = 1.f / 60.f;
            input.cursor_hidden = true;
            if (ready_frames % frames_per_phase >= frames_per_phase / 2) {
                input.camera_right = (ready_frames / frames_per_phase) % 2 == 0;
                input.camera_left = !input.camera_right;
            }
            return input;
        }});
        if (ready_frames != phases.size() * frames_per_phase) {
            throw std::runtime_error("Shader effect phases did not complete");
        }
        engine.ShutDown();
        std::cout << "[TESTCASE][PASS] ShaderEffectsSmoke completed all phases\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "[TESTCASE][FAIL] " << error.what() << '\n';
        engine.ShutDown();
        return 1;
    }
}
