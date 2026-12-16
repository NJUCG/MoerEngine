# MoerEngine — Project Guidelines

## Analysis, Design & Optimization Principles

Start from real constraints and derive the necessary mechanisms. Distinguish complexity imposed by hardware, API contracts, concurrency and resource lifetimes from complexity introduced by our own design choices.

- Establish the logical model first: who owns each resource, who uses it, which dependencies matter, when use ends, and who permits reuse or destruction.
- Give each state, object, abstraction and synchronization mechanism a concrete responsibility. "Convenient to manage", "safer" or "UE does it this way" is not sufficient justification; identify the actual condition it guarantees.
- Before adding machinery to handle a complication, reconsider the design choice that created it. Question whether duplicated state, copying, rebuilding or a separate lifecycle is necessary at all.
- Prefer fewer independent states and clearer ownership. Reuse existing submission, pooling and completion mechanisms where their guarantees fit; judge simplification by the logical model, not just line count.
- When removing a mechanism, explicitly answer: **Who now guarantees the condition it used to guarantee?** Distinguish reuse of an existing guarantee, transfer to a coarser boundary, and an accidentally lost guarantee. Explain the cost of moving responsibility; preserve required correctness and synchronization.
- Keep request outcomes, accepted work, execution completion and resource reclamation conditions distinct whenever their meanings differ.
- Explain analysis and design documents through the evolution of the model: original coupling, reason for change, new responsibility boundaries and tradeoffs. Keep commit chronology, runtime logs and detailed validation procedures out of that narrative unless requested.

## Build & Run

```
just b              # Build (Debug, 30 threads, Ninja + Clang)
just r              # Run MoerEditor
just br             # Build + Run
just gbr            # Generate + Build + Run (full rebuild)
just b Release      # Release build
just clean          # Remove build/ and target/
```

- CMake generator: **Ninja**, compiler: **Clang** (C++20)
- Shader compiler: **DXC** with `-O3 -spirv -fspv-target-env=vulkan1.3 -fvk-use-dx-layout -all-resources-bound`, target `ps_6_0` / `cs_6_0`
- Shaders are compiled at runtime, cached in `asset/shader_cache/{platform}.sdc`
- Output: `target/bin/{Config}/MoerEditor.exe`
- When an agent is debugging, it should validate the result immediately after making the change. Run `just b` first; if `just` is unavailable, use the equivalent build command such as `cmake --build build`.
- If the build succeeds and the change affects runtime behavior, run `just r` next; if `just` is unavailable, launch `target/bin/{Config}/MoerEditor.exe` directly.
- Before building or running, check the root `MoerEngine.toml`. This file is copied to the executable directory on every build and controls the default scene path and the default renderer.
- Set `default_render_method = "Raster"` when working on the raster pipeline, and set `default_render_method = "Raytracing"` when working on the ray tracing pipeline.
- After starting the editor with `just r`, allow up to one minute for the engine to finish loading so startup errors, validation errors, and obvious runtime regressions have time to surface.

## Design and Explanation Principles

- 从少数真实约束推导设计。解释机制时先说明约束来源，区分 API/硬件的强制要求、业务与并发/生命周期要求，以及当前实现自行选择的组织方式或性能优化。
- 始终追问：我们是在解决原本存在的问题，还是在解决上一个抽象引入的问题？不能用“现有类需要这个字段/接口”证明该抽象本身必要；应说明删去机制后，哪个实际场景会违反哪条约束。
- 每个状态应有明确含义、所有者和有效期；每个机制应有具体责任。新增状态、缓存、包装层或同步机制前，检查能否从已有信息推导、复用现有机制，或在更粗的生命周期边界统一管理。
- 整理复杂度时明确区分三种情况：归入已有机制；转移到更粗且安全的生命周期边界；补齐此前遗漏的真实约束。不要预设所有复杂度都能删除，也不要仅靠新增抽象掩盖问题。
- 回答按“真实约束 → 最简可行模型 → 当前设计选择及代价 → 可简化之处”展开。命名与函数抽取应让这些关系更清楚；成熟引擎的做法只能作为参考，不能代替必要性论证。
- 详细判断方法见 [从真实约束推导设计](docs/DEVELOPMENT.md#从真实约束推导设计)。

## Architecture Overview

```
source/
  editor/                        # ImGui editor app
    main.cpp, Editor.cpp/h       # Entry point, editor lifecycle
    EditorUI.cpp/h               # Main UI layout
    raster_ui/                   #   Raster pipeline UI controls (RasterUI.cpp/h)
    raytracing_ui/               #   RT pipeline UI controls
  runtime/
    core/                        # Math, containers, platform, logging, task graph
      include/math/              #   Vector, Matrix (Base.h, Matrix.h)
      include/misc/              #   Types.h (fixed-width integers), Traits.h (C++ ↔ HLSL types)
    Engine.cpp/h                 # Engine init/loop
    render/
      renderer/
        Renderer.cpp/h           # Top-level renderer (selects raster or RT)
        raster/                  # ★ RASTER PIPELINE (most frequently modified)
          RasterRenderer.cpp/h   #   Frame loop: calls each pass in order
          RasterResource.h       #   Per-frame resources (textures, buffers, CSM data)
          RasterTextures.h       #   GBuffer / RT texture definitions
          RasterConfig.h         #   UI-driven config struct (shadow, AO, AA settings)
          RasterFrameStatus.h    #   Output statistics returned to the editor
          DirectionalShadowMaskPass.cpp/h  # Shadow Mask pass
          ShadowDepthPass.cpp/h  #   CSM depth rendering (cascade setup, frustum split)
          LightingPass.h         #   Deferred lighting pass
          GeometryPass.h         #   Geometry / GBuffer pass
          AoPass.h               #   SSAO / RTAO / SSDO
          AoFrameResources.h     #   One frame's AO targets and accepted-history selection
          AaPass.h               #   SMAA / FXAA
          SkyboxPass.cpp/h       #   Skybox rendering
          TonemappingPass.cpp/h  #   Transient histogram and persistent exposure
        raytracing/              # RT pipeline (ReSTIR DI, path tracing)
        common/ui/               # ImGui renderer integration
      rhi/                       # ★ RHI ABSTRACTION LAYER
        RHI.h, RHIResource.h     #   Core types (BufferRef, TextureRef, EBufferUsageFlags)
        RHICommon.h              #   Enums (EBufferUsageFlags, EPixelFormat, etc.)
        RHICommand.h             #   Command list / draw dispatching
        executor/                #   Submission admission, ordered work queue and backend dispatch
          RHIExecutor.cpp/h      #     Public entry points, batch publication and lifecycle
          testing/               #     Executor test hooks, separate from the public API
        backends/                #   Graphics API implementations
          vulkan/                  #   Vulkan backend
            VulkanDevice.cpp/h     #     Device setup, capabilities and resource entry points
            VulkanDeviceInitialization.cpp/h # Native feature queries and device creation with local chains
            VulkanPipelineCreation.cpp # Shader reflection, native pipeline construction
            VulkanQueue.cpp/h      #     Queue reservation, native submission and completion handoff
            VulkanCommandRecorder.cpp/h # Recording workspaces and reusable Context pools
            VulkanCommandRecording.cpp # RHI command replay into Vulkan command buffers
            VulkanCopyCommandRecording.cpp # Copy command validation and recording
            VulkanSubmission.h     #     Owning packets shared by recording, submission and completion
            VulkanQueueCompletion.cpp # GPU completion, callbacks and resource retirement
            VulkanQueuePresentation.cpp # Present source contracts and swapchain presentation
            VulkanQueueInternal.cpp/h # Shared queue dependency and failure publication helpers
            VulkanNativeQueue.cpp  #     Native queue submits, waits/signals and labels
            VulkanCopyQueue.cpp    #     Copy queue submission and completion
            VulkanCommandProfiler.cpp/h # GPU timestamps and CPU recording profiles
            VulkanRHIResource.cpp/h #    Buffer/Texture ownership and view caches
            VulkanEnumTranslator.cpp/h # RHI-to-Vulkan enum and pixel-format mapping
            VulkanPipeline.cpp/h   #     Pipeline layout and binding metadata
            VulkanBindlessArray.cpp/h #   Bindless updates and slot retirement
            VulkanRaytracingResource.cpp/h # BLAS/TLAS resources and scene updates
            VulkanTimeline.cpp/h   #     GPU semaphore and host completion state
            VulkanDescriptor.cpp/h #    Descriptor byte cache and GPU descriptor storage
          metal/                   #   Metal backend
          d3d12/                   #   D3D12 backend (partial)
      shader/
        ShaderPipeline.h         # ★ Pipeline class macros (DEFINE_SHADER_CONSTANT, etc.)
        ShaderCompiler.h          #   Shader compiler entry points
        DXC/DirectXShaderCompiler.cpp # DXC invocation, SPIR-V generation
        ShaderManager.cpp        #   PSO caching, hot-reload
      shaderheaders/shared/      # ★ C++/HLSL SHARED HEADERS (dual-language via #ifdef __cplusplus)
        raster/
          ShaderParameters.h     #   Raster shared params entry (includes sub-headers)
          SharedEnum.h           #   Shared enums (EShadowMapMode, ERtaoSampleMode, etc.)
          lighting_pass/ShaderParameters.h  # ★ LightingData, pass param structs
      scene/                     # Scene graph, GPU scene, camera, lights
        GpuScene.cpp/h           #   GPU-side scene buffers (instances, materials, lights)
      resources/                 # Vertex factories, mesh resources
```

```
shaders/                                # HLSL shader sources (see shaders/README.md)
  core/
    common/
      Bindless.hlsl                     # Bindless heap and resource access
      Common.hlsl                       # Shared utilities (packing, etc.)
    math/ScreenSpace.hlsli              # WorldPosFromDepth
  materials/
    Brdf.hlsli                          # PBR BRDF (GGX, multi-scatter)
    Material.hlsli                      # Material fetching
    RayHit.hlsli                        # Ray hit attributes and materials for GBuffer and ReSTIR DI
  pipelines/
    raster/
      culling/                          # Cull and Hi-Z
      geometry/                         # GBuffer and shadow depth variants
      lighting/
        DirectLighting.hlsli            # Light accumulation
        RasterLightingPass.frag.hlsl    # Deferred lighting entry point
      shadows/                          # ShadowMask.frag.hlsl, CSM, PCF, PCSS
      environment/                      # Skybox, prefilter, environment lighting
      reflections/                      # SSR and shared SsrTrace.hlsli
      ao/                               # SSAO, RTAO, SSDO, history, denoise, composite
      gizmos/                           # Camera and cascades
    raytracing/
      gbuffer/                          # Ray queries and GBuffer processing
      lighting/                         # Light and environment preparation
      restir_di/                        # Presampling, reservoirs, resampling, shading
      output/                           # Composition and visualization
      basic/                            # Standalone ray stage examples
    postprocess/
      aa/                               # SMAA, FXAA, TAA
      bloom/                            # Prefilter, downsample, upsample, apply
      filters/                          # Bilateral filter, upsample and scalar copy
      tonemapping/                      # Separate raster/ and raytracing/ bindings
```

## Key Patterns

### Fixed-Width Integer Types
- Engine-owned C++ uses `uint8` / `uint16` / `uint32` / `uint64` and `int8` / `int16` / `int32` / `int64` from `misc/Types.h`; qualify them with `Moer::` outside the namespace. Use `std::atomic<uint32>` and corresponding fixed-width aliases for atomic integers.
- Preserve semantic types such as `size_t`, `uintptr_t`, and `VkDeviceSize`, third-party/generated code, and CUDA interop type contracts.
- HLSL and shared C++/HLSL headers retain `uint`; `misc/Traits.h` provides the C++ compatibility alias. New C++-only code uses `uint32`.

### Bindless Architecture
All resources go through a unified bindless heap. Shaders declare `BINDLESS_BINDINGS(BufferSpace, TextureSpace, SamplerSpace, AccelSpace)` and access resources by uint handles via `ArrayBuffer(handle).Load<T>()` and `TextureHandle(handle).Sample2D<T>()`.

### Shared C++/HLSL Headers
Files in `shaderheaders/shared/` use `#ifdef __cplusplus` guards:
- C++ side: `namespace Moer::Render`, types from `Traits.h` (`float3` = `Vector3f`, `float4x4` = `Matrix4x4f`)
- HLSL side: `namespace Moer`, native HLSL types
- Both sides see the same struct layout. **Alignment must be manually kept in sync** (see pitfalls below).

### Vulkan Header Contract
- Vulkan RHI code gets Vulkan declarations through `rhi/backends/vulkan/VulkanCommon.h`; do not include `<volk.h>`, `<vulkan/vulkan_core.h>`, or platform Vulkan headers directly in the Render module.
- Targets that expose or consume Vulkan types must link `Moer::VulkanHeaders`. It propagates `VK_NO_PROTOTYPES`, the active Vulkan platform macro, the required include paths, and the Volk dependency.
- Keep Vulkan macro definitions in CMake. `VulkanCommon.h` checks the build contract and includes Volk; it does not supply fallback definitions or query policy types.
- `source/profile/VkLayer.cpp` is a standalone Vulkan layer and is the intentional exception to the Render-module rule.
- After changing the Vulkan include contract, build `TestVulkanHeaderContract` and run the `VulkanHeaderContract` CTest.

### Pipeline Definition (C++ side)
```cpp
class MyPipeline : public RasterPipeline {
    DEFINE_RASTER_PIPELINE_CLASS(MyPipeline);
    DEFINE_SHADER_BUFFER(lighting_data);             // [[vk::binding(N, S)]] ConstantBuffer / StructuredBuffer
    DEFINE_SHADER_CONSTANT(MyParam, param);          // [[vk::push_constant]]
    DEFINE_SHADER_BINDLESS_ARRAY(bdls);              // Bindless heap
    DEFINE_SHADER_ARGS(lighting_data, bdls, param);  // Arg order must match Gfx() call order
};
```
Pass code calls `cmd_list.Gfx(pipeline, bufferRef, bdls, paramStruct)` — argument order matches `DEFINE_SHADER_ARGS`.

### Pass Lifecycle
`RasterRenderer::RenderFrame()` declares each pass through `AddToGraph()`. Setup prepares immutable recording parameters; RDG owns resource accesses and command order. Scene updates and frame time are explicit inputs. `RasterContext` retains persistent resources. AO/AA history advances only after native submission acceptance; resource reclamation waits for GPU completion. See [渲染帧的数据与资源边界](docs/RENDERER_FRAME_OWNERSHIP.md).

## Shadow System Details

- CSM: up to `MAX_CSM_CASCADES` (currently 4) cascades, 4096² shadow maps
- PCSS: 16 blocker + 16 PCF samples, `[unroll]` loops, Poisson disk sampling
- Shadow mask is a separate full-screen pass (`DirectionalShadowMaskPass`) writing to a single-channel texture, read later by `RasterLightingPass`
- `LightingData` is bound as a **UBO (ConstantBuffer)** to the shadow mask shader for hardware-assisted scalarization (fields only enter registers when accessed, not all at once)

## Pitfalls & Lessons Learned

### Register Pressure from Large Struct Loads
**Problem:** `ByteAddressBuffer.Load<LargeStruct>()` loads the ENTIRE struct into vector registers (vgpr) at once. With `LightingData` (~600 bytes), this consumed ~150 live registers, causing 98% register-limited stalls.
**Root cause:** Dynamic array indexing (e.g., `world2shadow_clip[cascade_index]`) forces the compiler to keep all array elements alive simultaneously.
**Solution:** Use `ConstantBuffer<T>` (UBO) instead of `ByteAddressBuffer` for uniform data. The GPU has a dedicated **constant cache** (separate from registers) — fields are fetched via scalar loads (`s_buffer_load`) and shared across all lanes without per-lane register cost.

### cbuffer / std140 Array Padding
**Problem:** In `ConstantBuffer` (std140 layout), each element of a scalar array (e.g., `float[4]`, `uint[4]`) is padded to 16 bytes. A C++ struct with `float cascade_split_ratios[4]` = 16B but GPU sees 64B.
**Solution:** Use vector types instead: `float4 cascade_split_ratios`, `uint4 cascade_shadow_map`. HLSL supports `float4[i]` indexing, so shader code doesn't change.

### Shadow-Specific Optimizations (Applied)
- Sky pixel early-out: `if (depth < 1e-6) return 1.0` (reverse-Z, sky = 0)
- Full-blocker early-out in PCSS: skip PCF if all 16 blocker samples are shadow
- Cascade blend early-out: only sample next cascade when `blend_ratio > 0`
- Redundant texture sample removal in `get_single_shadow()`
- `tan(acos(x))` → `sqrt(1-x²)/x` in slope-scaled bias

### `[unroll]` vs `[loop]` with Static Arrays
Do NOT convert `[unroll]` to `[loop]` when the loop body indexes a `static const` array (e.g., Poisson disk). With `[loop]`, the array must be dynamically indexed, which pushes it into registers or local memory — registers **increase** instead of decrease.

### Depth Format
D32_FLOAT is sufficient (no need for D32_FLOAT_S8_UINT); stencil is unused by the shadow system. Saves VRAM and bandwidth.

### Push Constants Size Limit
Vulkan push constants are limited to 128 bytes on most hardware. Keep pass param structs small — remove fields that can be loaded from buffers instead.

## C++ Type Reference
| HLSL Type | C++ Type | Size | Align |
|-----------|----------|------|-------|
| `float3`  | `Vector3f` (12B, union of 3 floats) | 12 | 4 |
| `float4`  | `Vector4f` (16B) | 16 | 4 |
| `float4x4`| `Matrix4x4f` (64B, union of 4×Vector4f) | 64 | 4 |
| `uint`    | `uint32` | 4 | 4 |
| `uint4`   | `Vector4ui` | 16 | 4 |

Note: C++ side has **no implicit padding** (all 4-byte aligned). But **HLSL ConstantBuffer (std140) adds padding** to arrays of scalars — always use vector types for arrays in shared structs.
