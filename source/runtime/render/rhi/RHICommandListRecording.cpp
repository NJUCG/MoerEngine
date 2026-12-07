#include "PixelFormat.h"
#include "RHIImpl.h"
#include "misc/STL.h"
#include "misc/Types.h"
#include "rhi/RHICommand.h"
#include "rhi/RHICommandListInternal.h"
#include "rhi/RHICommon.h"
#include "rhi/RHIResource.h"
#include "rhi/RHIResourceInitializer.h"
#include "rhi/RHIThreadOwnership.h"
#include "shader/ShaderPipeline.h"
#include "shader/ShaderResourceManager.h"

#include <algorithm>
#include <atomic>
#include <iterator>
#include <limits>
#include <stdexcept>

namespace Moer::Render {
using CommandListDetail::InvokeCallbacksNoexcept;
using CommandListDetail::NextNonZeroId;
using CommandListDetail::RejectDetachedSignalsNoexcept;

namespace {
std::atomic<uint64> g_readback_token_id{1};

uint3 FullTextureMipExtent(
    const Texture& _texture,
    uint32         _mip_level
) noexcept {
    const uint3 base_extent = _texture.GetExtent();
    const auto  mip_dimension = [_mip_level](uint32 _dimension) noexcept {
        if (_mip_level >= std::numeric_limits<uint32>::digits) {
            return 1u;
        }
        return std::max(_dimension >> _mip_level, 1u);
    };
    return uint3(
        mip_dimension(uint32(base_extent.x)),
        mip_dimension(uint32(base_extent.y)),
        mip_dimension(uint32(base_extent.z))
    );
}

uint3 TextureCopyExtent(const TextureView& _view) noexcept {
    const Texture* texture = _view.GetTexture();
    if (texture == nullptr) {
        return _view.extent;
    }
    const uint3 base_extent = texture->GetExtent();
    if (_view.extent.x != base_extent.x ||
        _view.extent.y != base_extent.y ||
        _view.extent.z != base_extent.z) {
        // IO and explicit region callers already describe the selected mip
        // or partial region. Do not apply the mip shift a second time.
        return _view.extent;
    }
    return FullTextureMipExtent(*texture, _view.mip_level);
}

bool IsOwningTextureReadbackSupported(
    const TextureView& _view
) noexcept {
    const Texture* texture = _view.GetTexture();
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
        FullTextureMipExtent(*texture, _view.mip_level);
    const bool full_subresource_extent =
        (_view.extent.x == base_extent.x &&
         _view.extent.y == base_extent.y &&
         _view.extent.z == base_extent.z) ||
        (_view.extent.x == mip_extent.x &&
         _view.extent.y == mip_extent.y &&
         _view.extent.z == mip_extent.z);
    return contiguous_single_plane_color &&
           _view.format == texture->GetFormat() &&
           texture->GetAspectFlags() == ETextureAspectFlags::COLOR &&
           texture->GetNumSamples() == 1 &&
           (texture->GetUsage() & required_usage) == required_usage &&
           _view.offset.x == 0 && _view.offset.y == 0 &&
           _view.offset.z == 0 && full_subresource_extent;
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
    uint3            _group_count,
    std::string_view _name,
    ProfileSection   _section
) {
    ValidateRHICommandAccess("CommandList::Dispatch");
    if (pso.handle.IsValid() == false) {
        LOG_ERROR(
            "Attempt to dispatch a compute with invalid PSO. Please check if the PSO is created "
            "successfully. PSO name: \"{}\"",
            _name
        );
    }
    cmd_list.RetainResource(pso.handle.GetState());
    cmd_list.Retain(args);
    cmd_list.commands.push_back(MakeUnique<DispatchCmd>(std::move(args), pso.handle, _group_count, _section));
    cmd_list.commands.back()->name = _name;
}

void CommandList::ComputeDispatcher::DispatchIndirect(
    BufferView       _indirect,
    std::string_view _name,
    ProfileSection   _section
) {
    ValidateRHICommandAccess("CommandList::DispatchIndirect");
    cmd_list.Retain(_indirect);
    cmd_list.RetainResource(pso.handle.GetState());
    cmd_list.Retain(args);
    cmd_list.commands.push_back(MakeUnique<DispatchCmd>(std::move(args), pso.handle, _indirect, _section));
    cmd_list.commands.back()->name = _name;
}


void CommandList::CopyFrom(BufferView _src, BufferView _dst, std::string_view _name) {
    ValidateRHICommandAccess("CommandList::CopyFrom");
    Retain(_src);
    Retain(_dst);
    commands.push_back(
        MakeUnique<CopyBufferCmd>(
            reinterpret_cast<uint64>(_src.GetBuffer()),
            reinterpret_cast<uint64>(_dst.GetBuffer()),
            _src.byte_offset,
            _dst.byte_offset,
            _src.GetByteSize(),
            _name
        )
    );
}
void CommandList::CopyFrom(TextureView _src, TextureView _dst, std::string_view _name) {
    ValidateRHICommandAccess("CommandList::CopyFrom");
    const auto valid_range = [](TextureView view) {
        return view.texture && view.num_array && view.array_layer <= view.texture->GetNumArray() &&
               view.num_array <= view.texture->GetNumArray() - view.array_layer;
    };
    if (!valid_range(_src) || !valid_range(_dst) || _src.num_array != _dst.num_array) {
        throw std::invalid_argument("Texture copy requires matching, valid array ranges");
    }
    Retain(_src);
    Retain(_dst);
    for (uint32 layer = 0; layer < _src.num_array; ++layer) {
        commands.push_back(
            MakeUnique<CopyTextureCmd>(
                _src.texture->GetFormat(),
                reinterpret_cast<uint64>(_src.texture),
                reinterpret_cast<uint64>(_dst.texture),
                _src.mip_level,
                _dst.mip_level,
                _src.offset,
                _dst.offset,
                TextureCopyExtent(_src),
                _name,
                _src.array_layer + layer,
                _dst.array_layer + layer
            )
        );
    }
}
void CommandList::CopyFrom(TextureView _src, BufferView _dst, std::string_view _name) {
    ValidateRHICommandAccess("CommandList::CopyFrom");
    Retain(_src);
    Retain(_dst);
    commands.push_back(
        MakeUnique<CopyTextureToBufferCmd>(
            _src.texture->GetFormat(),
            reinterpret_cast<uint64>(_src.texture),
            reinterpret_cast<uint64>(_dst.GetBuffer()),
            _src.offset,
            _dst.byte_offset,
            TextureCopyExtent(_src),
            _src.mip_level,
            _src.array_layer,
            _name
        )
    );
}
void CommandList::CopyFrom(BufferView _src, TextureView _dst, std::string_view _name) {
    ValidateRHICommandAccess("CommandList::CopyFrom");
    Retain(_src);
    Retain(_dst);
    commands.push_back(
        MakeUnique<CopyBufferToTextureCmd>(
            _dst.texture->GetFormat(),
            reinterpret_cast<uint64>(_src.GetBuffer()),
            reinterpret_cast<uint64>(_dst.texture),
            _src.byte_offset,
            _dst.offset,
            TextureCopyExtent(_dst),
            _dst.mip_level,
            _dst.array_layer,
            _name
        )
    );
}

void CommandList::CopyFrom(std::span<byte> _data, TextureView _texture, std::string_view _name) {
    Retain(_texture);
    CopyFrom(std::span<const byte>(_data.data(), _data.size()), _texture, _name);
}

void CommandList::CopyFrom(
    std::span<const byte> _data,
    TextureView           _texture,
    std::string_view      _name
) {
    Retain(_texture);
    ValidateRHICommandAccess("CommandList::CopyFrom");
    uint3 extent = uint3(
        std::max(uint32(_texture.extent.x) >> _texture.mip_level, 1u),
        std::max(uint32(_texture.extent.y) >> _texture.mip_level, 1u),
        std::max(uint32(_texture.extent.z) >> _texture.mip_level, 1u)
    );
    Array<byte> owned_data(_data.begin(), _data.end());
    commands.push_back(
        MakeUnique<UploadTextureCmd>(
            _texture.texture->GetFormat(),
            reinterpret_cast<uint64>(_texture.texture),
            _texture.mip_level,
            _texture.array_layer,
            _texture.offset,
            extent,
            std::move(owned_data),
            _name
        )
    );
}

void CommandList::CopyFrom(std::span<byte> _data, BufferView _buffer, std::string_view _name) {
    Retain(_buffer);
    CopyFrom(std::span<const byte>(_data.data(), _data.size()), _buffer, _name);
}

void CommandList::CopyFrom(
    std::span<const byte> _data,
    BufferView            _buffer,
    std::string_view      _name
) {
    Retain(_buffer);
    ValidateRHICommandAccess("CommandList::CopyFrom");
    if (_data.size() == 0) {
        return;
    }
    Array<byte> owned_data(_data.begin(), _data.end());
    commands.push_back(
        MakeUnique<UploadBufferCmd>(
            reinterpret_cast<uint64>(_buffer.GetBuffer()),
            _buffer.GetByteOffset(),
            _data.size_bytes(),
            std::move(owned_data),
            _name
        )
    );
}

void CommandList::CopyFrom(BufferView _src, std::span<byte> _data, std::string_view _name) {
    Retain(_src);
    ValidateRHICommandAccess("CommandList::CopyFrom");
    commands.push_back(
        MakeUnique<CopyBackBufferCmd>(
            reinterpret_cast<uint64>(_src.GetBuffer()),
            _src.GetByteOffset(),
            _src.GetByteSize(),
            _data.data(),
            _name
        )
    );
}

void CommandList::CopyFrom(TextureView _src, std::span<byte> _data, std::string_view _name) {
    Retain(_src);
    ValidateRHICommandAccess("CommandList::CopyFrom");
    bool b_valid_size = _data.size() > 0 && _src.GetTexture();
    if (!b_valid_size) {
        return;
    }
    uint32 mip_size = _src.GetTexture()->GetMipByteSize(_src.mip_level);
    b_valid_size &= mip_size <= _data.size();

    assert(b_valid_size && "Fatal: Copy back data size is less than texture mip size");
    commands.push_back(
        MakeUnique<CopyBackTextureCmd>(
            reinterpret_cast<uint64>(_src.texture),
            _src.mip_level,
            _src.array_layer,
            _src.offset,
            TextureCopyExtent(_src),
            std::span<byte>(_data.data(), mip_size),
            _name
        )
    );
}

ReadbackFuture CommandList::Readback(
    BufferView       _src,
    std::string_view _name
) {
    ValidateRHICommandAccess("CommandList::Readback");
    if (_src.GetBuffer() == nullptr || _src.GetByteSize() == 0 ||
        !_src.GetBuffer()->SupportsOwningReadback()) {
        return {};
    }

    Retain(_src);
    GpuCompletionToken completion_token(
        CommandListDetail::NextGpuCompletionTokenId(), _name
    );
    GpuCompletionFuture completion = completion_token.GetFuture();
    ReadbackToken token = ReadbackBackendAccess::Create(
        NextNonZeroId(g_readback_token_id),
        static_cast<std::size_t>(_src.GetByteSize()),
        _name,
        std::move(completion)
    );
    ReadbackFuture future = token.GetFuture();
    UniquePtr<Command> command = MakeUnique<CopyBackBufferCmd>(
        reinterpret_cast<uint64>(_src.GetBuffer()),
        _src.GetByteOffset(),
        _src.GetByteSize(),
        std::move(token),
        _name
    );
    commands.reserve(commands.size() + 1);
    gpu_completion_tokens.reserve(gpu_completion_tokens.size() + 1);
    gpu_completion_cancellation_domain.Register(completion_token);
    gpu_completion_tokens.emplace_back(std::move(completion_token));
    commands.emplace_back(std::move(command));
    return future;
}

ReadbackFuture CommandList::Readback(
    TextureView      _src,
    std::string_view _name
) {
    ValidateRHICommandAccess("CommandList::Readback");
    const Texture* texture = _src.GetTexture();
    if (texture == nullptr ||
        _src.num_mips != 1 || _src.num_array != 1 ||
        _src.mip_level >= texture->GetNumMips() ||
        _src.array_layer >= texture->GetNumArray() ||
        !texture->SupportsOwningReadback() ||
        !IsOwningTextureReadbackSupported(_src)) {
        return {};
    }

    const uint64 byte_size =
        texture->GetMipByteSize(_src.mip_level);
    if (byte_size == 0) {
        return {};
    }

    Retain(_src);
    GpuCompletionToken completion_token(
        CommandListDetail::NextGpuCompletionTokenId(), _name
    );
    GpuCompletionFuture completion = completion_token.GetFuture();
    ReadbackToken token = ReadbackBackendAccess::Create(
        NextNonZeroId(g_readback_token_id),
        static_cast<std::size_t>(byte_size),
        _name,
        std::move(completion)
    );
    ReadbackFuture future = token.GetFuture();
    UniquePtr<Command> command = MakeUnique<CopyBackTextureCmd>(
        reinterpret_cast<uint64>(_src.texture),
        _src.mip_level,
        _src.array_layer,
        _src.offset,
        TextureCopyExtent(_src),
        std::move(token),
        _name
    );
    commands.reserve(commands.size() + 1);
    gpu_completion_tokens.reserve(gpu_completion_tokens.size() + 1);
    gpu_completion_cancellation_domain.Register(completion_token);
    gpu_completion_tokens.emplace_back(std::move(completion_token));
    commands.emplace_back(std::move(command));
    return future;
}

void CommandList::CopyFrom(Array<byte>&& _data, BufferView _dst, std::string_view _name) {
    Retain(_dst);
    ValidateRHICommandAccess("CommandList::CopyFrom");
    if (_data.size() == 0) {
        return;
    }
    commands.push_back(
        MakeUnique<UploadBufferCmd>(
            reinterpret_cast<uint64>(_dst.GetBuffer()),
            _dst.GetByteOffset(),
            _data.size(),
            std::move(_data),
            _name
        )
    );
}

void CommandList::CopyFrom(Array<byte>&& _data, TextureView _dst, std::string_view _name) {
    Retain(_dst);
    ValidateRHICommandAccess("CommandList::CopyFrom");
    if (_data.size() == 0) {
        return;
    }
    commands.push_back(
        MakeUnique<UploadTextureCmd>(
            _dst.texture->GetFormat(),
            reinterpret_cast<uint64>(_dst.texture),
            _dst.mip_level,
            _dst.array_layer,
            _dst.offset,
            TextureCopyExtent(_dst),
            std::move(_data),
            _name
        )
    );
}

void CommandList::SetRenderCmds(
    PipelineHandle&                 _handle,
    ArrayArguments&&                _args,
    RenderPassInfo&&                _info,
    Array<MeshDrawData>&&           _mesh_data,
    std::optional<std::string_view> _name
) {
    ValidateRHICommandAccess("CommandList::SetRenderCmds");
    if (!_handle.IsValid()) {
        LOG_ERROR(
            "Attempt to record a draw command with an invalid PSO. Please check if the PSO is created "
            "successfully. PSO name: \"{}\"",
            _name.value_or("Unnamed PSO")
        );
    }

    RetainResource(_handle.GetState());
    Retain(_args);
    Retain(_info);
    for (const auto& draw : _mesh_data) {
        Retain(draw);
    }
    commands.push_back(
        MakeUnique<SetDrawStateCmd>(_handle, std::move(_args), std::move(_info), std::move(_mesh_data))
    );
    if (_name.has_value()) {
        commands.back()->name = *_name;
    }
}

void CommandList::SetMultiRenderCmds(
    RenderPassInfo&& _pass_info,
    DrawBatch&&      _batch,
    std::string_view _name
) {
    ValidateRHICommandAccess("CommandList::SetMultiRenderCmds");
    Retain(_pass_info);
    for (const auto& draw : _batch.draw_cmds) {
        RetainResource(draw.handle.GetState());
        Retain(draw.args);
        std::visit([this](const auto& draws) {
            for (const auto& item : draws) {
                Retain(item);
            }
        },
                   draw.mesh_dispatch_data);
    }
    commands.push_back(MakeUnique<MultiDrawCmd>(std::move(_batch), std::move(_pass_info), _name));
}

void CommandList::UpdateBindlessArray(BindlessArrayRef _array) {
    ValidateRHICommandAccess("CommandList::UpdateBindlessArray");
    assert(_array && "Bindless array is null");
    RetainResource(_array.Get());

    if (auto update = _array->CreateUpdateCommand()) {
        commands.push_back(std::move(update));
    }
}

void CommandList::ClearResource(BufferView _buffer, uint32 _value) {
    ValidateRHICommandAccess("CommandList::ClearResource");
    Retain(_buffer);
    commands.emplace_back(MakeUnique<ClearResourceCmd>(_buffer, _value));
}

void CommandList::ClearResource(TextureView _texture, float4 _color) {
    ValidateRHICommandAccess("CommandList::ClearResource");
    Retain(_texture);
    commands.emplace_back(MakeUnique<ClearResourceCmd>(_texture, _color));
}

void CommandList::ClearResource(TextureView _texture, uint32 _value) {
    ValidateRHICommandAccess("CommandList::ClearResource");
    Retain(_texture);
    commands.emplace_back(MakeUnique<ClearResourceCmd>(_texture, _value));
}


#pragma region[ raytracing ]

void CommandList::BuildAccelerationStructures(Array<AccelerationStructureBuildParam>&& _geometries) {
    ValidateRHICommandAccess("CommandList::BuildAccelerationStructures");
    for (const auto& param : _geometries) {
        RetainResource(param.geometry.Get());
    }
    commands.emplace_back(MakeUnique<BuildAccelerationStructuresCmd>(std::move(_geometries)));
}

void CommandList::UpdateRaytracingScene(RaytracingSceneRef _scene) {
    ValidateRHICommandAccess("CommandList::UpdateRaytracingScene");
    if (!_scene) {
        return;
    }
    UniquePtr<Command> command = _scene->UpdateScene();
    if (command) {
        UpdateRaytracingScene(std::move(command));
    }
}

void CommandList::UpdateRaytracingScene(UniquePtr<Command>&& _prepared_update) {
    ValidateRHICommandAccess("CommandList::UpdateRaytracingScene");
    assert(
        _prepared_update && _prepared_update->Type() == Command::EType::BuildTLAS &&
        "Prepared ray tracing scene update must be a BuildTLAS command"
    );
    if (_prepared_update && _prepared_update->Type() == Command::EType::BuildTLAS) {
        const auto& update = static_cast<const UpdateRaytracingSceneCmd&>(*_prepared_update);
        RetainResource(update.Scene().Get());
        RetainResource(update.InstanceBuffer().Get());
        RetainResource(update.ScratchBuffer().Get());
        RetainResource(update.Tlas().Get());
        for (const auto& geometry : update.GeometryRefs()) {
            RetainResource(geometry.Get());
        }
        commands.emplace_back(std::move(_prepared_update));
    }
}

#pragma endregion

#pragma region[ custom commands ]

void CommandList::AddCustomCommand(UniquePtr<Command>&& _cmd, std::string_view _name) {
    ValidateRHICommandAccess("CommandList::AddCustomCommand");
    commands.push_back(std::move(_cmd));
    commands.back()->name = _name;
}

#pragma endregion

void CommandList::Barriers(
    std::span<const BarrierCreateInfo> _barriers,
    EQueueType                         _src_queue,
    EQueueType                         _dst_queue
) {
    ValidateRHICommandAccess("CommandList::Barriers");
    if (_barriers.empty()) {
        throw std::invalid_argument("explicit barrier batch cannot be empty");
    }
    if (_src_queue == EQueueType::Ignore || _src_queue == EQueueType::Num ||
        _src_queue != _dst_queue || _src_queue != queue_type) {
        throw std::invalid_argument(
            "explicit barrier command affinity must match its CommandList queue"
        );
    }

    const auto is_supported_ownership_queue = [](EQueueType queue) {
        return queue == EQueueType::Graphics || queue == EQueueType::Compute ||
               queue == EQueueType::Copy;
    };
    for (const BarrierCreateInfo& barrier : _barriers) {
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
        static_cast<uint32>(_barriers.size()), _src_queue, _dst_queue
    );
    for (const BarrierCreateInfo& barrier : _barriers) {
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
    uint32     _read_tex_cnt,
    uint32     _write_tex_cnt,
    uint32     _read_buf_cnt,
    uint32     _write_buf_cnt,
    EQueueType _src_queue,
    EQueueType _dst_queue
) {
    ValidateRHICommandAccess("CommandList::Barriers");
    commands.push_back(
        MakeUnique<BarrierCmd>(
            _read_tex_cnt, _write_tex_cnt, _read_buf_cnt, _write_buf_cnt, _src_queue, _dst_queue
        )
    );
    current_barriers = commands.back().get();
}

void CommandList::InnerReadBuffer(BufferView _buffer, EBufferState _state, EPassType _pass) {
    Retain(_buffer);
    BarrierCmd* barrier = static_cast<BarrierCmd*>(current_barriers);
    barrier->ReadBuffer(_buffer, _state, _pass);
}
void CommandList::InnerWriteBuffer(BufferView _buffer, EBufferState _state, EPassType _pass) {
    Retain(_buffer);
    BarrierCmd* barrier = static_cast<BarrierCmd*>(current_barriers);
    barrier->WriteBuffer(_buffer, _state, _pass);
}

void CommandList::InnerReadTexture(
    TextureView   _texture,
    ETextureState _state,
    EPassType     _pass,
    bool          _publish_external_state
) {
    Retain(_texture);
    BarrierCmd* barrier = static_cast<BarrierCmd*>(current_barriers);
    barrier->ReadTexture(
        _texture,
        _state,
        _pass,
        _publish_external_state
    );
}

void CommandList::InnerWriteTexture(TextureView _texture, ETextureState _state, EPassType _pass) {
    Retain(_texture);
    BarrierCmd* barrier = static_cast<BarrierCmd*>(current_barriers);
    barrier->WriteTexture(_texture, _state, _pass);
}

void CommandList::EndBarriers() {
    current_barriers = nullptr;
}

namespace {

template<typename TTextureItem, typename TBufferItem>
void ValidateQueueTransferResources(
    std::string_view          _operation,
    std::string_view          _queue_field,
    EQueueType                _queue,
    const Array<TTextureItem>& _textures,
    const Array<TBufferItem>&  _buffers
) {
    for (uint32 i = 0; i < _textures.size(); ++i) {
        if (_textures[i].texture.GetTexture() == nullptr) {
            LOG_WARNING(
                "{} got empty texture at index {}. {}={}",
                _operation,
                i,
                _queue_field,
                static_cast<uint32>(_queue)
            );
        }
    }
    for (uint32 i = 0; i < _buffers.size(); ++i) {
        if (_buffers[i].buffer.GetBuffer() == nullptr || _buffers[i].buffer.GetByteSize() == 0) {
            LOG_WARNING(
                "{} got empty buffer at index {}. {}={}",
                _operation,
                i,
                _queue_field,
                static_cast<uint32>(_queue)
            );
        }
    }
}

} // namespace

void CommandList::ImportResourcesFromQueue(
    EQueueType             _src_queue,
    Array<ImportTexture>&& _textures_to_import,
    Array<ImportBuffer>&&  _buffers_to_import
) {
    ValidateRHICommandAccess("CommandList::ImportResourcesFromQueue");
    for (const auto& resource : _textures_to_import) {
        Retain(resource.texture);
    }
    for (const auto& resource : _buffers_to_import) {
        Retain(resource.buffer);
    }
    ValidateQueueTransferResources(
        "ImportResourcesFromQueue", "src_queue", _src_queue, _textures_to_import, _buffers_to_import
    );
    commands.emplace_back(
        MakeUnique<QueueTransferCmd>(
            _src_queue, std::move(_textures_to_import), std::move(_buffers_to_import)
        )
    );
}

void CommandList::ExportResourcesToQueue(
    EQueueType             _dst_queue,
    Array<ExportTexture>&& _textures_to_export,
    Array<ExportBuffer>&&  _buffers_to_export
) {
    ValidateRHICommandAccess("CommandList::ExportResourcesToQueue");
    for (const auto& resource : _textures_to_export) {
        Retain(resource.texture);
    }
    for (const auto& resource : _buffers_to_export) {
        Retain(resource.buffer);
    }
    ValidateQueueTransferResources(
        "ExportResourcesToQueue", "dst_queue", _dst_queue, _textures_to_export, _buffers_to_export
    );
    commands.emplace_back(
        MakeUnique<QueueTransferCmd>(
            _dst_queue, std::move(_textures_to_export), std::move(_buffers_to_export)
        )
    );
}

} // namespace Moer::Render
