#ifndef MOER_RHI_SYNC_COMMANDS_H
#define MOER_RHI_SYNC_COMMANDS_H

#include "misc/STL.h"
#include "misc/Types.h"
#include "rhi/RHICommand.h"
#include "rhi/RHICommon.h"
#include "rhi/RHIResource.h"

#include <functional>
#include <span>
#include <string>
#include <string_view>

namespace Moer::Render {

struct TextureBarrier {
    uint64        handle;
    ETextureState state;
    EPassType     pass_type;
    bool          publish_external_state{false};
    uint32        mip_level : 8;
    uint32        mip_cnt : 8;
    uint32        array_layer : 8;
    uint32        array_cnt : 8;
};

struct BufferBarrier {
    uint64       handle;
    EBufferState state;
    EPassType    pass_type;
    uint64       offset{};
    uint64       byte_size{};
};

struct ExplicitTextureBarrier {
    uint64              handle{};
    BarrierState        src_state{};
    BarrierState        dst_state{};
    ETextureAspectFlags texture_aspects{ETextureAspectFlags::NONE};
    BarrierQueueTransfer queue_transfer{};
    bool                publish_external_state{false};
    uint8               mip_level{};
    uint8               mip_count{1};
    uint8               array_layer{};
    uint8               array_count{1};
};

struct ExplicitBufferBarrier {
    uint64       handle{};
    BarrierState src_state{};
    BarrierState dst_state{};
    BarrierQueueTransfer queue_transfer{};
    uint64       offset{};
    uint64       byte_size{};
    bool                 publish_external_state{false};
};

struct BarrierCmd : public Command {
private:
    BarrierCmd() : Command(EType::Barrier) {}
    Array<TextureBarrier> read_textures;
    Array<TextureBarrier> write_textures;
    Array<BufferBarrier>  read_buffers;
    Array<BufferBarrier>  write_buffers;
    Array<ExplicitTextureBarrier> explicit_textures;
    Array<ExplicitBufferBarrier>  explicit_buffers;
    EQueueType            src_queue{EQueueType::Ignore};
    EQueueType            dst_queue{EQueueType::Ignore};
    bool                  b_queue_transition = false;

public:
    BarrierCmd& ReadTexture(
        const TextureView& _view,
        ETextureState      _dst_state,
        EPassType          _pass_type,
        bool               _publish_external_state = false
    ) {
        read_textures.emplace_back(
            TextureBarrier{
                reinterpret_cast<uint64>(_view.texture),
                _dst_state,
                _pass_type,
                _publish_external_state,
                _view.mip_level,
                _view.num_mips,
                _view.array_layer,
                _view.num_array
            }
        );
        return *this;
    }
    BarrierCmd& WriteTexture(const TextureView& _view, ETextureState _dst_state, EPassType _pass_type) {
        write_textures.emplace_back(
            TextureBarrier{
                reinterpret_cast<uint64>(_view.texture),
                _dst_state,
                _pass_type,
                false,
                _view.mip_level,
                _view.num_mips,
                _view.array_layer,
                _view.num_array
            }
        );
        return *this;
    }
    BarrierCmd& ReadBuffer(const BufferView& _view, EBufferState _dst_state, EPassType _pass_type) {
        read_buffers.emplace_back(
            BufferBarrier{
                reinterpret_cast<uint64>(_view.GetBuffer()),
                _dst_state,
                _pass_type,
                _view.GetByteOffset(),
                _view.GetByteSize()
            }
        );
        return *this;
    }
    BarrierCmd& WriteBuffer(const BufferView& _view, EBufferState _dst_state, EPassType _pass_type) {
        write_buffers.emplace_back(
            BufferBarrier{
                reinterpret_cast<uint64>(_view.GetBuffer()),
                _dst_state,
                _pass_type,
                _view.GetByteOffset(),
                _view.GetByteSize()
            }
        );
        return *this;
    }

    BarrierCmd& AddExplicitBarrier(const BarrierCreateInfo& _barrier) {
        std::visit(
            [this, &_barrier](const auto& _resource) {
                using TResource = std::decay_t<decltype(_resource)>;
                if constexpr (std::is_same_v<TResource, TextureView>) {
                    assert(_resource.GetTexture() != nullptr && "explicit texture barrier requires a texture");
                    assert(
                        _barrier.texture_aspects != ETextureAspectFlags::NONE &&
                        "explicit texture barrier requires a non-empty aspect mask"
                    );
                    explicit_textures.emplace_back(ExplicitTextureBarrier{
                        .handle          = reinterpret_cast<uint64>(_resource.GetTexture()),
                        .src_state       = _barrier.src_state,
                        .dst_state       = _barrier.dst_state,
                        .texture_aspects = _barrier.texture_aspects,
                        .queue_transfer  = _barrier.queue_transfer,
                        .publish_external_state =
                            _barrier.publish_external_state,
                        .mip_level       = _resource.mip_level,
                        .mip_count       = _resource.num_mips,
                        .array_layer     = _resource.array_layer,
                        .array_count     = _resource.num_array,
                    });
                } else {
                    static_assert(std::is_same_v<TResource, BufferView>);
                    assert(_resource.GetBuffer() != nullptr && "explicit buffer barrier requires a buffer");
                    assert(
                        _barrier.texture_aspects == ETextureAspectFlags::NONE &&
                        "buffer barriers cannot carry texture aspects"
                    );
                    explicit_buffers.emplace_back(ExplicitBufferBarrier{
                        .handle                 = reinterpret_cast<uint64>(_resource.GetBuffer()),
                        .src_state              = _barrier.src_state,
                        .dst_state              = _barrier.dst_state,
                        .queue_transfer         = _barrier.queue_transfer,
                        .offset                 = _resource.GetByteOffset(),
                        .byte_size              = _resource.GetByteSize(),
                        .publish_external_state = _barrier.publish_external_state,
                    });
                }
            },
            _barrier.resource
        );
        return *this;
    }

    BarrierCmd(
        uint32     _read_tex_cnt,
        uint32     _write_tex_cnt,
        uint32     _read_buf_cnt,
        uint32     _write_buf_cnt,
        EQueueType _src_queue,
        EQueueType _dst_queue
    ) :
        Command(EType::Barrier),
        src_queue(_src_queue),
        dst_queue(_dst_queue),
        b_queue_transition(_src_queue != _dst_queue) {
        read_textures.reserve(_read_tex_cnt);
        write_textures.reserve(_write_tex_cnt);
        read_buffers.reserve(_read_buf_cnt);
        write_buffers.reserve(_write_buf_cnt);
    }

    BarrierCmd(
        uint32     _explicit_barrier_count,
        EQueueType _src_queue,
        EQueueType _dst_queue
    ) :
        Command(EType::Barrier),
        src_queue(_src_queue),
        dst_queue(_dst_queue),
        b_queue_transition(_src_queue != _dst_queue) {
        explicit_textures.reserve(_explicit_barrier_count);
        explicit_buffers.reserve(_explicit_barrier_count);
    }

    EQueueType GetQueueType() const override {
        return src_queue != EQueueType::Ignore ? src_queue : dst_queue;
    }
    const auto& ReadTextures() const {
        return read_textures;
    }
    const auto& WriteTextures() const {
        return write_textures;
    }
    const auto& ReadBuffers() const {
        return read_buffers;
    }
    const auto& WriteBuffers() const {
        return write_buffers;
    }
    const auto& ExplicitTextures() const {
        return explicit_textures;
    }
    const auto& ExplicitBuffers() const {
        return explicit_buffers;
    }
    bool HasExplicitBarriers() const {
        return !explicit_textures.empty() || !explicit_buffers.empty();
    }
    const bool IsQueueTransition() const {
        return b_queue_transition;
    }
    const EQueueType GetSrcQueue() const {
        return src_queue;
    }
    const EQueueType GetDstQueue() const {
        return dst_queue;
    }
};

struct QueueTransferCmd : public Command {
private:
    QueueTransferCmd() : Command(EType::QueueTransfer) {}

public:
    QueueTransferCmd(
        EQueueType             _src_queue,
        Array<ImportTexture>&& _textures_to_import,
        Array<ImportBuffer>&&  _buffer_to_import
    ) :
        Command(EType::QueueTransfer),
        src_queue(_src_queue),
        import_textures(std::move(_textures_to_import)),
        import_buffers(std::move(_buffer_to_import)),
        b_is_import(true) {}
    QueueTransferCmd(
        EQueueType             _dst_queue,
        Array<ExportTexture>&& _textures_to_export,
        Array<ExportBuffer>&&  _buffer_to_export
    ) :
        Command(EType::QueueTransfer),
        dst_queue(_dst_queue),
        export_textures(std::move(_textures_to_export)),
        export_buffers(std::move(_buffer_to_export)) {}

private:
    Array<ImportTexture> import_textures;
    Array<ExportTexture> export_textures;
    Array<ImportBuffer>  import_buffers;
    Array<ExportBuffer>  export_buffers;
    bool                 b_is_import = false;

public:
    EQueueType GetQueueType() const override {
        return EQueueType::Ignore;
    }
    mutable EQueueType src_queue;
    mutable EQueueType dst_queue;
    const auto&        ImportTextures() const {
        return import_textures;
    }
    const auto& ExportTextures() const {
        return export_textures;
    }
    const auto& ImportBuffers() const {
        return import_buffers;
    }
    const auto& ExportBuffers() const {
        return export_buffers;
    }
    const bool IsImport() const {
        return b_is_import;
    }
};


struct QueryCmd : public Command {
public:
    enum class EOp : uint8 {
        BeginTimestamp = 0,
        EndTimestamp   = 1,
        BeginOcclusion = 2,
        EndOcclusion   = 3,
    };

    QueryCmd(
        QueryToken       _token,
        EOp              _op,
        EQueueType       _queue_type,
        std::string_view _name = typenames[uint32(EType::Query)]
    ) :
        Command(EType::Query, _name),
        token(std::move(_token)),
        op(_op),
        queue_type(_queue_type) {}

    EQueueType GetQueueType() const override {
        return queue_type;
    }

    const QueryToken& Token() const noexcept {
        return token;
    }

    EOp Op() const noexcept {
        return op;
    }

    bool IsBegin() const noexcept {
        return op == EOp::BeginTimestamp || op == EOp::BeginOcclusion;
    }

    bool IsEnd() const noexcept {
        return op == EOp::EndTimestamp || op == EOp::EndOcclusion;
    }

    bool IsTimestamp() const noexcept {
        return op == EOp::BeginTimestamp || op == EOp::EndTimestamp;
    }

    bool IsOcclusion() const noexcept {
        return op == EOp::BeginOcclusion || op == EOp::EndOcclusion;
    }

private:
    QueryToken token{};
    EOp        op{EOp::BeginTimestamp};
    EQueueType queue_type{EQueueType::Graphics};
};

//command for push/pop debug scope
struct ScopeCmd : public Command {
public:
    ScopeCmd(
        std::string_view _name,
        bool             _push,
        bool             _query_timestamp,
        float4           _color = GpuMarkerPalette::Scope(),
        EQueueType       _queue_type = EQueueType::Graphics
    ) :
        Command(EType::Scope, _name),
        b_push(_push),
        scope_name(_name),
        b_query_timestamp(_query_timestamp),
        color(_color),
        queue_type(_queue_type) {}

public:
    EQueueType GetQueueType() const override {
        return queue_type;
    }
    bool IsPush() const {
        return b_push;
    }
    bool IsPop() const {
        return !b_push;
    }
    const std::string& ScopeName() const {
        return scope_name;
    }
    bool QueryTimestamp() const {
        return b_query_timestamp;
    }
    const float4& Color() const {
        return color;
    }

private:
    bool        b_push            = false;
    bool        b_query_timestamp = false;
    std::string scope_name;
    float4      color = GpuMarkerPalette::Scope();
    EQueueType  queue_type = EQueueType::Graphics;
};

struct CustomCmd : public Command {
public:
    enum class CustomCmdId : uint8 {
        CUSTOM_CMD_NONE = 0u,
        CUSTOM_RASTER,
        CUSTOM_DISPATCH,
        // ...
        CUSTOM_CMD_END = 0xffu,
    };

    static constexpr std::string_view custom_cmd_names[] = {
        "CUSTOM_CMD_NONE",
        "CUSTOM_RASTER",
        "CUSTOM_DISPATCH",
    };

private:
    CustomCmd() : custom_id(CustomCmdId::CUSTOM_CMD_NONE), Command(EType::Custom) {}

    CustomCmdId custom_id;

public:
    explicit CustomCmd(CustomCmdId _id) :
        custom_id(_id),
        Command(EType::Custom, custom_cmd_names[uint32(_id)]) {}
    explicit CustomCmd(CustomCmdId _id, std::string_view _name) :
        custom_id(_id),
        Command(EType::Custom, _name) {}
    virtual ~CustomCmd() = default;
    CustomCmdId CustomId() const {
        return custom_id;
    }
};

struct CustomDispatchCmd : public CustomCmd {
public:
    CustomDispatchCmd() : CustomCmd(CustomCmdId::CUSTOM_DISPATCH) {}
    ~CustomDispatchCmd() = default;

    virtual void IterateArgs(const std::function<void(const TArg&, ERHIAccessFlags)>& visit) const = 0;
};


} // namespace Moer::Render

#endif // MOER_RHI_SYNC_COMMANDS_H
