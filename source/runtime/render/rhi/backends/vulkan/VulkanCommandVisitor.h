#ifndef MOER_VULKAN_COMMAND_VISITOR_H
#define MOER_VULKAN_COMMAND_VISITOR_H

#include "PixelFormat.h"
#include "VulkanBarrier.h"
#include "VulkanCommandProfiler.h"
#include "VulkanCommandRecorder.h"
#include "VulkanCustomCommand.h"
#include "VulkanDescriptor.h"
#include "VulkanDevice.h"
#include "VulkanDynamicRendering.h"
#include "VulkanEnumTranslator.h"
#include "VulkanMacroUtils.h"
#include "VulkanPipeline.h"
#include "VulkanQueueInternal.h"
#include "VulkanRaytracingResource.h"
#include "log/LogSystem.h"
#include "misc/Alignment.h"
#include "misc/Timer.h"
#include "misc/Types.h"
#include "rhi/RHIMultiview.h"
#include "shader/ShaderPipeline.h"
#if MOER_VULKAN_TEST_SUPPORT
#include "vulkan/VulkanSubmissionTestHooksInternal.h"
#endif

#include <algorithm>
#include <exception>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <variant>

namespace Moer::Render {

inline void ValidateTextureTransferDataSize(const VulkanTexture& texture, uint3 extent, uint64 byte_size) {
    const uint64 expected_byte_size = GetSizeFromImageFormat(texture.GetFormat(), extent);
    if (byte_size != expected_byte_size) {
        throw std::invalid_argument(
            std::format(
                "Texture transfer data size mismatch: texture='{}', bytes={}, expected={}",
                texture.GetName(),
                byte_size,
                expected_byte_size
            )
        );
    }
}


class StaleBindlessUpdateBatch final : public std::runtime_error {
public:
    StaleBindlessUpdateBatch() :
        std::runtime_error("stale bindless update batch cannot be submitted with dependent commands") {}
};

inline std::shared_ptr<const VulkanDescriptorRecordingPlan> PrepareDescriptorRecordingPlan(
    VulkanDevice&                      device,
    const CmdSubmit&                   submit,
    const VulkanDescriptorBufferLease& lease
) {
    auto                               plan = std::make_shared<VulkanDescriptorRecordingPlan>();
    std::vector<std::vector<uint64>>   requests;
    std::vector<const Command*>        commands;
    for (const auto& command : submit.cmds) {
        std::vector<uint64>   binds;
        auto                  add = [&](const PipelineHandle& pipeline, size_t count = 1) {
            const auto* state = static_cast<const VulkanPipelineState*>(pipeline.GetState());
            if (state->GetDescriptorMode() != VulkanDescriptorMode::Sets) {
                const uint64 size = state->binding_template->resource_descriptor_allocation_size;
                if (size != 0) {
                    binds.insert(binds.end(), count, size);
                }
            }
        };
        switch (command->Type()) {
            case Command::EType::ShaderDispatch:
                add(static_cast<const DispatchCmd&>(*command).Pipeline());
                break;
            case Command::EType::SetDrawState:
                add(static_cast<const SetDrawStateCmd&>(*command).Pipeline());
                break;
            case Command::EType::MultiDraw:
                for (const auto& element : static_cast<const MultiDrawCmd&>(*command).draw_batch.draw_cmds) {
                    add(element.handle);
                }
                break;
            case Command::EType::UpdateBindlessArray:
                add(device.GetInternalShaders().sd_component_shuffle.handle, 3);
                break;
            case Command::EType::BuildTLAS:
                add(device.GetInternalShaders().sd_component_shuffle.handle);
                break;
            default:
                break;
        }
        if (!binds.empty()) {
            commands.push_back(command.get());
            requests.push_back(std::move(binds));
        }
    }
    // Allocate all CPU metadata before acquiring GPU storage.
    for (const auto* command : commands) {
        plan->commands.emplace(command, VulkanDescriptorBufferAllocator::Recording{});
    }
    auto recordings = device.GetGlobalDescriptorHeap().PrepareDescriptorRecordings(lease, requests);
    if (!recordings) {
        return nullptr;
    }
    for (size_t i = 0; i < commands.size(); ++i) {
        plan->commands.at(commands[i]) = std::move((*recordings)[i]);
    }
    return plan;
}

namespace {
// Both transfers finish by copying their staging bytes on Completion. The
// context retains staging storage through this callback for either command type.
template<typename ReadbackCommand>
void AddReadbackCompletion(VulkanDevice& device, VulkanCommandContext& context, const ReadbackCommand& command) {
    const BufferView staging = command.staging_buffer;
    const uint64 byte_size = command.ByteSize();
    if (command.HasOwningReadback()) {
        const ReadbackToken readback = command.OwningReadback();
        context.AddOnComplete([staging, device = &device, readback, byte_size] {
            // MaterializePayload uses a synchronous erased writer callback.
            struct WriterContext {
                VulkanDevice* device;
                BufferView staging;
                uint64 byte_size;
            } writer{device, staging, byte_size};
            (void)ReadbackBackendAccess::MaterializePayload(readback, &writer,
                [](void* value, std::span<byte> destination) {
                    const auto* writer = static_cast<const WriterContext*>(value);
                    if (!writer || destination.size_bytes() != writer->byte_size) {
                        throw std::runtime_error("Vulkan readback payload size mismatch");
                    }
                    writer->device->CopyData(destination.data(), writer->staging, writer->byte_size);
                });
        });
    } else {
        void* destination = [&]() -> void* {
            if constexpr (requires { command.Data().data(); }) {
                return command.Data().data();
            } else {
                return command.Data();
            }
        }();
        context.AddOnComplete([staging, device = &device, destination, byte_size] {
            device->CopyData(destination, staging, byte_size);
        });
    }
}
} // namespace

class VulkanCommandVisitor {
    VulkanDevice*          device;
    VulkanCommandList&     cmd_list;
    VulkanCommandContext&  command_context;
    const TCachedArgArray& cached_args;
    VulkanTimestampProfiler*       profiler                = nullptr;
    bool                   query_profiling_enabled = false;

    class ScopedNativeLabel {
    public:
        ScopedNativeLabel(VulkanCommandList& _cmd_list, std::string_view name, float4 color) : cmd_list(_cmd_list) {
            cmd_list.BeginLabel(name, color);
        }

        ~ScopedNativeLabel() {
            cmd_list.EndLabel();
        }

        ScopedNativeLabel(const ScopedNativeLabel&)            = delete;
        ScopedNativeLabel& operator=(const ScopedNativeLabel&) = delete;

    private:
        VulkanCommandList& cmd_list;
    };

public:
    VulkanCommandVisitor(
        VulkanDevice&          _device,
        VulkanCommandContext&  _command_context,
        VulkanCommandList&     _cmd_list,
        const TCachedArgArray& _cached_args,
        VulkanTimestampProfiler*       _profiler                = nullptr,
        bool                   _query_profiling_enabled = false
    ) :
        device(&_device),
        cmd_list(_cmd_list),
        command_context(_command_context),
        cached_args(_cached_args),
        profiler(_profiler),
        query_profiling_enabled(_query_profiling_enabled) {}

    void VisitCmd(const Command* cmd) {
        cmd_list.BeginDescriptorCommand(cmd);
        switch (cmd->Type()) {
            case Command::EType::UploadBuffer:
                Visit(static_cast<const UploadBufferCmd&>(*cmd));
                break;
            case Command::EType::CopyBackBuffer:
                Visit(static_cast<const CopyBackBufferCmd&>(*cmd));
                break;
            case Command::EType::CopyBackTexture:
                Visit(static_cast<const CopyBackTextureCmd&>(*cmd));
                break;
            case Command::EType::BufferToBuffer:
                Visit(static_cast<const CopyBufferCmd&>(*cmd));
                break;
            case Command::EType::BufferToTexture:
                Visit(static_cast<const CopyBufferToTextureCmd&>(*cmd));
                break;
            case Command::EType::TextureToBuffer:
                Visit(static_cast<const CopyTextureToBufferCmd&>(*cmd));
                break;
            case Command::EType::UploadTexture:
                Visit(static_cast<const UploadTextureCmd&>(*cmd));
                break;
            case Command::EType::TextureToTexture:
                Visit(static_cast<const CopyTextureCmd&>(*cmd));
                break;
            case Command::EType::ShaderDispatch:
                Visit(static_cast<const DispatchCmd&>(*cmd));
                break;
            case Command::EType::BuildAccel:
                Visit(static_cast<const BuildAccelerationStructuresCmd&>(*cmd));
                break;
            case Command::EType::BuildTLAS:
                Visit(static_cast<const UpdateRaytracingSceneCmd&>(*cmd));
                break;
            case Command::EType::Barrier:
                Visit(static_cast<const BarrierCmd&>(*cmd));
                break;
            case Command::EType::QueueTransfer:
            case Command::EType::ResourceAccessScope:
                break;
            case Command::EType::SetDrawState:
                Visit(static_cast<const SetDrawStateCmd&>(*cmd));
                break;
            case Command::EType::MultiDraw:
                Visit(static_cast<const MultiDrawCmd&>(*cmd));
                break;
            case Command::EType::ClearResource:
                Visit(static_cast<const ClearResourceCmd&>(*cmd));
                break;
            case Command::EType::TraceRay:
                assert(false && "TraceRay not implemented");
                break;
            case Command::EType::UpdateBindlessArray:
                Visit(static_cast<const UpdateBindlessArrayCmd&>(*cmd));
                break;
            case Command::EType::Scope:
                Visit(static_cast<const ScopeCmd&>(*cmd));
                break;
            case Command::EType::Query:
                Visit(static_cast<const QueryCmd&>(*cmd));
                break;
            case Command::EType::Custom:
                Visit(static_cast<const CustomCmd&>(*cmd));
                break;
            case Command::EType::Count:
                assert(false && "Unsupported command reached Vulkan recorder");
                break;
        }
    };
    void Visit(const UploadBufferCmd& cmd) {
        ScopedNativeLabel marker(cmd_list, cmd.name, GpuMarkerPalette::Transfer());
        auto              tmp_buffer = cmd.staging_buffer;
        VulkanBuffer*     buffer     = reinterpret_cast<VulkanBuffer*>(cmd.Handle());
        cmd_list.CopyBuffer(
            static_cast<VulkanBuffer*>(tmp_buffer.GetBuffer()),
            buffer,
            cmd.ByteSize(),
            tmp_buffer.GetByteOffset(),
            cmd.Offset()
        );
    }

    void Visit(const UploadTextureCmd& cmd) {
        ScopedNativeLabel marker(cmd_list, cmd.name, GpuMarkerPalette::Transfer());
        auto              tmp_buffer = cmd.staging_buffer;
        VulkanTexture*    texture    = reinterpret_cast<VulkanTexture*>(cmd.Handle());
        cmd_list.CopyBufferToTexture(
            static_cast<VulkanBuffer*>(tmp_buffer.GetBuffer()),
            texture,
            tmp_buffer.GetByteOffset(),
            cmd.Offset(),
            cmd.Size(),
            cmd.MipLevel(),
            cmd.ArrayLayer()
        );
    }

    void Visit(const CopyBufferCmd& cmd) {
        ScopedNativeLabel marker(cmd_list, cmd.name, GpuMarkerPalette::Transfer());
        VulkanBuffer*     src_buffer = reinterpret_cast<VulkanBuffer*>(cmd.SrcHandle());
        VulkanBuffer*     dst_buffer = reinterpret_cast<VulkanBuffer*>(cmd.DstHandle());

        cmd_list.CopyBuffer(src_buffer, dst_buffer, cmd.ByteSize(), cmd.SrcOffset(), cmd.DstOffset());
    }

    void Visit(const CopyBackBufferCmd& cmd) {
        ScopedNativeLabel marker(cmd_list, cmd.name, GpuMarkerPalette::Transfer());
        VulkanBuffer*     src_buffer = reinterpret_cast<VulkanBuffer*>(cmd.Handle());
        auto              tmp_buffer = cmd.staging_buffer;

        cmd_list.CopyBuffer(
            src_buffer,
            static_cast<VulkanBuffer*>(tmp_buffer.GetBuffer()),
            cmd.ByteSize(),
            cmd.Offset(),
            tmp_buffer.GetByteOffset()
        );

        AddReadbackCompletion(*device, command_context, cmd);
    }

    void Visit(const CopyBackTextureCmd& cmd) {
        ScopedNativeLabel marker(cmd_list, cmd.name, GpuMarkerPalette::Transfer());
        VulkanTexture*    src_texture = reinterpret_cast<VulkanTexture*>(cmd.Handle());
        auto              tmp_buffer  = cmd.staging_buffer;

        cmd_list.CopyTextureToBuffer(
            src_texture,
            static_cast<VulkanBuffer*>(tmp_buffer.GetBuffer()),
            cmd.Offset(),
            tmp_buffer.GetByteOffset(),
            cmd.Size(),
            cmd.MipLevel(),
            cmd.ArrayLayer()
        );

        AddReadbackCompletion(*device, command_context, cmd);
    }

    void Visit(const CopyTextureCmd& cmd) {
        ScopedNativeLabel marker(cmd_list, cmd.name, GpuMarkerPalette::Transfer());
        VulkanTexture*    src_texture = reinterpret_cast<VulkanTexture*>(cmd.SrcHandle());
        VulkanTexture*    dst_texture = reinterpret_cast<VulkanTexture*>(cmd.DstHandle());

        cmd_list.CopyTexture(
            src_texture,
            dst_texture,
            cmd.Size(),
            cmd.SrcOffset(),
            cmd.DstOffset(),
            cmd.SrcMipLevel(),
            cmd.DstMipLevel(),
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            cmd.SrcArrayLayer(),
            cmd.DstArrayLayer()
        );
    }

    void Visit(const CopyBufferToTextureCmd& cmd) {
        ScopedNativeLabel marker(cmd_list, cmd.name, GpuMarkerPalette::Transfer());
        VulkanBuffer*     src_buffer  = reinterpret_cast<VulkanBuffer*>(cmd.SrcHandle());
        VulkanTexture*    dst_texture = reinterpret_cast<VulkanTexture*>(cmd.DstHandle());

        cmd_list.CopyBufferToTexture(
            src_buffer, dst_texture, cmd.SrcOffset(), cmd.DstOffset(), cmd.Size(), cmd.MipLevel(), cmd.ArrayLayer()
        );
    }

    void Visit(const CopyTextureToBufferCmd& cmd) {
        ScopedNativeLabel marker(cmd_list, cmd.name, GpuMarkerPalette::Transfer());
        VulkanTexture*    src_texture = reinterpret_cast<VulkanTexture*>(cmd.SrcHandle());
        VulkanBuffer*     dst_buffer  = reinterpret_cast<VulkanBuffer*>(cmd.DstHandle());

        cmd_list.CopyTextureToBuffer(
            src_texture, dst_buffer, cmd.SrcOffset(), cmd.DstOffset(), cmd.Size(), cmd.MipLevel(), cmd.ArrayLayer()
        );
    }

    void Visit(const DispatchCmd& cmd) {
        static float4 dispatch_color = {0.0f, 0.0f, 1.0f, 1.0f};
        cmd_list.BeginLabel(cmd.name, dispatch_color);
        const auto& param                = cmd.Param();
        const auto  profile_section_name = cmd.ProfileSectionName();
        const bool  query_timestamp      = query_profiling_enabled && profile_section_name != "Other";

        if (query_timestamp) {
            assert(profiler && "profiler is not set");
            profiler->BeginProfilerSession(cmd_list, profile_section_name, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        }

        const PipelineHandle& pso = cmd.Pipeline();
        cmd_list.BindPipeline(cmd.Pipeline());
        const auto& args = cmd.Args(cached_args);

        cmd_list.BindShaderArguments(pso, args);

        std::visit(
            Overload{
                [&](uint3 param) {
                    cmd_list.Dispatch(param.x, param.y, param.z);
                },
                [&](const DispatchIndirectParam& param) {
                    cmd_list.DispatchIndirect(
                        static_cast<VulkanBuffer*>(param.indirect.GetBuffer()), param.indirect.GetByteOffset()
                    );
                }
            },
            param
        );

        if (query_timestamp) {
            profiler->EndProfilerSession(cmd_list, profile_section_name, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        }

        cmd_list.EndLabel();
    }

    // Explicit barriers are emitted by VulkanCommandPreparation before dispatch.
    void Visit(const BarrierCmd&) {}

    void SetRenderArea(const Rect2D& rect) {
        VkViewport viewport{
            .x        = float(rect.offset.x),
            .y        = float(rect.offset.y) + float(rect.extent.height),
            .width    = float(rect.extent.width),
            .height   = -float(rect.extent.height),
            .minDepth = 0.0f,
            .maxDepth = 1.0f
        };
        cmd_list.SetViewport(viewport);
        cmd_list.SetScissor({rect.offset.x, rect.offset.y, rect.extent.width, rect.extent.height});
    }

    void RecordMeshDraw(const MeshDrawData& draw_data) {
        auto num_of_vertex_buffers = draw_data.vtx_views.size();
        if (num_of_vertex_buffers > 0) {

            Array<VkBuffer>     vertex_buffers;
            Array<VkDeviceSize> vtx_offsets;

            vertex_buffers.reserve(num_of_vertex_buffers);
            vtx_offsets.reserve(num_of_vertex_buffers);

            for (const auto& vtx_view : draw_data.vtx_views) {
                vertex_buffers.emplace_back(ResourceCast(vtx_view.buffer)->GetHandle());
                vtx_offsets.emplace_back(vtx_view.offset);
            }

            cmd_list.SetVertexBuffers(0, vertex_buffers, vtx_offsets);
        }

        std::visit(
            Overload{
                [&](const IndexBuffer& idx_input) {
                    const auto& index_buffer = idx_input.buffer;

                    cmd_list.SetIndexBuffer(
                        static_cast<VulkanBuffer*>(index_buffer.GetBuffer()),
                        index_buffer.GetByteOffset(),
                        VulkanEnumTranslator::METoVKIndexType(idx_input.stride)
                    );

                    for (const auto& draw_param : draw_data.draw_params) {
                        cmd_list.DrawIndexedInstanced(
                            draw_param.index_cnt,
                            draw_param.instance_cnt,
                            draw_param.first_index,
                            draw_param.vertex_offset,
                            draw_param.first_instance
                        );
                    }

                    if (draw_data.indirect_draw_param.has_value()) {
                        VulkanBuffer* indirect_buffer = ResourceCast(draw_data.indirect_draw_param->buffer.GetBuffer());
                        if (draw_data.indirect_draw_param->count_buffer.has_value()) {
                            //draw indirect with count buffer
                            auto* count_buffer = ResourceCast(draw_data.indirect_draw_param->count_buffer->GetBuffer());
                            cmd_list.DrawIndexedIndirectCount(
                                indirect_buffer,
                                draw_data.indirect_draw_param->buffer.GetByteOffset(),
                                count_buffer,
                                draw_data.indirect_draw_param->count_buffer->GetByteOffset(),
                                draw_data.indirect_draw_param->count,
                                draw_data.indirect_draw_param->stride
                            );

                        } else {
                            //draw indirect without count buffer
                            cmd_list.DrawIndexedIndirect(
                                indirect_buffer,
                                draw_data.indirect_draw_param->buffer.GetByteOffset(),
                                draw_data.indirect_draw_param->count,
                                draw_data.indirect_draw_param->stride
                            );
                        }
                    }
                },
                [&](uint32) {
                    for (const auto& draw_param : draw_data.draw_params) {
                        cmd_list.DrawInstanced(
                            draw_param.index_cnt,
                            draw_param.instance_cnt,
                            draw_param.vertex_offset,
                            draw_param.first_instance
                        );
                    }

                    //draw indirect
                    if (draw_data.indirect_draw_param.has_value()) {
                        VulkanBuffer* indirect_buffer = ResourceCast(draw_data.indirect_draw_param->buffer.GetBuffer());
                        if (draw_data.indirect_draw_param->count_buffer.has_value()) {
                            //draw indirect with count buffer
                            auto* count_buffer = ResourceCast(draw_data.indirect_draw_param->count_buffer->GetBuffer());
                            cmd_list.DrawIndirectCount(
                                indirect_buffer,
                                draw_data.indirect_draw_param->buffer.GetByteOffset(),
                                count_buffer,
                                draw_data.indirect_draw_param->count_buffer->GetByteOffset(),
                                draw_data.indirect_draw_param->count,
                                draw_data.indirect_draw_param->stride
                            );

                        } else {
                            //draw indirect without count buffer
                            cmd_list.DrawIndirect(
                                indirect_buffer,
                                draw_data.indirect_draw_param->buffer.GetByteOffset(),
                                draw_data.indirect_draw_param->count,
                                draw_data.indirect_draw_param->stride
                            );
                        }
                    }
                }
            },
            draw_data.idx_view
        );
    }

    void Visit(const SetDrawStateCmd& cmd) {

        ValidateRenderPassMultiview(cmd.RenderPassInfo());
        ValidatePipelineViewMask(cmd.Pipeline(), cmd.RenderPassInfo());

        static float4 draw_color = {0.0f, 1.0f, 0.0f, 1.0f};
        cmd_list.BeginLabel(cmd.name, draw_color);

        const auto&           args = cmd.Args();
        const PipelineHandle& pso  = cmd.Pipeline();

        const auto& pass_info = cmd.RenderPassInfo();

        uint32 tex_min_width  = pass_info.render_area.extent.width + pass_info.render_area.offset.x;
        uint32 tex_min_height = pass_info.render_area.extent.height + pass_info.render_area.offset.y;

        for (size_t i = 0; i < pass_info.color_attachments.size(); ++i) {
            if (pass_info.color_attachments[i].target->GetWidth() < tex_min_width ||
                pass_info.color_attachments[i].target->GetHeight() < tex_min_height) {
                LOG_ERROR(
                    "Render target size is smaller than render area! target size: {}x{}, render area size: "
                    "{}x{}. Tex Name: {}. Command Name: {}",
                    pass_info.color_attachments[i].target->GetWidth(),
                    pass_info.color_attachments[i].target->GetHeight(),
                    tex_min_width,
                    tex_min_height,
                    pass_info.color_attachments[i].target->GetName(),
                    cmd.name
                );
            }
        }
        const bool uses_stencil_attachment = pass_info.depth_attachment.Valid() &&
                                             FormatHasStencil(pass_info.depth_attachment.target->GetFormat()) &&
                                             PipelineUsesStencilAttachment(cmd.Pipeline());
        VulkanDynamicRenderingEnvelope rendering_envelope(pass_info, uses_stencil_attachment);
        VkRenderingInfo                dynamic_rendering_info = rendering_envelope.RenderingInfo();
        cmd_list.BeginRendering(dynamic_rendering_info);

        cmd_list.BindPipeline(cmd.Pipeline());

        cmd_list.BindShaderArguments(pso, args);

        const auto& draw_datas = cmd.DrawData();
        SetRenderArea(pass_info.render_area);
        for (const MeshDrawData& draw_data : draw_datas) {
            RecordMeshDraw(draw_data);
        }
        cmd_list.EndRendering();
        cmd_list.EndLabel();
    }

    void Visit(const MultiDrawCmd& cmd) {
        ValidateRenderPassMultiview(cmd.RenderPassInfo());
        for (const DrawBatchElement& draw_cmd : cmd.draw_batch.draw_cmds) {
            ValidatePipelineViewMask(draw_cmd.handle, cmd.RenderPassInfo());
        }

        static float4 draw_color = {0.0f, 1.0f, 0.0f, 1.0f};
        cmd_list.BeginLabel(cmd.name, draw_color);

        const auto& pass_info               = cmd.RenderPassInfo();
        const bool  uses_stencil_attachment = pass_info.depth_attachment.Valid() &&
                                             FormatHasStencil(pass_info.depth_attachment.target->GetFormat()) &&
                                             DrawBatchUsesStencilAttachment(cmd.draw_batch);
        VulkanDynamicRenderingEnvelope rendering_envelope(pass_info, uses_stencil_attachment);
        VkRenderingInfo                dynamic_rendering_info = rendering_envelope.RenderingInfo();
        cmd_list.BeginRendering(dynamic_rendering_info);
        SetRenderArea(pass_info.render_area);

        for (const DrawBatchElement& draw_cmd : cmd.draw_batch.draw_cmds) {

            cmd_list.BindPipeline(draw_cmd.handle);
            const ArrayArguments& arguments = std::visit(
                Overload{
                    [](const ArrayArguments& args) -> const ArrayArguments& {
                        return args;
                    },
                    [&](ArrayArgReference reference) -> const ArrayArguments& {
                        return cached_args.at(reference());
                    },
                    [](TEmptyShaderArg) -> const ArrayArguments& {
                        throw std::invalid_argument("Vulkan MultiDraw requires shader arguments");
                    }
                },
                draw_cmd.args
            );
            cmd_list.BindShaderArguments(draw_cmd.handle, arguments);

            std::visit(
                Overload{
                    [&](const Array<MeshDrawData>& mesh_draw_cmds) {
                        for (const MeshDrawData& draw_data : mesh_draw_cmds) {
                            RecordMeshDraw(draw_data);
                        }
                    },

                    [&](const Array<DispatchMeshData>& mesh) {
                        for (const auto& draw_data : mesh) {
                            std::visit(
                                Overload{
                                    [&](const IndirectDrawParam& indirect) {
                                        VulkanBuffer* indirect_buffer = ResourceCast(indirect.buffer.GetBuffer());
                                        if (indirect.count_buffer.has_value()) {
                                            //draw indirect with count buffer
                                            auto* count_buffer = ResourceCast(indirect.count_buffer->GetBuffer());
                                            cmd_list.DispatchMeshIndirectCount(
                                                indirect_buffer,
                                                indirect.buffer.GetByteOffset(),
                                                count_buffer,
                                                indirect.count_buffer->GetByteOffset(),
                                                indirect.count,
                                                indirect.stride
                                            );

                                        } else {
                                            //draw indirect without count buffer
                                            cmd_list.DispatchMeshIndirect(
                                                indirect_buffer,
                                                indirect.buffer.GetByteOffset(),
                                                indirect.count,
                                                indirect.stride
                                            );
                                        }
                                    },
                                    [&](Vector3ui dim) {
                                        cmd_list.DispatchMesh(dim.x, dim.y, dim.z);
                                    }

                                },
                                draw_data.draw_param
                            );
                        }
                    }
                },
                draw_cmd.mesh_dispatch_data
            );
        }

        cmd_list.EndRendering();
        cmd_list.EndLabel();
    }

    void Visit(const ClearResourceCmd& cmd) {
        ScopedNativeLabel marker(cmd_list, cmd.name, GpuMarkerPalette::Transfer());
        std::visit(
            Overload{
                [&](const TextureView& arg) {
                    auto*                   vk_texture = ResourceCast(arg.GetTexture());
                    VkImageSubresourceRange range{
                        .aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT,
                        .baseMipLevel   = arg.mip_level,
                        .levelCount     = arg.num_mips,
                        .baseArrayLayer = arg.array_layer,
                        .layerCount     = arg.num_array
                    };
                    VkClearColorValue value;
                    std::visit(
                        Overload{
                            [&](float4 val) {
                                value = VkClearColorValue{.float32 = {val.x, val.y, val.z, val.w}};
                            },
                            [&](uint32 val) {
                                value = VkClearColorValue{.uint32 = {val, val, val, val}};
                            }
                        },
                        cmd.ClearValue()
                    );
                    cmd_list.ClearColorTexture(vk_texture, value, range);
                },
                [&](BufferView arg) {
                    auto* vk_buffer = ResourceCast(arg.GetBuffer());
                    cmd_list.ClearBufferUInt(vk_buffer, arg.GetByteOffset(), arg.GetByteSize(), cmd.UIntValue());
                }
            },
            cmd.Resource()
        );
    }

    void Visit(const UpdateBindlessArrayCmd& cmd) {
        VulkanBindlessArray* bindless_array = static_cast<VulkanBindlessArray*>(cmd.Handle());
        if (!cmd.HandOffUpdates()) {
            return;
        }
        const bool       update_is_current = bindless_array->BeginUpdateCommand(cmd.UpdateCommands());
        BindlessArrayRef array_ref(cmd.Handle());
        auto             updates   = cmd.UpdateCommands();
        auto             finalized = cmd.UpdateFinalizationToken();
        // Keep released resources conservatively visible through GPU
        // completion. This covers prior packets on every queue, prevents
        // descriptor-slot reuse while old work can still read it, and
        // gives record rejection a one-shot finalization token.
        command_context.AddOnComplete([array_ref = std::move(array_ref),
                                       updates   = std::move(updates),
                                       finalized = std::move(finalized),
                                       update_is_current]() mutable {
            FinalizeBindlessUpdatesOnce(array_ref, updates, finalized, update_is_current);
        });
        if (!update_is_current) {
            LOG_WARNING("Rejecting command submission containing a stale bindless update batch");
            // Silently omitting the upload would allow later draw/dispatch
            // commands in this same CmdSubmit to consume descriptors that were
            // never published. Let the queue reject the complete transaction.
            throw StaleBindlessUpdateBatch{};
        }

        auto          array_data          = cmd.StealArrayData();
        auto          array_indices_dat   = cmd.StealArrayIndicesData();
        auto          texture_data        = cmd.StealTextureData();
        auto          texture_indices_dat = cmd.StealTextureIndicesData();
        Array<byte>&& buffer_data         = cmd.StealBufferData();
        auto          buffer_indices_dat  = cmd.StealBufferIndicesData();

        auto& shuffle_sd = device->GetInternalShaders().sd_component_shuffle;

        bool b_array   = !array_data.empty();
        bool b_texture = !texture_data.empty();
        bool b_buffer  = !buffer_data.empty();

        //buffer for all data
        BufferView staging_buffer{};

        //staging data views
        BufferView texture_desc_staging{};
        BufferView buffer_desc_staging{};
        BufferView array_staging{};

        //indices data views
        BufferView array_indices_buf{};
        BufferView texture_indices_buf{};
        BufferView buffer_indices_buf{};

        //calculate all staging size and allocate buffer
        if (b_array) {
            uint32 storage_alignment = 256u;

            //calculate all staging size
            uint32 current_offset = 0;
            uint32 staging_size = 0, array_staging_offset = 0, texture_staging_offset = 0, buffer_staging_offset = 0;
            uint32 array_staging_size = 0, texture_staging_size = 0, buffer_staging_size = 0;
            uint32 array_indices_offset = 0, texture_indices_offset = 0, buffer_indices_offset = 0;
            uint32 array_indices_size = 0, texture_indices_size = 0, buffer_indices_size = 0;

            if (b_array) {
                array_staging_size   = array_data.size();
                staging_size         = array_staging_size;
                array_indices_offset = Moer::AlignUp(array_staging_size, storage_alignment);

                array_indices_size = sizeof(uint32) * (array_indices_dat.size()) * 2;

                current_offset = Moer::AlignUp(array_indices_size + array_indices_offset, storage_alignment);
            }

            if (b_texture) {
                texture_staging_size   = texture_data.size();
                texture_staging_offset = current_offset;

                texture_indices_offset =
                    Moer::AlignUp(texture_staging_size + texture_staging_offset, storage_alignment);
                texture_indices_size = sizeof(uint32) * texture_indices_dat.size() * 2;
                current_offset       = Moer::AlignUp(texture_indices_size + texture_indices_offset, storage_alignment);
            }

            if (b_buffer) {
                buffer_staging_size   = buffer_data.size();
                buffer_staging_offset = current_offset;
                buffer_indices_offset = Moer::AlignUp(buffer_staging_size + buffer_staging_offset, storage_alignment);
                buffer_indices_size   = sizeof(uint32) * buffer_indices_dat.size() * 2;

                current_offset = Moer::AlignUp(buffer_indices_size + buffer_indices_offset, storage_alignment);
            }

            staging_size = current_offset;

            staging_buffer = command_context.GetTemporaryBufferAllocator().AllocateShaderBuffer(staging_size);

            //copy cpu data to staging buffer
            if (b_array) {
                array_staging     = staging_buffer.buffer->GetView(array_staging_offset, array_staging_size);
                array_indices_buf = staging_buffer.buffer->GetView(array_indices_offset, array_indices_size);
                device->CopyData(array_staging, array_data.data(), array_staging_size);
                device->CopyData(array_indices_buf, array_indices_dat.data(), array_indices_size);
            }

            if (b_texture) {
                texture_desc_staging = staging_buffer.buffer->GetView(texture_staging_offset, texture_staging_size);
                texture_indices_buf  = staging_buffer.buffer->GetView(texture_indices_offset, texture_indices_size);
                device->CopyData(texture_desc_staging, texture_data.data(), texture_staging_size);
                device->CopyData(texture_indices_buf, texture_indices_dat.data(), texture_indices_size);
            }

            if (b_buffer) {
                buffer_desc_staging = staging_buffer.buffer->GetView(buffer_staging_offset, buffer_staging_size);
                buffer_indices_buf  = staging_buffer.buffer->GetView(buffer_indices_offset, buffer_indices_size);
                device->CopyData(buffer_desc_staging, buffer_data.data(), buffer_staging_size);
                device->CopyData(buffer_indices_buf, buffer_indices_dat.data(), buffer_indices_size);
            }
        }

        //recording bindless array updates
        if (b_array) {
            cmd_list.BeginLabel("UpdateBindlessArray", {0.0f, 1.0f, 0.0f, 1.0f});
            cmd_list.BindPipeline(shuffle_sd.handle);
            ComponentShuffleShader::Arg arg;

            {
                //bindless array update
                arg.component_cnt = array_indices_dat.size();
                arg.stride        = sizeof(uint32) >> 2;

                cmd_list.BindShaderArguments(
                    shuffle_sd.handle,
                    shuffle_sd.SetArgs(
                        arg, array_indices_buf, array_staging, bindless_array->GetIndexBuffer()->GetView()
                    )
                );
                cmd_list.Dispatch((array_indices_dat.size() + 63) / 64, 1, 1);
            }

            if (b_texture) {
                arg.component_cnt = texture_indices_dat.size();
                arg.stride =
                    device->GetGlobalDescriptorHeap().GetDescriptorSize(VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) >> 2;

                cmd_list.BindShaderArguments(
                    shuffle_sd.handle,
                    shuffle_sd.SetArgs(
                        arg,
                        texture_indices_buf,
                        texture_desc_staging,
                        bindless_array->GetTextureSamplerDescriptorBuffer()->GetView(
                            bindless_array->texture_offset_in_buffer
                        )
                    )
                );
                cmd_list.Dispatch((texture_indices_dat.size() + 63) / 64, 1, 1);
            }

            if (b_buffer) {
                arg.component_cnt = buffer_indices_dat.size();
                arg.stride =
                    device->GetGlobalDescriptorHeap().GetDescriptorSize(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) >> 2;

                cmd_list.BindShaderArguments(
                    shuffle_sd.handle,
                    shuffle_sd.SetArgs(
                        arg,
                        buffer_indices_buf,
                        buffer_desc_staging,
                        bindless_array->GetBufferDescriptorBuffer()->GetView(
                            bindless_array->buffer_descriptors_byte_offset
                        )
                    )
                );
                cmd_list.Dispatch((buffer_indices_dat.size() + 63) / 64, 1, 1);
            }

            cmd_list.EndLabel();
        }
    }

    void Visit(const ScopeCmd& cmd) {
        if (cmd.IsPush()) {
            cmd_list.BeginLabel(cmd.ScopeName(), cmd.Color());
            if (cmd.QueryTimestamp() && query_profiling_enabled) {
                assert(profiler && "profiler is not set");
                profiler->BeginProfilerSession(cmd_list, cmd.ScopeName());
            }
        } else {
            if (cmd.QueryTimestamp() && query_profiling_enabled) {
                assert(profiler && "profiler is not set");
                profiler->EndProfilerSession(cmd_list, cmd.ScopeName());
            }
            cmd_list.EndLabel();
        }
    }

    void Visit(const QueryCmd& cmd) {
        command_context.RecordQuery(cmd_list, cmd);
    }

    void Visit(const BuildAccelerationStructuresCmd& cmd) {
        const Array<AccelerationStructureBuildParam>& build_params = cmd.Params();

        Array<VkAccelerationStructureBuildGeometryInfoKHR> build_infos;
        Array<VkAccelerationStructureBuildRangeInfoKHR*>   build_ranges;

        uint64 scratch_alignment =
            device->GetOptionalProperties()
                .acceleration_structure_properties.minAccelerationStructureScratchOffsetAlignment;

        BufferView    scratch_view    = cmd.Scratch();
        VulkanBuffer* scratch_buf     = ResourceCast(scratch_view.GetBuffer());
        uint64        scratch_address = scratch_buf->DeviceAddress();
        //align scratch address
        scratch_address = Moer::AlignUp(scratch_address, scratch_alignment);

        build_infos.reserve(build_params.size());
        build_ranges.reserve(build_params.size());

        uint64 scratch_offset = 0;

        for (const auto& build_param : build_params) {
            VulkanRaytracingGeometry* geometry = ResourceCast(build_param.geometry.Get());
            build_ranges.emplace_back(geometry->build_ranges.data());

            VkAccelerationStructureBuildGeometryInfoKHR build_info{
                VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR
            };

            build_info.dstAccelerationStructure = geometry->GetHandle();
            if (build_param.mode == ERaytracingBuildMode::UPDATE) {
                build_info.srcAccelerationStructure = geometry->GetHandle();
            }
            build_info.type          = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
            build_info.geometryCount = geometry->build_geometries.size();
            build_info.pGeometries   = geometry->build_geometries.data();
            build_info.mode          = VulkanEnumTranslator::METoVKBuildAccelerationStructureMode(build_param.mode);
            build_info.flags =
                VulkanEnumTranslator::METoVKAccelerationStructureBuildType(geometry->GetInfo().build_flags);
            build_info.scratchData.deviceAddress = scratch_address + scratch_offset;
            build_infos.emplace_back(build_info);

            scratch_offset = Moer::AlignUp(scratch_offset, scratch_alignment);
            scratch_offset += build_param.mode == ERaytracingBuildMode::BUILD ?
                                  geometry->build_sizes_info.buildScratchSize :
                                  geometry->build_sizes_info.updateScratchSize;
        }
        cmd_list.BeginLabel(std::format("BuildBLAS {}", build_infos.size()), {});
        cmd_list.BuildAccelerationStructures(build_infos, build_ranges);
        cmd_list.EndLabel();
    }

    void Visit(const UpdateRaytracingSceneCmd& cmd) {
        const auto& to_update = cmd.InstancesToUpdate();

        VulkanBuffer*                instance_buffer = reinterpret_cast<VulkanBuffer*>(cmd.InstanceBufferHandle());
        VulkanBuffer*                scratch_buffer  = reinterpret_cast<VulkanBuffer*>(cmd.ScratchBufferHandle());
        VulkanAccelerationStructure* tlas            = reinterpret_cast<VulkanAccelerationStructure*>(cmd.TlasHandle());

        if (to_update.size() == 0 && !cmd.ForceUpdate()) {
            return;
        }

        // Calculate 16-byte aligned offset for TLAS instance data (Vulkan spec requirement)
        constexpr uint64 kInstanceDataAlignment = 256; // 256-byte for AMD GPU compatibility
        uint64           raw_device_address     = instance_buffer->DeviceAddress();
        uint64           aligned_device_address = Moer::AlignUp(raw_device_address, kInstanceDataAlignment);
        uint64           alignment_offset       = aligned_device_address - raw_device_address;

        if (to_update.size() != 0) {
            BufferView staging = command_context.GetTemporaryBufferAllocator().AllocateShaderBuffer(
                to_update.size() * sizeof(VkAccelerationStructureInstanceKHR)
            );
            BufferView indices = command_context.GetTemporaryBufferAllocator().AllocateShaderBuffer(
                to_update.size() * sizeof(uint32) * 2
            );

            Array<std::pair<uint32, uint32>> to_update_indices(to_update.size());

            for (size_t i = 0; i < to_update.size(); ++i) {
                const auto& id       = to_update[i];
                to_update_indices[i] = {i, id};
            }

            device->CopyData(
                staging, cmd.InstanceData().data(), to_update.size() * sizeof(VkAccelerationStructureInstanceKHR)
            );
            device->CopyData(indices, to_update_indices.data(), to_update.size() * sizeof(uint32) * 2);

            auto& shuffle_sd = device->GetInternalShaders().sd_component_shuffle;
            cmd_list.BindPipeline(shuffle_sd.handle);

            ComponentShuffleShader::Arg arg;
            arg.component_cnt = to_update.size();
            arg.stride        = sizeof(VkAccelerationStructureInstanceKHR) >> 2;

            // Create buffer view with alignment offset so data is written at the aligned address
            BufferView aligned_instance_buffer_view(
                instance_buffer,
                alignment_offset,
                (instance_buffer->GetByteSize() - alignment_offset) / sizeof(VkAccelerationStructureInstanceKHR),
                sizeof(VkAccelerationStructureInstanceKHR),
                EPixelFormat::PF_UNDEFINED
            );

            cmd_list.BindShaderArguments(
                shuffle_sd.handle, shuffle_sd.SetArgs(arg, indices, staging, aligned_instance_buffer_view)
            );

            cmd_list.Dispatch((to_update.size() + 63) / 64, 1, 1);

            VkBufferMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
            barrier.srcAccessMask       = VK_ACCESS_2_SHADER_WRITE_BIT;
            barrier.dstAccessMask       = VK_ACCESS_2_SHADER_READ_BIT;
            barrier.srcStageMask        = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT_KHR;
            barrier.dstStageMask        = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
            barrier.buffer              = instance_buffer->GetHandle();
            barrier.offset              = 0;
            barrier.size                = VK_WHOLE_SIZE;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;

            VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dependency.bufferMemoryBarrierCount = 1;
            dependency.pBufferMemoryBarriers    = &barrier;

            vkCmdPipelineBarrier2(cmd_list.GetHandle(), &dependency);
        }
        VkAccelerationStructureBuildGeometryInfoKHR build_info{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR
        };
        build_info.dstAccelerationStructure = tlas->handle;
        build_info.type                     = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        build_info.geometryCount            = 1;
        build_info.mode                     = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR; //now force build each frame

        VkAccelerationStructureGeometryKHR geometry{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
        geometry.geometryType                       = VK_GEOMETRY_TYPE_INSTANCES_KHR;
        geometry.flags                              = 0;
        geometry.geometry.instances.sType           = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
        geometry.geometry.instances.arrayOfPointers = VK_FALSE;
        // Use 16-byte aligned device address for TLAS instance data (Vulkan spec requirement)
        // Reuse the aligned address calculated earlier in this function
        geometry.geometry.instances.data.deviceAddress = aligned_device_address;

        VkAccelerationStructureBuildRangeInfoKHR build_range[] = {{}};
        build_range[0].primitiveCount                          = cmd.InstanceCount();
        VkAccelerationStructureBuildRangeInfoKHR* range        = build_range;
        build_info.pGeometries                                 = &geometry;

        VkAccelerationStructureBuildSizesInfoKHR size_infos{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR
        };

        uint32 instance_count = cmd.InstanceCount();
        vkGetAccelerationStructureBuildSizesKHR(
            device->GetDevice(),
            VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
            &build_info,
            &instance_count,
            &size_infos
        );

        assert(size_infos.accelerationStructureSize > 0 && "Invalid acceleration structure size!");
        assert(size_infos.buildScratchSize <= scratch_buffer->GetByteSize() && "Invalid scratch buffer size!");

        const uint64 scratch_alignment =
            device->GetOptionalProperties()
                .acceleration_structure_properties.minAccelerationStructureScratchOffsetAlignment;
        build_info.scratchData.deviceAddress = Moer::AlignUp(scratch_buffer->DeviceAddress(), scratch_alignment);

        cmd_list.BeginLabel(std::format("UpdateTLAS with {} instances", cmd.InstanceCount()), {});
        vkCmdBuildAccelerationStructuresKHR(cmd_list.GetHandle(), 1, &build_info, &range);
        cmd_list.EndLabel();
    }

    void Visit(const CustomCmd& cmd) {
        static float4 custom_color = {0.0f, 1.0f, 1.0f, 1.0f};
        cmd_list.BeginLabel(cmd.name, custom_color);
        switch (cmd.CustomId()) {
            case CustomCmd::CustomCmdId::CUSTOM_RASTER:
                assert(false && "Custom raster draw scene not implemented");
                break;
            case CustomCmd::CustomCmdId::CUSTOM_DISPATCH:
                Visit(static_cast<const VulkanCustomDispatchCmd&>(cmd));
                break;
            default:
                assert(false && "Custom Command Not Supported for VulkanCommandVisitor");
        }
        cmd_list.EndLabel();
    }

    void Visit(const VulkanCustomDispatchCmd& cmd) {
        const VulkanCustomDispatchCmd::VulkanDispatchContext context = {
            device->GetInstance(), device->GetGpu(), device->GetDevice(), cmd_list.GetHandle()
        };
        cmd.Execute(context);
    }
};


} // namespace Moer::Render

#endif // MOER_VULKAN_COMMAND_VISITOR_H
