#include "rhi/RHIResource.h"
#include "PixelFormat.h"
#include "misc/STL.h"
#include "misc/Types.h"
#include "rhi/RHICommon.h"

#include <algorithm>
#include <misc/Traits.h>

void RHIResource::Destroy() {
    MoerDelete(this);
}
namespace Moer::Render {

uint2 TextureWithHandle::GetSize(uint32 mip) const {
    return uint2(std::max(1u, tex->GetExtent().x >> mip), std::max(1u, tex->GetExtent().y >> mip));
}
uint32 TextureWithHandle::GetSizeX(uint32 mip) const {
    return std::max(1u, tex->GetExtent().x >> mip);
}
uint32 TextureWithHandle::GetSizeY(uint32 mip) const {
    return std::max(1u, tex->GetExtent().y >> mip);
}
Rect2D TextureWithHandle::GetRect2D(uint32 mip) const {
    uint2 size = GetSize(mip);
    return Rect2D(0, 0, size.x, size.y);
}

uint32 TextureWithHandle::GetMipHandle(uint32 mip) const {
    if (mip_handles.size() > mip) {
        return mip_handles[mip];
    }
    return hdl;
}

uint2 DepthBufferWithHandle::GetSize() {
    return uint2(tex->GetWidth(), tex->GetHeight());
}

TextureView::TextureView(Texture* _texture) :
    texture(_texture),
    offset(0),
    extent(_texture->GetExtent()),
    mip_level(0),
    array_layer(0),
    num_array(_texture->GetNumArray()),
    num_mips(1),
    format(_texture->GetFormat()) {}
TextureView::TextureView(TextureRef texture_ref) : TextureView(texture_ref.Get()) {}
TextureView::TextureView(Texture* _tex, EPixelFormat _fmt, uint8 _mip_level, uint8 _mip_cnt) :
    texture(_tex),
    format(_fmt),
    mip_level(_mip_level),
    num_mips(_mip_cnt),
    extent(_tex->GetExtent()),
    array_layer(0),
    num_array(_tex->GetNumArray()) {
    //calculate extent
}

//in case of const TextureView, so return copy
TextureView TextureView::Slice(uint32 layer, uint32 count) const {
    TextureView copy = *this;
    copy.array_layer = layer;
    copy.num_array   = count;
    return copy;
}

TextureView Texture::GetView(uint8 mip_level, uint8 mip_cnt) {
    return TextureView(this, this->GetFormat(), mip_level, mip_cnt);
}

TextureView Texture::GetView(EPixelFormat format, uint8 mip_level, uint8 mip_cnt) {
    return TextureView(this, format, mip_level, mip_cnt);
}

BufferView::BufferView(Buffer* _buffer, EPixelFormat _fmt) :
    buffer(_buffer),
    byte_offset(0),
    num_elements(_buffer->GetNumElement()),
    stride(_buffer->GetStride()),
    format(_fmt) {}
BufferView Buffer::GetView(uint64 byte_offset, uint64 byte_size) {
    if (byte_size == UINT64_MAX && byte_offset == 0) {
        return BufferView(this, info.format);
    }
    byte_size = std::min(byte_size, GetByteSize() - byte_offset);
    return BufferView(this, byte_offset, byte_size / GetStride(), GetStride(), info.format);
}

BufferView Buffer::GetView(EPixelFormat fmt, uint64 byte_offset, uint64 byte_size) {
    if (byte_size == UINT64_MAX && byte_offset == 0) {
        return BufferView(this, fmt);
    }
    byte_size = std::min(byte_size, GetByteSize() - byte_offset);
    return BufferView(this, byte_offset, byte_size / GetStride(), GetStride(), fmt);
}

BindlessArray::BindlessArray() : RHIResource(RRT_BINDLESS_ARRAY) {};

RaytracingInstance& RaytracingScene::GetInstance(uint32 array_idx) {
    return instances[array_idx];
}

const RaytracingInstance& RaytracingScene::GetInstance(uint32 array_idx) const {
    return instances[array_idx];
}

uint32 RaytracingScene::GetInstanceCount() const {
    return instances.size();
}

} // namespace Moer::Render
