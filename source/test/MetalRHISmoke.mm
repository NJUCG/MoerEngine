#include "taskgraph/Event.h"

#import <AppKit/AppKit.h>
#import <Metal/Metal.h>

#include <GLFW/glfw3.h>
#define GLFW_EXPOSE_NATIVE_COCOA
#include <GLFW/glfw3native.h>

#include "rhi/RHI.h"
#include "rhi/executor/RHIExecutor.h"
#include "rhi/RHIImpl.h"
#include "rhi/backends/metal/MetalDevice.h"
#include "config/ConfigManager.h"
#include "shader/ShaderCompiler.h"
#include "shader/ShaderResourceManager.h"
#include "shaderheaders/shared/test/ShaderConstants.h"
#include "taskgraph/TaskSystem.h"

#include "misc/Types.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

using namespace Moer;
using namespace Moer::Render;

class MultiConstantCompute : public Moer::Render::ComputePipeline {
public:
    DEFINE_COMPUTE_PIPELINE_CLASS(MultiConstantCompute);
    DEFINE_SHADER_BUFFER(values);
    DEFINE_SHADER_CONSTANTS(SHADER_TEST_CONSTANTS)
    DEFINE_SHADER_ARGS(scale, values, data, tint, transform, bias);
};

class MultiConstantGraphics : public Moer::Render::RasterPipeline {
public:
    DEFINE_RASTER_PIPELINE_CLASS(MultiConstantGraphics);
    DEFINE_SHADER_CONSTANTS(SHADER_TEST_CONSTANTS)
    DEFINE_SHADER_ARGS(scale, data, tint, transform, bias);
};

class BindlessGraphicsSmoke : public RasterPipeline {
public:
    DEFINE_RASTER_PIPELINE_CLASS(BindlessGraphicsSmoke);
    DEFINE_SHADER_BUFFER(scalar);
    DEFINE_SHADER_TEX(color);
    DEFINE_SHADER_SAMPLER(linear);
    DEFINE_SHADER_BINDLESS_ARRAY(bdls);
    DEFINE_SHADER_CONSTANT(uint32, params);
    DEFINE_SHADER_ARGS(scalar, color, linear, bdls, params);
};

class ScalarComputeSmoke : public ComputePipeline {
public:
    DEFINE_COMPUTE_PIPELINE_CLASS(ScalarComputeSmoke);
    DEFINE_SHADER_BUFFER(values);
    DEFINE_SHADER_CONSTANT(uint32, increment);
    DEFINE_SHADER_ARGS(values, increment);
};

class TextureComputeSmoke : public ComputePipeline {
public:
    DEFINE_COMPUTE_PIPELINE_CLASS(TextureComputeSmoke);
    DEFINE_SHADER_TEX(src);
    DEFINE_SHADER_TEX(dst);
    DEFINE_SHADER_ARGS(src, dst);
};

class HistogramComputeSmoke : public ComputePipeline {
public:
    DEFINE_COMPUTE_PIPELINE_CLASS(HistogramComputeSmoke);
    DEFINE_SHADER_BUFFER(histogram);
    DEFINE_SHADER_BUFFER(exposure);
    DEFINE_SHADER_ARGS(histogram, exposure);
};

class BindlessComputeSmoke : public ComputePipeline {
public:
    DEFINE_COMPUTE_PIPELINE_CLASS(BindlessComputeSmoke);
    DEFINE_SHADER_BUFFER(output);
    DEFINE_SHADER_BINDLESS_ARRAY(bdls);
    DEFINE_SHADER_CONSTANT(uint32, params);
    DEFINE_SHADER_ARGS(output, bdls, params);
};

void CheckShaderCompileFailure() {
    ShaderManager& manager          = ShaderManager::Get();
    bool           failure_reported = false;
    try {
        manager.CompileShader(
            ST_COMPUTE, "test/ShaderConstants.hlsl", TShaderMutationSet<>{}, "MissingShaderManagerEntry"
        );
    } catch (const std::runtime_error& error) {
        failure_reported = std::string_view(error.what()).starts_with("Shader compile failed:");
    }
    if (!failure_reported) {
        throw std::runtime_error("ShaderManager did not report shader compilation failure");
    }
    std::cout << "shader compilation failure: exception reported without aborting" << std::endl;
}

void CheckMultipleConstants() {
    using namespace Moer;
    using namespace Moer::Render;
    auto compute = ShaderManager::Get().Compute<MultiConstantCompute>(
        "test/ShaderConstants.hlsl", "ComputeMain");
    BufferRef output = RenderDevice::Get().CreateBuffer<float4>(
        "Multiple constant readback", 1,
        EBufferUsageFlags::CPU_VISIBLE | EBufferUsageFlags::UNORDERED_ACCESS);
    const auto matrix = float4x4::Identity();
    const float3 tint{0.25f, 0.5f, 0.75f};
    const ConstantTestData data{3, 4};
    for (uint32 bias : {5u, 17u}) {
        CommandList commands(EQueueType::Graphics);
        commands.Compute(compute, 2.0f, output, data, tint, matrix, bias).Dispatch(1);
        RHIExecutor::Get().Submit(EQueueType::Graphics, commands.FinishRecording());
        RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
        id<MTLBuffer> native = (__bridge id<MTLBuffer>)GetMetalNativeBuffer(output.Get());
        const float expected[] = {float(5 + bias), 0.25f, 0.75f, 5.0f};
        if (std::memcmp(native.contents, expected, sizeof(expected)) != 0) {
            throw std::runtime_error("Multiple compute constant arguments returned incorrect values");
        }
    }

    GfxPsoCreateInfo info(
        RHIRasterizeInfo::Preset<Rast::CULL_NONE>(), VertexStream{},
        {RHIColorAttachmentInfo::Preset<>(PF_R8G8B8A8_UNORM)});
    auto graphics = ShaderManager::Get().Raster()
        .Vertex("test/ShaderConstants.hlsl", "VertexMain")
        .Pixel("test/ShaderConstantsSubset.hlsl", "PixelMain")
        .Build<MultiConstantGraphics>(std::move(info));
    TextureRef texture = RenderDevice::Get().CreateTexture(
        Extent2D(8, 8), PF_R8G8B8A8_UNORM,
        ETextureUsageFlags::COLOR_ATTACHMENT | ETextureUsageFlags::TRANSFER_SRC);
    Array<MeshDrawData> meshes;
    meshes.emplace_back().EmplaceDraw(3, 0, 0);
    CommandList draw(EQueueType::Graphics);
    draw.Gfx(graphics, 1.0f, ConstantTestData{0, 0}, tint, matrix, 1u).Draw(
        Rect2D(0, 0, 8, 8), std::move(meshes),
        ColorAttachment{.target = texture.Get(), .action = AC_CLEAR_STORE,
                        .clear_color = {0, 0, 0, 1}});
    RHIExecutor::Get().Submit(EQueueType::Graphics, draw.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    id<MTLTexture> native = (__bridge id<MTLTexture>)GetMetalNativeTexture(texture.Get());
    id<MTLBuffer> readback = [native.device newBufferWithLength:256 * 8
                                                     options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> command = [[native.device newCommandQueue] commandBuffer];
    id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
    [blit copyFromTexture:native sourceSlice:0 sourceLevel:0
            sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(8, 8, 1)
                toBuffer:readback destinationOffset:0 destinationBytesPerRow:256
       destinationBytesPerImage:256 * 8];
    [blit endEncoding];
    [command commit];
    [command waitUntilCompleted];
    const auto* pixel = static_cast<const uint8*>(readback.contents) + 4 * 256 + 4 * 4;
    if (command.status != MTLCommandBufferStatusCompleted ||
        std::abs(int(pixel[0]) - 64) > 1 || std::abs(int(pixel[1]) - 128) > 1 ||
        std::abs(int(pixel[2]) - 191) > 1 || pixel[3] != 255) {
        throw std::runtime_error("Multiple graphics constant arguments returned an incorrect pixel");
    }
    std::cout << "multiple constants: compiled HLSL compute/graphics GPU readback success" << std::endl;
}

class SmokeWindowSource final : public Moer::Render::WindowSurfaceSource {
public:
    explicit SmokeWindowSource(GLFWwindow* window) : window_(window) {}

    Moer::Render::WindowSurfaceIdentity GetIdentity() const noexcept override {
        return {Moer::Render::EWindowSystemType::GLFW,
                reinterpret_cast<uintptr_t>(window_), 0, 1};
    }

    Moer::Render::WindowNativeHandle GetNativeWindow() const noexcept override {
        return {Moer::Render::EWindowSystemType::GLFW,
                reinterpret_cast<uintptr_t>(window_), 0};
    }

private:
    GLFWwindow* window_;
};

void CheckRasterTextureFormats() {
    using namespace Moer::Render;
    struct FormatCase {
        EPixelFormat format;
        MTLPixelFormat native_format;
        ETextureUsageFlags usage;
        uint32             pixel_stride;
    };
    const FormatCase formats[] = {
        {PF_R8_UNORM, MTLPixelFormatR8Unorm, ETextureUsageFlags::COLOR_ATTACHMENT, 1},
        {PF_R8G8_UNORM, MTLPixelFormatRG8Unorm, ETextureUsageFlags::COLOR_ATTACHMENT, 2},
        {PF_R16_SFLOAT, MTLPixelFormatR16Float, ETextureUsageFlags::COLOR_ATTACHMENT, 2},
        {PF_R16G16_SFLOAT, MTLPixelFormatRG16Float, ETextureUsageFlags::COLOR_ATTACHMENT, 4},
        {PF_R32_SFLOAT, MTLPixelFormatR32Float, ETextureUsageFlags::COLOR_ATTACHMENT, 4},
        {PF_A2R10G10B10_UNORM_PACK32, MTLPixelFormatBGR10A2Unorm,
         ETextureUsageFlags::COLOR_ATTACHMENT, 4},
        {PF_B10G11R11_UFLOAT_PACK32, MTLPixelFormatRG11B10Float,
         ETextureUsageFlags::COLOR_ATTACHMENT, 4},
        {PF_R16G16B16A16_SFLOAT, MTLPixelFormatRGBA16Float,
         ETextureUsageFlags::COLOR_ATTACHMENT, 8},
        {PF_D16_UNORM, MTLPixelFormatDepth16Unorm,
         ETextureUsageFlags::DEPTH_STENCIL_ATTACHMENT, 2},
        {PF_D32_SFLOAT, MTLPixelFormatDepth32Float,
         ETextureUsageFlags::DEPTH_STENCIL_ATTACHMENT, 4},
        {PF_D32_SFLOAT_S8_UINT, MTLPixelFormatDepth32Float_Stencil8,
         ETextureUsageFlags::DEPTH_STENCIL_ATTACHMENT, 8},
    };
    for (const FormatCase& item : formats) {
        TextureRef texture = RenderDevice::Get().CreateTexture(
            Extent2D(4, 4), item.format, item.usage | ETextureUsageFlags::SAMPLED
        );
        id<MTLTexture> native = (__bridge id<MTLTexture>)GetMetalNativeTexture(texture.Get());
        if (native == nil || native.pixelFormat != item.native_format ||
            (native.usage & MTLTextureUsageRenderTarget) == 0 ||
            texture->GetMipByteSize(0) != 16 * item.pixel_stride) {
            throw std::runtime_error("Metal raster texture format allocation failed");
        }
    }
    bool rejected_invalid_usage = false;
    try {
        RenderDevice::Get().CreateTexture(
            Extent2D(4, 4), PF_D32_SFLOAT, ETextureUsageFlags::COLOR_ATTACHMENT
        );
    } catch (const std::runtime_error&) {
        rejected_invalid_usage = true;
    }
    if (!rejected_invalid_usage) {
        throw std::runtime_error("Metal accepted a depth texture as a color attachment");
    }
    TextureRef packed = RenderDevice::Get().CreateTexture(
        Extent2D(4, 4), PF_A2R10G10B10_UNORM_PACK32,
        ETextureUsageFlags::COLOR_ATTACHMENT | ETextureUsageFlags::TRANSFER_SRC
    );
    CommandList clear(EQueueType::Graphics);
    clear.ClearResource(packed->GetView(), Moer::float4{1.0f, 0.0f, 0.0f, 1.0f});
    RHIExecutor::Get().Submit(EQueueType::Graphics, clear.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    id<MTLTexture> native = (__bridge id<MTLTexture>)GetMetalNativeTexture(packed.Get());
    id<MTLCommandQueue> queue = [native.device newCommandQueue];
    id<MTLBuffer> readback = [native.device newBufferWithLength:256 * 4
                                                       options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
    [blit copyFromTexture:native sourceSlice:0 sourceLevel:0
            sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(4, 4, 1)
                toBuffer:readback destinationOffset:0 destinationBytesPerRow:256
       destinationBytesPerImage:256 * 4];
    [blit endEncoding];
    [command commit];
    [command waitUntilCompleted];
    uint32 first_pixel = 0;
    std::memcpy(&first_pixel, readback.contents, sizeof(first_pixel));
    if (command.status != MTLCommandBufferStatusCompleted || first_pixel != 0xfff00000u) {
        throw std::runtime_error("Metal A2R10G10B10 channel packing is incorrect");
    }
    std::cout << "raster color/depth texture format allocation: success" << std::endl;
}

void CheckGraphicsPipeline() {
    using namespace Moer::Render;
    constexpr std::string_view source = R"(
        #include <metal_stdlib>
        using namespace metal;
        struct VertexInput {
            float2 position [[attribute(0)]];
            float4 color [[attribute(1)]];
        };
        struct VertexOutput {
            float4 position [[position]];
            float4 color;
        };
        vertex VertexOutput vertex_main(VertexInput input [[stage_in]]) {
            return {float4(input.position, 0.0, 1.0), input.color};
        }
        fragment float4 fragment_main(VertexOutput input [[stage_in]]) {
            return input.color;
        }
    )";
    std::vector<Moer::uint8> code(source.begin(), source.end());
    SingleShaderInfo vertex{.entry_point = "vertex_main", .shader_data = code,
                            .shader_type = EShaderType::ST_VERTEX};
    SingleShaderInfo fragment{.entry_point = "fragment_main", .shader_data = code,
                              .shader_type = EShaderType::ST_FRAGMENT};
    PipelineShaderInfo shaders{.shaders = {vertex, fragment}};
    VertexStream stream;
    stream.EmplacePerVertex({Moer::Render::VertexElement(EVertexFormat::Float2),
                             Moer::Render::VertexElement(EVertexFormat::Float4)});
    GfxPsoCreateInfo info(
        RHIRasterizeInfo::Preset<Rast::CULL_NONE>(), std::move(stream),
        {RHIColorAttachmentInfo::Preset<Blend::ALPHA_BLEND>(PF_B8G8R8A8_UNORM)}
    );
    PipelineHandle pipeline = RenderDevice::Get().CreatePipeline(std::move(info), std::move(shaders));
    if (!pipeline.IsValid()) throw std::runtime_error("Metal graphics pipeline was not created");
    pipeline = {};
    std::cout << "native Metal vertex/fragment pipeline with vertex input and blend: success"
              << std::endl;
}

void CheckGraphicsDraw() {
    using namespace Moer::Render;
    constexpr std::string_view source = R"(
        #include <metal_stdlib>
        using namespace metal;
        struct VertexOutput { float4 position [[position]]; };
        vertex VertexOutput draw_vertex(uint index [[vertex_id]]) {
            const float2 positions[3] = {float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0)};
            return {float4(positions[index], 0.0, 1.0)};
        }
        fragment float4 draw_fragment() { return float4(1.0, 0.0, 0.0, 1.0); }
    )";
    std::vector<Moer::uint8> code(source.begin(), source.end());
    SingleShaderInfo vertex{.entry_point = "draw_vertex", .shader_data = code,
                            .shader_type = EShaderType::ST_VERTEX};
    SingleShaderInfo fragment{.entry_point = "draw_fragment", .shader_data = code,
                              .shader_type = EShaderType::ST_FRAGMENT};
    PipelineShaderInfo shaders{.shaders = {vertex, fragment}};
    GfxPsoCreateInfo info(
        RHIRasterizeInfo::Preset<Rast::CULL_NONE>(), VertexStream{},
        {RHIColorAttachmentInfo::Preset<>(PF_R8G8B8A8_UNORM)}
    );
    PipelineHandle pipeline = RenderDevice::Get().CreatePipeline(std::move(info), std::move(shaders));
    RasterPipeline raster(pipeline);
    TextureRef texture = RenderDevice::Get().CreateTexture(
        Extent2D(8, 8), PF_R8G8B8A8_UNORM,
        ETextureUsageFlags::COLOR_ATTACHMENT | ETextureUsageFlags::TRANSFER_SRC
    );
    Moer::Array<MeshDrawData> meshes;
    meshes.emplace_back().EmplaceDraw(3, 0, 0);
    CommandList draw(EQueueType::Graphics);
    CommandList::DrawDispatcher(raster, draw).Draw(
        Rect2D(0, 0, 8, 8), std::move(meshes),
        ColorAttachment{.target = texture.Get(), .action = AC_CLEAR_STORE,
                        .clear_color = {0, 0, 0, 1}}
    );
    RHIExecutor::Get().Submit(EQueueType::Graphics, draw.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);

    id<MTLTexture> native = (__bridge id<MTLTexture>)GetMetalNativeTexture(texture.Get());
    id<MTLBuffer> readback = [native.device
        newBufferWithLength:256 * 8 options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> queue = [native.device newCommandQueue];
    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
    [blit copyFromTexture:native sourceSlice:0 sourceLevel:0
            sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(8, 8, 1)
                toBuffer:readback destinationOffset:0 destinationBytesPerRow:256
       destinationBytesPerImage:256 * 8];
    [blit endEncoding];
    [command commit];
    [command waitUntilCompleted];
    const auto* middle = static_cast<const uint8*>(readback.contents) + 4 * 256 + 4 * 4;
    if (command.status != MTLCommandBufferStatusCompleted ||
        middle[0] != 255 || middle[1] != 0 || middle[2] != 0 || middle[3] != 255) {
        throw std::runtime_error("Metal RHI triangle draw readback is not red");
    }
    std::cout << "RHI graphics draw and GPU color readback: success" << std::endl;
}

void CheckTessellationDraw() {
    using namespace Moer::Render;
    if (!RenderDevice::Get().SupportsTessellation()) return;
    constexpr std::string_view source = R"(
        #include <metal_stdlib>
        using namespace metal;
        struct Point { float3 position; };
        struct Output { float4 position [[position]]; float4 color; };
        kernel void patch_vertex(uint3 id [[thread_position_in_grid]],
                                 constant uint3& size [[buffer(30)]],
                                 device Point* output [[buffer(28)]]) {
            const float2 positions[3] = {
                float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0)
            };
            float2 position = positions[id.x];
            position.x = position.x * 0.5 + (id.y == 0 ? -0.5 : 0.5);
            output[id.y * size.x + id.x].position = float3(position, 0.0);
        }
        kernel void patch_hull(uint3 id [[thread_position_in_grid]],
                               device Point* output [[buffer(28)]],
                               constant uint* params [[buffer(29)]],
                               device MTLTriangleTessellationFactorsHalf* factors [[buffer(26)]],
                               const device Point* input [[buffer(22)]]) {
            output[id.x].position = input[id.x].position;
            if (id.x % params[0] == 0) {
                uint patch = id.x / params[0];
                factors[patch].edgeTessellationFactor[0] = half(2.0);
                factors[patch].edgeTessellationFactor[1] = half(2.0);
                factors[patch].edgeTessellationFactor[2] = half(2.0);
                factors[patch].insideTessellationFactor = half(2.0);
            }
        }
        [[patch(triangle, 3)]] vertex Output patch_domain(
            float3 barycentric [[position_in_patch]], uint patch [[patch_id]],
            const device Point* points [[buffer(22)]],
            const device MTLTriangleTessellationFactorsHalf* factors [[buffer(26)]]) {
            uint start = patch * 3;
            float3 position = points[start].position * barycentric.x +
                              points[start + 1].position * barycentric.y +
                              points[start + 2].position * barycentric.z;
            return {float4(position, 1.0), patch == 0 ?
                float4(1.0, 0.0, 0.0, 1.0) : float4(0.0, 1.0, 0.0, 1.0)};
        }
        fragment float4 patch_fragment(Output input [[stage_in]]) { return input.color; }
    )";
    std::vector<Moer::uint8> code(source.begin(), source.end());
    const auto stage = [&](const char* name, EShaderType type) {
        return SingleShaderInfo{.entry_point = name, .shader_data = code, .shader_type = type};
    };
    PipelineShaderInfo shaders{
        .shaders = {
            stage("patch_vertex", EShaderType::ST_VERTEX),
            stage("patch_hull", EShaderType::ST_HULL),
            stage("patch_domain", EShaderType::ST_DOMAIN),
            stage("patch_fragment", EShaderType::ST_FRAGMENT)
        }
    };
    GfxPsoCreateInfo info(
        RHIRasterizeInfo::Preset<Rast::CULL_NONE>(), VertexStream{},
        {RHIColorAttachmentInfo::Preset<>(PF_R8G8B8A8_UNORM)},
        RHIDepthStencilStateInfo::Preset(), PF_UNDEFINED,
        EPrimitiveTopology::PATCH_LIST
    );
    info.patch_control_points = 3;
    info.patch_control_point_stride = sizeof(float) * 4;
    PipelineHandle pipeline = RenderDevice::Get().CreatePipeline(std::move(info), std::move(shaders));
    RasterPipeline raster(pipeline);
    TextureRef texture = RenderDevice::Get().CreateTexture(
        Extent2D(8, 8), PF_R8G8B8A8_UNORM,
        ETextureUsageFlags::COLOR_ATTACHMENT | ETextureUsageFlags::TRANSFER_SRC
    );
    Moer::Array<MeshDrawData> meshes;
    meshes.emplace_back().EmplaceDraw(3, 0, 0, 2);
    CommandList draw(EQueueType::Graphics);
    CommandList::DrawDispatcher(raster, draw).Draw(
        Rect2D(0, 0, 8, 8), std::move(meshes),
        ColorAttachment{.target = texture.Get(), .action = AC_CLEAR_STORE,
                        .clear_color = {0, 0, 0, 1}}
    );
    RHIExecutor::Get().Submit(EQueueType::Graphics, draw.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    id<MTLTexture> native = (__bridge id<MTLTexture>)GetMetalNativeTexture(texture.Get());
    id<MTLBuffer> readback = [native.device
        newBufferWithLength:256 * 8 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> command = [[native.device newCommandQueue] commandBuffer];
    id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
    [blit copyFromTexture:native sourceSlice:0 sourceLevel:0
            sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(8, 8, 1)
                toBuffer:readback destinationOffset:0 destinationBytesPerRow:256
       destinationBytesPerImage:256 * 8];
    [blit endEncoding];
    [command commit];
    [command waitUntilCompleted];
    const auto* left  = static_cast<const uint8*>(readback.contents) + 4 * 256 + 2 * 4;
    const auto* right = static_cast<const uint8*>(readback.contents) + 4 * 256 + 6 * 4;
    if (command.status != MTLCommandBufferStatusCompleted ||
        left[0] != 255 || left[1] != 0 || left[2] != 0 || left[3] != 255 ||
        right[0] != 0 || right[1] != 255 || right[2] != 0 || right[3] != 255) {
        throw std::runtime_error("Metal tessellation patch draw produced incorrect pixels: left=" +
            std::to_string(left[0]) + "," + std::to_string(left[1]) + "," +
            std::to_string(left[2]) + "," + std::to_string(left[3]) +
            " right=" + std::to_string(right[0]) + "," +
            std::to_string(right[1]) + "," + std::to_string(right[2]) +
            "," + std::to_string(right[3]));
    }
    std::cout << "RHI two-patch tessellation draw and GPU color readback: success" << std::endl;
}

void CheckGraphicsMRT() {
    using namespace Moer::Render;
    constexpr std::string_view source = R"(
        #include <metal_stdlib>
        using namespace metal;
        struct VertexOutput { float4 position [[position]]; };
        struct FragmentOutput {
            float4 first [[color(0)]];
            float4 second [[color(1)]];
            float4 third [[color(2)]];
        };
        vertex VertexOutput draw_vertex(uint index [[vertex_id]]) {
            const float2 positions[3] = {float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0)};
            return {float4(positions[index], 0.0, 1.0)};
        }
        fragment FragmentOutput draw_fragment() {
            return {float4(1, 0, 0, 1), float4(0, 1, 0, 1), float4(0, 0, 1, 1)};
        }
    )";
    std::vector<Moer::uint8> code(source.begin(), source.end());
    SingleShaderInfo vertex{.entry_point = "draw_vertex", .shader_data = code,
                            .shader_type = EShaderType::ST_VERTEX};
    SingleShaderInfo fragment{.entry_point = "draw_fragment", .shader_data = code,
                              .shader_type = EShaderType::ST_FRAGMENT};
    PipelineShaderInfo shaders{.shaders = {vertex, fragment}};
    GfxPsoCreateInfo info(
        RHIRasterizeInfo::Preset<Rast::CULL_NONE>(), VertexStream{},
        {RHIColorAttachmentInfo::Preset<>(PF_R8G8B8A8_UNORM),
         RHIColorAttachmentInfo::Preset<>(PF_R8G8B8A8_UNORM),
         RHIColorAttachmentInfo::Preset<>(PF_R8G8B8A8_UNORM)}
    );
    PipelineHandle pipeline = RenderDevice::Get().CreatePipeline(std::move(info), std::move(shaders));
    RasterPipeline raster(pipeline);
    TextureRef targets[3];
    for (auto& target : targets) {
        target = RenderDevice::Get().CreateTexture(
            Extent2D(8, 8), PF_R8G8B8A8_UNORM,
            ETextureUsageFlags::COLOR_ATTACHMENT | ETextureUsageFlags::TRANSFER_SRC
        );
    }
    Moer::Array<MeshDrawData> meshes;
    meshes.emplace_back().EmplaceDraw(3, 0, 0);
    CommandList draw(EQueueType::Graphics);
    CommandList::DrawDispatcher(raster, draw).Draw(
        Rect2D(0, 0, 8, 8), std::move(meshes),
        ColorAttachment(targets[0]), ColorAttachment(targets[1]), ColorAttachment(targets[2])
    );
    RHIExecutor::Get().Submit(EQueueType::Graphics, draw.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    const uint8 expected[3][4] = {{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}};
    for (uint32 index = 0; index < 3; ++index) {
        id<MTLTexture> texture = (__bridge id<MTLTexture>)GetMetalNativeTexture(targets[index].Get());
        id<MTLBuffer> readback = [texture.device
            newBufferWithLength:256 * 8 options:MTLResourceStorageModeShared];
        id<MTLCommandQueue> queue = [texture.device newCommandQueue];
        id<MTLCommandBuffer> command = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
        [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0
                sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(8, 8, 1)
                    toBuffer:readback destinationOffset:0 destinationBytesPerRow:256
           destinationBytesPerImage:256 * 8];
        [blit endEncoding];
        [command commit];
        [command waitUntilCompleted];
        const auto* middle = static_cast<const uint8*>(readback.contents) + 4 * 256 + 4 * 4;
        if (command.status != MTLCommandBufferStatusCompleted ||
            std::memcmp(middle, expected[index], 4) != 0) {
            throw std::runtime_error("Metal MRT attachment readback differs from shader output");
        }
    }
    std::cout << "RHI three-attachment MRT draw and GPU readback: success" << std::endl;
}

void CheckGraphicsBindlessArguments() {
    using namespace Moer::Render;
    constexpr std::string_view source = R"(
        #include <metal_stdlib>
        using namespace metal;
        struct Set0 {
            device uint* values [[id(0)]];
            texture2d<float> color [[id(1)]];
            sampler linear [[id(2)]];
        };
        struct Set3 { device uint* indices [[id(0)]]; };
        struct Params { uint handle; };
        struct VertexOutput { float4 position [[position]]; };
        vertex VertexOutput draw_vertex(uint index [[vertex_id]],
                                       const device Set0& scalar [[buffer(0)]],
                                       const device Set3& table [[buffer(3)]],
                                       constant Params& params [[buffer(4)]]) {
            const float2 positions[3] = {float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0)};
            float scale = scalar.values[0] != 0 && table.indices[params.handle] != 0 ? 1.0 : 0.0;
            return {float4(positions[index] * scale, 0.0, 1.0)};
        }
        fragment float4 draw_fragment(const device Set0& scalar [[buffer(0)]],
                                      const device Set3& table [[buffer(3)]],
                                      constant Params& params [[buffer(4)]]) {
            return scalar.values[0] != 0 && table.indices[params.handle] != 0 ?
                scalar.color.sample(scalar.linear, float2(0.5, 0.5)) : float4(0, 0, 0, 1);
        }
    )";
    std::vector<Moer::uint8> code(source.begin(), source.end());
    ShaderParametersInfoMap reflection{};
    reflection.reflect_map["scalar"].GetSpirvReflection().data =
        ReflectParamInfo::Resource{.set = 0, .binding = 0, .count = 1, .custom_flag = {.active = 1}};
    reflection.reflect_map["color"].GetSpirvReflection().data =
        ReflectParamInfo::Resource{.set = 0, .binding = 1, .count = 1, .custom_flag = {.active = 1}};
    reflection.reflect_map["linear"].GetSpirvReflection().data =
        ReflectParamInfo::Resource{.set = 0, .binding = 2, .count = 1, .custom_flag = {.active = 1}};
    auto& bindless = reflection.reflect_map[std::string(ReflectParamInfo::bdls_name)]
                         .GetSpirvReflection()
                         .data.emplace<ReflectParamInfo::BindlessArray>();
    bindless.array = ReflectParamInfo::Bindless{
        .set = 3, .binding = 0, .custom_flag = {.active = 1}
    };
    reflection.reflect_map["params"].GetSpirvReflection().data = ReflectParamInfo::Constant{
        .offset = 0, .size = sizeof(uint32), .padded_size = sizeof(uint32), .custom_flag = {.active = 1}
    };
    SingleShaderInfo vertex{.entry_point = "draw_vertex", .shader_data = code,
                            .shader_type = EShaderType::ST_VERTEX,
                            .shader_param_map = &reflection};
    SingleShaderInfo fragment{.entry_point = "draw_fragment", .shader_data = code,
                              .shader_type = EShaderType::ST_FRAGMENT,
                              .shader_param_map = &reflection};
    PipelineShaderInfo shaders{.shaders = {vertex, fragment}};
    shaders.argument_metadata = BindlessGraphicsSmoke::GetArgumentMetadata();
    GfxPsoCreateInfo info(
        RHIRasterizeInfo::Preset<Rast::CULL_NONE>(), VertexStream{},
        {RHIColorAttachmentInfo::Preset<>(PF_R8G8B8A8_UNORM)}
    );
    PipelineHandle pipeline = RenderDevice::Get().CreatePipeline(std::move(info), std::move(shaders));
    RasterPipeline raster(pipeline);
    BindlessArrayRef array = RenderDevice::Get().CreateBindlessArray(8);
    BufferRef buffer = RenderDevice::Get().CreateBuffer(
        "Metal graphics bindless smoke", BufferInfo{4, 1, EBufferUsageFlags::UNORDERED_ACCESS}
    );
    BufferRef scalar = RenderDevice::Get().CreateBuffer(
        "Metal graphics scalar smoke", BufferInfo{1, sizeof(uint32), EBufferUsageFlags::CPU_VISIBLE | EBufferUsageFlags::UNORDERED_ACCESS}
    );
    id<MTLBuffer> native_scalar = (__bridge id<MTLBuffer>)GetMetalNativeBuffer(scalar.Get());
    *static_cast<uint32*>(native_scalar.contents) = 1;
    const uint32 handle                           = array->AllocateBuffer(buffer->GetView());
    TextureRef color = RenderDevice::Get().CreateTexture(
        Extent2D(1, 1), PF_R8G8B8A8_UNORM,
        ETextureUsageFlags::SAMPLED | ETextureUsageFlags::TRANSFER_DST
    );
    constexpr uint8 red_pixel[] = {255, 0, 0, 255};
    CommandList upload(EQueueType::Graphics);
    upload.CopyFrom(
        std::span<const Moer::byte>(
            reinterpret_cast<const Moer::byte*>(red_pixel), sizeof(red_pixel)),
        color->GetView()
    );
    RHIExecutor::Get().Submit(EQueueType::Graphics, upload.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    TextureRef target = RenderDevice::Get().CreateTexture(
        Extent2D(8, 8), PF_R8G8B8A8_UNORM,
        ETextureUsageFlags::COLOR_ATTACHMENT | ETextureUsageFlags::TRANSFER_SRC
    );
    TextureRef after_release = RenderDevice::Get().CreateTexture(
        Extent2D(8, 8), PF_R8G8B8A8_UNORM,
        ETextureUsageFlags::COLOR_ATTACHMENT | ETextureUsageFlags::TRANSFER_SRC
    );
    ArrayArguments args(5, 1, true);
    args.args[0] = scalar->GetView();
    args.args[1] = color->GetView();
    args.args[2] = Sampler(SF_LINEAR, SAM_CLAMP_TO_EDGE);
    args.args[3] = array;
    args.constants[0] = handle;
    Moer::Array<MeshDrawData> meshes;
    meshes.emplace_back().EmplaceDraw(3, 0, 0);
    CommandList draw(EQueueType::Graphics);
    draw.UpdateBindlessArray(array);
    CommandList::DrawDispatcher(raster, draw, std::move(args)).Draw(
        Rect2D(0, 0, 8, 8), std::move(meshes), ColorAttachment(target)
    );
    array->UnbindBuffer(handle);
    draw.UpdateBindlessArray(array);
    ArrayArguments after_args(5, 1, true);
    after_args.args[0] = scalar->GetView();
    after_args.args[1] = color->GetView();
    after_args.args[2] = Sampler(SF_LINEAR, SAM_CLAMP_TO_EDGE);
    after_args.args[3] = array;
    after_args.constants[0] = handle;
    Moer::Array<MeshDrawData> after_meshes;
    after_meshes.emplace_back().EmplaceDraw(3, 0, 0);
    CommandList::DrawDispatcher(raster, draw, std::move(after_args)).Draw(
        Rect2D(0, 0, 8, 8), std::move(after_meshes), ColorAttachment(after_release)
    );
    RHIExecutor::Get().Submit(EQueueType::Graphics, draw.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    id<MTLTexture> texture = (__bridge id<MTLTexture>)GetMetalNativeTexture(target.Get());
    id<MTLBuffer> readback = [texture.device
        newBufferWithLength:256 * 8 options:MTLResourceStorageModeShared];
    id<MTLTexture> after_texture =
        (__bridge id<MTLTexture>)GetMetalNativeTexture(after_release.Get());
    id<MTLBuffer> after_readback = [texture.device
        newBufferWithLength:256 * 8 options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> queue = [texture.device newCommandQueue];
    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
    [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0
            sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(8, 8, 1)
                toBuffer:readback destinationOffset:0 destinationBytesPerRow:256
       destinationBytesPerImage:256 * 8];
    [blit copyFromTexture:after_texture sourceSlice:0 sourceLevel:0
            sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(8, 8, 1)
                toBuffer:after_readback destinationOffset:0 destinationBytesPerRow:256
       destinationBytesPerImage:256 * 8];
    [blit endEncoding];
    [command commit];
    [command waitUntilCompleted];
    const auto* middle = static_cast<const uint8*>(readback.contents) + 4 * 256 + 4 * 4;
    const auto* after_middle =
        static_cast<const uint8*>(after_readback.contents) + 4 * 256 + 4 * 4;
    const uint8 red[]   = {255, 0, 0, 255};
    const uint8 black[] = {0, 0, 0, 0};
    if (command.status != MTLCommandBufferStatusCompleted ||
        std::memcmp(middle, red, 4) != 0 ||
        std::memcmp(after_middle, black, 4) != 0) {
        throw std::runtime_error(
            "Metal graphics ordered bindless updates failed: first=" +
            std::to_string(middle[0]) + "," + std::to_string(middle[1]) + "," +
            std::to_string(middle[2]) + "," + std::to_string(middle[3]) +
            " after=" + std::to_string(after_middle[0]) + "," +
            std::to_string(after_middle[1]) + "," +
            std::to_string(after_middle[2]) + "," +
            std::to_string(after_middle[3]));
    }
    std::cout << "RHI graphics scalar buffer, texture, sampler, ordered bindless updates, and constants: success"
              << std::endl;
}

void CheckIndexedGraphicsDraw(bool indirect) {
    using namespace Moer::Render;
    constexpr std::string_view source = R"(
        #include <metal_stdlib>
        using namespace metal;
        struct VertexInput {
            float2 position [[attribute(0)]];
            float4 color [[attribute(1)]];
            uint marker [[attribute(2)]];
        };
        struct VertexOutput { float4 position [[position]]; float4 color; };
        vertex VertexOutput indexed_vertex(VertexInput input [[stage_in]]) {
            return {float4(input.position, 0.0, 1.0),
                    input.marker == 0x12345678u ? input.color : float4(1.0, 0.0, 0.0, 1.0)};
        }
        fragment float4 indexed_fragment(VertexOutput input [[stage_in]]) {
            return input.color;
        }
    )";
    std::vector<Moer::uint8> code(source.begin(), source.end());
    SingleShaderInfo vertex{.entry_point = "indexed_vertex", .shader_data = code,
                            .shader_type = EShaderType::ST_VERTEX};
    SingleShaderInfo fragment{.entry_point = "indexed_fragment", .shader_data = code,
                              .shader_type = EShaderType::ST_FRAGMENT};
    PipelineShaderInfo shaders{.shaders = {vertex, fragment}};
    VertexStream stream;
    stream.EmplacePerVertex({Moer::Render::VertexElement(EVertexFormat::Float2),
                             Moer::Render::VertexElement(EVertexFormat::UByte4Normalized),
                             Moer::Render::VertexElement(EVertexFormat::UInt)});
    GfxPsoCreateInfo info(
        RHIRasterizeInfo::Preset<Rast::CULL_NONE>(), std::move(stream),
        {RHIColorAttachmentInfo::Preset<>(PF_R8G8B8A8_UNORM)}
    );
    RasterPipeline raster(RenderDevice::Get().CreatePipeline(std::move(info), std::move(shaders)));
    struct Vertex {
        float position[2];
        uint8  color[4];
        uint32 marker;
    };
    static_assert(sizeof(Vertex) == 16);
    constexpr Vertex vertices[] = {
        {{-1.0f, -1.0f}, {64, 128, 192, 255}, 0x12345678u},
        {{3.0f, -1.0f}, {64, 128, 192, 255}, 0x12345678u},
        {{-1.0f, 3.0f}, {64, 128, 192, 255}, 0x12345678u}
    };
    constexpr uint16 indices[]     = {99, 0, 1, 2};
    BufferRef vertex_buffer = RenderDevice::Get().CreateBuffer(
        "Metal indexed draw vertices",
        BufferInfo{sizeof(vertices), 1,
                   EBufferUsageFlags::VERTEX_BUFFER | EBufferUsageFlags::TRANSFER_DST}
    );
    BufferRef index_buffer = RenderDevice::Get().CreateBuffer(
        "Metal indexed draw indices",
        BufferInfo{sizeof(indices), 1,
                   EBufferUsageFlags::INDEX_BUFFER | EBufferUsageFlags::TRANSFER_DST}
    );
    CommandList upload(EQueueType::Graphics);
    upload.CopyFrom(
        std::span<const Moer::byte>(reinterpret_cast<const Moer::byte*>(vertices), sizeof(vertices)),
        vertex_buffer->GetView(0, sizeof(vertices))
    );
    upload.CopyFrom(
        std::span<const Moer::byte>(reinterpret_cast<const Moer::byte*>(indices), sizeof(indices)),
        index_buffer->GetView(0, sizeof(indices))
    );
    RHIExecutor::Get().Submit(EQueueType::Graphics, upload.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);

    TextureRef texture = RenderDevice::Get().CreateTexture(
        Extent2D(8, 8), PF_R8G8B8A8_UNORM,
        ETextureUsageFlags::COLOR_ATTACHMENT | ETextureUsageFlags::TRANSFER_SRC
    );
    MeshDrawData mesh;
    mesh.vtx_views.emplace_back(VertexBuffer{vertex_buffer.Get(), 0});
    mesh.idx_view = IndexBuffer{BufferView(index_buffer.Get(), 2, 3, 2), IET_UINT16};
    BufferRef argument_buffer;
    BufferRef count_buffer;
    if (indirect) {
        constexpr uint32 arguments[] = {3, 1, 0, 0, 0};
        argument_buffer = RenderDevice::Get().CreateBuffer(
            "Metal indexed indirect arguments",
            BufferInfo{sizeof(arguments), 1,
                EBufferUsageFlags::INDIRECT_BUFFER | EBufferUsageFlags::TRANSFER_DST}
        );
        count_buffer = RenderDevice::Get().CreateBuffer(
            "Metal indexed indirect count",
            BufferInfo{sizeof(uint32), 1, EBufferUsageFlags::INDIRECT_BUFFER | EBufferUsageFlags::UNORDERED_ACCESS}
        );
        CommandList arguments_upload(EQueueType::Graphics);
        arguments_upload.CopyFrom(
            std::span<const Moer::byte>(
                reinterpret_cast<const Moer::byte*>(arguments), sizeof(arguments)),
            argument_buffer->GetView()
        );
        RHIExecutor::Get().Submit(EQueueType::Graphics, arguments_upload.FinishRecording());
        RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
        mesh.DrawIndirect(argument_buffer->GetView(), count_buffer->GetView(), 1,
                          sizeof(arguments));
    } else {
        mesh.EmplaceDrawIndexed(0, 3, 0, 0);
    }
    Moer::Array<MeshDrawData> meshes;
    meshes.emplace_back(std::move(mesh));
    CommandList draw(EQueueType::Graphics);
    if (indirect) draw.ClearResource(count_buffer->GetView(), 1u);
    CommandList::DrawDispatcher(raster, draw).Draw(
        Rect2D(0, 0, 8, 8), std::move(meshes),
        ColorAttachment{.target = texture.Get(), .action = AC_CLEAR_STORE,
                        .clear_color = {0, 0, 0, 1}}
    );
    RHIExecutor::Get().Submit(EQueueType::Graphics, draw.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);

    id<MTLTexture> native = (__bridge id<MTLTexture>)GetMetalNativeTexture(texture.Get());
    id<MTLBuffer> readback = [native.device
        newBufferWithLength:256 * 8 options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> queue = [native.device newCommandQueue];
    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
    [blit copyFromTexture:native sourceSlice:0 sourceLevel:0
            sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(8, 8, 1)
                toBuffer:readback destinationOffset:0 destinationBytesPerRow:256
       destinationBytesPerImage:256 * 8];
    [blit endEncoding];
    [command commit];
    [command waitUntilCompleted];
    const auto* middle = static_cast<const uint8*>(readback.contents) + 4 * 256 + 4 * 4;
    if (command.status != MTLCommandBufferStatusCompleted ||
        middle[0] != 64 || middle[1] != 128 || middle[2] != 192 || middle[3] != 255) {
        throw std::runtime_error("Metal RHI mixed vertex format draw readback is incorrect");
    }
    std::cout << (indirect ? "RHI counted indexed indirect draw" : "RHI indexed graphics draw")
              << " with Float2/UByte4Normalized/UInt vertex fetch and GPU color readback: success" << std::endl;
}

void CheckDepthGraphicsDraw(EPixelFormat depth_format, bool depth_only_first = false) {
    using namespace Moer::Render;
    constexpr std::string_view source = R"(
        #include <metal_stdlib>
        using namespace metal;
        struct VertexOutput { float4 position [[position]]; };
        vertex VertexOutput front_vertex(uint index [[vertex_id]]) {
            const float2 positions[3] = {float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0)};
            return {float4(positions[index], 0.25, 1.0)};
        }
        vertex VertexOutput back_vertex(uint index [[vertex_id]]) {
            const float2 positions[3] = {float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0)};
            return {float4(positions[index], 0.75, 1.0)};
        }
        fragment float4 red_fragment() { return float4(1.0, 0.0, 0.0, 1.0); }
        fragment float4 green_fragment() { return float4(0.0, 1.0, 0.0, 1.0); }
        fragment void depth_fragment() {}
    )";
    std::vector<Moer::uint8> code(source.begin(), source.end());
    auto make_pipeline = [&](const char* vertex_entry, const char* fragment_entry, bool depth_only) {
        SingleShaderInfo vertex{.entry_point = vertex_entry, .shader_data = code,
                                .shader_type = EShaderType::ST_VERTEX};
        SingleShaderInfo fragment{.entry_point = fragment_entry, .shader_data = code,
                                  .shader_type = EShaderType::ST_FRAGMENT};
        PipelineShaderInfo shaders{.shaders = {vertex, fragment}};
        Moer::Array<RHIColorAttachmentInfo> color_attachments;
        if (!depth_only) color_attachments.emplace_back(RHIColorAttachmentInfo::Preset<>(PF_R8G8B8A8_UNORM));
        GfxPsoCreateInfo info(
            RHIRasterizeInfo::Preset<Rast::CULL_NONE>(), VertexStream{},
            std::move(color_attachments),
            RHIDepthStencilStateInfo(true, CO_LESS), depth_format
        );
        return RasterPipeline(RenderDevice::Get().CreatePipeline(std::move(info), std::move(shaders)));
    };
    RasterPipeline front = make_pipeline(
        "front_vertex", depth_only_first ? "depth_fragment" : "red_fragment", depth_only_first
    );
    RasterPipeline back = make_pipeline("back_vertex", "green_fragment", false);
    TextureRef color = RenderDevice::Get().CreateTexture(
        Extent2D(8, 8), PF_R8G8B8A8_UNORM,
        ETextureUsageFlags::COLOR_ATTACHMENT | ETextureUsageFlags::TRANSFER_SRC
    );
    TextureRef depth = RenderDevice::Get().CreateTexture(
        Extent2D(8, 8), depth_format, ETextureUsageFlags::DEPTH_STENCIL_ATTACHMENT
    );
    CommandList draw(EQueueType::Graphics);
    for (uint32 pass_index = 0; pass_index < 2; ++pass_index) {
        Moer::Array<MeshDrawData> meshes;
        meshes.emplace_back().EmplaceDraw(3, 0, 0);
        DepthAttachment depth_attachment(depth.Get());
        depth_attachment.action = pass_index == 0 ? AC_DS_CLEAR_STORE : AC_DS_LOAD_STORE;
        depth_attachment.clear_depth = 1.0f;
        if (pass_index == 0 && depth_only_first) {
            CommandList::DrawDispatcher(front, draw).Draw(
                Rect2D(0, 0, 8, 8), std::move(meshes), depth_attachment
            );
        } else {
            CommandList::DrawDispatcher(pass_index == 0 ? front : back, draw).Draw(
                Rect2D(0, 0, 8, 8), std::move(meshes), depth_attachment,
                ColorAttachment{.target = color.Get(),
                                .action = pass_index == 0 || depth_only_first ?
                                    AC_CLEAR_STORE : AC_LOAD_STORE,
                                .clear_color = {0, 0, 0, 1}}
            );
        }
    }
    RHIExecutor::Get().Submit(EQueueType::Graphics, draw.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);

    id<MTLTexture> native = (__bridge id<MTLTexture>)GetMetalNativeTexture(color.Get());
    id<MTLBuffer> readback = [native.device
        newBufferWithLength:256 * 8 options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> queue = [native.device newCommandQueue];
    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
    [blit copyFromTexture:native sourceSlice:0 sourceLevel:0
            sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(8, 8, 1)
                toBuffer:readback destinationOffset:0 destinationBytesPerRow:256
       destinationBytesPerImage:256 * 8];
    [blit endEncoding];
    [command commit];
    [command waitUntilCompleted];
    const auto* middle = static_cast<const uint8*>(readback.contents) + 4 * 256 + 4 * 4;
    if (command.status != MTLCommandBufferStatusCompleted ||
        middle[0] != (depth_only_first ? 0 : 255) || middle[1] != 0 ||
        middle[2] != 0 || middle[3] != 255) {
        throw std::runtime_error(
            "Metal RHI depth test did not reject the farther triangle: rgba=" +
            std::to_string(middle[0]) + "," + std::to_string(middle[1]) + "," +
            std::to_string(middle[2]) + "," + std::to_string(middle[3])
        );
    }
    std::cout << "RHI " << (depth_only_first ? "depth-only pass" : "depth attachment")
              << " and depth test (format "
              << static_cast<uint32>(depth_format) << "): success" << std::endl;
}

void CheckComputePipeline() {
    using namespace Moer::Render;
    constexpr std::string_view source = R"(
        #include <metal_stdlib>
        using namespace metal;
        kernel void compute_main(device uint* values [[buffer(0)]],
                                 uint index [[thread_position_in_grid]]) {
            values[index] += 7;
        }
    )";
    std::vector<Moer::uint8> code(source.begin(), source.end());
    SingleShaderInfo compute{.entry_point = "compute_main", .shader_data = code,
                             .shader_type = EShaderType::ST_COMPUTE};
    PipelineShaderInfo shaders{.shaders = {compute}};
    PipelineHandle pipeline = RenderDevice::Get().CreatePipeline(std::move(shaders));
    id<MTLComputePipelineState> native =
        (__bridge id<MTLComputePipelineState>)GetMetalNativeComputePipeline(pipeline);
    if (!pipeline.IsValid() || native == nil) {
        throw std::runtime_error("Metal compute pipeline was not created");
    }
    uint32                       input[] = {1, 2, 3, 4};
    id<MTLBuffer> values = [native.device newBufferWithBytes:input length:sizeof(input)
                                                    options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> queue = [native.device newCommandQueue];
    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLComputeCommandEncoder> encoder = [command computeCommandEncoder];
    [encoder setComputePipelineState:native];
    [encoder setBuffer:values offset:0 atIndex:0];
    [encoder dispatchThreads:MTLSizeMake(4, 1, 1)
      threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
    [encoder endEncoding];
    [command commit];
    [command waitUntilCompleted];
    const uint32 expected[] = {8, 9, 10, 11};
    if (command.status != MTLCommandBufferStatusCompleted ||
        std::memcmp(values.contents, expected, sizeof(expected)) != 0) {
        throw std::runtime_error("Metal compute pipeline dispatch returned the wrong values");
    }
    pipeline = {};
    std::cout << "native Metal compute pipeline creation and dispatch: success" << std::endl;
}

void CheckRHIComputeDispatch() {
    using namespace Moer::Render;
    constexpr std::string_view source = R"(
        #include <metal_stdlib>
        using namespace metal;
        struct SmokeSet0 { device uint* values [[id(0)]]; };
        kernel void compute_main(constant SmokeSet0& resources [[buffer(0)]],
                                 constant uint& increment [[buffer(1)]],
                                 uint index [[thread_position_in_grid]]) {
            resources.values[index] += increment;
        }
    )";
    std::vector<Moer::uint8> code(source.begin(), source.end());
    ShaderParametersInfoMap reflection{};
    auto&                      buffer_info = reflection.reflect_map["values"].GetSpirvReflection();
    buffer_info.data = ReflectParamInfo::Resource{
        .set = 0, .binding = 0, .count = 1, .custom_flag = {.active = 1}
    };
    auto& constant_info = reflection.reflect_map["increment"].GetSpirvReflection();
    constant_info.data  = ReflectParamInfo::Constant{
        .offset = 0, .size = sizeof(uint32), .padded_size = sizeof(uint32), .custom_flag = {.active = 1}
    };
    SingleShaderInfo compute{
        .entry_point = "compute_main", .shader_data = code,
        .shader_type = EShaderType::ST_COMPUTE, .shader_param_map = &reflection,
        .compute_local_size = Moer::uint3{4, 1, 1}
    };
    PipelineShaderInfo shaders{.shaders = {compute}};
    shaders.argument_metadata = ScalarComputeSmoke::GetArgumentMetadata();
    PipelineHandle pipeline = RenderDevice::Get().CreatePipeline(std::move(shaders));
    BufferRef      buffer     = RenderDevice::Get().CreateBuffer(
        "Metal compute dispatch smoke", BufferInfo{4, sizeof(uint32), EBufferUsageFlags::CPU_VISIBLE | EBufferUsageFlags::UNORDERED_ACCESS}
    );
    id<MTLBuffer> native = (__bridge id<MTLBuffer>)GetMetalNativeBuffer(buffer.Get());
    const uint32  input[] = {1, 2, 3, 4};
    std::memcpy(native.contents, input, sizeof(input));
    ArrayArguments args(2, 1, false);
    args.args[0] = buffer->GetView();
    args.constants[0] = 7;
    Moer::Array<Moer::UniquePtr<Command>> commands;
    commands.emplace_back(Moer::MakeUnique<DispatchCmd>(
        std::move(args), pipeline, Moer::uint3{1, 1, 1}, ProfileSection("Other")));
    CmdSubmit submit(std::move(commands), {}, {}, {});
    RHIExecutor::Get().Submit(EQueueType::Graphics, std::move(submit));
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    const uint32 expected[] = {8, 9, 10, 11};
    if (std::memcmp(native.contents, expected, sizeof(expected)) != 0) {
        throw std::runtime_error("Metal RHI compute dispatch returned the wrong values");
    }
    pipeline = {};
    std::cout << "RHI compute dispatch with argument buffer and constants: success" << std::endl;
}

void CheckRHIComputeTextureViews() {
    using namespace Moer::Render;
    constexpr std::string_view source = R"(
        #include <metal_stdlib>
        using namespace metal;
        struct SmokeSet0 {
            texture2d<float, access::read> src [[id(0)]];
            texture2d<float, access::write> dst [[id(1)]];
        };
        kernel void compute_main(constant SmokeSet0& resources [[buffer(0)]]) {
            resources.dst.write(resources.src.read(uint2(0, 0)), uint2(0, 0));
        }
    )";
    std::vector<Moer::uint8> code(source.begin(), source.end());
    ShaderParametersInfoMap reflection{};
    reflection.reflect_map["src"].GetSpirvReflection().data =
        ReflectParamInfo::Resource{.set = 0, .binding = 0, .count = 1, .custom_flag = {.active = 1}};
    reflection.reflect_map["dst"].GetSpirvReflection().data =
        ReflectParamInfo::Resource{.set = 0, .binding = 1, .count = 1, .custom_flag = {.active = 1}};
    SingleShaderInfo compute{
        .entry_point = "compute_main", .shader_data = code,
        .shader_type = EShaderType::ST_COMPUTE, .shader_param_map = &reflection,
        .compute_local_size = Moer::uint3{1, 1, 1}
    };
    PipelineShaderInfo shaders{.shaders = {compute}};
    shaders.argument_metadata = TextureComputeSmoke::GetArgumentMetadata();
    PipelineHandle pipeline = RenderDevice::Get().CreatePipeline(std::move(shaders));
    TextureRef src = RenderDevice::Get().CreateTexture(
        Extent2D(2, 2), PF_R32_SFLOAT,
        ETextureUsageFlags::SAMPLED | ETextureUsageFlags::TRANSFER_DST
    );
    TextureRef dst = RenderDevice::Get().CreateTexture(
        Extent2D(2, 2), PF_R32_SFLOAT,
        ETextureUsageFlags::UNORDERED_ACCESS | ETextureUsageFlags::TRANSFER_SRC, 2
    );
    constexpr float values[] = {0.75f, 0.0f, 0.0f, 0.0f};
    CommandList upload(EQueueType::Graphics);
    upload.CopyFrom(
        std::span<const Moer::byte>(
            reinterpret_cast<const Moer::byte*>(values), sizeof(values)),
        src->GetView()
    );
    RHIExecutor::Get().Submit(EQueueType::Graphics, upload.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    ArrayArguments args(2, 0, false);
    args.args[0] = src->GetView();
    args.args[1] = dst->GetView(1, 1);
    Moer::Array<Moer::UniquePtr<Command>> commands;
    commands.emplace_back(Moer::MakeUnique<DispatchCmd>(
        std::move(args), pipeline, Moer::uint3{1, 1, 1}, ProfileSection("Other")));
    CmdSubmit submit(std::move(commands), {}, {}, {});
    RHIExecutor::Get().Submit(EQueueType::Graphics, std::move(submit));
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    id<MTLTexture> native = (__bridge id<MTLTexture>)GetMetalNativeTexture(dst.Get());
    id<MTLBuffer> readback = [native.device
        newBufferWithLength:256 options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> queue = [native.device newCommandQueue];
    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
    [blit copyFromTexture:native sourceSlice:0 sourceLevel:1
            sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(1, 1, 1)
                toBuffer:readback destinationOffset:0 destinationBytesPerRow:256
       destinationBytesPerImage:256];
    [blit endEncoding];
    [command commit];
    [command waitUntilCompleted];
    if (command.status != MTLCommandBufferStatusCompleted ||
        *static_cast<const float*>(readback.contents) != values[0]) {
        throw std::runtime_error("Metal RHI compute texture mip view readback failed");
    }
    pipeline = {};
    std::cout << "RHI compute texture argument and mip view: success" << std::endl;
}

void CheckRHIComputeTexelBuffers() {
    using namespace Moer::Render;
    constexpr std::string_view source = R"(
        #include <metal_stdlib>
        using namespace metal;
        struct SmokeSet0 {
            texture2d<uint, access::read> histogram [[id(0)]];
            texture2d<uint, access::read_write> exposure [[id(1)]];
        };
        kernel void compute_main(constant SmokeSet0& resources [[buffer(0)]]) {
            uint value = resources.histogram.read(uint2(0, 0)).x;
            resources.exposure.write(uint4(value + 1), uint2(0, 0));
        }
    )";
    std::vector<Moer::uint8> code(source.begin(), source.end());
    ShaderParametersInfoMap reflection{};
    reflection.reflect_map["histogram"].GetSpirvReflection().data = ReflectParamInfo::Resource{
        .set         = 0,
        .binding     = 0,
        .count       = 1,
        .desc_type   = VDT_UNIFORM_TEXEL_BUFFER,
        .custom_flag = {.active = 1}
    };
    reflection.reflect_map["exposure"].GetSpirvReflection().data = ReflectParamInfo::Resource{
        .set         = 0,
        .binding     = 1,
        .count       = 1,
        .desc_type   = VDT_STORAGE_TEXEL_BUFFER,
        .custom_flag = {.active = 1}
    };
    SingleShaderInfo compute{
        .entry_point = "compute_main", .shader_data = code,
        .shader_type = EShaderType::ST_COMPUTE, .shader_param_map = &reflection,
        .compute_local_size = Moer::uint3{1, 1, 1}
    };
    PipelineShaderInfo shaders{.shaders = {compute}};
    shaders.argument_metadata = HistogramComputeSmoke::GetArgumentMetadata();
    PipelineHandle pipeline = RenderDevice::Get().CreatePipeline(std::move(shaders));
    BufferRef      histogram  = RenderDevice::Get().CreateBuffer<uint32>(
        "Metal histogram texel buffer", 256, EBufferUsageFlags::UNORDERED_ACCESS | EBufferUsageFlags::TEXTURE_BUFFER | EBufferUsageFlags::TRANSFER_DST
    );
    BufferRef exposure = RenderDevice::Get().CreateBuffer<uint32>(
        "Metal exposure texel buffer", 1, EBufferUsageFlags::UNORDERED_ACCESS | EBufferUsageFlags::TEXTURE_BUFFER | EBufferUsageFlags::CPU_VISIBLE
    );
    constexpr uint32 input = 41;
    CommandList upload(EQueueType::Graphics);
    upload.CopyFrom(
        std::span<const Moer::byte>(
            reinterpret_cast<const Moer::byte*>(&input), sizeof(input)),
        histogram->GetView(0, sizeof(input))
    );
    RHIExecutor::Get().Submit(EQueueType::Graphics, upload.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    ArrayArguments args(2, 0, false);
    args.args[0] = histogram->GetView();
    args.args[1] = exposure->GetView();
    Moer::Array<Moer::UniquePtr<Command>> commands;
    commands.emplace_back(Moer::MakeUnique<DispatchCmd>(
        std::move(args), pipeline, Moer::uint3{1, 1, 1}, ProfileSection("Other")));
    RHIExecutor::Get().Submit(EQueueType::Graphics,
                              CmdSubmit(std::move(commands), {}, {}, {}));
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    id<MTLBuffer> native = (__bridge id<MTLBuffer>)GetMetalNativeBuffer(exposure.Get());
    if (*static_cast<const uint32*>(native.contents) != 42) {
        throw std::runtime_error("Metal RHI texel buffer compute result was not 42");
    }
    pipeline = {};
    std::cout << "RHI compute R32Uint texel buffer read/write: success" << std::endl;
}

void CheckRHIComputeBindlessTexture() {
    using namespace Moer::Render;
    constexpr std::string_view source = R"(
        #include <metal_stdlib>
        using namespace metal;
        template<typename T> struct spvDescriptor { T value; };
        template<typename T> struct spvDescriptorArray {
            spvDescriptorArray(const device spvDescriptor<T>* p) : ptr(&p->value) {}
            const device T& operator[](size_t i) const { return ptr[i]; }
            const device T* ptr;
        };
        struct Set0 { device float4* output [[id(0)]]; };
        struct Set1 { const device uint* handles [[id(0)]]; };
        struct Set2 { spvDescriptor<texture2d<float>> textures [[id(0)]][1]; };
        struct Set3 { spvDescriptor<sampler> samplers [[id(0)]][1]; };
        struct Params { uint handle; };
        kernel void compute_main(
            const device Set0& scalar [[buffer(0)]],
            const device Set1& set1 [[buffer(1)]],
            const device Set2& set2 [[buffer(2)]],
            const device Set3& set3 [[buffer(3)]],
            constant Params& params [[buffer(4)]]) {
            uint packed = set1.handles[params.handle];
            spvDescriptorArray<texture2d<float>> textures{set2.textures};
            spvDescriptorArray<sampler> samplers{set3.samplers};
            scalar.output[0] = textures[packed >> 8].sample(
                samplers[packed & 255], float2(0.5, 0.5));
        }
    )";
    std::vector<Moer::uint8> code(source.begin(), source.end());
    ShaderParametersInfoMap reflection{};
    reflection.reflect_map["output"].GetSpirvReflection().data =
        ReflectParamInfo::Resource{.set = 0, .binding = 0, .count = 1, .custom_flag = {.active = 1}};
    auto& bindless = reflection.reflect_map[std::string(ReflectParamInfo::bdls_name)]
                         .GetSpirvReflection()
                         .data.emplace<ReflectParamInfo::BindlessArray>();
    bindless.array = ReflectParamInfo::Bindless{
        .set = 1, .binding = 0, .custom_flag = {.active = 1}
    };
    bindless.image = ReflectParamInfo::Bindless{
        .set = 2, .binding = 0, .custom_flag = {.active = 1}
    };
    bindless.sampler = ReflectParamInfo::Bindless{
        .set = 3, .binding = 0, .custom_flag = {.active = 1}
    };
    reflection.reflect_map["params"].GetSpirvReflection().data = ReflectParamInfo::Constant{
        .offset = 0, .size = sizeof(uint32), .padded_size = sizeof(uint32), .custom_flag = {.active = 1}
    };
    SingleShaderInfo compute{
        .entry_point = "compute_main", .shader_data = code,
        .shader_type = EShaderType::ST_COMPUTE, .shader_param_map = &reflection,
        .compute_local_size = Moer::uint3{1, 1, 1}
    };
    PipelineShaderInfo shaders{.shaders = {compute}};
    shaders.argument_metadata = BindlessComputeSmoke::GetArgumentMetadata();
    PipelineHandle pipeline = RenderDevice::Get().CreatePipeline(std::move(shaders));
    BufferRef output = RenderDevice::Get().CreateBuffer<Moer::float4>(
        "Metal compute bindless output", 1,
        EBufferUsageFlags::CPU_VISIBLE | EBufferUsageFlags::UNORDERED_ACCESS
    );
    TextureRef color = RenderDevice::Get().CreateTexture(
        Extent2D(1, 1), PF_R8G8B8A8_UNORM,
        ETextureUsageFlags::SAMPLED | ETextureUsageFlags::TRANSFER_DST
    );
    constexpr uint8 pixel[] = {64, 128, 192, 255};
    CommandList upload(EQueueType::Graphics);
    upload.CopyFrom(
        std::span<const Moer::byte>(reinterpret_cast<const Moer::byte*>(pixel), sizeof(pixel)),
        color->GetView()
    );
    RHIExecutor::Get().Submit(EQueueType::Graphics, upload.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    BindlessArrayRef array = RenderDevice::Get().CreateBindlessArray(8);
    const uint32     handle = array->AllocateSampledTexture(color->GetView(), Sampler(SF_LINEAR, SAM_CLAMP_TO_EDGE));
    CommandList update(EQueueType::Graphics);
    update.UpdateBindlessArray(array);
    RHIExecutor::Get().Submit(EQueueType::Graphics, update.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    ArrayArguments args(3, 1, true);
    args.args[0] = output->GetView();
    args.args[1] = array;
    args.constants[0] = handle;
    Moer::Array<Moer::UniquePtr<Command>> commands;
    commands.emplace_back(Moer::MakeUnique<DispatchCmd>(
        std::move(args), pipeline, Moer::uint3{1, 1, 1}, ProfileSection("Other")));
    RHIExecutor::Get().Submit(EQueueType::Graphics,
                              CmdSubmit(std::move(commands), {}, {}, {}));
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    auto* native = (__bridge id<MTLBuffer>)GetMetalNativeBuffer(output.Get());
    const float* result = static_cast<const float*>(native.contents);
    if (std::abs(result[0] - 64.0f / 255.0f) > 0.01f ||
        std::abs(result[1] - 128.0f / 255.0f) > 0.01f ||
        std::abs(result[2] - 192.0f / 255.0f) > 0.01f ||
        std::abs(result[3] - 1.0f) > 0.01f) {
        throw std::runtime_error("Metal RHI compute bindless texture result differs from upload");
    }
    pipeline = {};
    std::cout << "RHI compute bindless texture and sampler: success" << std::endl;
}

void CheckGraphicsUploads() {
    using namespace Moer::Render;
    constexpr NSUInteger width = 7;
    constexpr NSUInteger height = 5;
    std::vector<uint8>   pixels(width * height * 4);
    std::vector<uint8>   values(20);
    for (size_t i = 0; i < pixels.size(); ++i)
        pixels[i] = uint8(i * 13);
    for (size_t i = 0; i < values.size(); ++i)
        values[i] = uint8(i * 9);
    TextureRef texture = RenderDevice::Get().CreateTexture(
        Extent2D(width, height), PF_R8G8B8A8_UNORM,
        ETextureUsageFlags::SAMPLED | ETextureUsageFlags::TRANSFER_DST
    );
    BufferRef buffer = RenderDevice::Get().CreateBuffer(
        "Metal graphics upload buffer", BufferInfo{64, 1, EBufferUsageFlags::TRANSFER_DST}
    );
    CommandList upload(EQueueType::Graphics);
    upload.CopyFrom(
        std::span<const Moer::byte>(reinterpret_cast<const Moer::byte*>(pixels.data()), pixels.size()),
        texture->GetView()
    );
    upload.CopyFrom(
        std::span<const Moer::byte>(reinterpret_cast<const Moer::byte*>(values.data()), values.size()),
        buffer->GetView(8, values.size())
    );
    RHIExecutor::Get().Submit(EQueueType::Graphics, upload.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);

    id<MTLTexture> native_texture = (__bridge id<MTLTexture>)GetMetalNativeTexture(texture.Get());
    id<MTLBuffer> native_buffer = (__bridge id<MTLBuffer>)GetMetalNativeBuffer(buffer.Get());
    constexpr NSUInteger row_bytes = 256;
    id<MTLBuffer> texture_readback = [native_texture.device
        newBufferWithLength:row_bytes * height options:MTLResourceStorageModeShared];
    id<MTLBuffer> buffer_readback = [native_texture.device
        newBufferWithLength:64 options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> queue = [native_texture.device newCommandQueue];
    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
    [blit copyFromTexture:native_texture sourceSlice:0 sourceLevel:0
            sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(width, height, 1)
                toBuffer:texture_readback destinationOffset:0 destinationBytesPerRow:row_bytes
       destinationBytesPerImage:row_bytes * height];
    [blit copyFromBuffer:native_buffer sourceOffset:0
               toBuffer:buffer_readback destinationOffset:0 size:64];
    [blit endEncoding];
    [command commit];
    [command waitUntilCompleted];
    if (command.status != MTLCommandBufferStatusCompleted) {
        throw std::runtime_error("Metal graphics upload readback failed");
    }
    const auto* texture_bytes = static_cast<const uint8*>(texture_readback.contents);
    for (NSUInteger row = 0; row < height; ++row) {
        if (std::memcmp(texture_bytes + row * row_bytes, pixels.data() + row * width * 4,
                        width * 4) != 0) {
            throw std::runtime_error("Metal graphics texture upload differs from input");
        }
    }
    if (std::memcmp(static_cast<const uint8*>(buffer_readback.contents) + 8, values.data(), values.size()) != 0) {
        throw std::runtime_error("Metal graphics buffer upload differs from input");
    }
    std::cout << "graphics queue texture and buffer upload/readback: success" << std::endl;
}

void CheckMipTexture() {
    using namespace Moer::Render;
    constexpr NSUInteger mip = 2;
    constexpr NSUInteger width = 4;
    constexpr NSUInteger height = 2;
    TextureRef texture = RenderDevice::Get().CreateTexture(
        Extent2D(16, 8), PF_R8G8B8A8_UNORM,
        ETextureUsageFlags::SAMPLED | ETextureUsageFlags::TRANSFER_DST, 4
    );
    id<MTLTexture> native = (__bridge id<MTLTexture>)GetMetalNativeTexture(texture.Get());
    if (native.mipmapLevelCount != 4 || texture->GetMipByteSize(mip) != width * height * 4) {
        throw std::runtime_error("Metal mip texture allocation is incorrect");
    }
    std::vector<uint8> pixels(width * height * 4);
    for (size_t i = 0; i < pixels.size(); ++i)
        pixels[i] = uint8(i * 7);
    CommandList upload(EQueueType::Graphics);
    upload.CopyFrom(
        std::span<const Moer::byte>(reinterpret_cast<const Moer::byte*>(pixels.data()), pixels.size()),
        texture->GetView(mip)
    );
    RHIExecutor::Get().Submit(EQueueType::Graphics, upload.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);

    id<MTLBuffer> readback = [native.device
        newBufferWithLength:256 * height options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> queue = [native.device newCommandQueue];
    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
    [blit copyFromTexture:native sourceSlice:0 sourceLevel:mip
            sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(width, height, 1)
                toBuffer:readback destinationOffset:0 destinationBytesPerRow:256
       destinationBytesPerImage:256 * height];
    [blit endEncoding];
    [command commit];
    [command waitUntilCompleted];
    const auto* output = static_cast<const uint8*>(readback.contents);
    if (command.status != MTLCommandBufferStatusCompleted ||
        std::memcmp(output, pixels.data(), width * 4) != 0 ||
        std::memcmp(output + 256, pixels.data() + width * 4, width * 4) != 0) {
        throw std::runtime_error("Metal nonzero mip upload/readback differs from input");
    }
    std::cout << "mip texture allocation and level 2 upload/readback: success" << std::endl;
}

void CheckLayeredTextures() {
    using namespace Moer::Render;
    struct Case {
        TextureRef texture;
        MTLTextureType type;
        NSUInteger layer;
    };
    const Case cases[] = {
        {RenderDevice::Get().CreateTexture(
            Extent2D(8, 8), PF_R8G8B8A8_UNORM,
            ETextureUsageFlags::SAMPLED | ETextureUsageFlags::TRANSFER_DST, 2, 3
        ), MTLTextureType2DArray, 2},
        {RenderDevice::Get().CreateCubeMap(
            "Metal smoke cube", Extent2D(8, 8), PF_R8G8B8A8_UNORM,
            ETextureUsageFlags::SAMPLED | ETextureUsageFlags::TRANSFER_DST, 2
        ), MTLTextureTypeCube, 5},
    };
    constexpr NSUInteger width = 4;
    constexpr NSUInteger height = 4;
    for (const Case& item : cases) {
        id<MTLTexture> native = (__bridge id<MTLTexture>)GetMetalNativeTexture(item.texture.Get());
        if (native.textureType != item.type || native.mipmapLevelCount != 2) {
            throw std::runtime_error("Metal layered texture allocation is incorrect");
        }
        std::vector<uint8> pixels(width * height * 4);
        for (size_t i = 0; i < pixels.size(); ++i)
            pixels[i] = uint8(i * 3 + item.layer);
        CommandList upload(EQueueType::Graphics);
        upload.CopyFrom(
            std::span<const Moer::byte>(reinterpret_cast<const Moer::byte*>(pixels.data()), pixels.size()),
            item.texture->GetView(1).Slice(item.layer)
        );
        RHIExecutor::Get().Submit(EQueueType::Graphics, upload.FinishRecording());
        RHIExecutor::Get().Sync(ERHISyncDepth::RHI);

        id<MTLBuffer> readback = [native.device
            newBufferWithLength:256 * height options:MTLResourceStorageModeShared];
        id<MTLCommandQueue> queue = [native.device newCommandQueue];
        id<MTLCommandBuffer> command = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
        [blit copyFromTexture:native sourceSlice:item.layer sourceLevel:1
                sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(width, height, 1)
                    toBuffer:readback destinationOffset:0 destinationBytesPerRow:256
           destinationBytesPerImage:256 * height];
        [blit endEncoding];
        [command commit];
        [command waitUntilCompleted];
        if (command.status != MTLCommandBufferStatusCompleted) {
            throw std::runtime_error("Metal layered texture readback failed");
        }
        const auto* output = static_cast<const uint8*>(readback.contents);
        for (NSUInteger row = 0; row < height; ++row) {
            if (std::memcmp(output + row * 256, pixels.data() + row * width * 4,
                            width * 4) != 0) {
                throw std::runtime_error("Metal layered texture upload differs from input");
            }
        }
    }
    BindlessArrayRef bindless = RenderDevice::Get().CreateBindlessArray(16);
    const Sampler sampler(SF_LINEAR, SAM_CLAMP_TO_EDGE);
    const uint32     cube_base   = bindless->AllocateSampledTexture(cases[1].texture->GetView(), sampler);
    const uint32     cube_mip    = bindless->AllocateSampledTexture(cases[1].texture->GetView(1), sampler);
    const uint32     cube_face   = bindless->AllocateSampledTexture(cases[1].texture->GetView(1).Slice(5), sampler);
    const uint32     array_layer = bindless->AllocateSampledTexture(cases[0].texture->GetView(1).Slice(2), sampler);
    CommandList update(EQueueType::Graphics);
    update.UpdateBindlessArray(bindless);
    RHIExecutor::Get().Submit(EQueueType::Graphics, update.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    id<MTLBuffer> table = (__bridge id<MTLBuffer>)GetMetalNativeBindlessArgumentBuffer(bindless.Get(), 2);
    const auto*   ids   = static_cast<const uint64*>(table.contents);
    if (ids[cube_base] == 0 || ids[cube_mip] == 0 || ids[cube_face] == 0 ||
        ids[array_layer] == 0 || ids[cube_base] == ids[cube_mip] ||
        ids[cube_mip] == ids[cube_face]) {
        throw std::runtime_error("Metal layered bindless texture views are incorrect");
    }
    std::cout << "2D array and cube texture allocation and subresource upload: success" << std::endl;
}

Moer::Render::TextureRef ClearAndCheckTexture(int width, int height) {
    using namespace Moer::Render;
    TextureRef texture = RenderDevice::Get().CreateTexture(
        Extent2D(width, height), PF_R8G8B8A8_UNORM,
        ETextureUsageFlags::COLOR_ATTACHMENT | ETextureUsageFlags::TRANSFER_SRC
    );
    id<MTLTexture> native = (__bridge id<MTLTexture>)GetMetalNativeTexture(texture.Get());
    if (native == nil) throw std::runtime_error("Metal texture bridge failed");
    id<MTLCommandQueue> queue = [native.device newCommandQueue];

    CommandList clear(EQueueType::Graphics);
    clear.ClearResource(texture->GetView(), Moer::float4{0.08f, 0.4f, 0.75f, 1.0f});
    RHIExecutor::Get().Submit(EQueueType::Graphics, clear.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);

    const NSUInteger row_bytes = ((static_cast<NSUInteger>(width) * 4 + 255) / 256) * 256;
    id<MTLBuffer> readback = [native.device newBufferWithLength:row_bytes * height
                                                       options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
    [blit copyFromTexture:native sourceSlice:0 sourceLevel:0
            sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(width, height, 1)
                toBuffer:readback destinationOffset:0 destinationBytesPerRow:row_bytes
       destinationBytesPerImage:row_bytes * height];
    [blit endEncoding];
    [command commit];
    [command waitUntilCompleted];
    const auto* pixel = static_cast<const uint8*>(readback.contents);
    if (command.status != MTLCommandBufferStatusCompleted ||
        pixel[0] < 15 || pixel[0] > 30 ||
        pixel[1] < 95 || pixel[1] > 110 ||
        pixel[2] < 185 || pixel[2] > 200 || pixel[3] != 255) {
        throw std::runtime_error("Metal clear readback has an unexpected color");
    }
    std::cout << "clear/readback " << width << "x" << height << ": "
              << int(pixel[0]) << "," << int(pixel[1]) << ","
              << int(pixel[2]) << "," << int(pixel[3]) << std::endl;
    return texture;
}

void UploadAndCheckTexture(
    EPixelFormat           format,
    ETextureUsageFlags     usage,
    std::span<const uint8> input,
    size_t                 pixel_stride
) {
    using namespace Moer::Render;
    constexpr int width = 7;
    constexpr int height = 5;
    if (input.size_bytes() != width * height * pixel_stride) {
        throw std::runtime_error("Metal upload test input has the wrong size");
    }
    TextureRef texture = RenderDevice::Get().CreateTexture(Extent2D(width, height), format, usage);
    FenceRef copy_fence = RenderDevice::Get().GetCopyQueue().GetFenceHandle();
    const uint64 before_upload = copy_fence->GetValue();
    CommandList upload(EQueueType::Copy);
    upload.CopyFrom(
        std::span<const Moer::byte>(reinterpret_cast<const Moer::byte*>(input.data()), input.size()),
        texture->GetView()
    );
    RHIExecutor::Get().Submit(EQueueType::Copy, upload.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    const uint64 after_upload = copy_fence->GetValue();
    if (after_upload <= before_upload ||
        !copy_fence->WaitSubmitted(after_upload) || copy_fence->IsRejected(after_upload)) {
        throw std::runtime_error("Metal copy fence did not complete the upload");
    }

    TextureRef copied = RenderDevice::Get().CreateTexture(Extent2D(width, height), format, usage);
    CommandList copy(EQueueType::Copy);
    copy.CopyFrom(texture->GetView(), copied->GetView());
    RHIExecutor::Get().Submit(EQueueType::Copy, copy.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    const uint64 after_copy = copy_fence->GetValue();
    if (after_copy <= after_upload ||
        !copy_fence->WaitSubmitted(after_copy) || copy_fence->IsRejected(after_copy)) {
        throw std::runtime_error("Metal copy fence did not complete the texture copy");
    }

    Moer::Array<ExportTexture> exports;
    exports.emplace_back(copied->GetView(), ETextureState::SAMPLE);
    CommandList export_command(EQueueType::Copy);
    export_command.ExportResourcesToQueue(EQueueType::Graphics, std::move(exports), {});
    RHIExecutor::Get().Submit(EQueueType::Copy, export_command.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);

    Moer::Array<ImportTexture> imports;
    imports.emplace_back(copied->GetView(), ETextureState::SAMPLE);
    CommandList import_command(EQueueType::Graphics);
    import_command.ImportResourcesFromQueue(EQueueType::Copy, std::move(imports), {});
    RHIExecutor::Get().Submit(
        EQueueType::Graphics, import_command.FinishRecording().Wait(copy_fence, after_copy)
    );
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);

    id<MTLTexture> native = (__bridge id<MTLTexture>)GetMetalNativeTexture(copied.Get());
    if (native == nil) throw std::runtime_error("Metal upload texture bridge failed");
    const NSUInteger row_bytes = (width * pixel_stride + 255) & ~NSUInteger(255);
    id<MTLBuffer> readback = [native.device newBufferWithLength:row_bytes * height
                                                       options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> queue = [native.device newCommandQueue];
    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
    [blit copyFromTexture:native sourceSlice:0 sourceLevel:0
            sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(width, height, 1)
                toBuffer:readback destinationOffset:0 destinationBytesPerRow:row_bytes
       destinationBytesPerImage:row_bytes * height];
    [blit endEncoding];
    [command commit];
    [command waitUntilCompleted];
    if (command.status != MTLCommandBufferStatusCompleted) {
        throw std::runtime_error("Metal upload readback failed");
    }
    const auto* output = static_cast<const uint8*>(readback.contents);
    for (int y = 0; y < height; ++y) {
        for (size_t x = 0; x < width * pixel_stride; ++x) {
            if (output[y * row_bytes + x] != input[y * width * pixel_stride + x]) {
                throw std::runtime_error("Metal texture upload readback differs from input");
            }
        }
    }
    std::cout << "texture upload/copy/transfer/readback " << width << "x" << height
              << " stride " << pixel_stride << ": success" << std::endl;
}

void CheckBufferUpload() {
    using namespace Moer::Render;
    constexpr size_t offset = 16;
    std::vector<uint8> input(20);
    for (size_t i = 0; i < input.size(); ++i)
        input[i] = static_cast<uint8>(i * 11);
    BufferRef buffer = RenderDevice::Get().CreateBuffer(
        "Metal smoke buffer", BufferInfo{64, 1, EBufferUsageFlags::TRANSFER_SRC}
    );
    CommandList upload(EQueueType::Copy);
    upload.CopyFrom(
        std::span<const Moer::byte>(reinterpret_cast<const Moer::byte*>(input.data()), input.size()),
        buffer->GetView(offset, input.size())
    );
    RHIExecutor::Get().Submit(EQueueType::Copy, upload.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);

    BufferRef copied = RenderDevice::Get().CreateBuffer(
        "Metal smoke copied buffer", BufferInfo{64, 1, EBufferUsageFlags::TRANSFER_SRC}
    );
    constexpr size_t destination_offset = 8;
    CommandList copy(EQueueType::Copy);
    copy.CopyFrom(buffer->GetView(offset, input.size()),
                  copied->GetView(destination_offset, input.size()));
    RHIExecutor::Get().Submit(EQueueType::Copy, copy.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);

    id<MTLBuffer> native = (__bridge id<MTLBuffer>)GetMetalNativeBuffer(copied.Get());
    if (native == nil) throw std::runtime_error("Metal buffer bridge failed");
    id<MTLBuffer> readback = [native.device newBufferWithLength:input.size()
                                                       options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> queue = [native.device newCommandQueue];
    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
    [blit copyFromBuffer:native sourceOffset:destination_offset toBuffer:readback
      destinationOffset:0 size:input.size()];
    [blit endEncoding];
    [command commit];
    [command waitUntilCompleted];
    if (command.status != MTLCommandBufferStatusCompleted ||
        !std::equal(input.begin(), input.end(), static_cast<const uint8*>(readback.contents))) {
        throw std::runtime_error("Metal buffer upload readback differs from input");
    }
    std::cout << "buffer upload/copy/readback at offsets " << offset << "/"
              << destination_offset << ": success" << std::endl;
}

void CheckCopyCompletionCallbacks() {
    using namespace Moer::Render;
    auto callback_state = std::make_shared<std::atomic<int>>(0);
    BufferRef buffer = RenderDevice::Get().CreateBuffer(
        "Metal callback smoke buffer", BufferInfo{32, 1, EBufferUsageFlags::TRANSFER_SRC}
    );
    std::vector<uint8> input(32, 0x5a);
    CommandList upload(EQueueType::Copy);
    upload.CopyFrom(
        std::span<const Moer::byte>(reinterpret_cast<const Moer::byte*>(input.data()), input.size()),
        buffer->GetView()
    );
    upload.AddCallback([callback_state] {
        callback_state->fetch_add(1);
        CommandList nested(EQueueType::Copy);
        nested.AddSuccessCallback([callback_state] { callback_state->fetch_add(10); });
        RHIExecutor::Get().Submit(EQueueType::Copy, nested.FinishRecording());
    });
    upload.AddSuccessCallback([callback_state] {
        if (callback_state->load() == 1) callback_state->fetch_add(100);
    });
    RHIExecutor::Get().Submit(EQueueType::Copy, upload.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    if (callback_state->load() < 101) {
        throw std::runtime_error("Metal copy Sync returned before the outer callbacks finished");
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (callback_state->load() != 111 && std::chrono::steady_clock::now() < deadline) {
        RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (callback_state->load() != 111) {
        throw std::runtime_error("Metal copy completion callbacks did not run in order");
    }
    std::cout << "copy completion callbacks and reentrant submit: success" << std::endl;
}

void CheckGraphicsCompletionCallbacks() {
    using namespace Moer::Render;
    auto callback_state = std::make_shared<std::atomic<int>>(0);
    BufferRef buffer = RenderDevice::Get().CreateBuffer(
        "Metal graphics callback buffer", BufferInfo{32, 1, EBufferUsageFlags::TRANSFER_DST}
    );
    std::vector<uint8> input(32, 0x3c);
    CommandList upload(EQueueType::Graphics);
    upload.CopyFrom(
        std::span<const Moer::byte>(reinterpret_cast<const Moer::byte*>(input.data()), input.size()),
        buffer->GetView()
    );
    upload.AddCallback([callback_state] {
        callback_state->fetch_add(1);
        CommandList nested(EQueueType::Graphics);
        nested.AddSuccessCallback([callback_state] { callback_state->fetch_add(10); });
        RHIExecutor::Get().Submit(EQueueType::Graphics, nested.FinishRecording());
    });
    upload.AddSuccessCallback([callback_state] {
        if (callback_state->load() == 1) callback_state->fetch_add(100);
    });
    RHIExecutor::Get().Submit(EQueueType::Graphics, upload.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    if (callback_state->load() < 101) {
        throw std::runtime_error("Metal graphics Sync returned before completion callbacks");
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (callback_state->load() != 111 && std::chrono::steady_clock::now() < deadline) {
        RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (callback_state->load() != 111) {
        throw std::runtime_error("Metal graphics callbacks did not run in order");
    }
    std::cout << "graphics completion callbacks and reentrant submit: success" << std::endl;
}

void CheckGraphicsFrameSignal() {
    using namespace Moer::Render;
    FenceRef frame_fence = RenderDevice::Get().CreateFence();
    TextureRef target = RenderDevice::Get().CreateTexture(
        Extent2D(2, 2), PF_R8G8B8A8_UNORM, ETextureUsageFlags::COLOR_ATTACHMENT
    );
    CommandList frame(EQueueType::Graphics);
    frame.PushScope("Metal frame smoke");
    frame.ClearResource(target->GetView(), Moer::float4{0.25f, 0.5f, 0.75f, 1.0f});
    frame.PopScope();
    frame.Signal(frame_fence, 7);
    CmdSubmit submit = frame.FinishRecording();
    submit.TickProfiling();
    RHIExecutor::Get().Submit(EQueueType::Graphics, std::move(submit));
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    if (frame_fence->GetValue() < 7 || !frame_fence->WaitSubmitted(7)) {
        throw std::runtime_error("Metal graphics frame fence was not completed");
    }
    std::cout << "graphics frame signal and profiling marker: success" << std::endl;
}

void CheckGraphicsBufferClear() {
    using namespace Moer::Render;
    BufferRef buffer = RenderDevice::Get().CreateBuffer(
        "Metal clear smoke", BufferInfo{64, 1, EBufferUsageFlags::TRANSFER_SRC}
    );
    std::vector<uint8> initial(64, 0xff);
    CommandList commands(EQueueType::Graphics);
    commands.CopyFrom(
        std::span<const Moer::byte>(
            reinterpret_cast<const Moer::byte*>(initial.data()), initial.size()),
        buffer->GetView()
    );
    commands.ClearResource(buffer->GetView(16, 16), 0u);
    commands.ClearResource(buffer->GetView(32, 16), 0x01020304u);
    RHIExecutor::Get().Submit(EQueueType::Graphics, commands.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    id<MTLBuffer> native = (__bridge id<MTLBuffer>)GetMetalNativeBuffer(buffer.Get());
    id<MTLBuffer> readback = [native.device newBufferWithLength:64
                                                       options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> queue = [native.device newCommandQueue];
    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
    [blit copyFromBuffer:native sourceOffset:0 toBuffer:readback destinationOffset:0 size:64];
    [blit endEncoding];
    [command commit];
    [command waitUntilCompleted];
    const auto* bytes                    = static_cast<const uint8*>(readback.contents);
    const uint8 pattern[]                = {4, 3, 2, 1};
    bool repeated_pattern_matches = true;
    for (size_t i = 32; i < 48; ++i) {
        repeated_pattern_matches &= bytes[i] == pattern[(i - 32) % 4];
    }
    if (command.status != MTLCommandBufferStatusCompleted ||
        !std::all_of(bytes, bytes + 16, [](uint8 value) {
            return value == 0xff;
        }) ||
        !std::all_of(bytes + 16, bytes + 32, [](uint8 value) {
            return value == 0;
        }) ||
        !repeated_pattern_matches || !std::all_of(bytes + 48, bytes + 64, [](uint8 value) {
            return value == 0xff;
        })) {
        throw std::runtime_error("Metal graphics buffer clear did not preserve its range or value");
    }
    std::cout << "graphics buffer clear ranges and uint pattern: success" << std::endl;
}

void CheckGraphicsBufferReadback() {
    using namespace Moer::Render;
    BufferRef buffer = RenderDevice::Get().CreateBuffer(
        "Metal graphics readback smoke", BufferInfo{32, 1, EBufferUsageFlags::TRANSFER_SRC}
    );
    uint8 input[16];
    for (uint8 i = 0; i < 16; ++i)
        input[i] = i * 7;
    uint8       output[16]{};
    CommandList commands(EQueueType::Graphics);
    commands.CopyFrom(
        std::span<const Moer::byte>(
            reinterpret_cast<const Moer::byte*>(input), sizeof(input)),
        buffer->GetView(8, sizeof(input))
    );
    commands.Barriers(
        EQueueType::Graphics, EQueueType::Graphics, EPassType::Copy,
        ReadBuffer{buffer->GetView(8, sizeof(input)), EBufferState::TRANSFER}
    );
    commands.CopyFrom(
        buffer->GetView(8, sizeof(output)),
        std::span<Moer::byte>(reinterpret_cast<Moer::byte*>(output), sizeof(output))
    );
    RHIExecutor::Get().Submit(EQueueType::Graphics, commands.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    if (std::memcmp(input, output, sizeof(input)) != 0) {
        throw std::runtime_error("Metal graphics buffer readback returned incorrect bytes");
    }
    std::cout << "graphics buffer readback after upload: success" << std::endl;
}

void CheckBindlessTables() {
    using namespace Moer::Render;
    BindlessArrayRef array = RenderDevice::Get().CreateBindlessArray(8);
    id<MTLBuffer> indices = (__bridge id<MTLBuffer>)GetMetalNativeBindlessIndexBuffer(array.Get());
    id<MTLBuffer> buffers = (__bridge id<MTLBuffer>)GetMetalNativeBindlessArgumentBuffer(array.Get(), 1);
    id<MTLBuffer> textures = (__bridge id<MTLBuffer>)GetMetalNativeBindlessArgumentBuffer(array.Get(), 2);
    id<MTLBuffer> samplers = (__bridge id<MTLBuffer>)GetMetalNativeBindlessArgumentBuffer(array.Get(), 3);
    if (indices == nil || buffers == nil || textures == nil || samplers == nil ||
        GetMetalNativeBindlessArgumentBuffer(array.Get(), 4) != nullptr ||
        *static_cast<const uint64*>(buffers.contents) != indices.gpuAddress) {
        throw std::runtime_error("Metal bindless argument tables are incomplete");
    }
    TextureRef texture = RenderDevice::Get().CreateTexture(
        Extent2D(2, 2), PF_R8G8B8A8_UNORM, ETextureUsageFlags::SAMPLED
    );
    std::vector<uint8> pixels(2 * 2 * 4);
    for (size_t i = 0; i < pixels.size(); i += 4) {
        pixels[i] = 64; pixels[i + 1] = 128; pixels[i + 2] = 192; pixels[i + 3] = 255;
    }
    CommandList upload(EQueueType::Copy);
    upload.CopyFrom(
        std::span<const Moer::byte>(reinterpret_cast<const Moer::byte*>(pixels.data()), pixels.size()),
        texture->GetView()
    );
    RHIExecutor::Get().Submit(EQueueType::Copy, upload.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);

    const uint32 handle = array->AllocateSampledTexture(texture->GetView(), Sampler(SF_LINEAR, SAM_CLAMP_TO_EDGE));
    if (handle != 1 || static_cast<const uint32*>(indices.contents)[handle] != 0 ||
        static_cast<const uint64*>(textures.contents)[handle] != 0) {
        throw std::runtime_error("Metal bindless allocation became visible before its update command");
    }
    CommandList update(EQueueType::Graphics);
    update.UpdateBindlessArray(array);
    RHIExecutor::Get().Submit(EQueueType::Graphics, update.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    const uint32 sampler_index = uint32(SF_Num) * uint32(SAM_CLAMP_TO_EDGE) + uint32(SF_LINEAR);
    if (static_cast<const uint32*>(indices.contents)[handle] != ((handle << 8) | sampler_index) ||
        static_cast<const uint64*>(textures.contents)[handle] !=
            ((__bridge id<MTLTexture>)GetMetalNativeTexture(texture.Get())).gpuResourceID._impl ||
        static_cast<const uint64*>(samplers.contents)[sampler_index] == 0) {
        throw std::runtime_error("Metal bindless texture update did not publish the GPU descriptors");
    }

    // Match the SPIRV-Cross runtime-array argument-buffer ABI and prove that
    // the GPU can follow the indirect texture/sampler handle, not just that
    // the CPU wrote plausible descriptor bytes.
    static constexpr const char* shader_source = R"MSL(
#include <metal_stdlib>
using namespace metal;
template<typename T> struct spvDescriptor { T value; };
template<typename T> struct spvDescriptorArray {
    spvDescriptorArray(const device spvDescriptor<T>* p) : ptr(&p->value) {}
    const device T& operator[](size_t i) const { return ptr[i]; }
    const device T* ptr;
};
struct Set1 { const device uint* handles [[id(0)]]; };
struct Set2 { spvDescriptor<texture2d<float>> textures [[id(0)]][1]; };
struct Set3 { spvDescriptor<sampler> samplers [[id(0)]][1]; };
kernel void sample_bindless(
    device float4* output [[buffer(0)]],
    const device Set1& set1 [[buffer(1)]],
    const device Set2& set2 [[buffer(2)]],
    const device Set3& set3 [[buffer(3)]]) {
    uint packed = set1.handles[1];
    spvDescriptorArray<texture2d<float>> texture_table{set2.textures};
    spvDescriptorArray<sampler> sampler_table{set3.samplers};
    output[0] = texture_table[packed >> 8].sample(
        sampler_table[packed & 255], float2(0.5, 0.5));
}
)MSL";
    id<MTLDevice> device = indices.device;
    NSError* shader_error = nil;
    MTLCompileOptions* options = [MTLCompileOptions new];
    options.languageVersion = MTLLanguageVersion3_0;
    id<MTLLibrary> library = [device newLibraryWithSource:
        [NSString stringWithUTF8String:shader_source] options:options error:&shader_error];
    if (library == nil) {
        throw std::runtime_error("Cannot compile Metal bindless shader: " +
            std::string(shader_error.localizedDescription.UTF8String ?: "unknown error"));
    }
    id<MTLFunction> function = [library newFunctionWithName:@"sample_bindless"];
    id<MTLComputePipelineState> pipeline =
        [device newComputePipelineStateWithFunction:function error:&shader_error];
    if (pipeline == nil) {
        throw std::runtime_error("Cannot create Metal bindless pipeline: " +
            std::string(shader_error.localizedDescription.UTF8String ?: "unknown error"));
    }
    id<MTLBuffer> sampled = [device newBufferWithLength:sizeof(float) * 4
                                                options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> native_queue = [device newCommandQueue];
    id<MTLCommandBuffer> native_command = [native_queue commandBuffer];
    id<MTLComputeCommandEncoder> encoder = [native_command computeCommandEncoder];
    [encoder setComputePipelineState:pipeline];
    [encoder setBuffer:sampled offset:0 atIndex:0];
    [encoder setBuffer:buffers offset:0 atIndex:1];
    [encoder setBuffer:textures offset:0 atIndex:2];
    [encoder setBuffer:samplers offset:0 atIndex:3];
    [encoder useResource:(__bridge id<MTLTexture>)GetMetalNativeTexture(texture.Get())
                usage:MTLResourceUsageRead];
    [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [encoder endEncoding];
    [native_command commit];
    [native_command waitUntilCompleted];
    const float* color = static_cast<const float*>(sampled.contents);
    if (native_command.status != MTLCommandBufferStatusCompleted ||
        std::abs(color[0] - 64.0f / 255.0f) > 0.01f ||
        std::abs(color[1] - 128.0f / 255.0f) > 0.01f ||
        std::abs(color[2] - 192.0f / 255.0f) > 0.01f ||
        std::abs(color[3] - 1.0f) > 0.01f) {
        throw std::runtime_error("Metal bindless GPU texture sampling did not match the upload");
    }

    array->UnbindTexture(handle);
    CommandList release(EQueueType::Graphics);
    release.UpdateBindlessArray(array);
    RHIExecutor::Get().Submit(EQueueType::Graphics, release.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    if (static_cast<const uint32*>(indices.contents)[handle] != 0 ||
        static_cast<const uint64*>(textures.contents)[handle] != 0) {
        throw std::runtime_error("Metal bindless texture unbind left a GPU descriptor active");
    }
    BufferRef buffer = RenderDevice::Get().CreateBuffer(
        "Metal bindless buffer smoke", BufferInfo{32, 1, EBufferUsageFlags::TRANSFER_SRC}
    );
    const uint32 input_value = 0x12345678u;
    CommandList fill_buffer(EQueueType::Copy);
    fill_buffer.CopyFrom(
        std::span<const Moer::byte>(reinterpret_cast<const Moer::byte*>(&input_value), sizeof(input_value)),
        BufferView(buffer.Get(), 8, sizeof(input_value), 1)
    );
    RHIExecutor::Get().Submit(EQueueType::Copy, fill_buffer.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    const uint32 buffer_handle = array->AllocateBuffer(BufferView(buffer.Get(), 8, 8, 1));
    if (buffer_handle != handle) throw std::runtime_error("Metal bindless slot was not recycled");
    {
        CommandList dropped(EQueueType::Graphics);
        dropped.UpdateBindlessArray(array);
    }
    CommandList retry(EQueueType::Graphics);
    retry.UpdateBindlessArray(array);
    RHIExecutor::Get().Submit(EQueueType::Graphics, retry.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    if (static_cast<const uint32*>(indices.contents)[buffer_handle] != buffer_handle ||
        static_cast<const uint64*>(buffers.contents)[buffer_handle + 1] !=
            ((__bridge id<MTLBuffer>)GetMetalNativeBuffer(buffer.Get())).gpuAddress + 8) {
        throw std::runtime_error("Metal bindless buffer update was not recovered after a dropped command");
    }
    static constexpr const char* buffer_shader_source = R"MSL(
#include <metal_stdlib>
using namespace metal;
template<typename T> struct spvDescriptor { T value; };
template<typename T> struct spvDescriptorArray {
    spvDescriptorArray(const device spvDescriptor<T>* p) : ptr(&p->value) {}
    const device T& operator[](size_t i) const { return ptr[i]; }
    const device T* ptr;
};
struct Set1 {
    const device uint* handles [[id(0)]];
    spvDescriptor<const device uint*> buffers [[id(1)]][1];
};
kernel void read_bindless_buffer(device uint* output [[buffer(0)]],
                                 const device Set1& set1 [[buffer(1)]]) {
    spvDescriptorArray<const device uint*> table{set1.buffers};
    output[0] = table[set1.handles[1]][0];
}
)MSL";
    id<MTLLibrary> buffer_library = [device newLibraryWithSource:
        [NSString stringWithUTF8String:buffer_shader_source] options:options error:&shader_error];
    if (buffer_library == nil) {
        throw std::runtime_error("Cannot compile Metal bindless buffer shader: " +
            std::string(shader_error.localizedDescription.UTF8String ?: "unknown error"));
    }
    id<MTLFunction> buffer_function = [buffer_library newFunctionWithName:@"read_bindless_buffer"];
    id<MTLComputePipelineState> buffer_pipeline =
        [device newComputePipelineStateWithFunction:buffer_function error:&shader_error];
    if (buffer_pipeline == nil) {
        throw std::runtime_error("Cannot create Metal bindless buffer pipeline: " +
            std::string(shader_error.localizedDescription.UTF8String ?: "unknown error"));
    }
    id<MTLBuffer>                buffer_readback = [device newBufferWithLength:sizeof(uint32)
                                                                       options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> buffer_command = [native_queue commandBuffer];
    id<MTLComputeCommandEncoder> buffer_encoder = [buffer_command computeCommandEncoder];
    [buffer_encoder setComputePipelineState:buffer_pipeline];
    [buffer_encoder setBuffer:buffer_readback offset:0 atIndex:0];
    [buffer_encoder setBuffer:buffers offset:0 atIndex:1];
    [buffer_encoder useResource:(__bridge id<MTLBuffer>)GetMetalNativeBuffer(buffer.Get())
                         usage:MTLResourceUsageRead];
    [buffer_encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1)
                   threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [buffer_encoder endEncoding];
    [buffer_command commit];
    [buffer_command waitUntilCompleted];
    if (buffer_command.status != MTLCommandBufferStatusCompleted ||
        *static_cast<const uint32*>(buffer_readback.contents) != input_value) {
        throw std::runtime_error("Metal bindless GPU buffer read did not match the upload");
    }
    array->UnbindBuffer(buffer_handle);
    CommandList release_buffer(EQueueType::Graphics);
    release_buffer.UpdateBindlessArray(array);
    RHIExecutor::Get().Submit(EQueueType::Graphics, release_buffer.FinishRecording());
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
    if (static_cast<const uint64*>(buffers.contents)[buffer_handle + 1] != 0) {
        throw std::runtime_error("Metal bindless buffer unbind left a GPU descriptor active");
    }
    std::cout << "bindless texture/buffer GPU access, update, drop, and reuse: success" << std::endl;
}

void Present(Moer::Render::SwapchainRef swapchain, Moer::Render::TextureRef texture) {
    using namespace Moer::Render;
    auto receipt = std::make_shared<PresentReceipt>();
    RenderDevice::Get().GetCommandQueue(EQueueType::Graphics).Present(
        swapchain, texture->GetView(), receipt
    );
    const auto result = receipt->WaitForSubmission();
    if (!result.resolved || !result.submitted) {
        throw std::runtime_error("Metal Present was rejected");
    }
    RenderDevice::Get().GetCommandQueue(EQueueType::Graphics).Sync();
}

} // namespace

int main(int argc, char** argv) {
    @autoreleasepool {
        GLFWwindow* window = nullptr;
        bool task_system_initialized = false;
        try {
            if (!glfwInit()) throw std::runtime_error("glfwInit failed");
            glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
            window = glfwCreateWindow(640, 480, "MoerEngine Metal RHI smoke", nullptr, nullptr);
            if (window == nullptr) throw std::runtime_error("glfwCreateWindow failed");
            NSWindow* native_window = glfwGetCocoaWindow(window);
            std::cout << "smoke window id: " << native_window.windowNumber << std::endl;

            using namespace Moer::Render;
            Moer::ConfigManager::GetInstance().Init(MOER_TEST_WORKSPACE);
            ShaderCompiler::Init();
            Moer::TaskSystem::Init();
            task_system_initialized = true;
            RenderDevice::Init(DeviceInitInfo{.rhi_type = ERHIType::Metal, .name = "MetalRHISmoke"});
            if (RenderDevice::Get().GetShaderPlatform() != EShaderPlatform::SP_METAL_MSL) {
                throw std::runtime_error("Metal device selected the wrong shader platform");
            }
            if (RenderDevice::Get().SupportsRaytracingAccelerationStructures()) {
                throw std::runtime_error("Metal device advertised unimplemented raytracing structures");
            }
            FenceRef rejected_fence = RenderDevice::Get().CreateFence();
            rejected_fence->Reject(1);
            bool rejected_dependency_failed = false;
            try {
                RenderDevice::Get().GetCommandQueue(EQueueType::Graphics).Wait(WaitEvent{Moer::uint64(rejected_fence.Get()), 1});
            } catch (const std::runtime_error&) {
                rejected_dependency_failed = true;
            }
            if (!rejected_dependency_failed) {
                throw std::runtime_error("Metal graphics queue accepted a rejected dependency");
            }
            CheckRasterTextureFormats();
            CheckGraphicsPipeline();
            CheckGraphicsDraw();
            CheckTessellationDraw();
            CheckGraphicsMRT();
            CheckGraphicsBindlessArguments();
            CheckIndexedGraphicsDraw(false);
            CheckIndexedGraphicsDraw(true);
            CheckDepthGraphicsDraw(PF_D32_SFLOAT);
            CheckDepthGraphicsDraw(PF_D32_SFLOAT_S8_UINT);
            CheckDepthGraphicsDraw(PF_D32_SFLOAT, true);
            CheckDepthGraphicsDraw(PF_D32_SFLOAT_S8_UINT, true);
            CheckComputePipeline();
            CheckRHIComputeDispatch();
            CheckShaderCompileFailure();
            CheckMultipleConstants();
            CheckRHIComputeTextureViews();
            CheckRHIComputeTexelBuffers();
            CheckRHIComputeBindlessTexture();
            CheckGraphicsUploads();
            CheckMipTexture();
            CheckLayeredTextures();
            std::vector<Moer::uint8> rgba8(7 * 5 * 4);
            for (size_t i = 0; i < rgba8.size(); ++i)
                rgba8[i] = static_cast<Moer::uint8>(i * 17);
            UploadAndCheckTexture(PF_R8G8B8A8_UNORM, ETextureUsageFlags::SAMPLED, rgba8, 4);
            std::vector<Moer::uint8> r8(7 * 5);
            for (size_t i = 0; i < r8.size(); ++i)
                r8[i] = static_cast<Moer::uint8>(i * 7);
            UploadAndCheckTexture(PF_R8_UNORM, ETextureUsageFlags::SAMPLED, r8, 1);
            std::vector<Moer::uint8> rgba16f(7 * 5 * 8);
            for (size_t i = 0; i < rgba16f.size(); ++i)
                rgba16f[i] = static_cast<Moer::uint8>(i * 3);
            UploadAndCheckTexture(PF_R16G16B16A16_SFLOAT, ETextureUsageFlags::SAMPLED, rgba16f, 8);
            std::vector<float> rgba32f(7 * 5 * 4);
            for (size_t i = 0; i < rgba32f.size(); ++i) rgba32f[i] = float(i) / 100.0f;
            UploadAndCheckTexture(
                PF_R32G32B32A32_SFLOAT,
                ETextureUsageFlags::SAMPLED | ETextureUsageFlags::UNORDERED_ACCESS,
                std::span<const Moer::uint8>(reinterpret_cast<const Moer::uint8*>(rgba32f.data()), rgba32f.size() * sizeof(float)),
                16
            );
            CheckBufferUpload();
            CheckCopyCompletionCallbacks();
            CheckGraphicsCompletionCallbacks();
            CheckGraphicsFrameSignal();
            CheckGraphicsBufferClear();
            CheckGraphicsBufferReadback();
            CheckBindlessTables();
            auto source = std::make_shared<SmokeWindowSource>(window);
            int width = 0, height = 0;
            glfwGetFramebufferSize(window, &width, &height);
            if (width <= 0 || height <= 0) throw std::runtime_error("window has no drawable");
            SwapchainCreateInfo info{
                .surface = SwapchainSurfaceInfo{source},
                .size = Extent2D(width, height),
                .preferred_format = PF_R8G8B8A8_UNORM,
            };
            SwapchainRef swapchain = RenderDevice::Get().CreateSwapchain(info);
            if (!swapchain || !swapchain->IsPresentationReady()) {
                throw std::runtime_error("Metal swapchain creation failed");
            }
            TextureRef texture = ClearAndCheckTexture(width, height);
            Present(swapchain, texture);
            std::cout << "first present: success" << std::endl;

            glfwSetWindowSize(window, 800, 500);
            glfwPollEvents();
            glfwGetFramebufferSize(window, &width, &height);
            if (width <= 0 || height <= 0) throw std::runtime_error("resize produced no drawable");
            info.size = Extent2D(width, height);
            if (!swapchain->Recreate(info)) throw std::runtime_error("Metal swapchain resize failed");
            texture = ClearAndCheckTexture(width, height);
            Present(swapchain, texture);
            std::cout << "resize present: success" << std::endl;

            const int hold_seconds = argc > 1 ? std::max(0, std::atoi(argv[1])) : 2;
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(hold_seconds);
            while (std::chrono::steady_clock::now() < until && !glfwWindowShouldClose(window)) {
                glfwPollEvents();
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
            }
            texture = {};
            swapchain = {};
            source.reset();
            RenderDevice::Dispose();
            Moer::TaskSystem::ShutDown();
            task_system_initialized = false;
            glfwDestroyWindow(window);
            glfwTerminate();
            std::cout << "Metal RHI smoke passed" << std::endl;
            return 0;
        } catch (const std::exception& error) {
            std::cerr << "Metal RHI smoke failed: " << error.what() << std::endl;
            if (Moer::Render::RenderDevice::IsInitialized()) Moer::Render::RenderDevice::Dispose();
            if (task_system_initialized) Moer::TaskSystem::ShutDown();
            if (window != nullptr) glfwDestroyWindow(window);
            glfwTerminate();
            return 1;
        }
    }
}
