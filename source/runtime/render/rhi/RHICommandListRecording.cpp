#include "PixelFormat.h"
#include "RHIDeviceImpl.h"
#include "misc/STL.h"
#include "misc/Types.h"
#include "rhi/RHICommand.h"
#include "rhi/RHICommandListInternal.h"
#include "rhi/RHICommon.h"
#include "rhi/RHIResource.h"
#include "rhi/RHIPipelineState.h"
#include "rhi/RHIThreadOwnership.h"
#include "shader/ShaderPipeline.h"
#include "shader/ShaderResourceManager.h"

#include <algorithm>
#include <atomic>
#include <iterator>
#include <limits>
#include <optional>
#include <stdexcept>

namespace Moer::Render {
using CommandListDetail::InvokeCallbacksNoexcept;
using CommandListDetail::NextNonZeroId;
using CommandListDetail::RejectDetachedSignalsNoexcept;

namespace {
std::atomic<uint64> g_readback_token_id{1};

// A named dispatch uses the same profiling source as surrounding timed
// scopes. A dropped source must never silently reserve a legacy queue slot.
struct DispatchProfile {
    explicit DispatchProfile(CommandList& list, ProfileSection section) : legacy(section) {
        if (section.name == "Other") return;
        if (list.HasGpuScopeRecorder()) {
            marker.emplace(list, section.name, GpuMarkerPalette::Scope(), EGpuMarkerMode::Timestamp);
        } else if (!list.IsLegacyGpuProfilingSuppressedForGeneration()) {
            return;
        }
        legacy = ProfileSection("Other");
    }

    ProfileSection legacy;
    std::optional<ScopedGpuMarker> marker;
};

uint3 FullTextureMipExtent(
    const Texture& texture,
    uint32         mip_level
) noexcept {
    const uint3 base_extent = texture.GetExtent();
    const auto  mip_dimension = [mip_level](uint32 dimension) noexcept {
        if (mip_level >= std::numeric_limits<uint32>::digits) {
            return 1u;
        }
        return std::max(dimension >> mip_level, 1u);
    };
    return uint3(
        mip_dimension(uint32(base_extent.x)),
        mip_dimension(uint32(base_extent.y)),
        mip_dimension(uint32(base_extent.z))
    );
}

uint3 TextureCopyExtent(const TextureView& view) noexcept {
    const Texture* texture = view.GetTexture();
    if (texture == nullptr) {
        return view.extent;
    }
    const uint3 base_extent = texture->GetExtent();
    if (view.extent.x != base_extent.x ||
        view.extent.y != base_extent.y ||
        view.extent.z != base_extent.z) {
        // IO and explicit region callers already describe the selected mip
        // or partial region. Do not apply the mip shift a second time.
        return view.extent;
    }
    return FullTextureMipExtent(*texture, view.mip_level);
}

bool IsOwningTextureReadbackSupported(
    const TextureView& view
) noexcept {
    const Texture* texture = view.GetTexture();
    if (texture == nullptr) {
        return false;
    }

    // GetMipByteSize is currently a texel-stride calculation. Keep the
    // owning contract honest by accepting only the contiguous,
    // single-plane color range until block-compressed and multi-plane
    // packing is represented explicitly by the RHI.
    const uint32 format = static_cast<uint32>(texture->GetFormat());
    const bool   contiguous_single_plane_color =
        format >= static_cast<uint32>(PF_R4G4_UNORM_PACK8) &&
        format <= static_cast<uint32>(PF_E5B9G9R9_UFLOAT_PACK32);
    const ETextureUsageFlags required_usage =
        ETextureUsageFlags::TRANSFER_SRC;
    const uint3 base_extent = texture->GetExtent();
    const uint3 mip_extent =
        FullTextureMipExtent(*texture, view.mip_level);
    const bool full_subresource_extent =
        (view.extent.x == base_extent.x &&
         view.extent.y == base_extent.y &&
         view.extent.z == base_extent.z) ||
        (view.extent.x == mip_extent.x &&
         view.extent.y == mip_extent.y &&
         view.extent.z == mip_extent.z);
    return contiguous_single_plane_color &&
           view.format == texture->GetFormat() &&
           texture->GetAspectFlags() == ETextureAspectFlags::COLOR &&
           texture->GetNumSamples() == 1 &&
           (texture->GetUsage() & required_usage) == required_usage &&
           view.offset.x == 0 && view.offset.y == 0 &&
           view.offset.z == 0 && full_subresource_extent;
}

} // namespace

CommandList::ComputeDispatcher::ComputeDispatcher(
    ComputePipeline& _pso,
    CommandList&     _cmd_list,
    ArrayArguments&& _args
) :
    cmd_list(_cmd_list),
    pso(_pso),
    args(std::move(_args)) {}
CommandList::ComputeDispatcher::ComputeDispatcher(ComputePipeline& _pso, CommandList& _cmd_list) :
    cmd_list(_cmd_list),
    pso(_pso),
    args(TEmptyShaderArg{}) {}

CommandList::ComputeDispatcher::ComputeDispatcher(
    ComputePipeline&  _pso,
    CommandList&      _cmd_list,
    ArrayArgReference _arg_ref
) :
    cmd_list(_cmd_list),
    pso(_pso),
    args(_arg_ref) {}

CommandList::DrawDispatcher::DrawDispatcher(
    RasterPipeline&  _pso,
    CommandList&     _cmd_list,
    ArrayArguments&& _args
) :
    cmd_list(_cmd_list),
    args(std::move(_args)),
    pso(_pso) {}

CommandList::DrawDispatcher::DrawDispatcher(RasterPipeline& _pso, CommandList& _cmd_list) :
    cmd_list(_cmd_list),
    pso(_pso),
    args({}) {}

void CommandList::ComputeDispatcher::Dispatch(
    uint3            group_count,
    std::string_view name,
    ProfileSection   section
) {
    ValidateRHICommandAccess("CommandList::Dispatch");
    if (pso.handle.IsValid() == false) {
        LOG_ERROR(
            "Attempt to dispatch a compute with invalid PSO. Please check if the PSO is created "
            "successfully. PSO name: \"{}\"",
            name
        );
    }
    cmd_list.RetainResource(pso.handle.GetState());
    cmd_list.Retain(args);
    DispatchProfile profile(cmd_list, section);
    cmd_list.commands.push_back(MakeUnique<DispatchCmd>(std::move(args), pso.handle, group_count, profile.legacy));
    cmd_list.commands.back()->name = name;
}

void CommandList::ComputeDispatcher::DispatchIndirect(
    BufferView       indirect,
    std::string_view name,
    ProfileSection   section
) {
    ValidateRHICommandAccess("CommandList::DispatchIndirect");
    cmd_list.Retain(indirect);
    cmd_list.RetainResource(pso.handle.GetState());
    cmd_list.Retain(args);
    DispatchProfile profile(cmd_list, section);
    cmd_list.commands.push_back(MakeUnique<DispatchCmd>(std::move(args), pso.handle, indirect, profile.legacy));
    cmd_list.commands.back()->name = name;
}


void CommandList::CopyFrom(BufferView src, BufferView dst, std::string_view name) {
    ValidateRHICommandAccess("CommandList::CopyFrom");
    Retain(src);
    Retain(dst);
    commands.push_back(
        MakeUnique<CopyBufferCmd>(
            reinterpret_cast<uint64>(src.GetBuffer()),
            reinterpret_cast<uint64>(dst.GetBuffer()),
            src.byte_offset,
            dst.byte_offset,
            src.GetByteSize(),
            name
        )
    );
}
void CommandList::CopyFrom(TextureView src, TextureView dst, std::string_view name) {
    ValidateRHICommandAccess("CommandList::CopyFrom");
    const auto valid_range = [](TextureView view) {
        return view.texture && view.num_array && view.array_layer <= view.texture->GetNumArray() &&
               view.num_array <= view.texture->GetNumArray() - view.array_layer;
    };
    if (!valid_range(src) || !valid_range(dst) || src.num_array != dst.num_array) {
        throw std::invalid_argument("Texture copy requires matching, valid array ranges");
    }
    Retain(src);
    Retain(dst);
    for (uint32 layer = 0; layer < src.num_array; ++layer) {
        commands.push_back(
            MakeUnique<CopyTextureCmd>(
                src.texture->GetFormat(),
                reinterpret_cast<uint64>(src.texture),
                reinterpret_cast<uint64>(dst.texture),
                src.mip_level,
                dst.mip_level,
                src.offset,
                dst.offset,
                TextureCopyExtent(src),
                name,
                src.array_layer + layer,
                dst.array_layer + layer
            )
        );
    }
}
void CommandList::CopyFrom(TextureView src, BufferView dst, std::string_view name) {
    ValidateRHICommandAccess("CommandList::CopyFrom");
    Retain(src);
    Retain(dst);
    commands.push_back(
        MakeUnique<CopyTextureToBufferCmd>(
            src.texture->GetFormat(),
            reinterpret_cast<uint64>(src.texture),
            reinterpret_cast<uint64>(dst.GetBuffer()),
            src.offset,
            dst.byte_offset,
            TextureCopyExtent(src),
            src.mip_level,
            src.array_layer,
            name
        )
    );
}
void CommandList::CopyFrom(BufferView src, TextureView dst, std::string_view name) {
    ValidateRHICommandAccess("CommandList::CopyFrom");
    Retain(src);
    Retain(dst);
    commands.push_back(
        MakeUnique<CopyBufferToTextureCmd>(
            dst.texture->GetFormat(),
            reinterpret_cast<uint64>(src.GetBuffer()),
            reinterpret_cast<uint64>(dst.texture),
            src.byte_offset,
            dst.offset,
            TextureCopyExtent(dst),
            dst.mip_level,
            dst.array_layer,
            name
        )
    );
}

void CommandList::CopyFrom(std::span<byte> data, TextureView texture, std::string_view name) {
    Retain(texture);
    CopyFrom(std::span<const byte>(data.data(), data.size()), texture, name);
}

void CommandList::CopyFrom(
    std::span<const byte> data,
    TextureView           texture,
    std::string_view      name
) {
    Retain(texture);
    ValidateRHICommandAccess("CommandList::CopyFrom");
    uint3 extent = uint3(
        std::max(uint32(texture.extent.x) >> texture.mip_level, 1u),
        std::max(uint32(texture.extent.y) >> texture.mip_level, 1u),
        std::max(uint32(texture.extent.z) >> texture.mip_level, 1u)
    );
    Array<byte> owned_data(data.begin(), data.end());
    commands.push_back(
        MakeUnique<UploadTextureCmd>(
            texture.texture->GetFormat(),
            reinterpret_cast<uint64>(texture.texture),
            texture.mip_level,
            texture.array_layer,
            texture.offset,
            extent,
            std::move(owned_data),
            name
        )
    );
}

void CommandList::CopyFrom(std::span<byte> data, BufferView buffer, std::string_view name) {
    Retain(buffer);
    CopyFrom(std::span<const byte>(data.data(), data.size()), buffer, name);
}

void CommandList::CopyFrom(
    std::span<const byte> data,
    BufferView            buffer,
    std::string_view      name
) {
    Retain(buffer);
    ValidateRHICommandAccess("CommandList::CopyFrom");
    if (data.size() == 0) {
        return;
    }
    Array<byte> owned_data(data.begin(), data.end());
    commands.push_back(
        MakeUnique<UploadBufferCmd>(
            reinterpret_cast<uint64>(buffer.GetBuffer()),
            buffer.GetByteOffset(),
            data.size_bytes(),
            std::move(owned_data),
            name
        )
    );
}

void CommandList::CopyFrom(BufferView src, std::span<byte> data, std::string_view name) {
    Retain(src);
    ValidateRHICommandAccess("CommandList::CopyFrom");
    commands.push_back(
        MakeUnique<CopyBackBufferCmd>(
            reinterpret_cast<uint64>(src.GetBuffer()),
            src.GetByteOffset(),
            src.GetByteSize(),
            data.data(),
            name
        )
    );
}

void CommandList::CopyFrom(TextureView src, std::span<byte> data, std::string_view name) {
    Retain(src);
    ValidateRHICommandAccess("CommandList::CopyFrom");
    bool b_valid_size = data.size() > 0 && src.GetTexture();
    if (!b_valid_size) {
        return;
    }
    uint32 mip_size = src.GetTexture()->GetMipByteSize(src.mip_level);
    b_valid_size &= mip_size <= data.size();

    assert(b_valid_size && "Fatal: Copy back data size is less than texture mip size");
    commands.push_back(
        MakeUnique<CopyBackTextureCmd>(
            reinterpret_cast<uint64>(src.texture),
            src.mip_level,
            src.array_layer,
            src.offset,
            TextureCopyExtent(src),
            std::span<byte>(data.data(), mip_size),
            name
        )
    );
}

ReadbackFuture CommandList::Readback(
    BufferView       src,
    std::string_view name
) {
    ValidateRHICommandAccess("CommandList::Readback");
    if (src.GetBuffer() == nullptr || src.GetByteSize() == 0 ||
        !src.GetBuffer()->SupportsOwningReadback()) {
        return {};
    }

    Retain(src);
    GpuCompletionToken completion_token(
        CommandListDetail::NextGpuCompletionTokenId(), name
    );
    GpuCompletionFuture completion = completion_token.GetFuture();
    ReadbackToken token = ReadbackBackendAccess::Create(
        NextNonZeroId(g_readback_token_id),
        static_cast<std::size_t>(src.GetByteSize()),
        name,
        std::move(completion)
    );
    ReadbackFuture future = token.GetFuture();
    UniquePtr<Command> command = MakeUnique<CopyBackBufferCmd>(
        reinterpret_cast<uint64>(src.GetBuffer()),
        src.GetByteOffset(),
        src.GetByteSize(),
        std::move(token),
        name
    );
    commands.reserve(commands.size() + 1);
    gpu_completion_tokens.reserve(gpu_completion_tokens.size() + 1);
    gpu_completion_cancellation_domain.Register(completion_token);
    gpu_completion_tokens.emplace_back(std::move(completion_token));
    commands.emplace_back(std::move(command));
    return future;
}

ReadbackFuture CommandList::Readback(
    TextureView      src,
    std::string_view name
) {
    ValidateRHICommandAccess("CommandList::Readback");
    const Texture* texture = src.GetTexture();
    if (texture == nullptr ||
        src.num_mips != 1 || src.num_array != 1 ||
        src.mip_level >= texture->GetNumMips() ||
        src.array_layer >= texture->GetNumArray() ||
        !texture->SupportsOwningReadback() ||
        !IsOwningTextureReadbackSupported(src)) {
        return {};
    }

    const uint64 byte_size =
        texture->GetMipByteSize(src.mip_level);
    if (byte_size == 0) {
        return {};
    }

    Retain(src);
    GpuCompletionToken completion_token(
        CommandListDetail::NextGpuCompletionTokenId(), name
    );
    GpuCompletionFuture completion = completion_token.GetFuture();
    ReadbackToken token = ReadbackBackendAccess::Create(
        NextNonZeroId(g_readback_token_id),
        static_cast<std::size_t>(byte_size),
        name,
        std::move(completion)
    );
    ReadbackFuture future = token.GetFuture();
    UniquePtr<Command> command = MakeUnique<CopyBackTextureCmd>(
        reinterpret_cast<uint64>(src.texture),
        src.mip_level,
        src.array_layer,
        src.offset,
        TextureCopyExtent(src),
        std::move(token),
        name
    );
    commands.reserve(commands.size() + 1);
    gpu_completion_tokens.reserve(gpu_completion_tokens.size() + 1);
    gpu_completion_cancellation_domain.Register(completion_token);
    gpu_completion_tokens.emplace_back(std::move(completion_token));
    commands.emplace_back(std::move(command));
    return future;
}

void CommandList::CopyFrom(Array<byte>&& data, BufferView dst, std::string_view name) {
    Retain(dst);
    ValidateRHICommandAccess("CommandList::CopyFrom");
    if (data.size() == 0) {
        return;
    }
    commands.push_back(
        MakeUnique<UploadBufferCmd>(
            reinterpret_cast<uint64>(dst.GetBuffer()),
            dst.GetByteOffset(),
            data.size(),
            std::move(data),
            name
        )
    );
}

void CommandList::CopyFrom(Array<byte>&& data, TextureView dst, std::string_view name) {
    Retain(dst);
    ValidateRHICommandAccess("CommandList::CopyFrom");
    if (data.size() == 0) {
        return;
    }
    commands.push_back(
        MakeUnique<UploadTextureCmd>(
            dst.texture->GetFormat(),
            reinterpret_cast<uint64>(dst.texture),
            dst.mip_level,
            dst.array_layer,
            dst.offset,
            TextureCopyExtent(dst),
            std::move(data),
            name
        )
    );
}

void CommandList::SetRenderCmds(
    PipelineHandle&                 handle,
    ArrayArguments&&                args,
    RenderPassInfo&&                info,
    Array<MeshDrawData>&&           mesh_data,
    std::optional<std::string_view> name
) {
    ValidateRHICommandAccess("CommandList::SetRenderCmds");
    if (!handle.IsValid()) {
        LOG_ERROR(
            "Attempt to record a draw command with an invalid PSO. Please check if the PSO is created "
            "successfully. PSO name: \"{}\"",
            name.value_or("Unnamed PSO")
        );
    }

    RetainResource(handle.GetState());
    Retain(args);
    Retain(info);
    for (const auto& draw : mesh_data) {
        Retain(draw);
    }
    commands.push_back(
        MakeUnique<SetDrawStateCmd>(handle, std::move(args), std::move(info), std::move(mesh_data))
    );
    if (name.has_value()) {
        commands.back()->name = *name;
    }
}

void CommandList::SetMultiRenderCmds(
    RenderPassInfo&& pass_info,
    DrawBatch&&      batch,
    std::string_view name
) {
    ValidateRHICommandAccess("CommandList::SetMultiRenderCmds");
    Retain(pass_info);
    for (const auto& draw : batch.draw_cmds) {
        RetainResource(draw.handle.GetState());
        Retain(draw.args);
        std::visit([this](const auto& draws) {
            for (const auto& item : draws) {
                Retain(item);
            }
        },
                   draw.mesh_dispatch_data);
    }
    commands.push_back(MakeUnique<MultiDrawCmd>(std::move(batch), std::move(pass_info), name));
}

UniquePtr<Command> BindlessArray::CreateUpdateCommand() { return {}; }

void CommandList::UpdateBindlessArray(BindlessArrayRef array) {
    ValidateRHICommandAccess("CommandList::UpdateBindlessArray");
    assert(array && "Bindless array is null");
    if (auto update = array->CreateUpdateCommand()) {
        commands.push_back(std::move(update));
    }
}

void CommandList::ClearResource(BufferView buffer, uint32 value) {
    ValidateRHICommandAccess("CommandList::ClearResource");
    Retain(buffer);
    commands.emplace_back(MakeUnique<ClearResourceCmd>(buffer, value));
}

void CommandList::ClearResource(TextureView texture, float4 color) {
    ValidateRHICommandAccess("CommandList::ClearResource");
    Retain(texture);
    commands.emplace_back(MakeUnique<ClearResourceCmd>(texture, color));
}

void CommandList::ClearResource(TextureView texture, uint32 value) {
    ValidateRHICommandAccess("CommandList::ClearResource");
    Retain(texture);
    commands.emplace_back(MakeUnique<ClearResourceCmd>(texture, value));
}


#pragma region[ raytracing ]

void CommandList::BuildAccelerationStructures(Array<AccelerationStructureBuildParam>&& geometries) {
    ValidateRHICommandAccess("CommandList::BuildAccelerationStructures");
    for (const auto& param : geometries) {
        RetainResource(param.geometry.Get());
    }
    commands.emplace_back(MakeUnique<BuildAccelerationStructuresCmd>(std::move(geometries)));
}

void CommandList::UpdateRaytracingScene(RaytracingSceneRef scene) {
    ValidateRHICommandAccess("CommandList::UpdateRaytracingScene");
    if (!scene) {
        return;
    }
    UniquePtr<Command> command = scene->UpdateScene();
    if (command) {
        UpdateRaytracingScene(std::move(command));
    }
}

void CommandList::UpdateRaytracingScene(UniquePtr<Command>&& prepared_update) {
    ValidateRHICommandAccess("CommandList::UpdateRaytracingScene");
    assert(
        prepared_update && prepared_update->Type() == Command::EType::BuildTLAS &&
        "Prepared ray tracing scene update must be a BuildTLAS command"
    );
    if (prepared_update && prepared_update->Type() == Command::EType::BuildTLAS) {
        const auto& update = static_cast<const UpdateRaytracingSceneCmd&>(*prepared_update);
        RetainResource(update.Scene().Get());
        RetainResource(update.InstanceBuffer().Get());
        RetainResource(update.ScratchBuffer().Get());
        RetainResource(update.Tlas().Get());
        for (const auto& geometry : update.GeometryRefs()) {
            RetainResource(geometry.Get());
        }
        commands.emplace_back(std::move(prepared_update));
    }
}

#pragma endregion

#pragma region[ custom commands ]

void CommandList::AddCustomCommand(UniquePtr<Command>&& cmd, std::string_view name) {
    ValidateRHICommandAccess("CommandList::AddCustomCommand");
    commands.push_back(std::move(cmd));
    commands.back()->name = name;
}

#pragma endregion

void CommandList::Barriers(
    std::span<const BarrierCreateInfo> barriers,
    EQueueType                         src_queue,
    EQueueType                         dst_queue
) {
    ValidateRHICommandAccess("CommandList::Barriers");
    if (barriers.empty()) {
        throw std::invalid_argument("explicit barrier batch cannot be empty");
    }
    if (src_queue == EQueueType::Ignore || src_queue == EQueueType::Num ||
        src_queue != dst_queue || src_queue != queue_type) {
        throw std::invalid_argument(
            "explicit barrier command affinity must match its CommandList queue"
        );
    }

    const auto is_supported_ownership_queue = [](EQueueType queue) {
        return queue == EQueueType::Graphics || queue == EQueueType::Compute ||
               queue == EQueueType::Copy;
    };
    for (const BarrierCreateInfo& barrier : barriers) {
        const auto& transfer = barrier.queue_transfer;
        switch (transfer.phase) {
            case EBarrierQueueTransferPhase::None:
                if (transfer.external ||
                    !((transfer.src_queue == EQueueType::Ignore && transfer.dst_queue == EQueueType::Ignore
                      ) ||
                      (transfer.src_queue == queue_type && transfer.dst_queue == queue_type))) {
                    throw std::invalid_argument(
                        "local explicit barrier endpoints must be ignored or match "
                        "the CommandList queue"
                    );
                }
                break;
            case EBarrierQueueTransferPhase::Release:
            case EBarrierQueueTransferPhase::Acquire:
                if (transfer.external) {
                    const bool release  = transfer.phase == EBarrierQueueTransferPhase::Release;
                    const auto managed  = release ? transfer.src_queue : transfer.dst_queue;
                    const auto external = release ? transfer.dst_queue : transfer.src_queue;
                    if (resource_state_ownership != ERHIResourceStateOwnership::Compiled ||
                        !is_supported_ownership_queue(managed) || managed != queue_type ||
                        external != EQueueType::Ignore) {
                        throw std::invalid_argument(
                            "external ownership barrier requires a compiled list on its managed endpoint"
                        );
                    }
                    break;
                }
                if (!is_supported_ownership_queue(transfer.src_queue) ||
                    !is_supported_ownership_queue(transfer.dst_queue) ||
                    transfer.src_queue == transfer.dst_queue) {
                    throw std::invalid_argument(
                        "queue ownership barrier requires distinct managed "
                        "Graphics/Compute/Copy endpoints"
                    );
                }
                if ((transfer.phase == EBarrierQueueTransferPhase::Release &&
                     queue_type != transfer.src_queue) ||
                    (transfer.phase == EBarrierQueueTransferPhase::Acquire &&
                     queue_type != transfer.dst_queue)) {
                    throw std::invalid_argument(
                        "queue ownership barrier was recorded on the wrong endpoint"
                    );
                }
                break;
            default:
                throw std::invalid_argument(
                    "explicit barrier carries an unknown queue-transfer phase"
                );
        }

        std::visit(
            [&](const auto& resource) {
                using TResource = std::decay_t<decltype(resource)>;
                if constexpr (std::is_same_v<TResource, TextureView>) {
                    const auto* texture = resource.GetTexture();
                    const auto  aspects =
                        static_cast<uint32>(barrier.texture_aspects);
                    const auto available_aspects =
                        texture == nullptr ? 0u :
                                             static_cast<uint32>(texture->GetAspectFlags());
                    if (texture == nullptr || resource.num_mips == 0 ||
                        resource.num_array == 0 ||
                        resource.mip_level >= texture->GetNumMips() ||
                        resource.num_mips >
                            texture->GetNumMips() - resource.mip_level ||
                        resource.array_layer >= texture->GetNumArray() ||
                        resource.num_array >
                            texture->GetNumArray() - resource.array_layer ||
                        aspects == 0 || (aspects & ~available_aspects) != 0) {
                        throw std::invalid_argument(
                            "explicit texture barrier has an invalid resource, "
                            "range, or aspect"
                        );
                    }
                } else {
                    static_assert(std::is_same_v<TResource, BufferView>);
                    const auto* buffer = resource.GetBuffer();
                    if (buffer == nullptr || resource.GetByteSize() == 0 ||
                        resource.GetByteOffset() > buffer->GetByteSize() ||
                        resource.GetByteSize() >
                            buffer->GetByteSize() - resource.GetByteOffset() ||
                        barrier.texture_aspects != ETextureAspectFlags::NONE ||
                        barrier.src_state.texture_layout !=
                            ETextureLayout::TEXTURE_LAYOUT_UNDEFINED ||
                        barrier.dst_state.texture_layout !=
                            ETextureLayout::TEXTURE_LAYOUT_UNDEFINED) {
                        throw std::invalid_argument(
                            "explicit buffer barrier has an invalid resource, "
                            "range, aspect, or texture layout"
                        );
                    }
                }
            },
            barrier.resource
        );
    }

    auto barrier_cmd = MakeUnique<BarrierCmd>(
        static_cast<uint32>(barriers.size()), src_queue, dst_queue
    );
    for (const BarrierCreateInfo& barrier : barriers) {
        std::visit([this](const auto& resource) {
            Retain(resource);
        },
                   barrier.resource);
        barrier_cmd->AddExplicitBarrier(barrier);
    }
    commands.push_back(std::move(barrier_cmd));
    // Explicit barriers opt into the caller-owned dependency contract.
    if (!HasExplicitResourceStateOwnership()) {
        resource_state_ownership = ERHIResourceStateOwnership::Compiled;
    }
}


void CommandList::BeginBarriers(
    uint32     read_tex_cnt,
    uint32     write_tex_cnt,
    uint32     read_buf_cnt,
    uint32     write_buf_cnt,
    EQueueType src_queue,
    EQueueType dst_queue
) {
    ValidateRHICommandAccess("CommandList::Barriers");
    commands.push_back(
        MakeUnique<BarrierCmd>(
            read_tex_cnt, write_tex_cnt, read_buf_cnt, write_buf_cnt, src_queue, dst_queue
        )
    );
    current_barriers = commands.back().get();
}

void CommandList::InnerReadBuffer(BufferView buffer, EBufferState state, EPassType pass) {
    Retain(buffer);
    BarrierCmd* barrier = static_cast<BarrierCmd*>(current_barriers);
    barrier->ReadBuffer(buffer, state, pass);
}
void CommandList::InnerWriteBuffer(BufferView buffer, EBufferState state, EPassType pass) {
    Retain(buffer);
    BarrierCmd* barrier = static_cast<BarrierCmd*>(current_barriers);
    barrier->WriteBuffer(buffer, state, pass);
}

void CommandList::InnerReadTexture(
    TextureView   texture,
    ETextureState state,
    EPassType     pass,
    bool          publish_external_state
) {
    Retain(texture);
    BarrierCmd* barrier = static_cast<BarrierCmd*>(current_barriers);
    barrier->ReadTexture(
        texture,
        state,
        pass,
        publish_external_state
    );
}

void CommandList::InnerWriteTexture(TextureView texture, ETextureState state, EPassType pass) {
    Retain(texture);
    BarrierCmd* barrier = static_cast<BarrierCmd*>(current_barriers);
    barrier->WriteTexture(texture, state, pass);
}

void CommandList::EndBarriers() {
    current_barriers = nullptr;
}

namespace {

template<typename TTextureItem, typename TBufferItem>
void ValidateQueueTransferResources(
    std::string_view          operation,
    std::string_view          queue_field,
    EQueueType                queue,
    const Array<TTextureItem>& textures,
    const Array<TBufferItem>&  buffers
) {
    for (uint32 i = 0; i < textures.size(); ++i) {
        if (textures[i].texture.GetTexture() == nullptr) {
            LOG_WARNING(
                "{} got empty texture at index {}. {}={}",
                operation,
                i,
                queue_field,
                static_cast<uint32>(queue)
            );
        }
    }
    for (uint32 i = 0; i < buffers.size(); ++i) {
        if (buffers[i].buffer.GetBuffer() == nullptr || buffers[i].buffer.GetByteSize() == 0) {
            LOG_WARNING(
                "{} got empty buffer at index {}. {}={}",
                operation,
                i,
                queue_field,
                static_cast<uint32>(queue)
            );
        }
    }
}

} // namespace

void CommandList::ImportResourcesFromQueue(
    EQueueType             src_queue,
    Array<ImportTexture>&& textures_to_import,
    Array<ImportBuffer>&&  buffers_to_import
) {
    ValidateRHICommandAccess("CommandList::ImportResourcesFromQueue");
    for (const auto& resource : textures_to_import) {
        Retain(resource.texture);
    }
    for (const auto& resource : buffers_to_import) {
        Retain(resource.buffer);
    }
    ValidateQueueTransferResources(
        "ImportResourcesFromQueue", "src_queue", src_queue, textures_to_import, buffers_to_import
    );
    commands.emplace_back(
        MakeUnique<QueueTransferCmd>(
            src_queue, std::move(textures_to_import), std::move(buffers_to_import)
        )
    );
}

void CommandList::ExportResourcesToQueue(
    EQueueType             dst_queue,
    Array<ExportTexture>&& textures_to_export,
    Array<ExportBuffer>&&  buffers_to_export
) {
    ValidateRHICommandAccess("CommandList::ExportResourcesToQueue");
    for (const auto& resource : textures_to_export) {
        Retain(resource.texture);
    }
    for (const auto& resource : buffers_to_export) {
        Retain(resource.buffer);
    }
    ValidateQueueTransferResources(
        "ExportResourcesToQueue", "dst_queue", dst_queue, textures_to_export, buffers_to_export
    );
    commands.emplace_back(
        MakeUnique<QueueTransferCmd>(
            dst_queue, std::move(textures_to_export), std::move(buffers_to_export)
        )
    );
}

} // namespace Moer::Render
