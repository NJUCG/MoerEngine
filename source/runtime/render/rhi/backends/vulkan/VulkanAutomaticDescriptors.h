#pragma once

#include "VulkanDescriptor.h"
#include "VulkanPipeline.h"
#include "VulkanTemporaryBufferAllocator.h"
#include "shader/ShaderPipeline.h"

#include <array>
#include <map>

namespace Moer::Render {

struct VulkanShaderArguments {
    const ArrayArguments&   original;
    std::span<const uint32> constants = original.constants;
    Array<TArg>             index_blocks;

    struct Table {
        VkDescriptorSet set         = VK_NULL_HANDLE;
        uint64          byte_offset = 0;
    };
    std::array<Table, 4> tables{};

    const TArg& operator[](uint32 index) const {
        return index < first_index_block ? original[index] : index_blocks.at(index - first_index_block);
    }
    Table& GetTable(uint32 set) {
        return tables.at(set - 5);
    }
    const Table& GetTable(uint32 set) const {
        return tables.at(set - 5);
    }
};

// One owner per submission. All storage is reserved before recording can
// mutate native state. Only previously unused slots are written during replay.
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
        uint32                                     requested    = 0;
        std::map<IndexedViewKey, uint32>           views;
        std::array<bool, automatic_table_capacity> samplers{};
    };
    Table& GetTable(VulkanDescriptorMode mode, uint32 set);

    uint32 Insert(const VulkanDescriptorSetBinding& binding, Table& table, const IndexedShaderArgument& index, const TArg& argument);

    VulkanDevice& device;

    std::mutex                    mutex;
    std::array<Table, 4>          buffered;
    std::array<Table, 4>          sets;
    std::vector<VkDescriptorPool> pools;
};

} // namespace Moer::Render
