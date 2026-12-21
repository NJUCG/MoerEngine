#pragma once

#include "VulkanCommon.h"
#include "VulkanCommandQueries.h"
#include "VulkanDescriptorRecordingPlan.h"
#include "misc/STL.h"
#include "misc/Traits.h"
#include "rhi/RHIResource.h"

#include "misc/Types.h"
#include <functional>
#include <span>
#include <string_view>
#include <utility>

namespace Moer::Render {

class VulkanDevice;
class VulkanBuffer;
class VulkanTexture;
struct ArrayArguments;
struct VulkanShaderArguments;
class VulkanNativeQueryPool;

class VulkanCommandPool {
public:
    VulkanCommandPool(VulkanDevice* device, EQueueType queue_type);
    ~VulkanCommandPool();
    VulkanCommandPool(const VulkanCommandPool&)            = delete;
    VulkanCommandPool& operator=(const VulkanCommandPool&) = delete;
    VulkanCommandPool(VulkanCommandPool&&)                 = delete;
    VulkanCommandPool& operator=(VulkanCommandPool&&)      = delete;

    VkCommandPool GetHandle() const {
        return command_pool;
    }
    VulkanDevice& GetDevice() const {
        return *device;
    }
    EQueueType GetQueueType() const {
        return queue_type;
    }
    std::string_view GetQueueName() const;
    [[nodiscard]] VkCommandBuffer AllocateBuffer(VkCommandBufferLevel level) const;

private:
    VulkanDevice* device;
    EQueueType    queue_type;
    VkCommandPool command_pool{VK_NULL_HANDLE};
};

// Owns one native command buffer. Submission completion and pool reset belong
// to the surrounding command context; recording here does not submit work.
class VulkanCommandList {
public:
    explicit VulkanCommandList(VulkanCommandPool& command_pool);
    ~VulkanCommandList();
    VulkanCommandList(const VulkanCommandList&)            = delete;
    VulkanCommandList& operator=(const VulkanCommandList&) = delete;
    VulkanCommandList(VulkanCommandList&&)                 = delete;
    VulkanCommandList& operator=(VulkanCommandList&&)      = delete;

    VkCommandBuffer GetHandle() const {
        return command_buffer;
    }

    VkCommandPool GetPoolHandle() const { return command_pool.GetHandle(); }
    EQueueType GetQueueType() const { return command_pool.GetQueueType(); }

    // These outputs follow command-buffer order, independent of which pool
    // happened to service the recording task.
    VulkanCommandQueries& Queries() { return queries; }
    void AddOnComplete(std::function<void()>&& callback) {
        on_complete.push_back(std::move(callback));
    }
    bool CompleteSuccessCallbacks() noexcept;
    void OnPoolReset() {
        SetDescriptorRecordingPlan({});
        queries.ClearRecords();
        on_complete.clear();
    }

    // Recording lifecycle.
    [[nodiscard]] VkResult Begin();
    [[nodiscard]] VkResult End();

    // Rendering scope.
    void BeginRendering(const VkRenderingInfo& info);
    void EndRendering();

    // Pipeline and shader arguments.
    void BindPipeline(const PipelineHandle& pipeline_handle);
    void BindShaderArguments(
        class VulkanCommandContext& context, const PipelineHandle& pipeline_handle, const ArrayArguments& arguments
    );
    void SetDescriptorRecordingPlan(std::shared_ptr<const VulkanDescriptorRecordingPlan> plan) {
        descriptor_cursor         = {};
        descriptor_recording_plan = std::move(plan);
    }
    void BeginDescriptorCommand(const Command* command) {
        descriptor_cursor = {};
        if (descriptor_recording_plan) {
            const auto it = descriptor_recording_plan->commands.find(command);
            if (it != descriptor_recording_plan->commands.end()) {
                descriptor_cursor = VulkanDescriptorBufferAllocator::Cursor(it->second);
            }
        }
    }

    // Vertex input and dynamic state.
    void SetVertexBuffers(
        uint32                        first_binding,
        std::span<const VkBuffer>     buffers,
        std::span<const VkDeviceSize> offsets
    );
    void SetIndexBuffer(VulkanBuffer* buffer, uint64 offset, VkIndexType index_type);
    void SetScissor(const VkRect2D& scissor);
    void SetViewport(const VkViewport& viewport);

    // Draw and mesh commands.
    void DrawInstanced(
        uint32 vertex_count,
        uint32 instance_count,
        uint32 first_vertex,
        uint32 first_instance
    );
    void DrawIndexedInstanced(
        uint32 index_count,
        uint32 instance_count,
        uint32 first_index,
        uint32 vertex_offset,
        uint32 first_instance
    );
    void DrawIndirect(VulkanBuffer* buffer, uint64 offset, uint32 draw_count, uint32 stride);
    void DrawIndirectCount(
        VulkanBuffer* commands,
        uint64        commands_offset,
        VulkanBuffer* count_buffer,
        uint64        count_buffer_offset,
        uint32        max_draw_count,
        uint32        stride
    );
    void DrawIndexedIndirect(VulkanBuffer* buffer, uint64 offset, uint32 draw_count, uint32 stride);
    void DrawIndexedIndirectCount(
        VulkanBuffer* commands,
        uint64        commands_offset,
        VulkanBuffer* count_buffer,
        uint64        count_buffer_offset,
        uint32        max_draw_count,
        uint32        stride
    );
    void DispatchMesh(uint32 group_count_x, uint32 group_count_y, uint32 group_count_z);
    void DispatchMeshIndirect(VulkanBuffer* buffer, uint64 offset, uint32 draw_count, uint32 stride);
    void DispatchMeshIndirectCount(
        VulkanBuffer* commands,
        uint64        commands_offset,
        VulkanBuffer* count_buffer,
        uint64        count_buffer_offset,
        uint32        max_draw_count,
        uint32        stride
    );

    // Compute commands.
    void Dispatch(uint32 group_count_x, uint32 group_count_y, uint32 group_count_z);
    void DispatchIndirect(VulkanBuffer* buffer, uint64 offset);

    // Transfer and clear commands.
    void CopyBuffer(
        VulkanBuffer* src,
        VulkanBuffer* dst,
        uint64        byte_size,
        uint64        src_offset,
        uint64        dst_offset
    );
    // Tightly packed copies of one mip/layer in a supported single-aspect format.
    void CopyBufferToTexture(
        VulkanBuffer*  src,
        VulkanTexture* dst,
        uint64         src_offset,
        uint3          dst_offset,
        uint3          extent,
        uint32         mip_level,
        uint32         array_layer
    );
    void CopyTextureToBuffer(
        VulkanTexture* src,
        VulkanBuffer*  dst,
        uint3          src_offset,
        uint64         dst_offset,
        uint3          extent,
        uint32         mip_level,
        uint32         array_layer
    );
    void CopyTexture(
        VulkanTexture* src,
        VulkanTexture* dst,
        uint3          extent,
        uint3          src_offset,
        uint3          dst_offset,
        uint32         src_mip_level,
        uint32         dst_mip_level,
        VkImageLayout  src_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        VkImageLayout  dst_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        uint32         src_array_layer = 0,
        uint32         dst_array_layer = 0
    );
    void ClearBufferUInt(VulkanBuffer* buffer, uint64 offset, uint64 byte_size, uint32 data);
    void ClearColorTexture(
        VulkanTexture*                 texture,
        const VkClearColorValue&       color,
        const VkImageSubresourceRange& range
    );

    // Acceleration structures.
    void BuildAccelerationStructures(
        const Array<VkAccelerationStructureBuildGeometryInfoKHR>& build_infos,
        const Array<VkAccelerationStructureBuildRangeInfoKHR*>&   build_ranges
    );

    // Queries.
    void ResetQueryPool(VulkanNativeQueryPool& query_pool, uint32 first_query, uint32 query_count);
    void BeginQuery(VulkanNativeQueryPool& query_pool, uint32 query, VkQueryControlFlags flags = 0);
    void EndQuery(VulkanNativeQueryPool& query_pool, uint32 query);
    void WriteTimestamp(VulkanNativeQueryPool& query_pool, uint32 query, VkPipelineStageFlagBits2 stage);

    // Debug labels.
    void BeginLabel(std::string_view label, float4 color);
    void EndLabel();
    void InsertLabel(std::string_view label, float4 color);

private:
    VkCommandBuffer                                      command_buffer{VK_NULL_HANDLE};
    VulkanCommandPool&                                   command_pool;
    VulkanCommandQueries                                 queries;
    Array<std::function<void()>>                         on_complete;
    std::shared_ptr<const VulkanDescriptorRecordingPlan> descriptor_recording_plan;
    VulkanDescriptorBufferAllocator::Cursor              descriptor_cursor;
    // Same lifetime as this command buffer. Reset only when Begin is legal again.
    struct DescriptorPoolPage {
        VkDescriptorPool            pool           = VK_NULL_HANDLE;
        uint32                      remaining_sets = 64;
        Array<VkDescriptorPoolSize> remaining_descriptors;
    };
    Array<DescriptorPoolPage> descriptor_pools;
    Array<VkBufferView>       descriptor_buffer_views;
    void                      ResetTransientDescriptors();
    VkDescriptorSet AllocateDescriptorSet(VkDescriptorSetLayout layout, std::span<const VkDescriptorPoolSize> counts);
    void BindPipelineDescriptorSets(
        const class VulkanPipelineState& pipeline,
        const VulkanShaderArguments&     arguments
    );
    void BindHeapDescriptors(
        const class VulkanPipelineState& pipeline,
        const VulkanShaderArguments&     arguments,
        uint64                           allocation_offset
    );
};

} // namespace Moer::Render
