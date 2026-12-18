#pragma once

#include "VulkanDescriptor.h"
#include "rhi/DirectBindless.h"
#include "rhi/ShaderResourceIndex.h"

namespace Moer::Render {

constexpr bool IsBindlessSet(uint32 set) {
    return set >= first_resource_table && set <= last_resource_table;
}

struct VulkanDescriptorTable {
    VkDescriptorSet set         = VK_NULL_HANDLE;
    uint64          byte_offset = 0;
};

// Every registered view and every automatic argument of these types use
// the same immutable slots. Other descriptor types use submission pages.
class VulkanBindlessTables final : public DirectDescriptorCache {
public:
    static constexpr uint32 buffers  = ResourceInfo(IndexedResourceKind::ByteAddressBuffer).set;
    static constexpr uint32 images   = ResourceInfo(IndexedResourceKind::Texture2D).set;
    static constexpr uint32 samplers = ResourceInfo(IndexedResourceKind::Sampler).set;
    static constexpr uint32 capacity = 8192;

    explicit VulkanBindlessTables(VulkanDevice& device);
    ~VulkanBindlessTables() override;

    const VulkanDescriptorTable& Get(uint32 set) const {
        return tables.at(set - buffers);
    }

    static VkDescriptorSetLayout CreateLayout(VkDevice device, VkDescriptorType type, uint32 count);

private:
    struct Table : VulkanDescriptorTable {
        VkDescriptorSetLayout layout         = VK_NULL_HANDLE;
        Array<uint32>         free_slots;
        uint32                next = 1;
    };

    uint32 Create(const TextureView& view, IndexedResourceKind kind) override;
    uint32 Create(const BufferView& view) override;
    void   Free(IndexedResourceKind kind, uint32 slot) override;
    uint32 Publish(uint32 set, VkWriteDescriptorSet write, VulkanCachedDescriptor descriptor);
    void   Destroy();

    VulkanDevice&               device;
    VkDescriptorPool            pool = VK_NULL_HANDLE;
    VulkanDescriptorBufferLease lease;
    std::array<Table, 3>        tables;
};

constexpr bool IsPagedBindlessSet(uint32 set) {
    return IsBindlessSet(set) && set > VulkanBindlessTables::samplers;
}

} // namespace Moer::Render
