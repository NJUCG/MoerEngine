#pragma once

#include "rhi/ShaderResourceIndex.h"
#include "rhi/RHIThreadOwnership.h"

#include <map>
#include <memory>
#include <mutex>

namespace Moer::Render {

// The table does not own its entries. A registered view or an in-flight
// submission keeps both the immutable slot and its underlying resource alive.
class DirectDescriptorCache;

struct DirectDescriptor {
    DirectDescriptor(IndexedViewKey key, RHIResource* resource) :
        key(key),
        resource(resource) {}
    DirectDescriptor(const DirectDescriptor&)            = delete;
    DirectDescriptor& operator=(const DirectDescriptor&) = delete;
    ~DirectDescriptor();

    IndexedViewKey            key;
    CountableRef<RHIResource> resource;
    uint32                    slot  = 0;
    DirectDescriptorCache*    owner = nullptr;
};

using DirectDescriptorRef = std::shared_ptr<const DirectDescriptor>;
struct BindlessSnapshot {
    Array<DirectDescriptorRef> views;
};

class DirectDescriptorCache {
public:
    virtual ~DirectDescriptorCache() = default;

    DirectDescriptorRef Acquire(const TextureView& view, IndexedResourceKind kind) {
        if (!view.texture)
            throw std::invalid_argument("Null bindless texture");
        return Acquire(IndexedView({.kind = kind}, view), view.texture, [&] {
            return Create(view, kind);
        });
    }

    DirectDescriptorRef Acquire(const BufferView& view) {
        if (!view.buffer || !view.GetByteSize() || view.byte_offset % 4 || view.GetByteSize() % 4)
            throw std::invalid_argument("Invalid bindless byte buffer range");
        return Acquire(IndexedView({.kind = IndexedResourceKind::ByteAddressBuffer}, view), view.buffer, [&] {
            return Create(view);
        });
    }

private:
    friend struct DirectDescriptor;

    template<typename CreateSlot>
    DirectDescriptorRef Acquire(IndexedViewKey key, RHIResource* resource, CreateSlot create) {
        std::lock_guard lock(mutex);
        auto&           cached = views[key];
        if (auto live = cached.lock())
            return live;

        auto descriptor   = std::make_shared<DirectDescriptor>(key, resource);
        descriptor->slot  = create();
        descriptor->owner = this;
        cached            = descriptor;
        return descriptor;
    }

    void Release(const DirectDescriptor& descriptor) {
        std::lock_guard lock(mutex);
        // Another thread can reacquire the view after its last strong
        // reference expires but before its destructor takes this lock.
        auto it = views.find(descriptor.key);
        if (it != views.end() && it->second.expired())
            views.erase(it);
        Free(descriptor.key.kind, descriptor.slot);
    }

    virtual uint32 Create(const TextureView& view, IndexedResourceKind kind) = 0;
    virtual uint32 Create(const BufferView& view)                            = 0;
    virtual void   Free(IndexedResourceKind kind, uint32 slot)               = 0;

    std::mutex                                                      mutex;
    std::map<IndexedViewKey, std::weak_ptr<const DirectDescriptor>> views;
};

inline DirectDescriptor::~DirectDescriptor() {
    if (owner)
        owner->Release(*this);
}

inline IndexedResourceKind SampledTextureKind(const TextureView& view) {
    using enum IndexedResourceKind;
    const auto dimension = view.texture->GetDimension();
    if (dimension == ETextureDimension::TEX_3D)
        return Texture3D;
    if ((dimension == ETextureDimension::TEX_CUBE || dimension == ETextureDimension::TEX_CUBE_ARRAY) &&
        view.num_array >= 6)
        return view.num_array == 6 ? TextureCube : TextureCubeArray;
    return view.num_array > 1 ? Texture2DArray : Texture2D;
}

// A collection owns registrations, not a second shader-visible address space.
// Different collections may share immutable descriptors on the same device.
class DirectBindlessArray final : public BindlessArray {
public:
    DirectBindlessArray(DirectDescriptorCache& cache, uint32 capacity) :
        cache(cache),
        capacity(capacity) {
        if (!capacity)
            throw std::invalid_argument("Empty bindless array");
    }

    uint32 AllocateTexture(const TextureView& view) override {
        ValidateRHICommandAccess("BindlessArray::AllocateTexture");
        if (!view.texture)
            throw std::invalid_argument("Null bindless texture");
        return Register(cache.Acquire(view, SampledTextureKind(view)), true);
    }

    uint32 AllocateSampledTexture(const TextureView& view, Sampler sampler) override {
        return SampledTexture(AllocateTexture(view), SamplerIndex(sampler));
    }

    uint32 AllocateBuffer(BufferView view) override {
        ValidateRHICommandAccess("BindlessArray::AllocateBuffer");
        return Register(cache.Acquire(view), false);
    }

    void UnbindTexture(uint32 handle) override {
        Unregister(TextureIndex(handle), true);
    }
    void UnbindBuffer(uint32 handle) override {
        Unregister(handle, false);
    }

    std::shared_ptr<const BindlessSnapshot> CaptureViews() override {
        std::lock_guard lock(mutex);
        if (!snapshot) {
            auto result = std::make_shared<BindlessSnapshot>();
            result->views.reserve(entries.size());
            for (const auto& [key, entry] : entries)
                result->views.push_back(entry.view);
            snapshot = std::move(result);
        }
        return snapshot;
    }

private:
    struct Entry {
        DirectDescriptorRef view;
        uint32              registrations = 0;
    };

    uint32 Register(DirectDescriptorRef view, bool texture) {
        std::lock_guard lock(mutex);
        const auto      slot = view->slot;
        const auto      key  = std::pair{texture, slot};
        if (entries.size() >= capacity && !entries.contains(key))
            throw std::runtime_error("Bindless registration capacity exhausted");
        auto& entry = entries[key];
        if (entry.registrations++ == 0) {
            entry.view = std::move(view);
            snapshot.reset();
        }
        return slot;
    }

    void Unregister(uint32 slot, bool texture) {
        ValidateRHICommandAccess("BindlessArray::Unregister");
        std::lock_guard lock(mutex);
        auto            it = entries.find({texture, slot});
        if (it != entries.end() && --it->second.registrations == 0) {
            entries.erase(it);
            snapshot.reset();
        }
    }

    DirectDescriptorCache&                   cache;
    const uint32                             capacity;
    std::mutex                               mutex;
    std::map<std::pair<bool, uint32>, Entry> entries;
    std::shared_ptr<const BindlessSnapshot>  snapshot;
};

} // namespace Moer::Render
