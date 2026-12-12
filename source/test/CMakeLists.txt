set(moer_test_folder "test")

# Keep target and CTest names stable for external build scripts and test filters.
function(moer_add_contract target test_name source)
    add_executable(${target} "${source}")
    target_link_libraries(${target} PRIVATE ${ARGN})
    set_target_properties(${target} PROPERTIES FOLDER ${moer_test_folder})
    add_test(NAME ${test_name} COMMAND $<TARGET_FILE:${target}>)
endfunction()

# Explicit integration test: requires a Vulkan device and runtime shader compilation.
if (NOT APPLE)
    add_executable(TestGaussianRasterGpu GaussianRasterGpuTest.cpp
        "${moer_source_dir}/runtime/render/scene/camera/Camera.cpp")
    target_link_libraries(TestGaussianRasterGpu PRIVATE Moer::Render)
    set_target_properties(TestGaussianRasterGpu PROPERTIES FOLDER "${moer_test_folder}")
endif()

add_executable(TestGaussianSceneData GaussianSceneDataTest.cpp)
add_executable(TestGaussianEditorUi GaussianEditorUiTest.cpp "${moer_source_dir}/editor/inspector_ui/InspectorUI.cpp")
target_include_directories(TestGaussianEditorUi PRIVATE "${moer_source_dir}/editor")
target_link_libraries(TestGaussianEditorUi PRIVATE Moer::Render)
set_target_properties(TestGaussianEditorUi PROPERTIES FOLDER "${moer_test_folder}")
add_test(NAME GaussianEditorUiContract COMMAND $<TARGET_FILE:TestGaussianEditorUi>)
set_tests_properties(GaussianEditorUiContract PROPERTIES TIMEOUT 60 WORKING_DIRECTORY "$<TARGET_FILE_DIR:TestGaussianEditorUi>")
target_link_libraries(TestGaussianSceneData PRIVATE Moer::Render)
set_target_properties(TestGaussianSceneData PROPERTIES FOLDER "${moer_test_folder}")
add_test(NAME GaussianSceneDataContract COMMAND $<TARGET_FILE:TestGaussianSceneData>)
set_tests_properties(GaussianSceneDataContract PROPERTIES TIMEOUT 60 WORKING_DIRECTORY "$<TARGET_FILE_DIR:TestGaussianSceneData>")

option(MOER_D3D12_GPU_TESTS "Register D3D12 hardware integration tests in CTest" OFF)
if(WIN32)
    add_executable(TestD3D12Backend "D3D12BackendTest.cpp")
    target_link_libraries(TestD3D12Backend PRIVATE Moer::Render)
    target_compile_definitions(TestD3D12Backend PRIVATE MOER_TEST_WORKSPACE="${BINARY_ROOT_DIR}/bin/$<CONFIG>")
    set_target_properties(TestD3D12Backend PROPERTIES FOLDER ${moer_test_folder})
    if(MOER_D3D12_GPU_TESTS)
        add_test(NAME D3D12BackendContract COMMAND $<TARGET_FILE:TestD3D12Backend>)
        set_tests_properties(D3D12BackendContract PROPERTIES WORKING_DIRECTORY "${BINARY_ROOT_DIR}/bin/$<CONFIG>" TIMEOUT 120 LABELS "gpu;d3d12")
    endif()
endif()

add_subdirectory(math)
add_subdirectory(remote)
add_subdirectory(scripting)

moer_add_contract(TestHashValue HashValueContract HashValueTest.cpp Moer::Core)
set_tests_properties(HashValueContract PROPERTIES TIMEOUT 60)

moer_add_contract(TestCVarCommandCore CVarCommandCoreContract CVarCommandCoreTest.cpp Moer::Core)
set_tests_properties(CVarCommandCoreContract PROPERTIES TIMEOUT 60)

moer_add_contract(TestConsoleLogCore ConsoleLogCoreContract ConsoleLogCoreTest.cpp Moer::Core)
set_tests_properties(ConsoleLogCoreContract PROPERTIES TIMEOUT 60)

set(test_target TestConsoleSessionModel)
add_executable(
    ${test_target}
    "ConsoleSessionModelTest.cpp"
    "${moer_source_dir}/editor/console/ConsoleSessionModel.cpp"
)
target_include_directories(
    ${test_target}
    PRIVATE "${moer_source_dir}/editor"
)
target_link_libraries(${test_target}
    PRIVATE Moer::Runtime
)
set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
add_test(NAME ConsoleSessionModelContract COMMAND $<TARGET_FILE:${test_target}>)
set_tests_properties(ConsoleSessionModelContract PROPERTIES TIMEOUT 60)

moer_add_contract(TestEngineConsoleControl EngineConsoleControlContract EngineConsoleControlTest.cpp Moer::Runtime)
set_tests_properties(EngineConsoleControlContract PROPERTIES TIMEOUT 60)

set(test_target TestEditorUISettings)
add_executable(
    ${test_target}
    "EditorUISettingsTest.cpp"
    "${moer_source_dir}/editor/EditorUISettings.cpp"
)
target_include_directories(
    ${test_target}
    PRIVATE "${moer_source_dir}/editor"
)
target_link_libraries(${test_target}
    PRIVATE ImGui::imgui
)
set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
add_test(NAME EditorUISettingsContract COMMAND $<TARGET_FILE:${test_target}>)
set_tests_properties(EditorUISettingsContract PROPERTIES TIMEOUT 60)

set(test_target TestFatalDiagnostics)
add_executable(${test_target} "FatalDiagnosticsTest.cpp")
target_include_directories(${test_target}
    PRIVATE
        "${moer_source_dir}/runtime/core/source/profile"
        "${moer_source_dir}/runtime/core/source/platform/Windows"
)
target_link_libraries(${test_target}
    PRIVATE Moer::Core
)
if(WIN32)
    target_link_libraries(${test_target} PRIVATE dbghelp)
endif()
set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
add_test(NAME FatalDiagnosticsContract COMMAND $<TARGET_FILE:${test_target}>)
set_tests_properties(FatalDiagnosticsContract PROPERTIES TIMEOUT 60)

set(test_target TestProfileDumpCore)
add_executable(${test_target} "ProfileDumpCoreTest.cpp")
target_include_directories(${test_target}
    PRIVATE "${moer_source_dir}/runtime/core/source/profile"
)
target_link_libraries(${test_target}
    PRIVATE Moer::Core
)
set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
add_test(NAME ProfileDumpCoreContract COMMAND $<TARGET_FILE:${test_target}>)
set_tests_properties(ProfileDumpCoreContract PROPERTIES TIMEOUT 60)

moer_add_contract(TestProfileDumpConsumer ProfileDumpConsumerContract ProfileDumpConsumerTest.cpp Moer::ProfileConsumer)
set_tests_properties(ProfileDumpConsumerContract PROPERTIES TIMEOUT 120)

set(test_target TestProfileSummaryCli)
add_executable(${test_target} "ProfileSummaryCliTest.cpp")
target_link_libraries(${test_target}
    PRIVATE
        Moer::ProfileConsumer
        Moer::Core
        nlohmann_json::nlohmann_json
)
add_dependencies(${test_target} MoerProfileSummary)
set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
add_test(
    NAME ProfileSummaryCliContract
    COMMAND $<TARGET_FILE:${test_target}> $<TARGET_FILE:MoerProfileSummary>
)
set_tests_properties(ProfileSummaryCliContract PROPERTIES TIMEOUT 120)

moer_add_contract(TestProfileTimelineIndex ProfileTimelineIndexContract ProfileTimelineIndexTest.cpp Moer::ProfileConsumer Moer::Core)
set_tests_properties(ProfileTimelineIndexContract PROPERTIES TIMEOUT 60)

moer_add_contract(TestProfileDocumentLoader ProfileDocumentLoaderContract ProfileDocumentLoaderTest.cpp Moer::ProfileConsumer Moer::Core)
set_tests_properties(ProfileDocumentLoaderContract PROPERTIES TIMEOUT 120)

set(test_target TestProfileViewerModel)
add_executable(
    ${test_target}
    "ProfileViewerModelTest.cpp"
    "${moer_source_dir}/editor/profile_viewer_ui/ProfileViewerModel.cpp"
)
target_include_directories(
    ${test_target}
    PRIVATE "${moer_source_dir}/editor"
)
target_link_libraries(${test_target}
    PRIVATE
        Moer::ProfileConsumer
        Moer::Core
)
set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
add_test(
    NAME ProfileViewerModelContract
    COMMAND $<TARGET_FILE:${test_target}>
)
set_tests_properties(ProfileViewerModelContract PROPERTIES TIMEOUT 60)

set(test_target TestProfileScopeProducer)
add_executable(${test_target} "ProfileScopeProducerTest.cpp")
target_include_directories(${test_target}
    PRIVATE "${moer_source_dir}/runtime/core/source/profile"
)
target_link_libraries(${test_target}
    PRIVATE Moer::Core
)
set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
add_test(NAME ProfileScopeProducerContract COMMAND $<TARGET_FILE:${test_target}>)
set_tests_properties(ProfileScopeProducerContract PROPERTIES TIMEOUT 60)

set(test_target TestEngineOnly)
add_executable(${test_target} "TestEngineOnly.cpp")
target_link_libraries(${test_target}
    PRIVATE Moer::Runtime
)
set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})

add_executable(TestShaderEffectsSmoke "ShaderEffectsSmokeTest.cpp")
target_link_libraries(TestShaderEffectsSmoke PRIVATE Moer::Runtime)
set_target_properties(TestShaderEffectsSmoke PROPERTIES FOLDER ${moer_test_folder})
# Opt in: requires a Vulkan ray-tracing GPU and the configured scene assets.
option(MOER_SHADER_GPU_TESTS "Register shader effect rendering smoke tests" OFF)
if(MOER_SHADER_GPU_TESTS)
    add_test(NAME ShaderEffectsSmoke COMMAND $<TARGET_FILE:TestShaderEffectsSmoke>)
    set_tests_properties(ShaderEffectsSmoke PROPERTIES
        WORKING_DIRECTORY "${BINARY_ROOT_DIR}/bin/$<CONFIG>" TIMEOUT 180 LABELS "gpu;shader")
endif()

moer_add_contract(TestShaderStageSupport ShaderStageSupportContract ShaderStageSupportTest.cpp Moer::Render)

set(test_target TestShaderConstants)
add_executable(${test_target} "ShaderConstantsTest.cpp" "${moer_source_dir}/runtime/render/renderer/raytracing/Configs.cpp")
target_link_libraries(${test_target} PRIVATE Moer::Render)
target_compile_definitions(${test_target} PRIVATE MOER_TEST_WORKSPACE="${BINARY_ROOT_DIR}/bin/$<CONFIG>")
set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
add_test(NAME ShaderConstantsContract COMMAND $<TARGET_FILE:${test_target}>)
set_tests_properties(ShaderConstantsContract PROPERTIES TIMEOUT 120)

set(test_target TestShaderParameterReflection)
add_executable(${test_target} "ShaderParameterReflectionTest.cpp")
target_link_libraries(${test_target} PRIVATE Moer::Render)
target_compile_definitions(${test_target} PRIVATE MOER_TEST_WORKSPACE="${BINARY_ROOT_DIR}/bin/$<CONFIG>")
set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
add_test(NAME ShaderParameterReflectionContract COMMAND $<TARGET_FILE:${test_target}>)
set_tests_properties(ShaderParameterReflectionContract PROPERTIES TIMEOUT 60)

moer_add_contract(TestRenderGraph RenderGraphContract RenderGraphTest.cpp Moer::Render)

# Manual CPU benchmark; timing and allocation diagnostics use separate compilations.
set(test_target TestRenderGraphCompilerBenchmark)
add_executable(${test_target} "RenderGraphCompilerBenchmark.cpp")
target_link_libraries(${test_target} PRIVATE Moer::Render)
if(MOER_RDG_DIAGNOSTICS)
    target_sources(${test_target} PRIVATE "diagnostics/RdgAllocationOverrides.cpp")
    target_link_libraries(${test_target} PRIVATE dbghelp)
    add_test(NAME RenderGraphDiagnosticsContract COMMAND $<TARGET_FILE:${test_target}> --diagnose selftest)
endif()
set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})

moer_add_contract(TestCountableRef CountableRefContract CountableRefTest.cpp Moer::Core)

moer_add_contract(TestRenderGraphParameterAccess RenderGraphParameterAccessContract RenderGraphParameterAccessTest.cpp Moer::Render)
set_tests_properties(RenderGraphParameterAccessContract PROPERTIES TIMEOUT 60)

moer_add_contract(TestRenderGraphAsyncSetup RenderGraphAsyncSetupContract RenderGraphAsyncSetupTest.cpp Moer::Render)
set_tests_properties(RenderGraphAsyncSetupContract PROPERTIES TIMEOUT 60)

moer_add_contract(TestRenderGraphLowering RenderGraphLoweringContract RenderGraphLoweringTest.cpp Moer::Render)

moer_add_contract(TestRenderGraphActiveLowering RenderGraphActiveLoweringContract RenderGraphActiveLoweringTest.cpp Moer::Render)

moer_add_contract(TestRenderGraphResourcePool RenderGraphResourcePoolContract RenderGraphResourcePoolTest.cpp Moer::Render)

moer_add_contract(TestSceneRenderExtent SceneRenderExtentContract SceneRenderExtentTest.cpp Moer::Render)

moer_add_contract(TestWindowSurfaceSource WindowSurfaceSourceContract WindowSurfaceSourceContractTest.cpp Moer::Render)
set_tests_properties(WindowSurfaceSourceContract PROPERTIES TIMEOUT 60)

moer_add_contract(TestWindowFrameSnapshot WindowFrameSnapshotContract WindowFrameSnapshotContractTest.cpp Moer::Render)
set_tests_properties(WindowFrameSnapshotContract PROPERTIES TIMEOUT 60)

moer_add_contract(TestWindowPlacementPersistence WindowPlacementPersistenceContract WindowPlacementPersistenceContractTest.cpp Moer::Render)
set_tests_properties(WindowPlacementPersistenceContract PROPERTIES TIMEOUT 60)

moer_add_contract(TestPresentationSurface PresentationSurfaceContract PresentationSurfaceContractTest.cpp Moer::Render)
set_tests_properties(PresentationSurfaceContract PROPERTIES TIMEOUT 60)

moer_add_contract(TestWindowInputSnapshot WindowInputSnapshotContract WindowInputSnapshotContractTest.cpp Moer::Render)
set_tests_properties(WindowInputSnapshotContract PROPERTIES TIMEOUT 60)

moer_add_contract(TestRHIResourceLifetime RHIResourceLifetimeContract RHIResourceLifetimeTest.cpp Moer::Render)
set_tests_properties(RHIResourceLifetimeContract PROPERTIES TIMEOUT 60)

# CPU-only explicit barrier payload and exact-range validation.
moer_add_contract(TestRHIExplicitBarrier RHIExplicitBarrierContract RHIExplicitBarrierTest.cpp Moer::Render Moer::VulkanHeaders)
set_tests_properties(RHIExplicitBarrierContract PROPERTIES TIMEOUT 60)

# CPU-only contract for Vulkan-style multiview masks and attachment layer
# coverage. The Vulkan integration test below owns the real GPU draw/readback.
moer_add_contract(TestRHIMultiviewContract RHIMultiviewContract RHIMultiviewContractTest.cpp Moer::Render)
set_tests_properties(RHIMultiviewContract PROPERTIES TIMEOUT 60)

moer_add_contract(TestRHICommandMarker RHICommandMarkerContract RHICommandMarkerTest.cpp Moer::Render)

moer_add_contract(TestPixelFormatContract PixelFormatContract PixelFormatContractTest.cpp Moer::Render)

moer_add_contract(TestVertexFormatContract VertexFormatContract VertexFormatContractTest.cpp Moer::Render Moer::VulkanHeaders)

moer_add_contract(TestRHIQuery RHIQueryContract RHIQueryContractTest.cpp Moer::Render)

# CPU-only contract for the bounded, Completion-fed GPU scope stream. It
# validates queue-domain hierarchy, ordered frame visibility, capacity
# recovery, rejection ownership, and move/close lifetime without a GPU.
set(test_target TestRHIGpuScope)
add_executable(${test_target} "RHIGpuScopeContractTest.cpp")
target_compile_definitions(moer_render
    PRIVATE MOER_RHI_GPU_SCOPE_TEST_HOOKS=1
)
target_compile_definitions(${test_target}
    PRIVATE MOER_RHI_GPU_SCOPE_TEST_HOOKS=1
)
target_link_libraries(${test_target}
    PRIVATE Moer::Render
)
set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
add_test(NAME RHIGpuScopeContract COMMAND $<TARGET_FILE:${test_target}>)
set_tests_properties(RHIGpuScopeContract PROPERTIES TIMEOUT 60)

set(test_target TestRenderProfileCapture)
add_executable(${test_target} "RenderProfileCaptureTest.cpp")
target_compile_definitions(moer_render
    PRIVATE MOER_RENDER_PROFILE_CAPTURE_TEST_HOOKS=1
)
target_compile_definitions(${test_target}
    PRIVATE MOER_RENDER_PROFILE_CAPTURE_TEST_HOOKS=1
)
target_include_directories(${test_target}
    PRIVATE "${moer_source_dir}/runtime/core/source/profile"
)
target_link_libraries(${test_target}
    PRIVATE Moer::Render
)
set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
add_test(NAME RenderProfileCaptureContract COMMAND $<TARGET_FILE:${test_target}>)
set_tests_properties(RenderProfileCaptureContract PROPERTIES TIMEOUT 60)

moer_add_contract(TestProfileCaptureController ProfileCaptureControllerContract ProfileCaptureControllerTest.cpp Moer::Runtime)
set_tests_properties(ProfileCaptureControllerContract PROPERTIES TIMEOUT 60)

set(test_target TestProfileCaptureControlModel)
add_executable(
    ${test_target}
    "ProfileCaptureControlModelTest.cpp"
    "${moer_source_dir}/editor/profile_capture_ui/ProfileCaptureControlModel.cpp"
)
target_include_directories(
    ${test_target}
    PRIVATE "${moer_source_dir}/editor"
)
target_link_libraries(${test_target}
    PRIVATE Moer::Runtime
)
set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
add_test(
    NAME ProfileCaptureControlModelContract
    COMMAND $<TARGET_FILE:${test_target}>
)
set_tests_properties(ProfileCaptureControlModelContract PROPERTIES TIMEOUT 60)

moer_add_contract(TestRHIGpuCompletion RHIGpuCompletionContract RHIGpuCompletionContractTest.cpp Moer::Render)
set_tests_properties(RHIGpuCompletionContract PROPERTIES TIMEOUT 60)

moer_add_contract(TestRHIReadback RHIReadbackContract RHIReadbackContractTest.cpp Moer::Render)
set_tests_properties(RHIReadbackContract PROPERTIES TIMEOUT 60)

moer_add_contract(TestExternalCpuJoin ExternalCpuJoinContract ExternalCpuJoinTest.cpp Moer::Render)

moer_add_contract(TestRHISubmissionTopology RHISubmissionTopologyContract RHISubmissionTopologyTest.cpp Moer::Render)

moer_add_contract(TestRHIExecutorWorkQueue RHIExecutorWorkQueueContract RHIExecutorWorkQueueTest.cpp Moer::Render)
set_tests_properties(
    RHIExecutorWorkQueueContract
    PROPERTIES TIMEOUT 60
)

# CPU-only ownership contract for the Executor -> Translate -> Submission ->
# Completion pipeline and the move-only queue lease crossing Translate/Submit.
moer_add_contract(TestRHIThreadOwnership RHIThreadOwnershipContract RHIThreadOwnershipTest.cpp Moer::Render)

# CPU-only contract for the bounded cross-batch submission policy. It verifies
# the configured window clamp and the correctness-critical Graphics/Compute
# native-queue alias fallback without requiring alias-capable Vulkan hardware.
moer_add_contract(TestRHISubmissionPipelinePolicy RHISubmissionPipelinePolicyContract RHISubmissionPipelinePolicyTest.cpp Moer::Render)

# Header-only submission worker fault-injection and completion ownership.
set(test_target TestVulkanSubmissionRequestDispatch)
add_executable(${test_target} "VulkanSubmissionRequestDispatchTest.cpp")
target_include_directories(${test_target} PRIVATE
    "${moer_source_dir}/runtime/render"
    "${moer_source_dir}/runtime/core/include"
)
set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
add_test(NAME VulkanSubmissionRequestDispatchContract COMMAND $<TARGET_FILE:${test_target}>)

# This CPU-only contract links a Vulkan-only implementation, which the Render
# target excludes on macOS.
if (NOT APPLE)
    # Dependency-wave contract for same-batch Vulkan translation.
    set(test_target TestVulkanTranslateWaveScheduler)
    add_executable(${test_target} "VulkanTranslateWaveSchedulerTest.cpp")
    target_link_libraries(${test_target} PRIVATE Moer::Render)
    set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
    add_test(NAME VulkanTranslateWaveSchedulerContract COMMAND $<TARGET_FILE:${test_target}>)
endif()

set(test_target TestVulkanFailure)
add_executable(${test_target} "VulkanFailureTest.cpp")
target_link_libraries(${test_target} PRIVATE Moer::VulkanHeaders Moer::Render)
target_compile_definitions(${test_target} PRIVATE NDEBUG)
set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
add_test(NAME VulkanFailureContract COMMAND $<TARGET_FILE:${test_target}>)

moer_add_contract(TestVulkanRaytracingInstance VulkanRaytracingInstanceContract VulkanRaytracingInstanceTest.cpp Moer::VulkanHeaders Moer::Render)

# Compile-time contract for the engine's Volk integration. The source
# intentionally includes vulkan_core.h before engine Vulkan headers to ensure
# VK_NO_PROTOTYPES propagates through the same lightweight header interface
# used by Moer::Render.
set(test_target TestVulkanHeaderContract)
add_executable(${test_target} "VulkanHeaderContractTest.cpp")
# Public Render headers contain inline code that references Render symbols.
# Keep the Vulkan header contract explicit and satisfy those link dependencies.
target_link_libraries(${test_target}
    PRIVATE Moer::VulkanHeaders Moer::Render
)
set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
add_test(NAME VulkanHeaderContract COMMAND $<TARGET_FILE:${test_target}>)

# The Metal fence bookkeeping can exercise the shared wait contract without a GPU.
if (APPLE)
    add_executable(TestMetalFenceContract "MetalFenceContractTest.mm")
    target_link_libraries(TestMetalFenceContract
        PRIVATE Moer::Render "-framework Metal" "-framework Foundation"
    )
    target_compile_options(TestMetalFenceContract PRIVATE -fobjc-arc)
    set_target_properties(TestMetalFenceContract PROPERTIES FOLDER ${moer_test_folder})
    add_test(NAME MetalFenceContract COMMAND $<TARGET_FILE:TestMetalFenceContract>)
    set_tests_properties(MetalFenceContract PROPERTIES TIMEOUT 10)
endif()

# CPU-only feature checks are built from the platform-independent implementation
# so padding and capability regressions can be tested without a Vulkan GPU.
set(test_target TestVulkanDeviceFeatures)
add_executable(${test_target}
    "VulkanDeviceFeaturesTest.cpp"
    "${moer_source_dir}/runtime/render/rhi/backends/vulkan/VulkanDeviceFeature.cpp"
)
target_link_libraries(${test_target} PRIVATE Moer::VulkanHeaders)
set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
add_test(NAME VulkanDeviceFeaturesContract COMMAND $<TARGET_FILE:${test_target}>)
set_tests_properties(VulkanDeviceFeaturesContract PROPERTIES TIMEOUT 60)

# Property query chains are tested with mock Vulkan entry points, without a GPU.
set(test_target TestVulkanDeviceProperties)
add_executable(${test_target}
    "VulkanDevicePropertiesTest.cpp"
    "${moer_source_dir}/runtime/render/rhi/backends/vulkan/VulkanDeviceProperty.cpp"
)
target_link_libraries(${test_target} PRIVATE Moer::VulkanHeaders)
set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
add_test(NAME VulkanDevicePropertiesContract COMMAND $<TARGET_FILE:${test_target}>)
set_tests_properties(VulkanDevicePropertiesContract PROPERTIES TIMEOUT 60)

# Optional extension selection and native chain lifetime are tested without a GPU.
add_executable(TestVulkanDeviceInitialization
    "VulkanDeviceInitializationTest.cpp"
    "${moer_source_dir}/runtime/render/rhi/backends/vulkan/VulkanDeviceInitialization.cpp"
)
target_link_libraries(TestVulkanDeviceInitialization PRIVATE Moer::VulkanHeaders)
set_target_properties(TestVulkanDeviceInitialization PROPERTIES FOLDER ${moer_test_folder})
add_test(NAME VulkanDeviceInitializationContract COMMAND $<TARGET_FILE:TestVulkanDeviceInitialization>)
set_tests_properties(VulkanDeviceInitializationContract PROPERTIES TIMEOUT 30)

# Descriptor storage bookkeeping is CPU-only and is exercised on Metal hosts too.
find_package(Threads REQUIRED)
set(test_target TestVulkanDescriptorBufferAllocator)
add_executable(${test_target}
    "VulkanDescriptorBufferAllocatorTest.cpp"
    "${moer_source_dir}/runtime/render/rhi/backends/vulkan/VulkanDescriptorBufferAllocator.cpp"
)
target_include_directories(${test_target} PRIVATE
    "${moer_source_dir}/runtime/render"
    "${moer_source_dir}/runtime/core/include"
)
target_link_libraries(${test_target} PRIVATE Threads::Threads)
set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
add_test(NAME VulkanDescriptorBufferAllocatorContract COMMAND $<TARGET_FILE:${test_target}>)
set_tests_properties(VulkanDescriptorBufferAllocatorContract PROPERTIES TIMEOUT 30)

add_executable(TestVulkanDescriptorPolicy "VulkanDescriptorPolicyTest.cpp")
target_include_directories(TestVulkanDescriptorPolicy PRIVATE
    "${moer_source_dir}/runtime/render"
    "${moer_source_dir}/runtime/core/include"
)
set_target_properties(TestVulkanDescriptorPolicy PROPERTIES FOLDER ${moer_test_folder})
add_test(NAME VulkanDescriptorPolicyContract COMMAND $<TARGET_FILE:TestVulkanDescriptorPolicy>)

# Exercise the real temporary allocator against counted, failing buffer creation.
# Keep Render out of this target so test doubles never replace runtime symbols.
set(test_target TestVulkanTemporaryBufferAllocator)
add_executable(${test_target}
    "VulkanTemporaryBufferAllocatorTest.cpp"
    "${moer_source_dir}/runtime/render/rhi/backends/vulkan/VulkanTemporaryBufferAllocator.cpp"
)
target_link_libraries(${test_target} PRIVATE Moer::VulkanHeaders)
target_compile_definitions(${test_target} PRIVATE RENDER_MODULE_SHARED_LIB)
if (WIN32)
    target_compile_definitions(${test_target} PRIVATE NOMINMAX)
endif()
set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
add_test(NAME VulkanTemporaryBufferAllocatorContract COMMAND $<TARGET_FILE:${test_target}>)
set_tests_properties(VulkanTemporaryBufferAllocatorContract PROPERTIES TIMEOUT 30)

# Vulkan integration seam for ordered multi-primary submission and the
# recoverable worker-failure path. It is intentionally run explicitly because
# it requires a Vulkan-capable machine; the CPU-only contracts above remain in
# the default CTest suite.
if (NOT APPLE)
    add_executable(TestVulkanDescriptorBackend "VulkanDescriptorBackendTest.cpp")
    target_link_libraries(TestVulkanDescriptorBackend PRIVATE Moer::Render)
    set_target_properties(TestVulkanDescriptorBackend PROPERTIES FOLDER ${moer_test_folder})

endif()

if (NOT APPLE AND MOER_VULKAN_TEST_SUPPORT)
    set(test_target TestRHIParallelRecordVulkan)
    add_executable(${test_target} "RHIParallelRecordVulkanTest.cpp")
    target_link_libraries(${test_target}
        PRIVATE Moer::Render
    )
    set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
endif()

foreach(probe IN ITEMS PhysicalAllocator AdaptiveLayout GeometryClassifier DirtyTracker Clipmap Streaming)
    add_executable(TestProbe${probe} "Probe${probe}Test.cpp")
    target_link_libraries(TestProbe${probe} PRIVATE Moer::Render)
    set_target_properties(TestProbe${probe} PROPERTIES FOLDER ${moer_test_folder})
endforeach()

set(test_target TestTaskGraph)
add_executable(${test_target} "TaskGraphTest.cpp")
target_include_directories(${test_target}
PUBLIC $<BUILD_INTERFACE:${moer_source_dir}/runtime/core/include>
)
target_link_libraries(${test_target}
    # PUBLIC mimalloc
    PUBLIC Moer::Core
)
set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
add_test(NAME TaskGraphContract COMMAND $<TARGET_FILE:${test_target}>)
set_tests_properties(
    TaskGraphContract
    PROPERTIES TIMEOUT 120 CONFIGURATIONS Debug
)

set(pipe_test_target TestTaskPipe)
add_executable(${pipe_test_target} "TaskPipeTest.cpp")
target_include_directories(${pipe_test_target}
PUBLIC $<BUILD_INTERFACE:${moer_source_dir}/runtime/core/include>
)
target_link_libraries(${pipe_test_target}
    PUBLIC Moer::Core
)
set_target_properties(${pipe_test_target} PROPERTIES FOLDER ${moer_test_folder})
add_test(NAME TaskPipeContract COMMAND $<TARGET_FILE:${pipe_test_target}>)
set_tests_properties(
    TaskPipeContract
    PROPERTIES TIMEOUT 60 CONFIGURATIONS Debug
)

moer_add_contract(TestTaskGraphScheduler TaskGraphSchedulerContract TaskGraphSchedulerTest.cpp Moer::Core)
set_tests_properties(TaskGraphSchedulerContract PROPERTIES TIMEOUT 60)

add_executable(MeshProcessTest "MeshProcessTest.cpp")
target_link_libraries(MeshProcessTest
    PRIVATE Moer::Core
    PRIVATE AssetLoad
    PRIVATE meshoptimizer
    PRIVATE metis
)
set_target_properties(MeshProcessTest PROPERTIES FOLDER ${moer_test_folder})

# CUDA Test
if (TARGET Moer::Cuda)
    if (MOER_VULKAN_TEST_SUPPORT)
        add_executable(TestCudaInterop CudaInteropTest.cpp)
        target_link_libraries(TestCudaInterop PRIVATE Moer::Runtime Moer::Cuda)
        set_target_properties(TestCudaInterop PROPERTIES FOLDER ${moer_test_folder})
    endif()

    set(test_target TestCuda)
    add_executable(${test_target} CudaTest.cpp)
    target_include_directories(${test_target}
        PRIVATE $<BUILD_INTERFACE:${moer_source_dir}/runtime>
        PRIVATE $<BUILD_INTERFACE:${moer_source_dir}/runtime/core/include>
        PRIVATE $<BUILD_INTERFACE:${moer_source_dir}/runtime/render/include>
    )
    target_link_libraries(${test_target}
        PRIVATE Moer::Render
        PRIVATE glfw
    )
    target_link_libraries(${test_target}
        PRIVATE Moer::Cuda # Link CUDA and add includes
    )
    set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
endif()

if (TARGET LibTorch)
    set(test_target TestTorch)
    add_executable(${test_target} TorchTest.cpp)
    target_include_directories(${test_target}
        PRIVATE $<BUILD_INTERFACE:${moer_source_dir}/runtime>
        PRIVATE $<BUILD_INTERFACE:${moer_source_dir}/runtime/core/include>
        PRIVATE $<BUILD_INTERFACE:${moer_source_dir}/runtime/render/include>
    )
    target_link_libraries(${test_target}
        PRIVATE Moer::Render
        PRIVATE glfw
    )
    target_link_libraries(${test_target}
        PRIVATE LibTorch
    )
    set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
endif()

if (TARGET TensorRT)
    set(test_target TestTensorRT)
    add_executable(${test_target} TensorRTTest.cpp)
    target_include_directories(${test_target}
        PRIVATE $<BUILD_INTERFACE:${moer_source_dir}/runtime>
        PRIVATE $<BUILD_INTERFACE:${moer_source_dir}/runtime/core/include>
        PRIVATE $<BUILD_INTERFACE:${moer_source_dir}/runtime/render/include>
    )
    target_link_libraries(${test_target}
        PRIVATE Moer::Render
        PRIVATE glfw
    )
    target_link_libraries(${test_target}
        PRIVATE TensorRT
    )
    set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
endif()

# These tests execute GPU work and fail on unavailable runtimes or wrong readbacks.
# Keep SDK DLL lookup local to each test instead of relying on a global PATH.
foreach(cuda_test IN ITEMS TestCuda TestTorch TestTensorRT TestCudaInterop)
    if (TARGET ${cuda_test})
        add_test(NAME ${cuda_test}Smoke COMMAND $<TARGET_FILE:${cuda_test}>)
        set_tests_properties(${cuda_test}Smoke PROPERTIES
            TIMEOUT 180
            LABELS "gpu;cuda"
            RESOURCE_LOCK cuda_gpu
            ENVIRONMENT_MODIFICATION
                "PATH=path_list_prepend:${CUDAToolkit_BIN_DIR};PATH=path_list_prepend:${LIBTORCH_DIR}/lib;PATH=path_list_prepend:${TENSORRT_DIR}/lib;PATH=path_list_prepend:${TENSORRT_DIR}/bin"
        )
    endif()
endforeach()

if (TARGET EnTT::EnTT)
    set(test_target TestEnTT)
    add_executable(${test_target} EnTTTest.cpp)
    target_link_libraries(${test_target}
        PRIVATE EnTT::EnTT
    )
    set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
endif()

if (TARGET gtl)
    set(test_target TestGtl)
    add_executable(${test_target} TestGtl.cpp)
    target_link_libraries(${test_target}
        PRIVATE gtl
    )
    set_target_properties(${test_target} PROPERTIES FOLDER ${moer_test_folder})
endif()
