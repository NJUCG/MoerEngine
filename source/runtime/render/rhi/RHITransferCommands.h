#ifndef MOER_RHI_TRANSFER_COMMANDS_H
#define MOER_RHI_TRANSFER_COMMANDS_H

#include "misc/STL.h"
#include "misc/Types.h"
#include "rhi/RHICommand.h"
#include "rhi/RHICommon.h"
#include "rhi/RHIResource.h"

#include <span>
#include <string_view>
#include <variant>

namespace Moer::Render {

struct UploadBufferCmd : public Command {
private:
    uint64                                           handle{};
    uint64                                           offset{};
    uint64                                           byte_size{};
    std::variant<Array<byte>, std::span<const byte>> storage;
    UploadBufferCmd() : Command(EType::UploadBuffer) {}

public:
    UploadBufferCmd(
        uint64           _handle,
        uint64           _offset,
        uint64           _byte_size,
        const void*      _data,
        std::string_view _name = typenames[uint32(EType::UploadBuffer)]
    ) :
        Command(EType::UploadBuffer, _name),
        handle(_handle),
        offset(_offset),
        byte_size(_byte_size),
        storage(std::span<const byte>(reinterpret_cast<const byte*>(_data), _byte_size)) {}

    UploadBufferCmd(
        uint64           _handle,
        uint64           _offset,
        uint64           _byte_size,
        Array<byte>&&    _data,
        std::string_view _name = typenames[uint32(EType::UploadBuffer)]
    ) :
        Command(EType::UploadBuffer, _name),
        handle(_handle),
        offset(_offset),
        byte_size(_byte_size),
        storage(std::move(_data)) {}

    EQueueType GetQueueType() const override {
        return EQueueType::Copy;
    }
    auto Handle() const {
        return handle;
    }
    auto Offset() const {
        return offset;
    }
    auto ByteSize() const {
        return byte_size;
    }
    bool OwnsData() const noexcept {
        return std::holds_alternative<Array<byte>>(storage);
    }
    auto Data() const {
        return std::visit(
            [](const auto& data) -> std::span<const byte> {
                return std::span<const byte>(data.data(), data.size());
            },
            storage
        );
    }

    mutable BufferView staging_buffer;
};

struct CopyBackBufferCmd : public Command {
private:
    uint64      handle{};
    uint64      offset{};
    uint64      byte_size{};
    void*       data{};
    ReadbackToken owning_readback{};
    CopyBackBufferCmd() : Command(EType::CopyBackBuffer) {}

public:
    CopyBackBufferCmd(
        uint64           _handle,
        uint64           _offset,
        uint64           _byte_size,
        void* const      _data,
        std::string_view _name = typenames[uint32(EType::CopyBackBuffer)]
    ) :
        Command(EType::CopyBackBuffer, _name),
        handle(_handle),
        offset(_offset),
        byte_size(_byte_size),
        data(_data) {}

    CopyBackBufferCmd(
        uint64           _handle,
        uint64           _offset,
        uint64           _byte_size,
        ReadbackToken    _owning_readback,
        std::string_view _name = typenames[uint32(EType::CopyBackBuffer)]
    ) :
        Command(EType::CopyBackBuffer, _name),
        handle(_handle),
        offset(_offset),
        byte_size(_byte_size),
        owning_readback(std::move(_owning_readback)) {}

    EQueueType GetQueueType() const override {
        return EQueueType::Copy;
    }
    auto Handle() const {
        return handle;
    }
    auto Offset() const {
        return offset;
    }
    auto ByteSize() const {
        return byte_size;
    }
    auto Data() const {
        return data;
    }
    bool HasOwningReadback() const noexcept {
        return owning_readback.Valid();
    }
    const ReadbackToken& OwningReadback() const noexcept {
        return owning_readback;
    }

    mutable BufferView staging_buffer;
};

struct CopyBackTextureCmd : public Command {
private:
    uint64          handle{};
    uint32          mip_level{};
    uint32          array_layer{};
    uint3           offset{};
    uint3           size{};
    uint64          byte_size{};
    std::span<byte> data;
    ReadbackToken   owning_readback{};
    CopyBackTextureCmd() : Command(EType::CopyBackTexture) {}

public:
    CopyBackTextureCmd(
        uint64           _handle,
        uint32           _mip_level,
        uint32           _array_layer,
        uint3            _offset,
        uint3            _size,
        std::span<byte>  _data,
        std::string_view _name = typenames[uint32(EType::CopyBackTexture)]
    ) :
        Command(EType::CopyBackTexture, _name),
        handle(_handle),
        mip_level(_mip_level),
        array_layer(_array_layer),
        offset{_offset.x, _offset.y, _offset.z},
        size{_size.x, _size.y, _size.z},
        byte_size(_data.size_bytes()),
        data(_data) {}

    CopyBackTextureCmd(
        uint64           _handle,
        uint32           _mip_level,
        uint32           _array_layer,
        uint3            _offset,
        uint3            _size,
        ReadbackToken    _owning_readback,
        std::string_view _name = typenames[uint32(EType::CopyBackTexture)]
    ) :
        Command(EType::CopyBackTexture, _name),
        handle(_handle),
        mip_level(_mip_level),
        array_layer(_array_layer),
        offset{_offset.x, _offset.y, _offset.z},
        size{_size.x, _size.y, _size.z},
        byte_size(_owning_readback.ByteSize()),
        owning_readback(std::move(_owning_readback)) {}

    EQueueType GetQueueType() const override {
        return EQueueType::Copy;
    }

    auto Handle() const {
        return handle;
    }
    auto MipLevel() const {
        return mip_level;
    }
    auto ArrayLayer() const {
        return array_layer;
    }
    auto Offset() const {
        return offset;
    }
    auto Size() const {
        return size;
    }
    auto Data() const {
        return data;
    }
    auto ByteSize() const {
        return byte_size;
    }
    bool HasOwningReadback() const noexcept {
        return owning_readback.Valid();
    }
    const ReadbackToken& OwningReadback() const noexcept {
        return owning_readback;
    }

    mutable BufferView staging_buffer;
};

struct CopyBufferCmd : public Command {
public:
    uint64 src_handle{};
    uint64 dst_handle{};
    uint64 src_offset{};
    uint64 dst_offset{};
    uint64 byte_size{};

private:
    CopyBufferCmd() : Command(EType::BufferToBuffer) {}

public:
    CopyBufferCmd(
        uint64           _src_handle,
        uint64           _dst_handle,
        uint64           _src_offset,
        uint64           _dst_offset,
        uint64           _byte_size,
        std::string_view _name = typenames[uint32(EType::BufferToBuffer)]
    ) :
        Command(EType::BufferToBuffer, _name),
        src_handle(_src_handle),
        dst_handle(_dst_handle),
        src_offset(_src_offset),
        dst_offset(_dst_offset),
        byte_size(_byte_size) {}

    EQueueType GetQueueType() const override {
        return EQueueType::Copy;
    }

    auto SrcHandle() const {
        return src_handle;
    }
    auto DstHandle() const {
        return dst_handle;
    }
    auto SrcOffset() const {
        return src_offset;
    }
    auto DstOffset() const {
        return dst_offset;
    }
    auto ByteSize() const {
        return byte_size;
    }
};

struct CopyTextureCmd : public Command {
public:
    EPixelFormat format{};
    uint64       src_handle{};
    uint64       dst_handle{};
    uint32       src_mip_level{};
    uint32       dst_mip_level{};
    uint32       src_array_layer{};
    uint32       dst_array_layer{};
    uint3        src_offset{};
    uint3        dst_offset{};
    uint3        size{};

private:
    CopyTextureCmd() : Command(EType::TextureToTexture) {}

public:
    CopyTextureCmd(
        EPixelFormat     _format,
        uint64           _src_handle,
        uint64           _dst_handle,
        uint32           _src_mip_level,
        uint32           _dst_mip_level,
        uint3            _src_offset,
        uint3            _dst_offset,
        uint3            _size,
        std::string_view _name = typenames[uint32(EType::TextureToTexture)],
        uint32           _src_array_layer = 0,
        uint32           _dst_array_layer = 0
    ) :
        Command(EType::TextureToTexture, _name),
        format(_format),
        src_handle(_src_handle),
        dst_handle(_dst_handle),
        src_mip_level(_src_mip_level),
        dst_mip_level(_dst_mip_level),
        src_array_layer(_src_array_layer),
        dst_array_layer(_dst_array_layer),
        src_offset{_src_offset.x, _src_offset.y, _src_offset.z},
        dst_offset{_dst_offset.x, _dst_offset.y, _dst_offset.z},
        size{_size.x, _size.y, _size.z} {}

    EQueueType GetQueueType() const override {
        return EQueueType::Copy;
    }

    auto Format() const {
        return format;
    }
    auto SrcHandle() const {
        return src_handle;
    }
    auto DstHandle() const {
        return dst_handle;
    }
    auto SrcMipLevel() const {
        return src_mip_level;
    }
    auto DstMipLevel() const {
        return dst_mip_level;
    }
    auto SrcArrayLayer() const {
        return src_array_layer;
    }
    auto DstArrayLayer() const {
        return dst_array_layer;
    }
    auto SrcOffset() const {
        return src_offset;
    }
    auto DstOffset() const {
        return dst_offset;
    }
    auto Size() const {
        return size;
    }
};

struct CopyBufferToTextureCmd : public Command {
public:
    EPixelFormat format{};
    uint64       src_handle{};
    uint64       dst_handle{};
    uint32       src_offset{};
    uint3        dst_offset{};
    uint3        size{};
    uint32       mip_level{};
    uint32       array_layer{};

private:
    CopyBufferToTextureCmd() : Command(EType::BufferToTexture) {}

public:
    CopyBufferToTextureCmd(
        EPixelFormat     _format,
        uint64           _src_handle,
        uint64           _dst_handle,
        uint32           _src_offset,
        uint3            _dst_offset,
        uint3            _size,
        uint32           _mip_level,
        uint32           _array_layer,
        std::string_view _name = typenames[uint32(EType::BufferToTexture)]
    ) :
        Command(EType::BufferToTexture, _name),
        format(_format),
        src_handle(_src_handle),
        dst_handle(_dst_handle),
        src_offset(_src_offset),
        dst_offset{_dst_offset.x, _dst_offset.y, _dst_offset.z},
        size{_size.x, _size.y, _size.z},
        mip_level{_mip_level},
        array_layer{_array_layer} {}

    EQueueType GetQueueType() const override {
        return EQueueType::Copy;
    }

    auto Format() const {
        return format;
    }
    auto SrcHandle() const {
        return src_handle;
    }
    auto DstHandle() const {
        return dst_handle;
    }
    auto SrcOffset() const {
        return src_offset;
    }
    auto DstOffset() const {
        return dst_offset;
    }
    auto Size() const {
        return size;
    }
    auto ByteSize() const {
        return GetSizeFromImageFormat(format, size);
    }
    auto MipLevel() const {
        return mip_level;
    }
    auto ArrayLayer() const {
        return array_layer;
    }
};

struct CopyTextureToBufferCmd : public Command {
public:
    EPixelFormat format{};
    uint64       src_handle{};
    uint64       dst_handle{};
    uint3        src_offset{};
    uint32       dst_offset{};
    uint3        size{};
    uint32       mip_level{};
    uint32       array_layer{};

private:
    CopyTextureToBufferCmd() : Command(EType::TextureToBuffer) {}

public:
    CopyTextureToBufferCmd(
        EPixelFormat     _format,
        uint64           _src_handle,
        uint64           _dst_handle,
        uint3            _src_offset,
        uint32           _dst_offset,
        uint3            _size,
        uint32           _mip_level,
        uint32           _array_layer,
        std::string_view _name = typenames[uint32(EType::TextureToBuffer)]
    ) :
        Command(EType::TextureToBuffer, _name),
        format(_format),
        src_handle(_src_handle),
        dst_handle(_dst_handle),
        src_offset{_src_offset.x, _src_offset.y, _src_offset.z},
        dst_offset(_dst_offset),
        size{_size.x, _size.y, _size.z},
        mip_level(_mip_level),
        array_layer(_array_layer) {}

    EQueueType GetQueueType() const override {
        return EQueueType::Copy;
    }

    auto Format() const {
        return format;
    }
    auto SrcHandle() const {
        return src_handle;
    }
    auto DstHandle() const {
        return dst_handle;
    }
    auto SrcOffset() const {
        return src_offset;
    }
    auto DstOffset() const {
        return dst_offset;
    }
    auto Size() const {
        return size;
    }
    auto ByteSize() const {
        return GetSizeFromImageFormat(format, size);
    }
    auto MipLevel() const {
        return mip_level;
    }
    auto ArrayLayer() const {
        return array_layer;
    }
};

struct UploadTextureCmd : public Command {
public:
    EPixelFormat                                     format{};
    uint64                                           handle{};
    uint32                                           mip_level{};
    uint32                                           array_layer{};
    uint3                                            offset{};
    uint3                                            size{};
    std::variant<std::span<const byte>, Array<byte>> storage;

private:
    UploadTextureCmd() : Command(EType::UploadTexture) {}

public:
    UploadTextureCmd(
        EPixelFormat     _format,
        uint64           _handle,
        uint32           _mip_level,
        uint32           _array_layer,
        uint3            _offset,
        uint3            _size,
        const void*      _data,
        std::string_view _name = typenames[uint32(EType::UploadTexture)]
    ) :
        Command(EType::UploadTexture, _name),
        format(_format),
        handle(_handle),
        mip_level(_mip_level),
        array_layer(_array_layer),
        offset{_offset.x, _offset.y, _offset.z},
        size{_size.x, _size.y, _size.z},
        storage(
            std::span<const byte>(
                reinterpret_cast<const byte*>(_data),
                GetSizeFromImageFormat(_format, _size)
            )
        ) {}

    UploadTextureCmd(
        EPixelFormat     _format,
        uint64           _handle,
        uint32           _mip_level,
        uint32           _array_layer,
        uint3            _offset,
        uint3            _size,
        Array<byte>&&    _data,
        std::string_view _name = typenames[uint32(EType::UploadTexture)]
    ) :
        Command(EType::UploadTexture, _name),
        format(_format),
        handle(_handle),
        mip_level(_mip_level),
        array_layer(_array_layer),
        offset{_offset.x, _offset.y, _offset.z},
        size{_size.x, _size.y, _size.z},
        storage(std::move(_data)) {}

    EQueueType GetQueueType() const override {
        return EQueueType::Copy;
    }

    auto Format() const {
        return format;
    }
    auto Handle() const {
        return handle;
    }
    auto MipLevel() const {
        return mip_level;
    }
    auto ArrayLayer() const {
        return array_layer;
    }
    auto Offset() const {
        return offset;
    }
    auto Size() const {
        return size;
    }
    bool OwnsData() const noexcept {
        return std::holds_alternative<Array<byte>>(storage);
    }
    auto Data() const {
        return std::visit(
            [](const auto& data) -> std::span<const byte> {
                return std::span<const byte>(data.data(), data.size());
            },
            storage
        );
    }

    mutable BufferView staging_buffer;
};


} // namespace Moer::Render

#endif // MOER_RHI_TRANSFER_COMMANDS_H
