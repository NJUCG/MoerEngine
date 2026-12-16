#pragma once

#include "VulkanDescriptor.h"
#include "VulkanPipeline.h"
#include "VulkanTemporaryBufferAllocator.h"
#include "shader/ShaderPipeline.h"

#include <array>
#include <map>

namespace Moer::Render {

template<class T>
using ResourceTables = std::array<T, last_resource_table - first_resource_table + 1>;

VkBufferView CreateTexelView(VkDevice device, const BufferView& view, EPixelFormat format, Array<VkBufferView>& owner);

struct VulkanShaderArguments {
    const ArrayArguments&   original;
    std::span<const uint32> constants = original.constants;
    Array<TArg>             index_blocks;

    struct Table {
        VkDescriptorSet set         = VK_NULL_HANDLE;
        uint64          byte_offset = 0;
    };
    ResourceTables<Table> tables{};

    const TArg& operator[](uint32 index) const {
        return index < first_index_block ? original[index] : index_blocks.at(index - first_index_block);
    }
    Table& GetTable(uint32 set) {
        return tables.at(set - first_resource_table);
    }
    const Table& GetTable(uint32 set) const {
        return tables.at(set - first_resource_table);
    }
};

// One command context replays a submission in order. Reserve table pages
// before native recording and only write unused slots during playback.
class VulkanAutomaticDescriptors {
public:
    explicit VulkanAutomaticDescriptors(VulkanDevice& device);
    ~VulkanAutomaticDescriptors();

    bool Reserve(const VulkanPipelineState& pipeline, const VulkanDescriptorBufferLease& lease);
    void Bind(const VulkanPipelineState& pipeline, VulkanShaderArguments& arguments, VulkanTemporaryBufferAllocator& uploads);

private:
    struct Table {
        std::vector<VulkanShaderArguments::Table>  pages;
        uint32                                     current_page = 0;
        uint32                                     remaining    = 0;
        std::map<IndexedViewKey, uint32>           views;
        std::array<bool, automatic_table_capacity> samplers{};
    };
    Table& GetTable(VulkanDescriptorMode mode, uint32 set);

    uint32 Insert(const VulkanDescriptorSetBinding& binding, Table& table, const IndexedShaderArgument& index, const TArg& argument);

    VulkanDevice& device;

    ResourceTables<Table>          buffered;
    ResourceTables<Table>          sets;
    std::vector<VkDescriptorPool> pools;
    Array<VkBufferView>           texel_views;
};

} // namespace Moer::Render
