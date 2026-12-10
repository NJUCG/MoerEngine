#include "VulkanBindlessArray.h"
#include "VulkanDescriptor.h"
#include "VulkanDevice.h"
#include "VulkanMacroUtils.h"
#include "log/LogSystem.h"
#include "misc/Alignment.h"
#include "misc/RAII.h"
#include "misc/Types.h"
#include "rhi/RHIBindlessUpdateLifecycle.h"
#include "rhi/executor/RHIExecutor.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <type_traits>

namespace Moer::Render {

namespace {
uint32 PopFreeSlot(std::deque<uint32>& slots) {
    if (slots.empty()) {
        return 0;
    }
    const uint32 slot = slots.front();
    slots.pop_front();
    return slot;
}
} // namespace

static constexpr std::string_view s_bindless_index_buffer_name       = "VkBindless::IndexTable";
static constexpr std::string_view s_bindless_buffer_descriptors_name = "VkBindless::BufferDescriptors";
static constexpr std::string_view s_bindless_texture_descriptors_name =
    "VkBindless::TextureAndSamplerDescriptors";

struct VulkanBindlessArray::LegacyDescriptorSets {
    VkDevice              device;
    VkDescriptorPool      pool = VK_NULL_HANDLE;
    VkDescriptorSet       sets[3]{};
    VkDescriptorSetLayout layouts[3]{};
    explicit LegacyDescriptorSets(VkDevice native_device) : device(native_device) {}
    ~LegacyDescriptorSets() {
        if (pool)
            vkDestroyDescriptorPool(device, pool, nullptr);
        for (auto layout : layouts)
            if (layout)
                vkDestroyDescriptorSetLayout(device, layout, nullptr);
    }
};

VulkanBindlessArray::VulkanBindlessArray(VulkanDevice* _device, uint32 _max_size) :
    BindlessArray(),
    texture_offset_in_buffer(GetBindlessTextureDescriptorOffset(*_device)),
    bindings(_max_size),
    device(_device),
    descriptor_heap(_device->GetGlobalDescriptorHeap()),
    texture_slot_offset(1),
    buffer_slot_offset(1),
    slot_offset(1),
    array_slot_generations(_max_size, 0),
    texture_slot_generations(_max_size, 0),
    buffer_slot_generations(_max_size, 0),
    array_slot_claim_tokens(_max_size, 0),
    texture_slot_claim_tokens(_max_size, 0),
    buffer_slot_claim_tokens(_max_size, 0),
    texture_view_infos(_max_size) {
    if (!_max_size || _max_size > RenderDevice::k_default_bindless_array_size)
        throw std::invalid_argument("Bindless array exceeds the shader table capacity");
    CreateLegacySets(_max_size);
    const auto create_buffer = [&](std::string_view name, uint64 bytes, VkBufferUsageFlags usage) -> VulkanBufferRef {
        return MoerNew(VulkanBuffer)(
            name,
            BufferInfo(bytes, 1, EBufferUsageFlags::UNORDERED_ACCESS),
            *device,
            VulkanBufferAllocationInfo{
                .vk_usage =
                    usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            }
        );
    };
    index_buffer = create_buffer(
        s_bindless_index_buffer_name, uint64(_max_size) * sizeof(uint32), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
    );
    if (_device->GetDescriptorMode() == VulkanDescriptorMode::Sets)
        return;
    const uint32 buffer_size = descriptor_heap.GetDescriptorSize(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    const uint32 image_size  = descriptor_heap.GetDescriptorSize(VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
    if (_device->GetDescriptorMode() == VulkanDescriptorMode::Heap) {
        heap_lease = descriptor_heap.CreateDescriptorBufferLease();
        try {
            const uint64 buffer_bytes =
                Moer::AlignUp(uint64(_max_size) * buffer_size, descriptor_heap.GetStorageAlignment());
            const uint64 image_bytes =
                Moer::AlignUp(uint64(_max_size) * image_size, descriptor_heap.GetStorageAlignment());
            auto offset = descriptor_heap.ReserveDescriptorRange(heap_lease, buffer_bytes + image_bytes);
            if (!offset)
                throw std::runtime_error("Persistent bindless heap allocation exhausted");
            buffer_descriptors_byte_offset = *offset;
            texture_offset_in_buffer       = *offset + buffer_bytes;
            heap_buffer                    = descriptor_heap.GetResourceHeapBuffer();
        } catch (...) {
            descriptor_heap.RecycleDescriptorBufferLease(std::move(heap_lease));
            throw;
        }
        return;
    }
    // Query both layouts: implementations may add padding before binding 0.
    auto table_size = [&](VkDescriptorType type, uint32 count, uint64& binding_offset) {
        VkDescriptorSetLayoutBinding   binding{0, type, count, VK_SHADER_STAGE_ALL};
        const VkDescriptorBindingFlags flags = VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT |
                                               VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
                                               VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;
        VkDescriptorSetLayoutBindingFlagsCreateInfo binding_flags{
            VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO
        };
        binding_flags.bindingCount  = 1;
        binding_flags.pBindingFlags = &flags;
        VkDescriptorSetLayoutCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        info.flags        = VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;
        info.pNext        = &binding_flags;
        info.bindingCount = 1;
        info.pBindings    = &binding;
        VkDescriptorSetLayout layout;
        VK_CHECK_RESULT(vkCreateDescriptorSetLayout(_device->GetDevice(), &info, nullptr, &layout));
        auto   release = OnScopeExit([&] {
            vkDestroyDescriptorSetLayout(_device->GetDevice(), layout, nullptr);
        });
        uint64 size    = 0;
        vkGetDescriptorSetLayoutSizeEXT(_device->GetDevice(), layout, &size);
        vkGetDescriptorSetLayoutBindingOffsetEXT(_device->GetDevice(), layout, 0, &binding_offset);
        return size;
    };
    const uint32 table_capacity = RenderDevice::k_default_bindless_array_size;
    const uint64 buffer_bytes =
        table_size(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, table_capacity, buffer_descriptors_byte_offset);
    uint64       image_binding_offset = 0;
    const uint64 image_bytes =
        table_size(VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, table_capacity, image_binding_offset);
    const uint64 image_set_offset = GetBindlessTextureDescriptorOffset(*_device);
    texture_offset_in_buffer      = image_set_offset + image_binding_offset;
    buffer_descriptors          = create_buffer(
        s_bindless_buffer_descriptors_name,
        buffer_bytes,
        VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
    );
    texture_sampler_descriptors = create_buffer(
        s_bindless_texture_descriptors_name,
        image_set_offset + image_bytes,
        VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT |
            VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
    );
    const uint32 sampler_stride = descriptor_heap.GetDescriptorSize(VK_DESCRIPTOR_TYPE_SAMPLER);
    Array<byte> sampler_data(VulkanDevice::bindless_sampler_count * sampler_stride);
    for (uint32 i = 0; i < VulkanDevice::bindless_sampler_count; ++i)
        descriptor_heap.CopyDescriptorToMemory(
            {VK_DESCRIPTOR_TYPE_SAMPLER, i},
            std::span(sampler_data).subspan(i * sampler_stride, sampler_stride)
        );
    CommandList cmd;
    cmd.SetResourceStateOwnership(ERHIResourceStateOwnership::Compiled);
    const auto sampler_view =
        texture_sampler_descriptors->GetView(descriptor_heap.GetBindlessSamplerBindingOffset(), sampler_data.size());
    cmd.CopyFrom(std::span(sampler_data), sampler_view);
    // This is backend-owned descriptor storage. Publish the upload directly
    // to descriptor fetch; app resource dependencies remain the graph's job.
    cmd.Barriers({BarrierCreateInfo::Transition(
        sampler_view,
        BarrierState::Buffer(ERHIPipelineStageFlags::PS_TRANSFER, ERHIAccessFlags::TRANSFER_WRITE),
        BarrierState::Buffer(ERHIPipelineStageFlags::PS_ALL_COMMANDS, ERHIAccessFlags::MEMORY_READ)
    )});
    RHIExecutor::Get().Submit(EQueueType::Graphics, cmd.Submit(), ERHIExecSubmitFlags::FlushGPU);
    RHIExecutor::Get().Sync(ERHISyncDepth::RHI);
}

void VulkanBindlessArray::CreateLegacySets(uint32 max_size) {
    legacy_sets                    = std::make_unique<LegacyDescriptorSets>(device->GetDevice());
    const VkDescriptorType types[] = {
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLER
    };
    const uint32         counts[] = {max_size, max_size, VulkanDevice::bindless_sampler_count};
    auto&                layouts  = legacy_sets->layouts;
    VkDescriptorPoolSize sizes[3]{};
    for (uint32 i = 0; i < 3; ++i) {
        VkDescriptorSetLayoutBinding binding{
            0, types[i], i == 2 ? counts[i] : RenderDevice::k_default_bindless_array_size, VK_SHADER_STAGE_ALL
        };
        const VkDescriptorBindingFlags flags = VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT |
                                               VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
                                               VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT |
                                               VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
        VkDescriptorSetLayoutBindingFlagsCreateInfo binding_flags{
            VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO
        };
        binding_flags.bindingCount  = 1;
        binding_flags.pBindingFlags = &flags;
        VkDescriptorSetLayoutCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        info.flags        = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
        info.pNext        = &binding_flags;
        info.bindingCount = 1;
        info.pBindings    = &binding;
        VK_CHECK_RESULT(vkCreateDescriptorSetLayout(device->GetDevice(), &info, nullptr, &layouts[i]));
        sizes[i] = {types[i], counts[i]};
    }
    VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool.flags         = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
    pool.maxSets       = 3;
    pool.poolSizeCount = 3;
    pool.pPoolSizes    = sizes;
    VK_CHECK_RESULT(vkCreateDescriptorPool(device->GetDevice(), &pool, nullptr, &legacy_sets->pool));
    VkDescriptorSetVariableDescriptorCountAllocateInfo variable{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO
    };
    variable.descriptorSetCount = 3;
    variable.pDescriptorCounts  = counts;
    VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocate.pNext              = &variable;
    allocate.descriptorPool     = legacy_sets->pool;
    allocate.descriptorSetCount = 3;
    allocate.pSetLayouts        = layouts;
    VK_CHECK_RESULT(vkAllocateDescriptorSets(device->GetDevice(), &allocate, legacy_sets->sets));
    Array<VkDescriptorImageInfo> samplers(counts[2]);
    for (uint32 i = 0; i < counts[2]; ++i)
        samplers[i].sampler = device->GetImmutableSamplers()[i < device->ImmutableSamplerCount() ? i : 0];
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet          = legacy_sets->sets[2];
    write.descriptorCount = counts[2];
    write.descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLER;
    write.pImageInfo      = samplers.data();
    vkUpdateDescriptorSets(device->GetDevice(), 1, &write, 0, nullptr);
}

VkDescriptorSet VulkanBindlessArray::GetLegacySet(VkDescriptorType type) const {
    return legacy_sets->sets
        [type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ? 0 :
         type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE  ? 1 :
                                                     2];
}

VkAccessFlags2 VulkanBindlessArray::GetDescriptorReadAccess() const {
    return device->GetDescriptorMode() == VulkanDescriptorMode::Heap ?
               VK_ACCESS_2_RESOURCE_HEAP_READ_BIT_EXT :
               VK_ACCESS_2_DESCRIPTOR_BUFFER_READ_BIT_EXT;
}

static uint32 SamplerToIndex(const Sampler& samp) {
    uint32 idx = uint32(samp.filter) + uint32(samp.address_mode) * uint32(SF_Num) +
                 uint32(samp.compare_function) * uint32(SAM_Num) * uint32(SF_Num);
    return idx;
}

static bool RangeOverlap(uint32 a_start, uint32 _a_count, uint32 b_start, uint32 _b_count) {
    uint32 a_count = _a_count == 0 ? 1u : _a_count;
    uint32 b_count = _b_count == 0 ? 1u : _b_count;
    uint32 a_end   = a_start + a_count;
    uint32 b_end   = b_start + b_count;
    return a_start < b_end && b_start < a_end;
}

void VulkanBindlessArray::TrackResource(RHIResource* _resource) {
    const uint64 _handle = uint64(_resource);
    if (_handle == 0) {
        throw std::runtime_error("cannot track a null bindless resource");
    }
    auto [resource, inserted] = resource_allocation_counts.try_emplace(_handle);
    if (inserted) {
        resource->second.resource = CountableRef<RHIResource>(_resource);
    }
    if (resource->second.count == std::numeric_limits<uint32>::max()) {
        throw std::runtime_error("bindless resource reference count overflow");
    }
    ++resource->second.count;
}

void VulkanBindlessArray::UntrackResource(uint64 handle) {
    const auto resource = resource_allocation_counts.find(handle);
    if (resource == resource_allocation_counts.end() || resource->second.count == 0) {
        throw std::runtime_error("cannot untrack an unknown bindless resource");
    }
    if (resource->second.count == 1) {
        resource_allocation_counts.erase(resource);
    } else {
        --resource->second.count;
    }
}

void VulkanBindlessArray::TrackTextureView(uint32 array_idx, const TextureView& view) {
    if (array_idx >= texture_view_infos.size()) {
        throw std::runtime_error("bindless texture view slot is outside capacity");
    }
    UntrackTextureView(array_idx);
    auto*  vk_texture  = ResourceCast(view.texture);
    uint64 texture_ptr = uint64(vk_texture);
    if (texture_ptr == 0) {
        return;
    }
    ValidateSubresourceRange(
        view.texture, view.mip_level, view.num_mips, view.array_layer, view.num_array
    );
    TextureSubresourceKeyT<VulkanTexture> key{
        vk_texture, view.mip_level, view.num_mips, view.array_layer, view.num_array
    };
    texture_view_infos[array_idx] = key;
    uint32& ref_count              = texture_view_ref_counts[texture_ptr][key];
    if (ref_count == std::numeric_limits<uint32>::max()) {
        throw std::runtime_error("bindless texture view reference count overflow");
    }
    ++ref_count;
}

void VulkanBindlessArray::UntrackTextureView(uint32 array_idx) {
    if (array_idx >= texture_view_infos.size()) {
        return;
    }
    const auto key = texture_view_infos[array_idx];
    if (key.texture == nullptr) {
        return;
    }
    uint64     texture_ptr = uint64(key.texture);
    const auto texture     = texture_view_ref_counts.find(texture_ptr);
    if (texture == texture_view_ref_counts.end()) {
        throw std::runtime_error("cannot untrack an unknown bindless texture");
    }
    const auto view = texture->second.find(key);
    if (view == texture->second.end() || view->second == 0) {
        throw std::runtime_error("cannot untrack an unknown bindless texture view");
    }
    if (view->second == 1) {
        texture->second.erase(view);
        if (texture->second.empty()) {
            texture_view_ref_counts.erase(texture);
        }
    } else {
        --view->second;
    }
    texture_view_infos[array_idx] = {};
}

std::array<uint32, 3> VulkanBindlessArray::SnapshotPendingUpdates() {
    std::array<uint32, 3> counts{};
    auto& [array_count, texture_count, buffer_count] = counts;
    uint64 command_token = 0;
    if (!update_cmds.empty()) {
        if (next_update_command_token == std::numeric_limits<uint64>::max()) {
            throw std::runtime_error("bindless update command token exhausted");
        }
        command_token = ++next_update_command_token;
    }
    for (UpdateCmd& update : update_cmds) {
        std::visit([&](auto& command) {
            using T = std::decay_t<decltype(command)>;
            if constexpr (std::is_same_v<T, TextureUpdateInfo> || std::is_same_v<T, BufferUpdateInfo>) {
                command.command_token = command_token;
                if (command.free) {
                    auto& binding = bindings[command.array_idx];
                    if constexpr (std::is_same_v<T, TextureUpdateInfo>) {
                        assert(binding.IsTexture() && "Invalid texture binding");
                        assert(command.texture.Get() == binding.resource && "Bindless texture release lost resource ownership");
                    } else {
                        assert(binding.IsBuffer() && "Invalid buffer binding");
                        assert(command.buffer.Get() == binding.resource && "Bindless buffer release lost resource ownership");
                    }
                    binding = {};
                    return;
                }
                ++array_count;
                if constexpr (std::is_same_v<T, TextureUpdateInfo>) {
                    ++texture_count;
                } else {
                    ++buffer_count;
                }
            }
        }, update);
    }
    return counts;
}

uint32 VulkanBindlessArray::WriteDescriptorUpdate(
    const TextureUpdateInfo& update, std::span<byte> descriptor_data
) {
    bindings[update.array_idx] = BindingRecord{
        .resource        = update.texture.Get(),
        .descriptor_slot = update.slot,
        .type            = EResourceType::Texture,
    };
    VulkanTexture* vk_texture = ResourceCast(update.texture.Get());
    TextureView    view(vk_texture, update.format, update.mip_level, update.num_mips);
    if (update.array_count > 0) {
        view = view.Slice(update.array_layer, update.array_count);
    }

    VkDescriptorImageInfo native_image{};
    native_image.imageView = vk_texture->GetView(
        view.mip_level,
        view.num_mips,
        view.array_layer,
        view.num_array ? view.num_array : 1
    );
    native_image.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkWriteDescriptorSet native_write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    native_write.dstSet          = GetLegacySet(VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
    native_write.dstArrayElement = update.slot;
    native_write.descriptorCount = 1;
    native_write.descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    native_write.pImageInfo      = &native_image;
    // Slots are unpublished until the GPU index-table update; retirement
    // prevents overwriting descriptors still reachable by earlier draws.
    vkUpdateDescriptorSets(device->GetDevice(), 1, &native_write, 0, nullptr);
    if (device->GetDescriptorMode() != VulkanDescriptorMode::Sets) {
        const auto descriptor =
            descriptor_heap.GetOrCreateImageDescriptor(&view, native_image.imageLayout);
        descriptor_heap.CopyDescriptorToMemory(
            descriptor,
            descriptor_data
        );
    }
    return (device->GetSamplerIndex(update.sampler) & 0xff) | (update.slot & 0xffffff) << 8;
}

uint32 VulkanBindlessArray::WriteDescriptorUpdate(
    const BufferUpdateInfo& update, std::span<byte> descriptor_data
) {
    bindings[update.array_idx] = BindingRecord{
        .resource        = update.buffer.Get(),
        .descriptor_slot = update.slot,
        .type            = EResourceType::Buffer,
    };
    VulkanBuffer*    vk_buffer = ResourceCast(update.buffer.Get());
    VkDescriptorType type      = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    if (update.format != PF_UNDEFINED) {
        LOG_WARNING(
            "Bindless buffer with format is not supported yet, current buffer: {}",
            update.buffer->GetName()
        );
    }
    VkDescriptorBufferInfo native_buffer{
        vk_buffer->GetHandle(), 0, vk_buffer->GetByteSize()
    };
    VkWriteDescriptorSet native_write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    native_write.dstSet          = GetLegacySet(type);
    native_write.dstArrayElement = update.slot;
    native_write.descriptorCount = 1;
    native_write.descriptorType  = type;
    native_write.pBufferInfo     = &native_buffer;
    vkUpdateDescriptorSets(device->GetDevice(), 1, &native_write, 0, nullptr);
    if (device->GetDescriptorMode() != VulkanDescriptorMode::Sets) {
        const auto descriptor =
            descriptor_heap.GetOrCreateBufferDescriptor(vk_buffer->GetView(update.format), type);
        descriptor_heap.CopyDescriptorToMemory(
            descriptor,
            descriptor_data
        );
    }
    return update.slot;
}

UniquePtr<Command> VulkanBindlessArray::CreateUpdateCommand() {
    std::unique_lock lock(slot_mutex);
    const uint64 texture_stride = descriptor_heap.GetDescriptorSize(VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
    const uint64 buffer_stride = descriptor_heap.GetDescriptorSize(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    const auto [array_count, texture_count, buffer_count] = SnapshotPendingUpdates();

    Array<std::pair<uint32, uint32>> array_indices(array_count);
    Array<std::pair<uint32, uint32>> texture_indices(texture_count);
    Array<std::pair<uint32, uint32>> buffer_indices(buffer_count);
    Array<byte> array_data(array_count * sizeof(uint32));
    Array<byte> texture_data(texture_count * texture_stride);
    Array<byte> buffer_data(buffer_count * buffer_stride);
    uint32 array_index = 0, texture_index = 0, buffer_index = 0;

    // Index entries remain relative to their descriptor binding's byte offset.
    for (const UpdateCmd& update : update_cmds) {
        std::visit([&](const auto& command) {
            if constexpr (std::is_same_v<std::decay_t<decltype(command)>, TextureUpdateInfo> || std::is_same_v<std::decay_t<decltype(command)>, BufferUpdateInfo>) {
                if (command.free) {
                    return;
                }
                constexpr bool texture = std::is_same_v<std::decay_t<decltype(command)>, TextureUpdateInfo>;
                auto& data = texture ? texture_data : buffer_data;
                auto& indices = texture ? texture_indices : buffer_indices;
                auto& index = texture ? texture_index : buffer_index;
                const uint64 stride = texture ? texture_stride : buffer_stride;
                const uint32 handle = WriteDescriptorUpdate(command, std::span<byte>(data).subspan(index * stride, stride));
                std::memcpy(array_data.data() + array_index * sizeof(uint32), &handle, sizeof(handle));
                array_indices[array_index] = {array_index, command.array_idx};
                indices[index] = {index, command.slot};
                ++array_index;
                ++index;
            }
        }, update);
    }
    if (device->GetDescriptorMode() == VulkanDescriptorMode::Sets) {
        texture_indices.clear();
        texture_data.clear();
        buffer_indices.clear();
        buffer_data.clear();
    }
    pending_slot_to_update_index.clear();
    auto command = MakeUnique<UpdateBindlessArrayCmd>(
        this, std::move(update_cmds), std::move(array_data), std::move(array_indices),
        std::move(buffer_data), std::move(buffer_indices), std::move(texture_data), std::move(texture_indices)
    );
    update_cmds.clear();
    return command;
}

uint32 VulkanBindlessArray::AllocateTexture(const TextureView& texture, Sampler sampler) {
    std::unique_lock<std::mutex> lk(slot_mutex);
    const uint32                 capacity              = static_cast<uint32>(bindings.size());
    const uint32                 reused_array_slot     = PopFreeSlot(free_slots);
    const uint32                 reused_texture_slot   = PopFreeSlot(free_texture_slots);
    auto                         rollback_reused_slots = [&] {
        if (reused_array_slot != 0 && reused_array_slot < capacity) {
            free_slots.push_back(reused_array_slot);
        }
        if (reused_texture_slot != 0 && reused_texture_slot < capacity) {
            free_texture_slots.push_back(reused_texture_slot);
        }
    };
    if ((reused_array_slot != 0 && reused_array_slot >= capacity) ||
        (reused_texture_slot != 0 && reused_texture_slot >= capacity)) {
        rollback_reused_slots();
        throw std::runtime_error("bindless texture free-list slot is outside capacity");
    }
    if ((reused_array_slot == 0 && slot_offset >= capacity) ||
        (reused_texture_slot == 0 && texture_slot_offset >= capacity)) {
        rollback_reused_slots();
        throw std::runtime_error("bindless texture capacity exhausted");
    }

    const uint32 slot_idx     = reused_array_slot == 0 ? slot_offset++ : reused_array_slot;
    const uint32 texture_slot = reused_texture_slot == 0 ? texture_slot_offset++ : reused_texture_slot;
    if (array_slot_generations[slot_idx] == std::numeric_limits<uint64>::max() ||
        texture_slot_generations[texture_slot] == std::numeric_limits<uint64>::max()) {
        free_slots.push_back(slot_idx);
        free_texture_slots.push_back(texture_slot);
        throw std::runtime_error("bindless texture slot generation exhausted");
    }
    const uint64 array_generation           = ++array_slot_generations[slot_idx];
    const uint64 texture_generation         = ++texture_slot_generations[texture_slot];
    array_slot_claim_tokens[slot_idx]       = 0;
    texture_slot_claim_tokens[texture_slot] = 0;

    update_cmds.emplace_back(
        TextureUpdateInfo{
            texture.texture,
            sampler,
            texture.format,
            slot_idx,
            texture_slot,
            texture.mip_level,
            texture.num_mips,
            texture.array_layer,
            texture.num_array,
            array_generation,
            texture_generation,
            0,
            false
        }
    );
    pending_slot_to_update_index[slot_idx] = update_cmds.size() - 1;
    // textures_allocated.emplace_back(_texture.texture, _sampler, _texture.format, slot_idx, texture_slot, _texture.mip_level, _texture.num_mips);
    TrackResource(texture.texture);
    TrackTextureView(slot_idx, texture);
    return slot_idx;
}

uint32 VulkanBindlessArray::AllocateBuffer(BufferView buffer) {
    std::unique_lock<std::mutex> lk(slot_mutex);
    const uint32                 capacity              = static_cast<uint32>(bindings.size());
    const uint32                 reused_array_slot     = PopFreeSlot(free_slots);
    const uint32                 reused_buffer_slot    = PopFreeSlot(free_buffer_slots);
    auto                         rollback_reused_slots = [&] {
        if (reused_array_slot != 0 && reused_array_slot < capacity) {
            free_slots.push_back(reused_array_slot);
        }
        if (reused_buffer_slot != 0 && reused_buffer_slot < capacity) {
            free_buffer_slots.push_back(reused_buffer_slot);
        }
    };
    if ((reused_array_slot != 0 && reused_array_slot >= capacity) ||
        (reused_buffer_slot != 0 && reused_buffer_slot >= capacity)) {
        rollback_reused_slots();
        throw std::runtime_error("bindless buffer free-list slot is outside capacity");
    }
    if ((reused_array_slot == 0 && slot_offset >= capacity) ||
        (reused_buffer_slot == 0 && buffer_slot_offset >= capacity)) {
        rollback_reused_slots();
        throw std::runtime_error("bindless buffer capacity exhausted");
    }

    const uint32 slot_idx    = reused_array_slot == 0 ? slot_offset++ : reused_array_slot;
    const uint32 buffer_slot = reused_buffer_slot == 0 ? buffer_slot_offset++ : reused_buffer_slot;
    if (array_slot_generations[slot_idx] == std::numeric_limits<uint64>::max() ||
        buffer_slot_generations[buffer_slot] == std::numeric_limits<uint64>::max()) {
        free_slots.push_back(slot_idx);
        free_buffer_slots.push_back(buffer_slot);
        throw std::runtime_error("bindless buffer slot generation exhausted");
    }
    const uint64 array_generation         = ++array_slot_generations[slot_idx];
    const uint64 buffer_generation        = ++buffer_slot_generations[buffer_slot];
    array_slot_claim_tokens[slot_idx]     = 0;
    buffer_slot_claim_tokens[buffer_slot] = 0;
    update_cmds.emplace_back(
        BufferUpdateInfo{
            buffer.buffer,
            slot_idx,
            buffer_slot,
            buffer.format,
            array_generation,
            buffer_generation,
            0,
            false
        }
    );
    pending_slot_to_update_index[slot_idx] = update_cmds.size() - 1;
    // buffers_allocated.emplace_back(_buffer.buffer, slot_idx, buffer_slot);
    TrackResource(buffer.buffer);
    return slot_idx;
}
static const Sampler s_spl = {ESamplerFilter::SF_LINEAR, SAM_CLAMP_TO_BORDER};
void VulkanBindlessArray::UnbindTexture(uint32 array_idx) {
    UnbindSlot(array_idx);
}

void VulkanBindlessArray::UnbindBuffer(uint32 array_idx) {
    UnbindSlot(array_idx);
}

void VulkanBindlessArray::UnbindSlot(uint32 array_idx) {
    std::unique_lock lock(slot_mutex);
    // An uncaptured update can be cancelled immediately. Captured updates keep
    // their generation/token claims until the existing Completion path retires them.
    if (auto iter = pending_slot_to_update_index.find(array_idx); iter != pending_slot_to_update_index.end()) {
        std::visit([&](const auto& command) {
            using Update = std::decay_t<decltype(command)>;
            if constexpr (!std::is_same_v<Update, InvalidUpdateInfo>) {
                constexpr bool texture = std::is_same_v<Update, TextureUpdateInfo>;
                const std::string_view kind = texture ? "texture" : "buffer";
                if (command.free) {
                    LOG_WARNING("Bindless {} release is already pending, array index: {}", kind, array_idx);
                    return;
                }
                auto& generations = texture ? texture_slot_generations : buffer_slot_generations;
                auto& claims = texture ? texture_slot_claim_tokens : buffer_slot_claim_tokens;
                auto& free_descriptors = texture ? free_texture_slots : free_buffer_slots;
                if (array_slot_generations[command.array_idx] != command.array_generation ||
                    generations[command.slot] != command.slot_generation ||
                    array_slot_claim_tokens[command.array_idx] != 0 || claims[command.slot] != 0) {
                    throw std::runtime_error("pending bindless cancellation lost slot ownership");
                }
                if (array_slot_generations[command.array_idx] == std::numeric_limits<uint64>::max() ||
                    generations[command.slot] == std::numeric_limits<uint64>::max()) {
                    throw std::runtime_error("pending bindless cancellation generation exhausted");
                }
                ++array_slot_generations[command.array_idx];
                ++generations[command.slot];
                const uint64 resource = [&] {
                    if constexpr (texture) {
                        return uint64(command.texture.Get());
                    } else {
                        return uint64(command.buffer.Get());
                    }
                }();
                UntrackResource(resource);
                if constexpr (texture) {
                    UntrackTextureView(array_idx);
                }
                free_slots.push_back(command.array_idx);
                free_descriptors.push_back(command.slot);
                update_cmds[iter->second] = InvalidUpdateInfo{array_idx};
                LOG_DEBUG("Cancelled a pending bindless {} allocation before submission, array index: {}", kind, array_idx);
            }
        }, update_cmds[iter->second]);
        return;
    }

    if (array_idx >= bindings.size()) {
        LOG_WARNING("You are releasing an out-of-range bindless resource, array index: {}", array_idx);
        return;
    }
    const auto& binding = bindings[array_idx];
    if (binding.resource == nullptr) {
        LOG_WARNING("You are releasing an empty bindless resource slot, array index: {}", array_idx);
        return;
    }
    if (binding.IsTexture()) {
        update_cmds.emplace_back(
            TextureUpdateInfo{
                TextureRef(static_cast<Texture*>(binding.resource)),
                s_spl,
                PF_UNDEFINED,
                array_idx,
                binding.descriptor_slot,
                0,
                0,
                0,
                0,
                array_slot_generations[array_idx],
                texture_slot_generations[binding.descriptor_slot],
                0,
                true
            }
        );
    } else if (binding.IsBuffer()) {
        update_cmds.emplace_back(
            BufferUpdateInfo{
                BufferRef(static_cast<Buffer*>(binding.resource)),
                array_idx,
                binding.descriptor_slot,
                PF_UNDEFINED,
                array_slot_generations[array_idx],
                buffer_slot_generations[binding.descriptor_slot],
                0,
                true
            }
        );
    } else {
        LOG_WARNING("You are releasing an empty bindless resource slot, array index: {}", array_idx);
        return;
    }
    pending_slot_to_update_index[array_idx] = update_cmds.size() - 1;
}


VulkanBindlessArray::~VulkanBindlessArray() {
    if (heap_lease)
        descriptor_heap.RecycleDescriptorBufferLease(std::move(heap_lease));
}

} // namespace Moer::Render
