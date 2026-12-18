#include "Core.h"
#include "AutomaticBindlessReadback.h"
#include "TessellationGeometryReadback.h"
#include "config/ConfigManager.h"
#include "log/LogSystem.h"
#include "misc/RAII.h"
#include "misc/Types.h"
#include "rhi/RHI.h"
#include "rhi/RHICommand.h"
#include "rhi/backends/vulkan/VulkanDescriptor.h"
#include "rhi/backends/vulkan/VulkanDescriptorMode.h"
#include "rhi/backends/vulkan/VulkanDevice.h"
#include "rhi/backends/vulkan/VulkanPipeline.h"
#include "rhi/backends/vulkan/VulkanTimeline.h"
#include "rhi/executor/RHIExecutor.h"
#include "shader/ShaderResourceManager.h"
#include "taskgraph/TaskSystem.h"

#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>

using namespace Moer;
using namespace Moer::Render;

class DescriptorBoundTest : public ComputePipeline {
public:
    DEFINE_COMPUTE_PIPELINE_CLASS(DescriptorBoundTest);
    DEFINE_SHADER_BUFFER(parameters);
    DEFINE_SHADER_BUFFER(result);
    DEFINE_SHADER_CONSTANT(uint2, index);
    DEFINE_SHADER_CONSTANT(uint32, iteration);
    DEFINE_SHADER_TEX(depth_source);
    DEFINE_SHADER_ARGS(parameters, result, depth_source, index, iteration);
};
class DescriptorBindlessTest : public ComputePipeline {
public:
    DEFINE_COMPUTE_PIPELINE_CLASS(DescriptorBindlessTest);
    DEFINE_SHADER_BUFFER(parameters);
    DEFINE_SHADER_BUFFER(result);
    DEFINE_SHADER_BUFFER(typed_source);
    DEFINE_SHADER_TEX(depth_source);
    DEFINE_SHADER_BINDLESS_ARRAY(bdls);
    DEFINE_SHADER_CONSTANT(uint2, index);
    DEFINE_SHADER_CONSTANT(uint32, iteration);
    DEFINE_SHADER_ARGS(parameters, result, typed_source, depth_source, bdls, index, iteration);
};
class DescriptorArrayTest : public ComputePipeline {
public:
    DEFINE_COMPUTE_PIPELINE_CLASS(DescriptorArrayTest);
    DEFINE_SHADER_BUFFER_ARRAY(sources, 40);
    DEFINE_SHADER_BUFFER(result);
    DEFINE_SHADER_CONSTANT(uint2, index);
    DEFINE_SHADER_CONSTANT(uint32, iteration);
    DEFINE_SHADER_ARGS(sources, result, index, iteration);
};
struct DescriptorPadding {
    uint4 values[14];
};
class DescriptorFallbackTest : public ComputePipeline {
public:
    DEFINE_COMPUTE_PIPELINE_CLASS(DescriptorFallbackTest);
    DEFINE_SHADER_BUFFER(parameters);
    DEFINE_SHADER_BUFFER(result);
    DEFINE_SHADER_BUFFER(typed_source);
    DEFINE_SHADER_TEX(depth_source);
    DEFINE_SHADER_BINDLESS_ARRAY(bdls);
    DEFINE_SHADER_CONSTANT(uint2, index);
    DEFINE_SHADER_CONSTANT(uint32, iteration);
    DEFINE_SHADER_CONSTANT(DescriptorPadding, padding);
    DEFINE_SHADER_ARGS(parameters, result, typed_source, depth_source, bdls, index, iteration, padding);
};

template<class T>
std::span<const Moer::byte> Bytes(const T& value) {
    return {reinterpret_cast<const Moer::byte*>(&value), sizeof(value)};
}

void CheckIndexedTlasReadback() {
    auto& device = RenderDevice::Get();
    auto& native = *static_cast<VulkanDevice*>(device.GetImpl());
    if (!native.SupportsAutomaticBindless(IndexedResourceKind::AccelerationStructure)) {
        std::cout << "[SKIP] Vulkan has no automatic TLAS table\n";
        return;
    }
    auto pipeline = Testing::CreateIndexedRayQuery();
    const auto* state = static_cast<VulkanPipelineState*>(pipeline.handle.GetState());
    if (!state || state->GetDescriptorMode() != native.GetDescriptorMode())
        throw std::runtime_error("Unexpected TLAS descriptor mode");
    const auto& bindings = state->GetSetLayouts();
    const auto table = bindings.find(8);
    if (Testing::AutomaticBindingEnabled() ?
            (table == bindings.end() || table->second.indexed_argument_count != 2) :
            table != bindings.end())
        throw std::runtime_error("TLAS descriptors disagree with the selected binding mode");

    constexpr auto usage = EBufferUsageFlags::TRANSFER_DST | EBufferUsageFlags::ACCELERATION_STRUCTURE_BUILD_INPUT;
    auto vertices = device.CreateBuffer<float3>("triangle", 3, usage);
    auto indices = device.CreateBuffer<uint32>("indices", 3, usage);
    auto output = device.CreateBuffer<uint32>("hit mask", 1, EBufferUsageFlags::UNORDERED_ACCESS | EBufferUsageFlags::TRANSFER_SRC);
    RaytracingGeometryInfo info{};
    info.segments.push_back({.vertex_count = 3, .vertex_stride = 12, .primitive_count = 1,
                             .vertex_buffer = vertices, .index_buffer = indices});
    auto geometry = device.CreateRaytracingGeometry(info);
    auto scene = device.CreateRaytracingScene();
    auto& instance = scene->AddInstance();
    instance.geom = geometry.Get();
    instance.transform = Matrix3x4f(float4{1, 0, 0, 0}, float4{0, 1, 0, 0}, float4{0, 0, 1, 0});

    using Stage = ERHIPipelineStageFlags;
    using Access = ERHIAccessFlags;
    const auto upload = BarrierState::Buffer(Stage::PS_TRANSFER, Access::TRANSFER_WRITE);
    const auto input = BarrierState::Buffer(Stage::PS_ACCELERATION_STRUCTURE_BUILD, Access::SHADER_READ);
    const auto built = BarrierState::Buffer(Stage::PS_ACCELERATION_STRUCTURE_BUILD, Access::ACCELERATION_STRUCTURE_WRITE_BIT);
    const auto build_read = BarrierState::Buffer(Stage::PS_ACCELERATION_STRUCTURE_BUILD, Access::ACCELERATION_STRUCTURE_READ_BIT);
    const auto trace = BarrierState::Buffer(Stage::PS_COMPUTE_SHADER, Access::ACCELERATION_STRUCTURE_READ_BIT);
    const auto write = BarrierState::Buffer(Stage::PS_COMPUTE_SHADER, Access::SHADER_WRITE);
    const auto read = BarrierState::Buffer(Stage::PS_TRANSFER, Access::TRANSFER_READ);
    const auto submit = [](CommandList& list) {
        RHIExecutor::Get().Submit(EQueueType::Graphics, list.Submit(), ERHIExecSubmitFlags::FlushGPU);
        RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    };
    const std::array<float3, 3> points{float3{-1, -1, 1}, float3{1, -1, 1}, float3{0, 1, 1}};
    const std::array<uint32, 3> faces{0, 1, 2};
    CommandList build;
    build.SetResourceStateOwnership(ERHIResourceStateOwnership::Compiled);
    build.CopyFrom(Bytes(points), vertices->GetView());
    build.CopyFrom(Bytes(faces), indices->GetView());
    build.Barriers({BarrierCreateInfo::Transition(vertices->GetView(), upload, input),
                    BarrierCreateInfo::Transition(indices->GetView(), upload, input)});
    build.BuildAccelerationStructures({AccelerationStructureBuildParam{geometry, ERaytracingBuildMode::BUILD}});
    build.Barriers({BarrierCreateInfo::Transition(geometry->GetUnderlyingBuffer()->GetView(), built, build_read)});
    build.UpdateRaytracingScene(scene);
    build.Barriers({BarrierCreateInfo::Transition(scene->GetTlas()->GetUnderlyingBuffer()->GetView(), built, trace)});
    submit(build);

    scene->AdvanceFrame();
    instance.transform.r2.w = 20;
    scene->MarkModified(instance.array_idx);
    CommandList update;
    update.SetResourceStateOwnership(ERHIResourceStateOwnership::Compiled);
    update.UpdateRaytracingScene(scene);
    update.Barriers({BarrierCreateInfo::Transition(scene->GetTlas()->GetUnderlyingBuffer()->GetView(), built, trace)});
    const auto run = [&](RaytracingTlasRef current, RaytracingTlasRef previous) {
        update.Compute(pipeline, output, current, previous).Dispatch(1);
        update.Barriers({BarrierCreateInfo::Transition(output->GetView(), write, read)});
        return update.Readback(output->GetView());
    };
    auto history = run(scene->GetTlas(), scene->GetPrevTlas());
    update.Barriers({BarrierCreateInfo::Transition(output->GetView(), read, write)});
    auto reversed = run(scene->GetPrevTlas(), scene->GetTlas());
    submit(update);
    const auto value = [](ReadbackFuture& future) {
        if (!future.Valid() || !future.WaitFor(std::chrono::seconds(10)))
            throw std::runtime_error("TLAS readback did not complete");
        return future.Get().ReadValue<uint32>();
    };
    if (value(history) != 2 || value(reversed) != 1)
        throw std::runtime_error("Current and previous Vulkan TLAS hit masks differ from 2 and 1");
    std::cout << "[PASS] Vulkan TLAS history hit masks are 2 and 1\n";
}

void RunDescriptorReadback(bool test_reservation_pressure) {
    auto& device   = RenderDevice::Get();
    auto& shaders  = ShaderManager::Get();
    auto  bound    = shaders.Compute<DescriptorBoundTest>("test/DescriptorBackend.hlsl", "BoundMain");
    auto  bindless = shaders.Compute<DescriptorBindlessTest>("test/DescriptorBackend.hlsl", "BindlessMain");
    auto  uniform_push = shaders.Compute<DescriptorBindlessTest>("test/DescriptorUniformPush.hlsl", "BindlessMain");
    auto  arrays   = shaders.Compute<DescriptorArrayTest>("test/DescriptorBackend.hlsl", "ArrayMain");
    auto& native_device = *static_cast<VulkanDevice*>(device.GetImpl());
    const bool  large_constants =
        native_device.GetCoreProperties().core_1_0.limits.maxPushConstantsSize >= 256;
    auto fallback =
        large_constants ?
            shaders.Compute<DescriptorFallbackTest>("test/DescriptorFallback.hlsl", "BindlessMain") :
            DescriptorFallbackTest{};
    const auto* native_bound    = static_cast<VulkanPipelineState*>(bound.handle.GetState());
    const auto* native_bindless = static_cast<VulkanPipelineState*>(bindless.handle.GetState());
    const auto* native_arrays   = static_cast<VulkanPipelineState*>(arrays.handle.GetState());
    const auto* native_uniform_push = static_cast<VulkanPipelineState*>(uniform_push.handle.GetState());
    if (native_bound->GetDescriptorMode() != native_device.GetDescriptorMode() ||
        native_arrays->GetDescriptorMode() != native_device.GetDescriptorMode() ||
        native_uniform_push->GetDescriptorMode() != native_device.GetDescriptorMode() ||
        native_bindless->GetDescriptorMode() != native_device.GetDescriptorMode())
        throw std::runtime_error("Eligible ordinary and bindless pipelines must use the device backend");
    const auto find_push_set = [](const VulkanPipelineState& pipeline) {
        std::optional<uint32> pushed_set;
        for (const auto& [set, layout] : pipeline.GetSetLayouts()) {
            if (layout.kind != VulkanSetKind::PushDescriptor)
                continue;
            if (pushed_set)
                throw std::runtime_error("Only one set may use push descriptors");
            pushed_set = set;
            for (const auto& binding : layout.bindings) {
                const auto& reflection = binding.reflection;
                if (reflection.descriptorCount && reflection.descriptorType != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER)
                    throw std::runtime_error("Only uniform buffers may use push descriptors");
            }
        }
        return pushed_set;
    };
    if (find_push_set(*native_bound) || find_push_set(*native_bindless) || find_push_set(*native_arrays))
        throw std::runtime_error("Mixed UB/SSBO, texture and texel-buffer sets must use ordinary storage");
    const auto& caps = native_device.GetDescriptorCapabilities();
    const bool expect_uniform_push = caps.push && caps.max_push_descriptors >= 1 &&
        (native_uniform_push->GetDescriptorMode() == VulkanDescriptorMode::Sets ||
         (native_uniform_push->GetDescriptorMode() == VulkanDescriptorMode::Buffer && caps.buffer_push));
    const auto uniform_push_set = find_push_set(*native_uniform_push);
    if (uniform_push_set != (expect_uniform_push ? std::optional<uint32>{1} : std::nullopt))
        throw std::runtime_error("A pure UB set with binding gaps must use push descriptors when supported");
    if (large_constants && native_device.GetDescriptorMode() == VulkanDescriptorMode::Heap && caps.max_push_data < 272) {
        const auto* state = static_cast<VulkanPipelineState*>(fallback.handle.GetState());
        if (!state || state->GetDescriptorMode() != VulkanDescriptorMode::Sets)
            throw std::runtime_error("Heap push-data overflow did not fall back to native descriptor sets");
        if (state->GetResourceDescriptorSize() || state->GetHeapPushSize())
            throw std::runtime_error("Descriptor set fallback retained heap allocation requirements");
        for (const auto& [set, layout] : state->GetSetLayouts()) {
            if (layout.heap_base_push_offset || layout.draw_byte_offset || layout.table_page_bytes)
                throw std::runtime_error("Descriptor set fallback retained heap set offsets or table storage");
            for (const auto& binding : layout.bindings) {
                if (binding.heap_value_push_offset || binding.set_byte_offset)
                    throw std::runtime_error("Descriptor set fallback retained heap binding offsets");
            }
        }
    }
    constexpr auto usage = EBufferUsageFlags::UNORDERED_ACCESS | EBufferUsageFlags::TRANSFER_SRC |
                           EBufferUsageFlags::TRANSFER_DST;
    auto input = device.CreateBuffer<uint32>("descriptor_input", 1, usage | EBufferUsageFlags::TEXTURE_BUFFER);
    auto uniform =
        device.CreateBuffer<uint4>("descriptor_uniform", 1, usage | EBufferUsageFlags::CONSTANT_BUFFER);
    auto output  = device.CreateBuffer<uint32>("descriptor_output", 192, usage);
    auto texture = device.CreateTexture(
        "descriptor_texture",
        Extent3D(1, 1, 1),
        PF_R8G8B8A8_UNORM,
        ETextureUsageFlags::SAMPLED | ETextureUsageFlags::TRANSFER_DST
    );
    auto depth = device.CreateDepthBuffer(
        "descriptor_depth", Extent2D(1, 1), PF_D32_SFLOAT, 1,
        ETextureUsageFlags::DEPTH_STENCIL_ATTACHMENT | ETextureUsageFlags::SAMPLED | ETextureUsageFlags::TRANSFER_DST
    );
    const float depth_value = 0.25f;
    auto        table       = device.CreateBindlessArray();
    const uint32 input_index = table->AllocateBuffer(input->GetView());
    const uint32 texture_index =
        table->AllocateSampledTexture(texture->GetView(), Sampler(SF_LINEAR, SAM_CLAMP_TO_EDGE));
    const uint2 indices(input_index, texture_index);
    Array<BufferView> input_views{input->GetView(PF_R32_UINT)
    }; // The RHI pads the rest of the declared array.
    const uint32      input_value = 23;
    const uint32      texel       = 0xffffffffu;
    const uint4       params{100, 0, 0, 0};
    const auto undefined = BarrierState::Texture(ERHIPipelineStageFlags::PS_NONE,
        ERHIAccessFlags::UNDEFINED, ETextureLayout::TEXTURE_LAYOUT_UNDEFINED);
    const auto texture_write = BarrierState::Texture(ERHIPipelineStageFlags::PS_TRANSFER,
        ERHIAccessFlags::TRANSFER_WRITE, ETextureLayout::TEXTURE_LAYOUT_TRANSFER_DST);
    const auto sampled = BarrierState::Texture(ERHIPipelineStageFlags::PS_COMPUTE_SHADER,
        ERHIAccessFlags::SHADER_READ, ETextureLayout::TEXTURE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    const auto transfer_write = BarrierState::Buffer(ERHIPipelineStageFlags::PS_TRANSFER, ERHIAccessFlags::TRANSFER_WRITE);
    const auto transfer_read = BarrierState::Buffer(ERHIPipelineStageFlags::PS_TRANSFER, ERHIAccessFlags::TRANSFER_READ);
    const auto shader_read = BarrierState::Buffer(ERHIPipelineStageFlags::PS_COMPUTE_SHADER,
        ERHIAccessFlags::SHADER_READ | ERHIAccessFlags::UNIFORM_READ);
    const auto shader_write = BarrierState::Buffer(ERHIPipelineStageFlags::PS_COMPUTE_SHADER,
        ERHIAccessFlags::SHADER_WRITE);
    // Bindless indices hide their targets from shader arguments. Declare the
    // candidates alongside ordinary bindings for the current access contract.
    const std::array shader_accesses{
        RHIResourceAccess{uniform->GetView(), shader_read},
        RHIResourceAccess{input->GetView(), shader_read},
        RHIResourceAccess{output->GetView(), shader_write},
        RHIResourceAccess{texture->GetView(), sampled, ETextureAspectFlags::COLOR},
        RHIResourceAccess{depth->GetView(), sampled, ETextureAspectFlags::DEPTH_SLICE},
    };
    CommandList       upload;
    upload.Barriers({
        BarrierCreateInfo::Transition(texture->GetView(), undefined, texture_write, ETextureAspectFlags::COLOR),
        BarrierCreateInfo::Transition(depth->GetView(), undefined, texture_write, ETextureAspectFlags::DEPTH_SLICE)});
    upload.CopyFrom(Bytes(input_value), input->GetView());
    upload.CopyFrom(Bytes(params), uniform->GetView());
    upload.CopyFrom(Bytes(texel), texture->GetView());
    upload.CopyFrom(Bytes(depth_value), depth->GetView());
    upload.Barriers({
        BarrierCreateInfo::Transition(input->GetView(), transfer_write, shader_read),
        BarrierCreateInfo::Transition(uniform->GetView(), transfer_write, shader_read),
        BarrierCreateInfo::Transition(texture->GetView(), texture_write, sampled, ETextureAspectFlags::COLOR),
        BarrierCreateInfo::Transition(depth->GetView(), texture_write, sampled, ETextureAspectFlags::DEPTH_SLICE)});
    upload.UpdateBindlessArray(table);
    RHIExecutor::Get().Submit(EQueueType::Graphics, upload.Submit(), ERHIExecSubmitFlags::FlushGPU);
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);

    if (test_reservation_pressure && native_bindless->GetDescriptorMode() != VulkanDescriptorMode::Sets &&
        native_bindless->GetResourceDescriptorSize() != 0) {
        auto& heap = native_device.GetGlobalDescriptorHeap();
        auto occupied = heap.CreateDescriptorBufferLease();
        auto release = OnScopeExit([&] { heap.RecycleDescriptorBufferLease(std::move(occupied)); });
        while (heap.ReserveDescriptorRange(occupied, 64 * 1024)) {}
        // Also consume any sub-page holes left by atom-granular reservations.
        const std::vector<std::vector<uint64>> atom{{heap.GetStorageAlignment()}};
        while (heap.PrepareDescriptorRecordings(occupied, atom)) {}
        std::atomic<uint32> completed{0}, succeeded{0};
        auto done = device.CreateFence();
        CommandList rejected;
        const uint32        poison = 999;
        rejected.Barriers({BarrierCreateInfo::Transition(input->GetView(), shader_read, transfer_write)});
        rejected.CopyFrom(Bytes(poison), input->GetView());
        rejected.Barriers({BarrierCreateInfo::Transition(input->GetView(), transfer_write, shader_read)});
        rejected.BeginResourceAccesses(shader_accesses, "DescriptorCapacityCandidates");
        rejected.Compute(bindless, uniform, output, input_views[0], depth->GetView(), table, indices, 0u)
            .Dispatch(uint3(1, 1, 1));
        rejected.EndResourceAccesses();
        rejected.AddCallback([&] { ++completed; });
        rejected.AddSuccessCallback([&] { ++succeeded; });
        auto submit = rejected.Submit();
        submit.Signal(done.Get(), 1);
        RHIExecutor::Get().Submit(EQueueType::Graphics, std::move(submit), ERHIExecSubmitFlags::FlushGPU);
        RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
        auto* native_done = ResourceCast(done.Get());
        if (!native_done->IsRejected(1) || native_done->IsFailed() ||
            completed != 1 || succeeded != 0) {
            throw std::runtime_error("Descriptor capacity rejection was not recoverable and exactly once");
        }
        std::cout << "[PASS] descriptor reservation pressure rejected exactly once without failing the fence\n";
        // The readback workload below must still see 23, proving that the
        // poisoned upload in the rejected transaction never reached the GPU.
    }

    const auto        start = std::chrono::steady_clock::now();
    DescriptorPadding padding{};
    padding.values[13].x = 7;
    std::array<std::array<uint32, 192>, 8> readbacks{};
    for (uint32 batch = 0; batch < 8; ++batch) {
        auto&       readback = readbacks[batch];
        CommandList commands;
        commands.Barriers({BarrierCreateInfo::Transition(output->GetView(), transfer_read, shader_write)});
        commands.BeginResourceAccesses(shader_accesses, "DescriptorReadbackCandidates");
        for (uint32 i = 0; i < readback.size(); ++i) {
            const uint32 iteration = batch * uint32(readback.size()) + i;
            if (large_constants && i % 4 == 3)
                commands
                    .Compute(
                        fallback,
                        uniform,
                        output,
                        input_views[0],
                        depth->GetView(),
                        table,
                        indices,
                        iteration,
                        padding
                    )
                    .Dispatch(uint3(1, 1, 1));
            else if (i % 5 == 4)
                commands
                    .Compute(uniform_push, uniform, output, input_views[0], depth->GetView(), table, indices, iteration)
                    .Dispatch(uint3(1, 1, 1));
            else if (i % 3 == 0)
                commands.Compute(bound, uniform, output, depth->GetView(), indices, iteration)
                    .Dispatch(uint3(1, 1, 1));
            else if (i % 3 == 1)
                commands
                    .Compute(bindless, uniform, output, input_views[0], depth->GetView(), table, indices, iteration)
                    .Dispatch(uint3(1, 1, 1));
            else
                commands.Compute(arrays, std::span<BufferView>(input_views), output, indices, iteration)
                    .Dispatch(uint3(1, 1, 1));
        }
        commands.EndResourceAccesses();
        commands.Barriers({BarrierCreateInfo::Transition(output->GetView(), shader_write, transfer_read)});
        commands.CopyFrom(
            output->GetView(),
            std::span<Moer::byte>(reinterpret_cast<Moer::byte*>(readback.data()), sizeof(readback))
        );
        RHIExecutor::Get().Submit(
            EQueueType::Graphics,
            commands.Submit(),
            batch % 4 == 3 ? ERHIExecSubmitFlags::FlushGPU : ERHIExecSubmitFlags::None
        );
        if (batch % 4 == 3)
            RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    }
    for (uint32 batch = 0; batch < readbacks.size(); ++batch) {
        const auto& readback = readbacks[batch];
        for (uint32 i = 0; i < readback.size(); ++i) {
            const uint32 expected = batch * uint32(readback.size()) + i +
                                    (large_constants && i % 4 == 3 ? 409 :
                                     i % 5 == 4                    ? 402 :
                                     i % 3 == 0                    ? 101 :
                                     i % 3 == 1                    ? 402 :
                                                                     23);
            if (readback[i] != expected)
                throw std::runtime_error(
                    "Descriptor readback mismatch at " + std::to_string(i) + ": " +
                    std::to_string(readback[i]) + " != " + std::to_string(expected)
                );
        }
    }
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start)
            .count();
    std::cout << "[PASS] descriptor backend="
              << VulkanDescriptorModeName(native_bindless->GetDescriptorMode())
              << " bound_backend=" << VulkanDescriptorModeName(native_bound->GetDescriptorMode())
              << " array_backend=" << VulkanDescriptorModeName(native_arrays->GetDescriptorMode())
              << " uniform_push=" << uniform_push_set.has_value()
              << " dispatches=1536 arrays=40 batches=8 in_flight=4 large_constants="
              << large_constants << " elapsed_ms=" << elapsed << '\n';
}

int main(int argc, char** argv) {
    bool tasks = false, device = false, shaders = false;
    int  result = 0;
    try {
        bool pressure = false;
        for (int i = 1; i < argc; ++i) {
            const std::string_view arg(argv[i]);
            if (arg == "--reservation-pressure") pressure = true;
            else throw std::invalid_argument("Unknown test argument");
        }
        LogSystem::Init();
        ConfigManager::GetInstance().Init(std::filesystem::current_path());
        TaskSystem::Init();
        tasks = true;

        RenderDevice::Init(DeviceInitInfo{
            .rhi_type                               = ERHIType::Vulkan,
            .name                                   = "DescriptorBackendTest",
            .rhi_api_version                        = "1.3",
        });
        device  = true;
        shaders = true;
        RunDescriptorReadback(pressure);
        Testing::CheckAutomaticBindlessReadback();
        Testing::CheckIndexedGraphicsReadback();
        Testing::CheckIndexedWrites();
        Testing::CheckIndexedFormats();
        Testing::CheckIndexedUniform();
        Testing::CheckIndexedSlices();
        CheckIndexedTlasReadback();
        const auto& device_features = static_cast<VulkanDevice*>(RenderDevice::Get().GetImpl())->GetCoreFeatures();
        const auto& features = device_features.GetCore10Features();
        if (features.tessellationShader && features.geometryShader) {
            Testing::CheckTessellationGeometryReadback();
        } else {
            std::cout << "[SKIP] Combined tessellation and geometry stages unavailable\n";
        }
    } catch (const std::exception& error) {
        std::cerr << "[FAIL] " << error.what() << '\n';
        result = 1;
    }
    if (shaders)
        ShaderManager::ShutDown();
    if (device)
        RenderDevice::Dispose();
    if (tasks)
        TaskSystem::ShutDown();
    return result;
}
