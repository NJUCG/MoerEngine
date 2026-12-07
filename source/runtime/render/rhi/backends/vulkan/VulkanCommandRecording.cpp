#include "VulkanCommandVisitor.h"
#include "VulkanDynamicRendering.h"

namespace Moer::Render {

// Validate before native recording or consuming command payloads. Build/update
// commands retain their backend-private protocols; application dependencies
// must already be compiled into the submission.
bool VulkanCommandRecorder::SupportsCompiledCommands(const CmdSubmit& submit, EQueueType queue) {
    if (!submit.cmds.empty() && submit.resource_state_ownership != ERHIResourceStateOwnership::Compiled) {
        return false;
    }
    for (const auto& command : submit.cmds) {
        if (!command) {
            return false;
        }
        switch (command->Type()) {
            case Command::EType::UploadBuffer:
            case Command::EType::UploadTexture:
            case Command::EType::BufferToBuffer:
            case Command::EType::BufferToTexture:
            case Command::EType::TextureToBuffer:
            case Command::EType::TextureToTexture:
            case Command::EType::CopyBackBuffer:
            case Command::EType::CopyBackTexture:
            case Command::EType::ShaderDispatch:
            case Command::EType::SetDrawState:
            case Command::EType::MultiDraw:
            case Command::EType::ClearResource:
            case Command::EType::Query:
            case Command::EType::Scope:
            case Command::EType::ResourceAccessScope:
                break;
            case Command::EType::BuildAccel:
            case Command::EType::BuildTLAS:
            case Command::EType::UpdateBindlessArray:
                // The update command and its private storage currently belong
                // to Graphics. A copy queue cannot execute the shuffle shader.
                if (queue != EQueueType::Graphics) {
                    return false;
                }
                break;
            case Command::EType::Custom: {
                if (static_cast<const CustomCmd&>(*command).CustomId() != CustomCmd::CustomCmdId::CUSTOM_DISPATCH) {
                    return false;
                }
                const auto& custom = static_cast<const VkCustomDispatchCmd&>(*command);
                if (custom.GetQueueType() != queue || !custom.PreservesCompiledResourceStates()) {
                    return false;
                }
                break;
            }
            case Command::EType::Barrier:
                if (!static_cast<const BarrierCmd&>(*command).HasExplicitBarriers()) {
                    return false;
                }
                break;
            default:
                return false;
        }
    }
    return true;
}

void RecordCompiledBindlessUpdate(
    VulkanDevice&                 device,
    VulkanCommandList&            native,
    VulkanCommandVisitor&         visitor,
    const UpdateBindlessArrayCmd& command
) {
    auto*              table = static_cast<VulkanBindlessArray*>(command.Handle());
    VulkanBarrierBatch before, after;
    auto               protect = [&](VulkanBuffer* buffer, uint64 offset, uint64 size, VkAccessFlags2 read_access) {
        VkBufferMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
        barrier.srcStageMask        = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        barrier.srcAccessMask       = read_access | VK_ACCESS_2_SHADER_WRITE_BIT;
        barrier.dstStageMask        = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        barrier.dstAccessMask       = VK_ACCESS_2_SHADER_WRITE_BIT;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.buffer              = buffer->GetHandle();
        barrier.offset              = offset;
        barrier.size                = size;
        before.buffer_barriers.push_back(barrier);
        barrier.srcStageMask  = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        barrier.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        barrier.dstStageMask  = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        barrier.dstAccessMask = read_access;
        after.buffer_barriers.push_back(barrier);
    };
    // These are table-storage dependencies, not dependencies of the resources
    // named by the table. RDG owns target access declarations and publication
    // order (a Write/Read token suffices on Graphics). Protect only this table's
    // ranges, including when several tables share one resource heap.
    if (command.HasUpdates()) {
        auto* indices = table->GetIndexBuffer();
        protect(indices, 0, indices->GetByteSize(), VK_ACCESS_2_SHADER_READ_BIT);
    }
    const auto& heap = device.GetGlobalDescriptorHeap();
    if (command.HasBufferUpdates()) {
        protect(
            table->GetBufferDescriptorBuffer(),
            table->buffer_descriptors_byte_offset,
            table->bindings.size() * heap.GetDescriptorSize(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),
            table->GetDescriptorReadAccess()
        );
    }
    if (command.HasTextureUpdates()) {
        protect(
            table->GetTextureSamplerDescriptorBuffer(),
            table->texture_offset_in_buffer,
            table->bindings.size() * heap.GetDescriptorSize(VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE),
            table->GetDescriptorReadAccess()
        );
    }
    before.Record(native);
    // Keep the existing staging, stale-batch rejection, completion token and
    // slot retirement protocol. Capture barriers before the visitor moves data.
    visitor.VisitCmd(&command);
    after.Record(native);
}

void RecordCompiledTlasUpdate(
    VulkanCommandList&              native,
    VulkanCommandVisitor&           visitor,
    const UpdateRaytracingSceneCmd& command
) {
    if (command.InstancesToUpdate().empty() && !command.ForceUpdate()) {
        return;
    }
    VulkanBarrierBatch before;
    const auto         protect = [&](VulkanBuffer* buffer, VkPipelineStageFlags2 stage, VkAccessFlags2 access) {
        VkBufferMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
        barrier.srcStageMask        = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        barrier.srcAccessMask       = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        barrier.dstStageMask        = stage;
        barrier.dstAccessMask       = access;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.buffer              = buffer->GetHandle();
        barrier.size                = VK_WHOLE_SIZE;
        before.buffer_barriers.push_back(barrier);
    };
    protect(
        ResourceCast(command.InstanceBuffer().Get()),
        command.InstancesToUpdate().empty() ? VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR :
                                              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        command.InstancesToUpdate().empty() ? VK_ACCESS_2_SHADER_READ_BIT : VK_ACCESS_2_SHADER_WRITE_BIT
    );
    protect(
        ResourceCast(command.ScratchBuffer().Get()),
        VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
        VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR
    );
    before.Record(native);
    // The visitor records the private upload -> build dependency. Public BLAS
    // input and TLAS output dependencies have already been emitted by RDG.
    visitor.VisitCmd(&command);
}

// Backend-private allocation and explicit barrier preparation. Each staging
// slice is exclusively owned until completion; no application state is inferred.
struct VulkanCommandPreparation {
    VulkanDevice&                   device;
    VulkanTemporaryBufferAllocator& temporary_buffer_allocator;
    EQueueType                      current_queue;
    VulkanBarrierRecorder           barriers;

    void UploadDependency(const BufferView& view) {
        barriers.Append(
            ResourceCast(view.GetBuffer()),
            view.GetByteOffset(),
            view.GetByteSize(),
            EBarrierQueueTransferPhase::None,
            VK_QUEUE_FAMILY_IGNORED,
            VK_QUEUE_FAMILY_IGNORED,
            VK_PIPELINE_STAGE_2_HOST_BIT,
            VK_ACCESS_2_HOST_WRITE_BIT,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT
        );
    }

    void Visit(const UploadBufferCmd* _cmd) {
        auto data_span  = _cmd->Data();
        auto tmp_buffer = temporary_buffer_allocator.AllocateUploadBuffer(_cmd->ByteSize(), 16);
        device.CopyData(tmp_buffer, data_span.data(), data_span.size_bytes());
        _cmd->staging_buffer = tmp_buffer;

        UploadDependency(_cmd->staging_buffer);
    }

    void Visit(const UploadTextureCmd* _cmd) {
        const auto data_span  = _cmd->Data();
        auto*      vk_texture = reinterpret_cast<VulkanTexture*>(_cmd->Handle());
        // The staging buffer can be larger than this upload's slice. Validate
        // the supplied data before allocating or copying into that slice.
        ValidateTextureTransferDataSize(*vk_texture, _cmd->Size(), data_span.size_bytes());
        auto tmp_buffer = temporary_buffer_allocator.AllocateUploadBuffer(data_span.size_bytes(), 16);
        device.CopyData(tmp_buffer, data_span.data(), data_span.size_bytes());
        _cmd->staging_buffer = tmp_buffer;

        UploadDependency(_cmd->staging_buffer);
    }

    void Visit(const CopyBackBufferCmd* _cmd) {
        auto tmp_buffer      = temporary_buffer_allocator.AllocateReadbackBuffer(_cmd->ByteSize(), 16);
        _cmd->staging_buffer = tmp_buffer;
    }

    void Visit(const CopyBackTextureCmd* _cmd) {
        auto* vk_texture = reinterpret_cast<VulkanTexture*>(_cmd->Handle());
        ValidateTextureTransferDataSize(*vk_texture, _cmd->Size(), _cmd->ByteSize());
        auto tmp_buffer      = temporary_buffer_allocator.AllocateReadbackBuffer(_cmd->ByteSize(), 16);
        _cmd->staging_buffer = tmp_buffer;
    }

    void Visit(const BuildAccelerationStructuresCmd* _cmd) {
        const Array<AccelerationStructureBuildParam>& params  = _cmd->Params();
        BufferView&                                   scratch = _cmd->Scratch();
        if (!scratch.GetBuffer()) {
            uint64 scratch_size      = 0;
            uint64 scratch_alignment = 256u;

            for (const AccelerationStructureBuildParam& param : params) {
                auto* vk_geo = ResourceCast(param.geometry.Get());
                scratch_size = Moer::AlignUp(scratch_size, scratch_alignment);
                scratch_size += param.mode == ERaytracingBuildMode::BUILD ? vk_geo->build_sizes_info.buildScratchSize :
                                                                            vk_geo->build_sizes_info.updateScratchSize;
            }
            scratch_size += scratch_alignment;

            scratch = temporary_buffer_allocator.AllocateScratch(scratch_size);
        }
    }

    void Visit(const BarrierCmd* _cmd) {
        if (!_cmd->HasExplicitBarriers()) {
            throw std::invalid_argument("Vulkan requires fully specified barriers");
        }

        if (_cmd->GetSrcQueue() != current_queue || _cmd->GetDstQueue() != current_queue) {
            LOG_CRITICAL(
                "Explicit BarrierCmd queue affinity mismatch: command={} "
                "current={}",
                static_cast<uint32>(_cmd->GetSrcQueue()),
                static_cast<uint32>(current_queue)
            );
            throw std::logic_error("explicit barrier recorded on the wrong queue");
        }

        const auto resolve_transfer = [&](const BarrierQueueTransfer& transfer) {
            std::pair<uint32, uint32> families{
                VK_QUEUE_FAMILY_IGNORED,
                VK_QUEUE_FAMILY_IGNORED,
            };
            if (transfer.phase == EBarrierQueueTransferPhase::None) {
                if (transfer.external) {
                    throw std::invalid_argument("Vulkan external ownership barrier requires a phase");
                }
                return families;
            }
            if (transfer.phase != EBarrierQueueTransferPhase::Release &&
                transfer.phase != EBarrierQueueTransferPhase::Acquire) {
                throw std::invalid_argument("Vulkan ownership barrier carries an unknown phase");
            }
            if (transfer.external) {
                const bool release  = transfer.phase == EBarrierQueueTransferPhase::Release;
                const auto managed  = release ? transfer.src_queue : transfer.dst_queue;
                const auto external = release ? transfer.dst_queue : transfer.src_queue;
                if (managed != current_queue || external != EQueueType::Ignore) {
                    throw std::invalid_argument("Vulkan external ownership barrier endpoint mismatch");
                }
                const auto family = device.GetQueueFamilyIndex(managed);
                if (family == VK_QUEUE_FAMILY_IGNORED) {
                    throw std::invalid_argument("Vulkan external ownership barrier has no native queue");
                }
                return release ? std::pair{family, uint32(VK_QUEUE_FAMILY_EXTERNAL)} :
                                 std::pair{uint32(VK_QUEUE_FAMILY_EXTERNAL), family};
            }
            if ((transfer.src_queue != EQueueType::Graphics && transfer.src_queue != EQueueType::Compute &&
                 transfer.src_queue != EQueueType::Copy) ||
                (transfer.dst_queue != EQueueType::Graphics && transfer.dst_queue != EQueueType::Compute &&
                 transfer.dst_queue != EQueueType::Copy) ||
                transfer.src_queue == transfer.dst_queue) {
                throw std::invalid_argument(
                    "Vulkan ownership barrier requires distinct managed "
                    "Graphics/Compute/Copy endpoints"
                );
            }
            const EQueueType expected_queue =
                transfer.phase == EBarrierQueueTransferPhase::Release ? transfer.src_queue : transfer.dst_queue;
            if (current_queue != expected_queue) {
                throw std::logic_error("Vulkan ownership barrier recorded on the wrong endpoint");
            }
            families.first  = device.GetQueueFamilyIndex(transfer.src_queue);
            families.second = device.GetQueueFamilyIndex(transfer.dst_queue);
            if (families.first == VK_QUEUE_FAMILY_IGNORED || families.second == VK_QUEUE_FAMILY_IGNORED ||
                families.first == families.second) {
                throw std::invalid_argument("Vulkan ownership barrier requires two distinct queue families");
            }
            return families;
        };

        for (const ExplicitBufferBarrier& barrier : _cmd->ExplicitBuffers()) {
            if (barrier.publish_external_state && barrier.src_state == barrier.dst_state &&
                !BarrierStateWrites(barrier.src_state) && barrier.queue_transfer.phase == EBarrierQueueTransferPhase::None) {
                continue; // Accepted export evidence only; no GPU dependency is needed.
            }
            if (barrier.src_state.texture_layout != ETextureLayout::TEXTURE_LAYOUT_UNDEFINED ||
                barrier.dst_state.texture_layout != ETextureLayout::TEXTURE_LAYOUT_UNDEFINED) {
                throw std::invalid_argument("explicit buffer barrier cannot carry a texture layout");
            }
            const auto [src_family, dst_family] = resolve_transfer(barrier.queue_transfer);
            barriers.Append(
                reinterpret_cast<VulkanBuffer*>(barrier.handle),
                barrier.offset,
                barrier.byte_size,
                barrier.queue_transfer.phase,
                src_family,
                dst_family,
                VulkanEnumTranslator::METoVkPipelineStageFlags2(barrier.src_state.stage),
                VulkanEnumTranslator::METoVkAccessFlags2(barrier.src_state.access),
                VulkanEnumTranslator::METoVkPipelineStageFlags2(barrier.dst_state.stage),
                VulkanEnumTranslator::METoVkAccessFlags2(barrier.dst_state.access)
            );
        }
        for (const ExplicitTextureBarrier& barrier : _cmd->ExplicitTextures()) {
            if (barrier.publish_external_state && barrier.src_state == barrier.dst_state &&
                !BarrierStateWrites(barrier.src_state) && barrier.queue_transfer.phase == EBarrierQueueTransferPhase::None) {
                continue;
            }
            const VkImageLayout src_layout = VulkanEnumTranslator::METoVKImageLayout(barrier.src_state.texture_layout);
            const VkImageLayout dst_layout = VulkanEnumTranslator::METoVKImageLayout(barrier.dst_state.texture_layout);
            if (src_layout == VK_IMAGE_LAYOUT_MAX_ENUM || dst_layout == VK_IMAGE_LAYOUT_MAX_ENUM) {
                throw std::invalid_argument("explicit texture barrier carries an unsupported layout");
            }
            const auto [src_family, dst_family] = resolve_transfer(barrier.queue_transfer);
            barriers.Append(
                reinterpret_cast<VulkanTexture*>(barrier.handle),
                VulkanEnumTranslator::METoVKImageAspectFlags(barrier.texture_aspects),
                barrier.mip_level,
                barrier.mip_count,
                barrier.array_layer,
                barrier.array_count,
                barrier.queue_transfer.phase,
                src_family,
                dst_family,
                VulkanEnumTranslator::METoVkPipelineStageFlags2(barrier.src_state.stage),
                VulkanEnumTranslator::METoVkAccessFlags2(barrier.src_state.access),
                src_layout,
                VulkanEnumTranslator::METoVkPipelineStageFlags2(barrier.dst_state.stage),
                VulkanEnumTranslator::METoVkAccessFlags2(barrier.dst_state.access),
                dst_layout
            );
        }
    }
};

void RecordCompiledCommands(
    VulkanDevice&         device,
    VulkanCommandContext& context,
    CmdSubmit&            submit,
    VulkanCommandVisitor& visitor,
    EQueueType            queue,
    bool                  suppress_timestamp_queries = false
) {
    VulkanCommandPreparation preparation{device, context.GetTemporaryBufferAllocator(), queue};
    for (const auto& command : submit.cmds) {
        if (suppress_timestamp_queries && command->Type() == Command::EType::Query) {
            continue;
        }
        if (command->Type() == Command::EType::UpdateBindlessArray) {
            RecordCompiledBindlessUpdate(
                device, context.GetCommandList(), visitor, static_cast<const UpdateBindlessArrayCmd&>(*command)
            );
            continue;
        }
        if (command->Type() == Command::EType::BuildAccel) {
            const auto* build = static_cast<const BuildAccelerationStructuresCmd*>(command.get());
            preparation.Visit(build);
            // Scratch is backend-private. Vertex/index inputs and BLAS output
            // are exclusively synchronized by the graph's declared resources.
            VulkanBarrierBatch     before;
            VkBufferMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
            barrier.srcStageMask  = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            barrier.srcAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            barrier.dstStageMask  = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
            barrier.dstAccessMask =
                VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
            barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.buffer                                            = ResourceCast(build->Scratch().GetBuffer())->GetHandle();
            barrier.offset                                            = build->Scratch().byte_offset;
            barrier.size                                              = build->Scratch().GetByteSize();
            before.buffer_barriers.push_back(barrier);
            before.Record(context.GetCommandList());
            visitor.VisitCmd(command.get());
            continue;
        }
        if (command->Type() == Command::EType::BuildTLAS) {
            RecordCompiledTlasUpdate(
                context.GetCommandList(), visitor, static_cast<const UpdateRaytracingSceneCmd&>(*command)
            );
            continue;
        }
        // Only private staging allocations and explicit barriers are prepared.
        // Shader arguments, attachments and bindless membership are not scanned.
        switch (command->Type()) {
            case Command::EType::UploadBuffer:
                preparation.Visit(static_cast<const UploadBufferCmd*>(command.get()));
                break;
            case Command::EType::UploadTexture:
                preparation.Visit(static_cast<const UploadTextureCmd*>(command.get()));
                break;
            case Command::EType::CopyBackBuffer:
                preparation.Visit(static_cast<const CopyBackBufferCmd*>(command.get()));
                break;
            case Command::EType::CopyBackTexture:
                preparation.Visit(static_cast<const CopyBackTextureCmd*>(command.get()));
                break;
            case Command::EType::Barrier:
                preparation.Visit(static_cast<const BarrierCmd*>(command.get()));
                break;
            default:
                break;
        }
        preparation.barriers.Flush(context.GetCommandList());
        visitor.VisitCmd(command.get());
        const BufferView readback = command->Type() == Command::EType::CopyBackBuffer ?
                                        static_cast<const CopyBackBufferCmd*>(command.get())->staging_buffer :
                                    command->Type() == Command::EType::CopyBackTexture ?
                                        static_cast<const CopyBackTextureCmd*>(command.get())->staging_buffer :
                                        BufferView{};
        if (readback.GetBuffer()) {
            preparation.barriers.Append(
                ResourceCast(readback.GetBuffer()),
                readback.GetByteOffset(),
                readback.GetByteSize(),
                EBarrierQueueTransferPhase::None,
                VK_QUEUE_FAMILY_IGNORED,
                VK_QUEUE_FAMILY_IGNORED,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_HOST_BIT,
                VK_ACCESS_2_HOST_READ_BIT
            );
            preparation.barriers.Flush(context.GetCommandList());
        }
    }
}

void VulkanCommandRecorder::RecordCopyCommands(
    VulkanCommandContext& context,
    CmdSubmit&            submit,
    bool                  suppress_timestamp_queries
) {
    auto&                 native = context.GetCommandList();
    VulkanCommandVisitor  visitor(device, context, native, submit.cached_args);
    VK_CHECK_RESULT(native.Begin());
    native.BeginLabel("Copy", {0.0f, 1.0f, 1.0f, 1.0f});
    RecordCompiledCommands(device, context, submit, visitor, EQueueType::Copy, suppress_timestamp_queries);
    native.EndLabel();
    VK_CHECK_RESULT(native.End());
}

namespace {

struct VulkanCommandRecordingFailure {
    std::string_view reason;
    VkResult         result;
};

struct QueryRequirements {
    uint32 timestamps{0};
    uint32 occlusions{0};
};

QueryRequirements ValidateRecordingRequest(VulkanDevice& device, const CmdSubmit& submit, EQueueType queue) {
    size_t timestamps = 0;
    size_t occlusions = 0;
    for (const auto& command : submit.cmds) {
        if (!command || command->Type() != Command::EType::Query) {
            continue;
        }
        const auto& query = static_cast<const QueryCmd&>(*command);
        timestamps += query.IsTimestamp();
        occlusions += query.IsOcclusion() && query.IsBegin();
    }
    if (timestamps != 0 && device.GetTimestampValidBits(queue) == 0) {
        throw VulkanCommandRecordingFailure{
            "queue family does not support timestamp queries", VK_ERROR_FEATURE_NOT_PRESENT
        };
    }
    if (occlusions != 0 && queue != EQueueType::Graphics) {
        throw VulkanCommandRecordingFailure{
            "occlusion queries require the Graphics queue", VK_ERROR_FEATURE_NOT_PRESENT
        };
    }
    if (timestamps > std::numeric_limits<uint32>::max() || occlusions > std::numeric_limits<uint32>::max()) {
        throw VulkanCommandRecordingFailure{"query capacity exceeds uint32", VK_ERROR_OUT_OF_POOL_MEMORY};
    }
    if (!submit.cmds.empty() && submit.resource_state_ownership != ERHIResourceStateOwnership::Compiled) {
        throw VulkanCommandRecordingFailure{
            "submission did not provide a compiled resource plan", VK_ERROR_FEATURE_NOT_PRESENT
        };
    }
    return {static_cast<uint32>(timestamps), static_cast<uint32>(occlusions)};
}

void PrepareQueryPools(
    VulkanCommandContext&    context,
    const QueryRequirements& queries,
    EQueueType               queue,
    uint64                   timeline
) {
#if MOER_VULKAN_TEST_SUPPORT
    if (queries.timestamps != 0) {
        if (const auto* override = GetVulkanScriptedQueryPreparationOverrideForTesting()) {
            VkResult result = override->callback(override->context, queue, timeline, queries.timestamps);
            // A scripted preparation failure must not masquerade as device loss.
            if (result == VK_ERROR_DEVICE_LOST) {
                result = VK_ERROR_FEATURE_NOT_PRESENT;
            }
            if (result != VK_SUCCESS) {
                throw VulkanCommandRecordingFailure{"scripted timestamp query preparation rejection", result};
            }
        }
    }
#endif
    // Reserve before Begin(): preparation failure must not follow native side effects.
    context.EnsureQueryCapacity(queries.timestamps, queries.occlusions);
}

} // namespace

void VulkanCommandRecorder::RecordCommands(VulkanPendingSubmission& pending) {
    assert(GetCurrentRHIThreadRole() == ERHIThreadRole::Translate);
    if (device.IsFaulted()) {
        RejectRecording(pending, {EVulkanOperationStatus::Rejected, device.GetFirstFaultResult()}, "device is faulted");
        return;
    }

    QueryRequirements queries;
    try {
        pending.resource_state_program = VulkanResourceStateValidator::Compile(pending.submit);
        queries                     = ValidateRecordingRequest(device, pending.submit, queue_type);
        if (!SupportsCompiledCommands(pending.submit, queue_type)) {
            throw VulkanCommandRecordingFailure{
                "compiled submission contains an unsupported command or inferred barrier", VK_ERROR_FEATURE_NOT_PRESENT
            };
        }
    } catch (const VulkanCommandRecordingFailure& failure) {
        RejectRecording(pending, {EVulkanOperationStatus::Rejected, failure.result}, failure.reason);
        return;
    } catch (const std::logic_error& error) {
        RejectRecording(pending, {EVulkanOperationStatus::Rejected, VK_ERROR_FEATURE_NOT_PRESENT}, error.what());
        return;
    } catch (const std::bad_alloc& error) {
        RejectRecording(pending, {EVulkanOperationStatus::Rejected, VK_ERROR_OUT_OF_HOST_MEMORY}, error.what());
        return;
    }

    std::shared_ptr<const VulkanDescriptorRecordingPlan> descriptor_plan;
    try {
        pending.descriptor_lease = device.GetGlobalDescriptorHeap().CreateDescriptorBufferLease();
        descriptor_plan          = PrepareDescriptorRecordingPlan(device, pending.submit, pending.descriptor_lease);
    } catch (const std::bad_alloc&) {
        RejectRecording(
            pending,
            {EVulkanOperationStatus::Rejected, VK_ERROR_OUT_OF_HOST_MEMORY},
            "descriptor reservation metadata allocation failed"
        );
        return;
    }
    if (!descriptor_plan) {
        RejectRecording(
            pending,
            device.IsFaulted() ? VulkanOperationResult{EVulkanOperationStatus::Faulted, device.GetFirstFaultResult()} :
                                 VulkanOperationResult{EVulkanOperationStatus::Rejected, VK_ERROR_OUT_OF_POOL_MEMORY},
            "descriptor batch does not fit available storage"
        );
        return;
    }

    // Retain the context before any recording or query-pool side effects.
    pending.command_context       = AcquireContext();
    VulkanCommandContext& context = *pending.command_context;
    try {
        PrepareQueryPools(context, queries, queue_type, pending.timeline);
    } catch (const VulkanCommandRecordingFailure& failure) {
        RejectRecording(pending, {EVulkanOperationStatus::Rejected, failure.result}, failure.reason);
        return;
    } catch (const std::exception& error) {
        const bool faulted = device.IsFaulted();
        RejectRecording(
            pending,
            {faulted ? EVulkanOperationStatus::Faulted : EVulkanOperationStatus::Rejected,
             faulted ? device.GetFirstFaultResult() : VK_ERROR_OUT_OF_POOL_MEMORY},
            error.what()
        );
        return;
    } catch (...) {
        const bool faulted = device.IsFaulted();
        RejectRecording(
            pending,
            {faulted ? EVulkanOperationStatus::Faulted : EVulkanOperationStatus::Rejected,
             faulted ? device.GetFirstFaultResult() : VK_ERROR_OUT_OF_POOL_MEMORY},
            "query pool preparation failed"
        );
        return;
    }

    const auto fail_recording = [&](std::string_view reason, VkResult result) {
        // Native recording can have CPU-side effects. Do not replay this request.
        device.TryLatchFirstFault(pending.context, result, false, false, true);
        RejectRecording(pending, {EVulkanOperationStatus::Rejected, result}, reason);
        pending.deferred_releases = TakeDeferredReleases();
    };
    double elapsed_ms = 0.0;
    try {
        elapsed_ms = RecordPreparedCommands(pending, descriptor_plan);
    } catch (const VulkanCommandRecordingFailure& failure) {
        fail_recording(failure.reason, failure.result);
        return;
    } catch (const StaleBindlessUpdateBatch&) {
        fail_recording("stale-bindless-update", VK_ERROR_VALIDATION_FAILED_EXT);
        return;
    } catch (const std::exception& error) {
        fail_recording(error.what(), VK_ERROR_OUT_OF_POOL_MEMORY);
        return;
    } catch (...) {
        fail_recording("unknown-recording-exception", VK_ERROR_UNKNOWN);
        return;
    }

    pending.deferred_releases   = TakeDeferredReleases();
    pending.has_native_commands = !pending.submit.cmds.empty();
    profiler->FinishRecording(pending.submit, elapsed_ms);
}

double VulkanCommandRecorder::RecordPreparedCommands(
    VulkanPendingSubmission&                                    _pending,
    const std::shared_ptr<const VulkanDescriptorRecordingPlan>& _descriptor_plan
) {
    const CmdSubmit&      submit                   = _pending.submit;
    VulkanCommandContext& context                  = *_pending.command_context;
    VulkanCommandList&    command_list             = context.GetCommandList();
    const bool            has_cmd                  = !submit.cmds.empty();
    const bool            begins_profiling_frame   = submit.BeginsProfilingFrame();
    const bool            ends_profiling_frame     = submit.EndsProfilingFrame();
    const bool            complete_profiling_frame = submit.ProfilingPhase() == ERHIProfilingPhase::Complete;
    Timer                 timer;
    VulkanCommandVisitor  visitor(
        device, context, command_list, submit.cached_args, &profiler->storage, submit.EmitsProfilingQueries()
    );
    if (has_cmd) {
        command_list.SetDescriptorRecordingPlan(_descriptor_plan);
        const VkResult begin_result = command_list.Begin();
        if (begin_result != VK_SUCCESS) {
            throw VulkanCommandRecordingFailure{"command-buffer-begin-failed", begin_result};
        }
        if (begins_profiling_frame) {
            profiler->storage.CollectProfiling(command_list.GetHandle());

            {
                std::unique_lock<std::mutex> profiler_lock(profiler->mutex);
                profiler->cached_entry = profiler->storage.GetProfilerEntry();
            }
            profiler->storage.BeginProfilerSession(command_list, "Graphics Exec");

            if (complete_profiling_frame) {
                profiler->ResetSplitFrame();
                timer.Start();
            } else {
                profiler->BeginSplitFrame();
            }
        }

        const std::string_view queue_label = !submit.debug_label.empty()        ? std::string_view(submit.debug_label) :
                                             queue_type == EQueueType::Graphics ? "Graphics Exec" :
                                             queue_type == EQueueType::Compute  ? "Compute Exec" :
                                                                                  "Copy Exec";
        const float4           queue_label_color =
            !submit.debug_label.empty() ? submit.debug_label_color : float4{1.0f, 0.0f, 0.0f, 1.0f};
        command_list.BeginLabel(queue_label, queue_label_color);
    }

    RecordCompiledCommands(device, context, _pending.submit, visitor, queue_type);
    if (has_cmd) {
        if (ends_profiling_frame) {
            profiler->storage.EndProfilerSession(command_list, "Graphics Exec");
        }
        command_list.EndLabel();
        const VkResult end_result = command_list.End();
        if (end_result != VK_SUCCESS) {
            throw VulkanCommandRecordingFailure{"command-buffer-end-failed", end_result};
        }
        device.GetGlobalDescriptorHeap().FlushDescriptorWrites(_pending.descriptor_lease);
    }

    if (has_cmd && complete_profiling_frame) {
        timer.Stop();
        return timer.ElapsedMilliseconds();
    }
    return 0.0;
}

} // namespace Moer::Render
