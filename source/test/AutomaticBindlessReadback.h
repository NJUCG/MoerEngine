#pragma once

#include "rhi/RHI.h"
#include "rhi/RHICommand.h"
#include "rhi/executor/RHIExecutor.h"
#include "shader/ShaderResourceManager.h"

#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>

namespace Moer::Render::Testing {

class IndexedCompute : public ComputePipeline {
public:
    DEFINE_COMPUTE_PIPELINE_CLASS(IndexedCompute);
    DEFINE_SHADER_BUFFER(result);
    DEFINE_SHADER_BUFFER(items);
    DEFINE_SHADER_BUFFER(raw_input);
    DEFINE_SHADER_TEX(color);
    DEFINE_SHADER_SAMPLER(filter_sampler);
    DEFINE_SHADER_ARGS(result, items, raw_input, color, filter_sampler);
};

class SharedDescriptors : public ComputePipeline {
public:
    DEFINE_COMPUTE_PIPELINE_CLASS(SharedDescriptors);
    DEFINE_SHADER_BINDLESS_ARRAY(bdls);
    DEFINE_SHADER_BUFFER(result);
    DEFINE_SHADER_BUFFER(raw_input);
    DEFINE_SHADER_TEX(color);
    DEFINE_SHADER_SAMPLER(filter_sampler);
    DEFINE_SHADER_CONSTANT(uint4, handles);
    DEFINE_SHADER_ARGS(bdls, result, raw_input, color, filter_sampler, handles);
};

class IndexedUniform : public ComputePipeline {
public:
    DEFINE_COMPUTE_PIPELINE_CLASS(IndexedUniform);
    static constexpr auto binding_mode = ShaderBindingMode::AutomaticBindless;
    DEFINE_SHADER_BUFFER(uniform_input);
    DEFINE_SHADER_BUFFER(result);
    DEFINE_SHADER_ARGS(uniform_input, result);
};

class IndexedTyped : public ComputePipeline {
public:
    DEFINE_COMPUTE_PIPELINE_CLASS(IndexedTyped);
    static constexpr auto binding_mode = ShaderBindingMode::AutomaticBindless;
    DEFINE_SHADER_BUFFER(as_uint);
    DEFINE_SHADER_BUFFER(as_float);
    DEFINE_SHADER_BUFFER(typed_output);
    DEFINE_SHADER_ARGS(as_uint, as_float, typed_output);
};

class IndexedWrite : public ComputePipeline {
public:
    DEFINE_COMPUTE_PIPELINE_CLASS(IndexedWrite);
    static constexpr auto binding_mode = ShaderBindingMode::AutomaticBindless;
    DEFINE_SHADER_BUFFER(writable_bytes);
    DEFINE_SHADER_TEX(writable_color);
    DEFINE_SHADER_ARGS(writable_bytes, writable_color);
};

class IndexedRead : public ComputePipeline {
public:
    DEFINE_COMPUTE_PIPELINE_CLASS(IndexedRead);
    static constexpr auto binding_mode = ShaderBindingMode::AutomaticBindless;
    DEFINE_SHADER_BUFFER(raw_input);
    DEFINE_SHADER_TEX(color);
    DEFINE_SHADER_BUFFER(result);
    DEFINE_SHADER_ARGS(raw_input, color, result);
};

class IndexedSlices : public ComputePipeline {
public:
    DEFINE_COMPUTE_PIPELINE_CLASS(IndexedSlices);
    static constexpr auto binding_mode = ShaderBindingMode::AutomaticBindless;
    DEFINE_SHADER_BUFFER(raw_input);
    DEFINE_SHADER_BUFFER(result);
    DEFINE_SHADER_ARGS(raw_input, result);
};

class IndexedGraphics : public RasterPipeline {
public:
    DEFINE_RASTER_PIPELINE_CLASS(IndexedGraphics);
    DEFINE_SHADER_TEX(color);
    DEFINE_SHADER_SAMPLER(filter_sampler);
    DEFINE_SHADER_ARGS(color, filter_sampler);
};

class IndexedRayQuery : public ComputePipeline {
public:
    DEFINE_COMPUTE_PIPELINE_CLASS(IndexedRayQuery);
    DEFINE_SHADER_BUFFER(result);
    DEFINE_SHADER_TLAS(tlas);
    DEFINE_SHADER_TLAS(prev_tlas);
    DEFINE_SHADER_ARGS(result, tlas, prev_tlas);
};

inline IndexedRayQuery CreateIndexedRayQuery() {
    ShaderAsset asset("test/AutomaticBindless.hlsl", "TraceMain");
    asset.environment.SetDefine("TEST_TLAS", true);
    asset.environment.binding_mode = ShaderBindingMode::AutomaticBindless;
    return ShaderManager::Get().Compute<IndexedRayQuery>(std::move(asset));
}

inline bool AutomaticBindingEnabled() {
    const auto* enabled = std::getenv("MOER_AUTO_BINDLESS");
    return !enabled || std::string_view(enabled) != "0";
}

inline void CheckSharedDescriptors() {
    auto&       device    = RenderDevice::Get();
    const bool  automatic = AutomaticBindingEnabled();
    ShaderAsset asset("test/SharedBindless.hlsl", "SharedMain");
    asset.environment.binding_mode = ShaderBindingMode::AutomaticBindless;
    asset.environment.SetDefine("CHECK_GENERATED_INDICES", uint32(automatic));
    auto pipeline = ShaderManager::Get().Compute<SharedDescriptors>(std::move(asset));

    constexpr auto usage = EBufferUsageFlags::UNORDERED_ACCESS | EBufferUsageFlags::TRANSFER_SRC |
                           EBufferUsageFlags::TRANSFER_DST;
    constexpr auto sampled_usage = ETextureUsageFlags::SAMPLED | ETextureUsageFlags::TRANSFER_DST;
    auto           input         = device.CreateBuffer<uint32>("shared input", 128, usage);
    auto           output        = device.CreateBuffer<uint32>("shared output", 7, usage);
    auto           texture       = device.CreateTexture(Extent2D(2, 1), PF_R8G8B8A8_UNORM, sampled_usage);
    auto           other         = device.CreateTexture(Extent2D(2, 1), PF_R8G8B8A8_UNORM, sampled_usage);
    const auto     slice         = input->GetView(256, 4);
    const Sampler  repeat(SF_NEAREST, SAM_REPEAT);
    const Sampler  clamp(SF_NEAREST, SAM_CLAMP_TO_EDGE);

    auto       table   = device.CreateBindlessArray(2);
    const auto buffer  = table->AllocateBuffer(slice);
    const auto image   = table->AllocateTexture(texture->GetView());
    const auto wrapped = table->AllocateSampledTexture(texture->GetView(), repeat);
    const auto clamped = SampledTexture(image, SamplerIndex(clamp));
    if (!buffer || !image || image != TextureIndex(wrapped) || TextureSamplerIndex(wrapped) != SamplerIndex(repeat) ||
        wrapped == clamped)
        throw std::runtime_error("Sampler selection changed the texture slot");
    auto second = device.CreateBindlessArray(2);
    if (second->AllocateBuffer(slice) != buffer || second->AllocateSampledTexture(texture->GetView(), clamp) != clamped)
        throw std::runtime_error("Distinct registration owners duplicated a view");
    second->UnbindTexture(clamped);
    second->UnbindBuffer(buffer);
    table->UnbindTexture(wrapped);

    using Stage                          = ERHIPipelineStageFlags;
    using Access                         = ERHIAccessFlags;
    using Layout                         = ETextureLayout;
    const auto                  initial  = BarrierState::Texture(Stage::PS_NONE, Access::UNDEFINED, Layout::TEXTURE_LAYOUT_UNDEFINED);
    const auto                  transfer = BarrierState::Texture(Stage::PS_TRANSFER, Access::TRANSFER_WRITE, Layout::TEXTURE_LAYOUT_TRANSFER_DST);
    const auto                  sampled  = BarrierState::Texture(Stage::PS_COMPUTE_SHADER, Access::SHADER_READ, Layout::TEXTURE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    const uint32                word     = 83;
    const std::array<uint32, 2> texels{0xff00001du, 0xff000047u};
    CommandList                 commands;
    commands.SetResourceStateOwnership(ERHIResourceStateOwnership::Compiled);
    commands.Barriers({BarrierCreateInfo::Transition(texture->GetView(), initial, transfer, ETextureAspectFlags::COLOR)});
    commands.CopyFrom(std::span<const byte>(reinterpret_cast<const byte*>(&word), sizeof(word)), slice);
    commands.CopyFrom(std::span<const byte>(reinterpret_cast<const byte*>(texels.data()), sizeof(texels)), texture->GetView());
    commands.Barriers({BarrierCreateInfo::Transition(texture->GetView(), transfer, sampled, ETextureAspectFlags::COLOR), BarrierCreateInfo::Transition(slice, BarrierState::Buffer(Stage::PS_TRANSFER, Access::TRANSFER_WRITE), BarrierState::Buffer(Stage::PS_COMPUTE_SHADER, Access::SHADER_READ))});
    const std::array candidates{
        RHIResourceAccess{slice, BarrierState::Buffer(Stage::PS_COMPUTE_SHADER, Access::SHADER_READ)},
        RHIResourceAccess{output->GetView(), BarrierState::Buffer(Stage::PS_COMPUTE_SHADER, Access::SHADER_WRITE)},
        RHIResourceAccess{texture->GetView(), sampled, ETextureAspectFlags::COLOR},
    };
    commands.BeginResourceAccesses(candidates, "SharedDescriptors");
    commands.Compute(pipeline, table, output, slice, texture, clamp, uint4(buffer, wrapped, clamped, 0)).Dispatch(1);
    commands.EndResourceAccesses();
    commands.Barriers({BarrierCreateInfo::Transition(output->GetView(), BarrierState::Buffer(Stage::PS_COMPUTE_SHADER, Access::SHADER_WRITE), BarrierState::Buffer(Stage::PS_TRANSFER, Access::TRANSFER_READ))});
    auto future = commands.Readback(output->GetView());

    // No publication command. Drop registrations before native recording and
    // allocate new views while the recorded draw still owns the originals.
    table->UnbindTexture(image);
    table->UnbindBuffer(buffer);
    if (table->AllocateTexture(other->GetView()) == image || table->AllocateBuffer(input->GetView(0, 4)) == buffer)
        throw std::runtime_error("An unsubmitted command lost its bindless slots");
    RHIExecutor::Get().Submit(EQueueType::Graphics, commands.FinishRecording(), ERHIExecSubmitFlags::FlushGPU);
    if (!future.WaitFor(std::chrono::seconds(10)))
        throw std::runtime_error("Shared descriptor readback timed out");
    const auto                  result = future.Get();
    const std::array<uint32, 7> expected{word, word, 29, 71, 71, buffer, clamped};
    if (result.status != ReadbackStatus::Ready || result.ByteSize() < sizeof(expected) ||
        std::memcmp(result.Bytes().data(), expected.data(), sizeof(expected)) != 0)
        throw std::runtime_error("Direct buffer, texture or sampler indices disagreed");
    std::cout << "[PASS] Shared buffer slice and texture, repeat=29 clamp=71 automatic=" << automatic << '\n';
}

inline void CheckAutomaticBindlessReadback() {
    CheckSharedDescriptors();
    auto&      device   = RenderDevice::Get();
    const auto pipeline = [&](ShaderBindingMode mode) {
        ShaderAsset asset("test/AutomaticBindless.hlsl", "ComputeMain");
        asset.environment.binding_mode = mode;
        return ShaderManager::Get().Compute<IndexedCompute>(std::move(asset));
    };
    auto ordinary = pipeline(ShaderBindingMode::Ordinary);
    auto indexed  = pipeline(ShaderBindingMode::AutomaticBindless);
    if (!ordinary.handle.IsValid() || !indexed.handle.IsValid() ||
        indexed.handle.GetState()->GetActiveArgumentBits() != 31)
        throw std::runtime_error("Invalid automatic bindless pipeline or active arguments");

    constexpr auto usage = EBufferUsageFlags::UNORDERED_ACCESS | EBufferUsageFlags::TRANSFER_SRC |
                           EBufferUsageFlags::TRANSFER_DST;
    // One allocation is interpreted both as raw data and as a pair of uint2 elements.
    auto                        input  = device.CreateBuffer<uint32>("index inputs", 4, usage);
    auto                        output = device.CreateBuffer<uint32>("index output", 1, usage);
    auto                        color  = device.CreateTexture(Extent2D(1, 1), PF_R8G8B8A8_UNORM, ETextureUsageFlags::SAMPLED | ETextureUsageFlags::TRANSFER_DST);
    const std::array<uint32, 4> values{7, 91, 43, 21};
    const uint32                texel = 0xff00001du;
    const auto                  bytes = [](const auto& value) {
        return std::span<const byte>(reinterpret_cast<const byte*>(&value), sizeof(value));
    };

    using Stage          = ERHIPipelineStageFlags;
    using Access         = ERHIAccessFlags;
    using Layout         = ETextureLayout;
    const auto  initial  = BarrierState::Texture(Stage::PS_NONE, Access::UNDEFINED, Layout::TEXTURE_LAYOUT_UNDEFINED);
    const auto  transfer = BarrierState::Texture(Stage::PS_TRANSFER, Access::TRANSFER_WRITE, Layout::TEXTURE_LAYOUT_TRANSFER_DST);
    const auto  sampled  = BarrierState::Texture(Stage::PS_COMPUTE_SHADER, Access::SHADER_READ, Layout::TEXTURE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    const auto  read     = BarrierState::Buffer(Stage::PS_COMPUTE_SHADER, Access::SHADER_READ);
    const auto  write    = BarrierState::Buffer(Stage::PS_COMPUTE_SHADER, Access::SHADER_WRITE);
    const auto  src      = BarrierState::Buffer(Stage::PS_TRANSFER, Access::TRANSFER_READ);
    const auto  dst      = BarrierState::Buffer(Stage::PS_TRANSFER, Access::TRANSFER_WRITE);
    CommandList commands;
    commands.SetResourceStateOwnership(ERHIResourceStateOwnership::Compiled);
    commands.Barriers({BarrierCreateInfo::Transition(color->GetView(), initial, transfer, ETextureAspectFlags::COLOR)});
    commands.CopyFrom(bytes(texel), color->GetView());
    commands.CopyFrom(bytes(values), input->GetView());
    commands.Barriers({BarrierCreateInfo::Transition(color->GetView(), transfer, sampled, ETextureAspectFlags::COLOR), BarrierCreateInfo::Transition(input->GetView(), dst, read)});
    const auto run = [&](IndexedCompute& shader) {
        commands.Compute(shader, output, input, input, color, Sampler(SF_LINEAR, SAM_CLAMP_TO_EDGE)).Dispatch(1);
        commands.Barriers({BarrierCreateInfo::Transition(output->GetView(), write, src)});
        return commands.Readback(output->GetView());
    };
    auto reference = run(ordinary);
    commands.Barriers({BarrierCreateInfo::Transition(output->GetView(), src, write)});
    auto converted = run(indexed);
    RHIExecutor::Get().Submit(EQueueType::Graphics, commands.FinishRecording(), ERHIExecSubmitFlags::FlushGPU);
    for (auto* future : {&reference, &converted}) {
        if (!future->Valid() || !future->WaitFor(std::chrono::seconds(10)))
            throw std::runtime_error("Automatic bindless readback did not complete");
        auto result = future->Get();
        if (result.status != ReadbackStatus::Ready || result.ReadValue<uint32>() != 57)
            throw std::runtime_error("Both binding mode requests must produce 57");
    }
    std::cout << "[PASS] Both pipeline requests read texture, sampler, raw and structured buffers correctly (57)\n";
}

inline void CheckIndexedUniform() {
    auto& device = RenderDevice::Get();
    auto pipeline = ShaderManager::Get().Compute<IndexedUniform>("test/AutomaticBindless.hlsl", "UniformView");
    auto source = device.CreateBuffer<uint32>("UBO slices", 128, EBufferUsageFlags::CONSTANT_BUFFER | EBufferUsageFlags::TRANSFER_DST);
    auto output = device.CreateBuffer<uint32>("uniform values", 128, EBufferUsageFlags::UNORDERED_ACCESS | EBufferUsageFlags::TRANSFER_SRC);
    std::array<uint32, 128> values{};
    values[0] = 23;
    values[2] = 7;
    values[64] = 41;
    values[66] = 19;
    using Stage = ERHIPipelineStageFlags;
    using Access = ERHIAccessFlags;
    CommandList commands;
    commands.SetResourceStateOwnership(ERHIResourceStateOwnership::Compiled);
    commands.CopyFrom({reinterpret_cast<const byte*>(values.data()), sizeof(values)}, source->GetView());
    commands.Barriers({BarrierCreateInfo::Transition(
        source->GetView(), BarrierState::Buffer(Stage::PS_TRANSFER, Access::TRANSFER_WRITE),
        BarrierState::Buffer(Stage::PS_COMPUTE_SHADER, Access::UNIFORM_READ)
    )});
    for (uint32 offset : {0u, 256u})
        commands.Compute(pipeline, source->GetView(offset, 16), output->GetView(offset, 4)).Dispatch(1);
    commands.Barriers({BarrierCreateInfo::Transition(
        output->GetView(), BarrierState::Buffer(Stage::PS_COMPUTE_SHADER, Access::SHADER_WRITE),
        BarrierState::Buffer(Stage::PS_TRANSFER, Access::TRANSFER_READ)
    )});
    auto future = commands.Readback(output->GetView());
    RHIExecutor::Get().Submit(EQueueType::Graphics, commands.FinishRecording(), ERHIExecSubmitFlags::FlushGPU);
    if (!future.WaitFor(std::chrono::seconds(10)))
        throw std::runtime_error("ConstantBuffer readback timed out");
    const auto result = future.Get().CopyAs<uint32>();
    if (!result || result->size() != 128 || (*result)[0] != 30 || (*result)[64] != 60)
        throw std::runtime_error("Indexed ConstantBuffer offset mismatch");
    std::cout << "[PASS] Indexed ConstantBuffer slices retain their offsets\n";
}

inline void CheckIndexedFormats() {
    auto& device = RenderDevice::Get();
    auto pipeline = ShaderManager::Get().Compute<IndexedTyped>("test/AutomaticBindless.hlsl", "TypedViews");
    auto source = device.CreateBuffer<uint32>("two formats", 1, EBufferUsageFlags::TEXTURE_BUFFER | EBufferUsageFlags::TRANSFER_DST);
    auto output = device.CreateBuffer<uint32>("typed UAV", 1, EBufferUsageFlags::UNORDERED_ACCESS | EBufferUsageFlags::TRANSFER_SRC);
    using Stage = ERHIPipelineStageFlags;
    using Access = ERHIAccessFlags;
    CommandList commands;
    commands.SetResourceStateOwnership(ERHIResourceStateOwnership::Compiled);
    const float value = 1.5f;
    commands.CopyFrom({reinterpret_cast<const byte*>(&value), sizeof(value)}, source->GetView());
    commands.Barriers({BarrierCreateInfo::Transition(
        source->GetView(), BarrierState::Buffer(Stage::PS_TRANSFER, Access::TRANSFER_WRITE),
        BarrierState::Buffer(Stage::PS_COMPUTE_SHADER, Access::SHADER_READ)
    )});
    // Both descriptors reference the same four bytes. The shader interprets
    // them as R32_UINT (exponent 127) and R32_SFLOAT (1.5 * 8 == 12).
    commands.Compute(pipeline, source, source, output).Dispatch(1);
    commands.Barriers({BarrierCreateInfo::Transition(
        output->GetView(), BarrierState::Buffer(Stage::PS_COMPUTE_SHADER, Access::SHADER_WRITE),
        BarrierState::Buffer(Stage::PS_TRANSFER, Access::TRANSFER_READ)
    )});
    auto future = commands.Readback(output->GetView());
    RHIExecutor::Get().Submit(EQueueType::Graphics, commands.FinishRecording(), ERHIExecSubmitFlags::FlushGPU);
    if (!future.WaitFor(std::chrono::seconds(10)) || future.Get().ReadValue<uint32>() != 139)
        throw std::runtime_error("Indexed texel buffer descriptors lost their view formats");
    std::cout << "[PASS] Indexed uint/float views and typed UAV match\n";
}

inline void CheckIndexedWrites() {
    auto& device = RenderDevice::Get();
    auto& manager = ShaderManager::Get();
    auto write = manager.Compute<IndexedWrite>("test/AutomaticBindless.hlsl", "WriteViews");
    auto read = manager.Compute<IndexedRead>("test/AutomaticBindless.hlsl", "ReadViews");
    auto bytes = device.CreateBuffer<uint32>("raw UAV", 1, EBufferUsageFlags::UNORDERED_ACCESS);
    auto color = device.CreateTexture(Extent2D(1, 1), PF_R16G16B16A16_SFLOAT,
                                     ETextureUsageFlags::UNORDERED_ACCESS | ETextureUsageFlags::SAMPLED);
    auto result = device.CreateBuffer<uint32>("UAV check", 1, EBufferUsageFlags::UNORDERED_ACCESS | EBufferUsageFlags::TRANSFER_SRC);

    using Stage = ERHIPipelineStageFlags;
    using Access = ERHIAccessFlags;
    using Layout = ETextureLayout;
    const auto storage = BarrierState::Texture(Stage::PS_COMPUTE_SHADER, Access::SHADER_WRITE, Layout::TEXTURE_LAYOUT_COMMON);
    const auto sampled = BarrierState::Texture(Stage::PS_COMPUTE_SHADER, Access::SHADER_READ, Layout::TEXTURE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    const auto written = BarrierState::Buffer(Stage::PS_COMPUTE_SHADER, Access::SHADER_WRITE);
    CommandList commands;
    commands.SetResourceStateOwnership(ERHIResourceStateOwnership::Compiled);
    commands.Barriers({BarrierCreateInfo::Transition(
        color->GetView(), BarrierState::Texture(Stage::PS_NONE, Access::UNDEFINED, Layout::TEXTURE_LAYOUT_UNDEFINED),
        storage, ETextureAspectFlags::COLOR
    )});
    commands.Compute(write, bytes, color).Dispatch(1);
    commands.Barriers({
        BarrierCreateInfo::Transition(color->GetView(), storage, sampled, ETextureAspectFlags::COLOR),
        BarrierCreateInfo::Transition(bytes->GetView(), written, BarrierState::Buffer(Stage::PS_COMPUTE_SHADER, Access::SHADER_READ))
    });
    commands.Compute(read, bytes, color, result).Dispatch(1);
    commands.Barriers({BarrierCreateInfo::Transition(
        result->GetView(), written, BarrierState::Buffer(Stage::PS_TRANSFER, Access::TRANSFER_READ)
    )});
    auto future = commands.Readback(result->GetView());
    RHIExecutor::Get().Submit(EQueueType::Graphics, commands.FinishRecording(), ERHIExecSubmitFlags::FlushGPU);
    if (!future.WaitFor(std::chrono::seconds(10)) || future.Get().ReadValue<uint32>() != 52)
        throw std::runtime_error("Automatic storage image or raw UAV did not survive the transition to SRV");
    std::cout << "[PASS] Automatic raw and rgba16f UAV writes read back through SRVs\n";
}

inline void CheckIndexedSlices() {
    constexpr uint32 count    = 273;
    constexpr uint32 stride   = 256; // Also satisfies Vulkan storage-buffer offset alignment.
    constexpr uint32 words    = stride / sizeof(uint32);
    auto&            device   = RenderDevice::Get();
    auto             pipeline = ShaderManager::Get().Compute<IndexedSlices>("test/AutomaticBindless.hlsl", "PageMain");
    constexpr auto   usage    = EBufferUsageFlags::UNORDERED_ACCESS;
    auto             input    = device.CreateBuffer<uint32>("source slices", count * words, usage | EBufferUsageFlags::TRANSFER_DST);
    auto             output   = device.CreateBuffer<uint32>("destination slices", count * words, usage | EBufferUsageFlags::TRANSFER_SRC);
    Array<uint32>    values(count * words);
    for (uint32 i = 0; i < count; ++i)
        values[i * words] = 1000 + i;

    CommandList commands;
    commands.SetResourceStateOwnership(ERHIResourceStateOwnership::Compiled);
    commands.CopyFrom(std::span<const byte>(reinterpret_cast<const byte*>(values.data()), count * stride), input->GetView());
    using Stage  = ERHIPipelineStageFlags;
    using Access = ERHIAccessFlags;
    commands.Barriers({BarrierCreateInfo::Transition(
        input->GetView(), BarrierState::Buffer(Stage::PS_TRANSFER, Access::TRANSFER_WRITE), BarrierState::Buffer(Stage::PS_COMPUTE_SHADER, Access::SHADER_READ)
    )});
    for (uint32 i = 0; i < count; ++i) {
        const auto src = input->GetView(i * stride, sizeof(uint32));
        const auto dst = output->GetView(i * stride, sizeof(uint32));
        commands.Compute(pipeline, src, dst).Dispatch(1);
    }
    commands.Barriers({BarrierCreateInfo::Transition(
        output->GetView(), BarrierState::Buffer(Stage::PS_COMPUTE_SHADER, Access::SHADER_WRITE), BarrierState::Buffer(Stage::PS_TRANSFER, Access::TRANSFER_READ)
    )});
    auto future = commands.Readback(output->GetView());
    RHIExecutor::Get().Submit(EQueueType::Graphics, commands.FinishRecording(), ERHIExecSubmitFlags::FlushGPU);
    if (!future.Valid() || !future.WaitFor(std::chrono::seconds(10)))
        throw std::runtime_error("Indexed slice readback did not complete");
    const auto result = future.Get();
    if (result.status != ReadbackStatus::Ready || result.ByteSize() < count * stride)
        throw std::runtime_error("Indexed slice readback failed");
    for (uint32 i = 0; i < count; ++i) {
        uint32 word;
        std::memcpy(&word, result.Bytes().data() + i * stride, sizeof(word));
        if (word != values[i * words])
            throw std::runtime_error("Indexed slice changed after table rollover: " + std::to_string(i));
    }
    std::cout << "[PASS] 273 indexed buffer slices retained their own data\n";
}

inline void CheckIndexedGraphicsReadback() {
    auto&      device = RenderDevice::Get();
    const auto stage  = [](const char* entry) {
        ShaderAsset asset("test/AutomaticBindless.hlsl", entry);
        asset.environment.SetDefine("TEST_GRAPHICS", true);
        asset.environment.binding_mode = ShaderBindingMode::AutomaticBindless;
        return asset;
    };
    GfxPsoCreateInfo info(
        RHIRasterizeInfo::Preset<Rast::CULL_NONE>(), {}, {RHIColorAttachmentInfo::Preset(PF_R8G8B8A8_UNORM)}
    );
    auto pipeline = ShaderManager::Get().Raster().Vertex(stage("VertexMain")).Pixel(stage("PixelMain")).Build<IndexedGraphics>(std::move(info));
    if (!pipeline.handle.IsValid())
        throw std::runtime_error("Cannot create the indexed graphics pipeline");

    auto input             = device.CreateTexture(Extent2D(1, 1), PF_R8G8B8A8_UNORM, ETextureUsageFlags::SAMPLED | ETextureUsageFlags::TRANSFER_DST);
    auto output            = device.CreateTexture(Extent2D(1, 1), PF_R8G8B8A8_UNORM, ETextureUsageFlags::COLOR_ATTACHMENT | ETextureUsageFlags::TRANSFER_SRC);
    using Stage            = ERHIPipelineStageFlags;
    using Access           = ERHIAccessFlags;
    using Layout           = ETextureLayout;
    const auto     initial = BarrierState::Texture(Stage::PS_NONE, Access::UNDEFINED, Layout::TEXTURE_LAYOUT_UNDEFINED);
    const auto     dst     = BarrierState::Texture(Stage::PS_TRANSFER, Access::TRANSFER_WRITE, Layout::TEXTURE_LAYOUT_TRANSFER_DST);
    const auto     src     = BarrierState::Texture(Stage::PS_TRANSFER, Access::TRANSFER_READ, Layout::TEXTURE_LAYOUT_TRANSFER_SRC);
    const auto     draw    = BarrierState::Texture(Stage::PS_COLOR_ATTACHMENT_OUTPUT, Access::COLOR_ATTACHMENT_WRITE, Layout::TEXTURE_LAYOUT_COLOR_ATTACHMENT);
    const auto     sampled = BarrierState::Texture(Stage::PS_VERTEX_SHADER | Stage::PS_FRAGMENT_SHADER, Access::SHADER_READ, Layout::TEXTURE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    constexpr auto aspect  = ETextureAspectFlags::COLOR;
    CommandList    commands;
    commands.SetResourceStateOwnership(ERHIResourceStateOwnership::Compiled);
    commands.Barriers({BarrierCreateInfo::Transition(input->GetView(), initial, dst, aspect), BarrierCreateInfo::Transition(output->GetView(), initial, draw, aspect)});
    uint32 texel = 0xff000061u;
    commands.CopyFrom(std::span<const byte>(reinterpret_cast<const byte*>(&texel), sizeof(texel)), input->GetView());
    commands.Barriers({BarrierCreateInfo::Transition(input->GetView(), dst, sampled, aspect)});
    Array<MeshDrawData> draws;
    draws.emplace_back().EmplaceDraw(3, 0, 0);
    commands.Gfx(pipeline, input, Sampler(SF_LINEAR, SAM_CLAMP_TO_EDGE)).Draw(Rect2D(0, 0, 1, 1), std::move(draws), ColorAttachment{.target = output.Get(), .action = AC_CLEAR_STORE});
    commands.Barriers({BarrierCreateInfo::Transition(output->GetView(), draw, src, aspect)});
    auto future = commands.Readback(output->GetView());
    RHIExecutor::Get().Submit(EQueueType::Graphics, commands.FinishRecording(), ERHIExecSubmitFlags::FlushGPU);
    if (!future.Valid() || !future.WaitFor(std::chrono::seconds(10)))
        throw std::runtime_error("Indexed graphics readback did not complete");
    const auto result = future.Get();
    if (result.status != ReadbackStatus::Ready || result.ReadValue<uint32>() != 0xff006161u)
        throw std::runtime_error("VS/PS indexed texture mismatch");
    std::cout << "[PASS] Vertex and pixel shaders read the same indexed texture\n";
}

} // namespace Moer::Render::Testing
