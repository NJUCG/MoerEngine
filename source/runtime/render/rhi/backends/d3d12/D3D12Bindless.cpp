#include "D3D12Backend.h"

namespace Moer::Render::D3D12 {

namespace {
template<typename View>
uint32 AllocateView(DeviceContext& context, const View& view, ED3D12ShaderVariableType type) {
    const uint32 slot = context.views->Allocate(1);
    try {
        context.WriteView(view, type, slot);
    } catch (...) {
        context.views->Free(slot, 1);
        throw;
    }
    return slot;
}
} // namespace

uint32 DeviceContext::Create(const TextureView& view, IndexedResourceKind kind) {
    return AllocateView(*this, view, ResourceInfo(kind).dx_type);
}

uint32 DeviceContext::Create(const BufferView& view) {
    return AllocateView(*this, view, ED3D12ShaderVariableType::ByteAddressBuffer);
}

void DeviceContext::Free(IndexedResourceKind, uint32 slot) {
    views->Free(slot, 1);
}

void Recorder::PrepareBindlessViews(const BindlessSnapshot& snapshot) {
    // Preserve the legacy first-use transition for resources uploaded outside
    // the graph. Explicit barriers still decide SRV versus UAV access.
    const auto first_use = [](D3D12_RESOURCE_STATES state) {
        return state == D3D12_RESOURCE_STATE_COMMON || state == D3D12_RESOURCE_STATE_COPY_DEST ||
               state == D3D12_RESOURCE_STATE_COPY_SOURCE;
    };
    for (const auto& entry : snapshot.views) {
        const auto& key = entry->key;
        if (key.kind == IndexedResourceKind::ByteAddressBuffer) {
            auto& buffer = *static_cast<GpuBuffer*>(entry->resource.Get());
            if (first_use(buffer.state))
                Transition(buffer, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
            continue;
        }
        auto& texture = *static_cast<GpuTexture*>(entry->resource.Get());
        for (uint32 mip = key.mip; mip < key.mip + key.mip_count; ++mip)
            for (uint32 layer = key.layer; layer < key.layer + key.layer_count; ++layer)
                if (first_use(texture.states[texture.Subresource(mip, layer)]))
                    Transition(texture, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, mip, 1, layer, 1);
    }
}
} // namespace Moer::Render::D3D12
