#pragma once

#include "VulkanBindlessTables.h"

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

    using Table = VulkanDescriptorTable;
    ResourceTables<Table> tables{};

    const TArg& Get(const VulkanBindingInfo& binding) const {
        return binding.source == VulkanBindingInfo::Source::IndexBlock ?
                   index_blocks.at(binding.source_index) :
                   original[binding.source_index];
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
    };
    Table& GetTable(VulkanDescriptorMode mode, uint32 set);

    uint32 Insert(const VulkanBindingInfo& binding, Table& table, const IndexedShaderArgument& index, const TArg& argument);

    VulkanDevice& device;
    Array<DirectDescriptorRef> shared_descriptors;

    ResourceTables<Table>          heap_tables;
    ResourceTables<Table>          sets;
    std::vector<VkDescriptorPool> pools;
    Array<VkBufferView>           texel_views;
};

} // namespace Moer::Render
