#include "VulkanAutomaticDescriptors.h"
#include "VulkanEnumTranslator.h"
#include "VulkanPipeline.h"
#include "VulkanBindlessArray.h"
#include "VulkanRaytracingResource.h"
#include "VulkanCommandList.h"
#include "VulkanCommandContext.h"

#include "misc/STL.h"
#include "rhi/RHICommon.h"
#include "rhi/RHIResource.h"

#include "VulkanCommandQueries.h"
#include "VulkanDescriptor.h"
#include "VulkanDevice.h"
#include "VulkanFault.h"
#include "VulkanRHIResource.h"
#include <string_view>

#include "shader/ShaderPipeline.h"

#include "misc/Types.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <format>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <variant>
namespace Moer::Render {

VulkanCommandPool::VulkanCommandPool(VulkanDevice* _device, EQueueType _queue_type) :
    device(_device),
    queue_type(_queue_type) {
    // Use the selected queue-role mapping, including vendor overrides, so the
    // command pool belongs to the same family as the actual submission queue.
    const uint32 family_index = device->GetQueueFamilyIndex(_queue_type);

    VkCommandPoolCreateInfo pool_info = {
        .sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .pNext            = nullptr,
        .flags            = 0,
        .queueFamilyIndex = family_index
    };

    const VkResult result = vkCreateCommandPool(_device->GetDevice(), &pool_info, nullptr, &command_pool);
    if (result != VK_SUCCESS) {
        _device->TryLatchFirstFault(
            VulkanOperationContext{
                .operation  = EVulkanFaultOperation::CommandPoolCreate,
                .queue_type = queue_type,
            },
            result
        );
        throw std::runtime_error(
            "Vulkan command-pool creation failed: " + std::string(VulkanResultName(result))
        );
    }
}

VulkanCommandPool::~VulkanCommandPool() {
    if (command_pool != VK_NULL_HANDLE) {
        vkDestroyCommandPool(device->GetDevice(), command_pool, nullptr);
        command_pool = VK_NULL_HANDLE;
    }
}

std::string_view VulkanCommandPool::GetQueueName() const {
    switch (queue_type) {
        case EQueueType::Graphics:
            return "Graphics";
        case EQueueType::Compute:
            return "Compute";
        case EQueueType::Copy:
            return "Copy";
        default:
            return "Unknown";
    }
}

VulkanCommandList::VulkanCommandList(VulkanCommandPool& _command_pool) :
    command_pool(_command_pool) {
    VulkanDevice&               device              = command_pool.GetDevice();
    VkCommandBufferAllocateInfo command_buffer_info = {
        .sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .pNext              = nullptr,
        .commandPool        = command_pool.GetHandle(),
        .level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1
    };
    const VkResult result =
        vkAllocateCommandBuffers(device.GetDevice(), &command_buffer_info, &command_buffer);
    if (result != VK_SUCCESS) {
        device.TryLatchFirstFault(
            VulkanOperationContext{
                .operation  = EVulkanFaultOperation::CommandBufferAllocate,
                .queue_type = command_pool.GetQueueType(),
            },
            result
        );
        throw std::runtime_error(
            "Vulkan command-buffer allocation failed: " + std::string(VulkanResultName(result))
        );
    }
    try {
        device.SetResourceName(
            (uint64)command_buffer,
            VK_OBJECT_TYPE_COMMAND_BUFFER,
            std::format(
                "PrimaryCommandBuffer_{}", command_pool.GetQueueName()
            )
        );
    } catch (...) {
        // A failed constructor has no destructor to release the native buffer.
        vkFreeCommandBuffers(device.GetDevice(), command_pool.GetHandle(), 1, &command_buffer);
        throw;
    }
}

VulkanCommandList::~VulkanCommandList() {
    ResetTransientDescriptors();
    vkFreeCommandBuffers(command_pool.GetDevice().GetDevice(), command_pool.GetHandle(), 1, &command_buffer);
}

// Recording lifecycle.
VkResult VulkanCommandList::Begin() {
    descriptor_cursor = {};
    ResetTransientDescriptors();
    VkCommandBufferBeginInfo begin_info = {
        .sType            = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext            = nullptr,
        .flags            = 0,
        .pInheritanceInfo = nullptr
    };
    return vkBeginCommandBuffer(command_buffer, &begin_info);
}

VkResult VulkanCommandList::End() {
    descriptor_cursor = {};
    // Automatic descriptor pools survive until the command pool can be reset.
    if (descriptor_recording_plan && !descriptor_recording_plan->automatic)
        descriptor_recording_plan.reset();
    return vkEndCommandBuffer(command_buffer);
}

// Rendering scope.
void VulkanCommandList::BeginRendering(const VkRenderingInfo& info) {
    vkCmdBeginRendering(command_buffer, &info);
}

void VulkanCommandList::EndRendering() {
    vkCmdEndRendering(command_buffer);
}

// Pipeline and shader arguments.
void VulkanCommandList::BindPipeline(const PipelineHandle& pipeline_handle) {
    auto* pipeline = static_cast<VulkanPipelineState*>(pipeline_handle.GetState());
    vkCmdBindPipeline(command_buffer, pipeline->GetPipelineBindPoint(), pipeline->GetHandle());
}

namespace {

template<typename View, typename WriteDescriptor>
void WriteViewDescriptors(
    const TArg&       argument,
    uint32            descriptor_count,
    uint32            descriptor_size,
    uint64            binding_byte_offset,
    std::string_view  resource_kind,
    WriteDescriptor&& write_descriptor
) {
    if (descriptor_count == 1) {
        write_descriptor(std::get<View>(argument), binding_byte_offset);
        return;
    }
    const auto& views = std::get<Array<View>>(argument);
    if (views.empty()) {
        throw std::runtime_error(std::string(resource_kind) + " descriptor array is empty");
    }
    if (views.size() > descriptor_count) {
        throw std::runtime_error(
            std::string(resource_kind) + " descriptor array exceeds its declared capacity"
        );
    }
    // Ordinary sets do not enable partial binding. Fill unused capacity with
    // the last provided view so every declared descriptor remains initialized.
    for (uint32 element_index = 0; element_index < descriptor_count; ++element_index) {
        write_descriptor(
            views[std::min<size_t>(element_index, views.size() - 1)],
            binding_byte_offset + element_index * descriptor_size
        );
    }
}

void WriteResourceBindingDescriptors(
    VulkanDescriptorHeap&        heap,
    const VulkanResourceBinding& binding,
    const TArg&                  argument,
    VkFormat                     buffer_format,
    uint64                       binding_byte_offset
) {
    const VkDescriptorType descriptor_type = binding.descriptor_type;
    switch (descriptor_type) {
        case VK_DESCRIPTOR_TYPE_SAMPLER: {
            if (binding.descriptor_count != 1) {
                throw std::runtime_error("sampler descriptor arrays are not supported by ArrayArguments");
            }
            heap.CopyDescriptorToBuffer(
                heap.GetSamplerDescriptor(std::get<Sampler>(argument)), binding_byte_offset
            );
            break;
        }
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: {
            const bool is_storage = descriptor_type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            WriteViewDescriptors<TextureView>(
                argument,
                binding.descriptor_count,
                heap.GetDescriptorSize(descriptor_type),
                binding_byte_offset,
                is_storage ? "storage-image" : "sampled-image",
                [&](const TextureView& texture, uint64 destination_byte_offset) {
                    const VkImageLayout image_layout =
                        is_storage ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                    const VulkanCachedDescriptor descriptor =
                        heap.GetOrCreateImageDescriptor(&texture, image_layout, descriptor_type);
                    heap.CopyDescriptorToBuffer(descriptor, destination_byte_offset);
                }
            );
            break;
        }
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: {
            WriteViewDescriptors<BufferView>(
                argument,
                binding.descriptor_count,
                heap.GetDescriptorSize(descriptor_type),
                binding_byte_offset,
                "buffer",
                [&](const BufferView& buffer, uint64 destination_byte_offset) {
                    const VulkanCachedDescriptor descriptor =
                        heap.GetOrCreateBufferDescriptor(buffer, descriptor_type, buffer_format);
                    heap.CopyDescriptorToBuffer(descriptor, destination_byte_offset);
                }
            );
            break;
        }
        case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR: {
            if (binding.descriptor_count != 1) {
                throw std::runtime_error(
                    "acceleration-structure descriptor arrays are not supported by ArrayArguments"
                );
            }
            VulkanAccelerationStructure* acceleration_structure =
                ResourceCast(std::get<RaytracingTlasRef>(argument).Get());
            heap.CopyDescriptorToBuffer(
                heap.GetOrCreateAccelerationStructureDescriptor(acceleration_structure),
                binding_byte_offset
            );
            break;
        }
        case VK_DESCRIPTOR_TYPE_MAX_ENUM:
            break;
        default:
            throw std::runtime_error("unsupported descriptor type");
    }
}

void WriteResourceSetDescriptors(
    VulkanDescriptorHeap&            heap,
    const VulkanPipelineState&       pipeline,
    const VulkanResourceSetBindings& resource_bindings,
    const VulkanShaderArguments&            arguments,
    uint64                           set_byte_offset
) {
    const uint64 active_argument_bits = pipeline.GetActiveArgumentBits();
    for (const auto& binding : resource_bindings.bindings) {
        const uint32 argument_index = binding.argument_index;
        if (binding.heap_push_offset != UINT32_MAX || !binding.Active(active_argument_bits)) {
            continue;
        }
        const bool is_texel = binding.descriptor_type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER ||
                              binding.descriptor_type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
        const VkFormat buffer_format = is_texel ?
            VulkanEnumTranslator::METoVKFormat(pipeline.GetArgumentInfo(argument_index).texel_format) : VK_FORMAT_UNDEFINED;
        WriteResourceBindingDescriptors(
            heap, binding, arguments[argument_index], buffer_format, set_byte_offset + binding.byte_offset
        );
    }
}

void WriteShaderArgumentDescriptors(
    VulkanDescriptorHeap&                       heap,
    const VulkanPipelineState&                  pipeline,
    const VulkanShaderArguments&                       arguments,
    std::span<VkDescriptorBufferBindingInfoEXT> descriptor_buffers,
    uint64                                      resource_byte_offset
) {
    for (const auto& [set_index, set_binding] : pipeline.binding_template->set_bindings) {
        if (set_binding.push || set_binding.IsAutomatic())
            continue;
        auto& descriptor_buffer = descriptor_buffers[set_binding.buffer_index];
        std::visit(
            Overload{
                [&]<VkDescriptorType DescriptorType>(
                    const VulkanBindlessBinding<DescriptorType>& resource_bindings
                ) {
                    BindlessArrayRef array =
                        std::get<BindlessArrayRef>(arguments[resource_bindings.argument_index]);
                    VulkanBindlessArray* bindless_array = static_cast<VulkanBindlessArray*>(array.Get());
                    if constexpr (DescriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
                        descriptor_buffer.address = bindless_array->GetBufferDescriptorBuffer()->DeviceAddress();
                    } else {
                        descriptor_buffer.address = bindless_array->GetTextureSamplerDescriptorBuffer()->DeviceAddress();
                    }
                },
                [&](const VulkanResourceSetBindings& resource_bindings) {
                    WriteResourceSetDescriptors(
                        heap,
                        pipeline,
                        resource_bindings,
                        arguments,
                        resource_byte_offset + set_binding.byte_offset
                    );
                }
            },
            set_binding.resource_bindings
        );
    }
}

void PushShaderConstants(
    VkCommandBuffer               command_buffer,
    const VkPushConstantsInfoKHR& push_constants_info,
    std::span<const uint32>       constants
) {
    if (push_constants_info.size == 0) {
        return;
    }
    if (constants.size_bytes() < push_constants_info.size) {
        throw std::invalid_argument("Push constant upload exceeds the source data buffer");
    }
    vkCmdPushConstants(
        command_buffer,
        push_constants_info.layout,
        push_constants_info.stageFlags,
        push_constants_info.offset,
        push_constants_info.size,
        constants.data()
    );
}

void PushBindlessIndexAddress(
    VkCommandBuffer                      command_buffer,
    const VulkanPipelineBindingTemplate& binding_template,
    const VulkanShaderArguments&                arguments
) {
    if (!binding_template.bindless_index_address) {
        return;
    }
    const auto&             binding = *binding_template.bindless_index_address;
    const BindlessArrayRef& array = std::get<BindlessArrayRef>(arguments[binding.argument_index]);
    if (!array) {
        throw std::invalid_argument("Cannot bind a null bindless index table");
    }
    const auto*           bindless = static_cast<const VulkanBindlessArray*>(array.Get());
    const VkDeviceAddress address = bindless->GetIndexBuffer()->DeviceAddress();
    const auto&           constants = binding_template.push_constants_info;
    vkCmdPushConstants(
        command_buffer, constants.layout, constants.stageFlags,
        binding.byte_offset, sizeof(address), &address
    );
}

} // namespace

void VulkanCommandList::BindShaderArguments(
    VulkanCommandContext& context,
    const PipelineHandle& pipeline_handle,
    const ArrayArguments& original
) {
    auto* pipeline = static_cast<VulkanPipelineState*>(pipeline_handle.GetState());
    assert(pipeline && pipeline->binding_template != nullptr && "Pipeline state has no bind template!");
    const VulkanPipelineBindingTemplate& binding_template = *pipeline->binding_template;
    VulkanDescriptorHeap&                descriptor_heap = command_pool.GetDevice().GetGlobalDescriptorHeap();

    VulkanShaderArguments arguments{original};
    if (!binding_template.index_blocks.empty()) {
        if (!descriptor_recording_plan || !descriptor_recording_plan->automatic)
            throw std::logic_error("Automatic descriptor tables were not reserved");
        descriptor_recording_plan->automatic->Bind(*pipeline, arguments, context.GetTemporaryBufferAllocator());
    }

    if (pipeline->GetDescriptorMode() == VulkanDescriptorMode::Sets) {
        BindPipelineDescriptorSets(*pipeline, arguments);
        PushShaderConstants(command_buffer, binding_template.push_constants_info, arguments.constants);
        PushBindlessIndexAddress(command_buffer, binding_template, arguments);
        return;
    }
    const std::optional<uint64> allocation_offset = descriptor_cursor.Allocate(
        binding_template.resource_descriptor_allocation_size
    );
    if (!allocation_offset.has_value()) {
        throw std::logic_error(
            "descriptor recording exceeded its prepared budget"
        );
    }

    if (pipeline->GetDescriptorMode() == VulkanDescriptorMode::Heap) {
        for (const auto& [set_index, set] : binding_template.set_bindings) {
            if (const auto* resources = std::get_if<VulkanResourceSetBindings>(&set.resource_bindings)) {
                WriteResourceSetDescriptors(
                    descriptor_heap, *pipeline, *resources, arguments, *allocation_offset + set.byte_offset
                );
            }
        }
        BindHeapDescriptors(*pipeline, arguments, *allocation_offset);
        return;
    }
    // Only addresses are mutable per recording. The backend binds at most three
    // buffer categories, so this scratch storage does not need a heap allocation.
    std::array<VkDescriptorBufferBindingInfoEXT, VulkanPipelineBindingTemplate::descriptor_buffer_capacity>
        descriptor_buffer_storage;
    assert(binding_template.descriptor_buffers.size() <= descriptor_buffer_storage.size());
    std::copy(
        binding_template.descriptor_buffers.begin(),
        binding_template.descriptor_buffers.end(),
        descriptor_buffer_storage.begin()
    );
    const std::span<VkDescriptorBufferBindingInfoEXT> descriptor_buffers{
        descriptor_buffer_storage.data(), binding_template.descriptor_buffers.size()
    };
    WriteShaderArgumentDescriptors(
        descriptor_heap, *pipeline, arguments, descriptor_buffers, *allocation_offset
    );
    if (!descriptor_buffers.empty()) {
        vkCmdBindDescriptorBuffersEXT(
            command_buffer, descriptor_buffers.size(), descriptor_buffers.data()
        );
    }
    BindPipelineDescriptorSets(*pipeline, arguments, *allocation_offset);
    PushShaderConstants(command_buffer, binding_template.push_constants_info, arguments.constants);
    PushBindlessIndexAddress(command_buffer, binding_template, arguments);
}

// Vertex input and dynamic state.
void VulkanCommandList::SetVertexBuffers(
    uint32                        first_binding,
    std::span<const VkBuffer>     buffers,
    std::span<const VkDeviceSize> offsets
) {
    if (buffers.size() != offsets.size()) {
        throw std::invalid_argument("Vertex buffer and offset counts must match");
    }
    if (buffers.size() > std::numeric_limits<uint32>::max()) {
        throw std::out_of_range("Vertex buffer count exceeds uint32_t");
    }
    vkCmdBindVertexBuffers(
        command_buffer,
        first_binding,
        static_cast<uint32>(buffers.size()),
        buffers.data(),
        offsets.data()
    );
}

void VulkanCommandList::SetIndexBuffer(VulkanBuffer* buffer, uint64 offset, VkIndexType index_type) {
    vkCmdBindIndexBuffer(command_buffer, buffer->GetHandle(), offset, index_type);
}

void VulkanCommandList::SetScissor(const VkRect2D& scissor) {
    vkCmdSetScissor(command_buffer, 0, 1, &scissor);
}

void VulkanCommandList::SetViewport(const VkViewport& viewport) {

    vkCmdSetViewport(command_buffer, 0, 1, &viewport);
}

// Draw and mesh commands.
void VulkanCommandList::DrawInstanced(
    uint32 vertex_count,
    uint32 instance_count,
    uint32 first_vertex,
    uint32 first_instance
) {
    vkCmdDraw(command_buffer, vertex_count, instance_count, first_vertex, first_instance);
}

void VulkanCommandList::DrawIndexedInstanced(
    uint32 index_count,
    uint32 instance_count,
    uint32 first_index,
    uint32 vertex_offset,
    uint32 first_instance
) {
    vkCmdDrawIndexed(
        command_buffer, index_count, instance_count, first_index, vertex_offset, first_instance
    );
}

void VulkanCommandList::DrawIndirect(
    VulkanBuffer* buffer,
    uint64        offset,
    uint32        draw_count,
    uint32        stride
) {
    vkCmdDrawIndirect(command_buffer, buffer->GetHandle(), offset, draw_count, stride);
}

void VulkanCommandList::DrawIndirectCount(
    VulkanBuffer* commands,
    uint64        commands_offset,
    VulkanBuffer* count_buffer,
    uint64        count_buffer_offset,
    uint32        max_draw_count,
    uint32        stride
) {
    vkCmdDrawIndirectCount(
        command_buffer,
        commands->GetHandle(),
        commands_offset,
        count_buffer->GetHandle(),
        count_buffer_offset,
        max_draw_count,
        stride
    );
}

void VulkanCommandList::DrawIndexedIndirect(
    VulkanBuffer* buffer,
    uint64        offset,
    uint32        draw_count,
    uint32        stride
) {
    vkCmdDrawIndexedIndirect(command_buffer, buffer->GetHandle(), offset, draw_count, stride);
}

void VulkanCommandList::DrawIndexedIndirectCount(
    VulkanBuffer* commands,
    uint64        commands_offset,
    VulkanBuffer* count_buffer,
    uint64        count_buffer_offset,
    uint32        max_draw_count,
    uint32        stride
) {
    vkCmdDrawIndexedIndirectCount(
        command_buffer,
        commands->GetHandle(),
        commands_offset,
        count_buffer->GetHandle(),
        count_buffer_offset,
        max_draw_count,
        stride
    );
}

void VulkanCommandList::DispatchMesh(
    uint32 group_count_x,
    uint32 group_count_y,
    uint32 group_count_z
) {
    vkCmdDrawMeshTasksEXT(command_buffer, group_count_x, group_count_y, group_count_z);
}

void VulkanCommandList::DispatchMeshIndirect(
    VulkanBuffer* buffer,
    uint64        offset,
    uint32        draw_count,
    uint32        stride
) {
    vkCmdDrawMeshTasksIndirectEXT(command_buffer, buffer->GetHandle(), offset, draw_count, stride);
}

void VulkanCommandList::DispatchMeshIndirectCount(
    VulkanBuffer* commands,
    uint64        commands_offset,
    VulkanBuffer* count_buffer,
    uint64        count_buffer_offset,
    uint32        max_draw_count,
    uint32        stride
) {
    vkCmdDrawMeshTasksIndirectCountEXT(
        command_buffer,
        commands->GetHandle(),
        commands_offset,
        count_buffer->GetHandle(),
        count_buffer_offset,
        max_draw_count,
        stride
    );
}

// Compute commands.
void VulkanCommandList::Dispatch(uint32 group_count_x, uint32 group_count_y, uint32 group_count_z) {
    vkCmdDispatch(command_buffer, group_count_x, group_count_y, group_count_z);
}

void VulkanCommandList::DispatchIndirect(VulkanBuffer* buffer, uint64 offset) {
    vkCmdDispatchIndirect(command_buffer, buffer->GetHandle(), offset);
}

// Transfer and clear commands.
void VulkanCommandList::CopyBuffer(
    VulkanBuffer* src,
    VulkanBuffer* dst,
    uint64        byte_size,
    uint64        src_offset,
    uint64        dst_offset
) {

    VkBufferCopy copy_region = {.srcOffset = src_offset, .dstOffset = dst_offset, .size = byte_size};
    vkCmdCopyBuffer(command_buffer, src->GetHandle(), dst->GetHandle(), 1, &copy_region);
}

namespace {

VkImageAspectFlags GetCopyAspect(const VulkanTexture& texture) {
    switch (GetPixelFormatInfo(texture.GetFormat()).aspect) {
        case EPixelFormatAspect::Color:
            return VK_IMAGE_ASPECT_COLOR_BIT;
        case EPixelFormatAspect::Depth:
            return VK_IMAGE_ASPECT_DEPTH_BIT;
        case EPixelFormatAspect::Stencil:
            return VK_IMAGE_ASPECT_STENCIL_BIT;
        default:
            // The current copy interface cannot select a plane of a combined
            // depth/stencil or multi-plane format. Do not silently choose one.
            throw std::invalid_argument("Texture copy requires a supported single-aspect format");
    }
}

VkBufferImageCopy MakeBufferImageCopy(
    const VulkanBuffer&  buffer,
    const VulkanTexture& texture,
    uint64               buffer_offset,
    uint3                texture_offset,
    uint3                extent,
    uint32               mip_level,
    uint32               array_layer
) {
    const VkImageAspectFlags aspect = GetCopyAspect(texture);
    if (mip_level >= texture.GetNumMips() || array_layer >= texture.GetNumArray()) {
        throw std::out_of_range("Texture copy subresource is out of range");
    }
    if (texture.GetNumSamples() != 1 || extent.x == 0 || extent.y == 0 || extent.z == 0) {
        throw std::invalid_argument("Buffer/image copy requires a nonempty single-sampled region");
    }
    const uint64 byte_size = GetSizeFromImageFormat(texture.GetFormat(), extent);
    if (buffer_offset > buffer.GetByteSize() || byte_size > buffer.GetByteSize() - buffer_offset) {
        throw std::out_of_range("Texture copy exceeds the buffer range");
    }
    return VkBufferImageCopy{
        .bufferOffset      = buffer_offset,
        .bufferRowLength   = 0,
        .bufferImageHeight = 0,
        .imageSubresource =
            {.aspectMask = aspect, .mipLevel = mip_level, .baseArrayLayer = array_layer, .layerCount = 1},
        .imageOffset =
            {static_cast<int32>(texture_offset.x),
             static_cast<int32>(texture_offset.y),
             static_cast<int32>(texture_offset.z)},
        .imageExtent = {extent.x, extent.y, extent.z}
    };
}

} // namespace

void VulkanCommandList::CopyBufferToTexture(
    VulkanBuffer*  src,
    VulkanTexture* dst,
    uint64         src_offset,
    uint3          dst_offset,
    uint3          extent,
    uint32         mip_level,
    uint32         array_layer
) {
    const VkBufferImageCopy copy_region =
        MakeBufferImageCopy(*src, *dst, src_offset, dst_offset, extent, mip_level, array_layer);
    vkCmdCopyBufferToImage(
        command_buffer,
        src->GetHandle(),
        dst->GetHandle(),
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        1,
        &copy_region
    );
}

void VulkanCommandList::CopyTextureToBuffer(
    VulkanTexture* src,
    VulkanBuffer*  dst,
    uint3          src_offset,
    uint64         dst_offset,
    uint3          extent,
    uint32         mip_level,
    uint32         array_layer
) {
    const VkBufferImageCopy copy_region =
        MakeBufferImageCopy(*dst, *src, dst_offset, src_offset, extent, mip_level, array_layer);
    vkCmdCopyImageToBuffer(
        command_buffer,
        src->GetHandle(),
        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        dst->GetHandle(),
        1,
        &copy_region
    );
}

void VulkanCommandList::CopyTexture(
    VulkanTexture* src,
    VulkanTexture* dst,
    uint3          extent,
    uint3          src_offset,
    uint3          dst_offset,
    uint32         src_mip_level,
    uint32         dst_mip_level,
    VkImageLayout  src_layout,
    VkImageLayout  dst_layout,
    uint32         src_array_layer,
    uint32         dst_array_layer
) {
    if ((src_layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL && src_layout != VK_IMAGE_LAYOUT_GENERAL) ||
        (dst_layout != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL && dst_layout != VK_IMAGE_LAYOUT_GENERAL)) {
        throw std::invalid_argument("vkCmdCopyImage requires GENERAL or transfer-optimal layouts");
    }
    const VkImageAspectFlags aspect = GetCopyAspect(*src);
    if (aspect != GetCopyAspect(*dst)) {
        throw std::invalid_argument("Image copy requires matching source and destination aspects");
    }
    VkImageCopy copy_region = {
        .srcSubresource =
            {.aspectMask = aspect, .mipLevel = src_mip_level, .baseArrayLayer = src_array_layer, .layerCount = 1},
        .srcOffset =
            {static_cast<int32>(src_offset.x),
             static_cast<int32>(src_offset.y),
             static_cast<int32>(src_offset.z)},
        .dstSubresource =
            {.aspectMask = aspect, .mipLevel = dst_mip_level, .baseArrayLayer = dst_array_layer, .layerCount = 1},
        .dstOffset =
            {static_cast<int32>(dst_offset.x),
             static_cast<int32>(dst_offset.y),
             static_cast<int32>(dst_offset.z)},
        .extent =
            {static_cast<uint32>(extent.x),
             static_cast<uint32>(extent.y),
             static_cast<uint32>(extent.z)}
    };

    vkCmdCopyImage(
        command_buffer, src->GetHandle(), src_layout, dst->GetHandle(), dst_layout, 1, &copy_region
    );
}

void VulkanCommandList::ClearBufferUInt(
    VulkanBuffer* buffer,
    uint64        offset,
    uint64        byte_size,
    uint32        data
) {
    vkCmdFillBuffer(command_buffer, buffer->GetHandle(), offset, byte_size, data);
}

void VulkanCommandList::ClearColorTexture(
    VulkanTexture*                 texture,
    const VkClearColorValue&       color,
    const VkImageSubresourceRange& range
) {
    vkCmdClearColorImage(
        command_buffer, texture->GetHandle(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range
    );
}

// Acceleration structures.
void VulkanCommandList::BuildAccelerationStructures(
    const Array<VkAccelerationStructureBuildGeometryInfoKHR>& build_infos,
    const Array<VkAccelerationStructureBuildRangeInfoKHR*>&   build_ranges
) {
    vkCmdBuildAccelerationStructuresKHR(
        command_buffer, build_infos.size(), build_infos.data(), build_ranges.data()
    );
}

// Queries.
void VulkanCommandList::ResetQueryPool(
    VulkanNativeQueryPool& query_pool,
    uint32             first_query,
    uint32             query_count
) {
    vkCmdResetQueryPool(command_buffer, query_pool.GetHandle(), first_query, query_count);
}

void VulkanCommandList::BeginQuery(
    VulkanNativeQueryPool&  query_pool,
    uint32              query,
    VkQueryControlFlags flags
) {
    vkCmdBeginQuery(command_buffer, query_pool.GetHandle(), query, flags);
}

void VulkanCommandList::EndQuery(VulkanNativeQueryPool& query_pool, uint32 query) {
    vkCmdEndQuery(command_buffer, query_pool.GetHandle(), query);
}

void VulkanCommandList::WriteTimestamp(
    VulkanNativeQueryPool&       query_pool,
    uint32                   query,
    VkPipelineStageFlagBits2 stage
) {
    vkCmdWriteTimestamp2(command_buffer, stage, query_pool.GetHandle(), query);
}

// Debug labels.
void VulkanCommandList::BeginLabel(std::string_view _label, float4 color) {
    const std::string    label_name(_label);
    VkDebugUtilsLabelEXT label = {
        .sType      = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT,
        .pNext      = nullptr,
        .pLabelName = label_name.c_str(),
        .color      = {color.x, color.y, color.z, color.w}
    };
    vkCmdBeginDebugUtilsLabelEXT(command_buffer, &label);
}

void VulkanCommandList::EndLabel() {
    vkCmdEndDebugUtilsLabelEXT(command_buffer);
}

void VulkanCommandList::InsertLabel(std::string_view _label, float4 color) {
    const std::string    label_name(_label);
    VkDebugUtilsLabelEXT label = {
        .sType      = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT,
        .pNext      = nullptr,
        .pLabelName = label_name.c_str(),
        .color      = {color.x, color.y, color.z, color.w}
    };
    vkCmdInsertDebugUtilsLabelEXT(command_buffer, &label);
}

} // namespace Moer::Render
