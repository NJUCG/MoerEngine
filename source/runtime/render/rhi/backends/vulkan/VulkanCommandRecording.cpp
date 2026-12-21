#include "VulkanCommandVisitor.h"
#include "VulkanDynamicRendering.h"
#include "profile/ProfileScope.h"

#include <algorithm>
#include <chrono>
#include <mutex>
#include <utility>

namespace Moer::Render {

// Validate before native recording or consuming command payloads. Build/update
// commands retain their backend-private protocols; application dependencies
// must already be compiled into the submission.
static bool SupportsCommandRange(
    std::span<const UniquePtr<Command>> commands, size_t argument_count, EQueueType queue
) {
    for (const auto& command : commands) {
        if (!command || !command->CachedArgumentReferencesAreValid(argument_count)) {
            return false;
        }
        switch (command->Type()) {
            case Command::EType::UploadBuffer:
            case Command::EType::UploadTexture:
            case Command::EType::BufferToBuffer:
            case Command::EType::BufferToTexture:
            case Command::EType::TextureToBuffer:
            case Command::EType::TextureToTexture:
            case Command::EType::CopyBackBuffer:
            case Command::EType::CopyBackTexture:
            case Command::EType::ShaderDispatch:
            case Command::EType::SetDrawState:
            case Command::EType::MultiDraw:
            case Command::EType::ClearResource:
            case Command::EType::Query:
            case Command::EType::Scope:
            case Command::EType::ResourceAccessScope:
                break;
            case Command::EType::BuildAccel:
            case Command::EType::BuildTLAS:
                // The update command and its private storage currently belong
                // to Graphics. A copy queue cannot execute the shuffle shader.
                if (queue != EQueueType::Graphics) {
                    return false;
                }
                break;
            case Command::EType::Custom: {
                if (static_cast<const CustomCmd&>(*command).CustomId() != CustomCmd::CustomCmdId::CUSTOM_DISPATCH) {
                    return false;
                }
                const auto* custom = dynamic_cast<const VulkanCustomDispatchCmd*>(command.get());
                if (!custom || custom->GetQueueType() != queue || !custom->PreservesCompiledResourceStates()) {
                    return false;
                }
                break;
            }
            case Command::EType::Barrier:
                if (!static_cast<const BarrierCmd&>(*command).HasExplicitBarriers()) {
                    return false;
                }
                break;
            default:
                return false;
        }
    }
    return true;
}

bool VulkanCommandRecorder::SupportsCompiledCommands(const CmdSubmit& submit, EQueueType queue) {
    return SupportsCommandRange(submit.cmds, submit.cached_args.size(), queue);
}

// Backend-private allocation and explicit barrier preparation. Each staging
// slice is exclusively owned until completion; no application state is inferred.
struct VulkanCommandPreparation {
    VulkanDevice&                   device;
    VulkanTemporaryBufferAllocator& temporary_buffer_allocator;
    EQueueType                      current_queue;
    VulkanBarrierRecorder           barriers;

    void UploadDependency(const BufferView& view) {
        barriers.Append(
            ResourceCast(view.GetBuffer()),
            view.GetByteOffset(),
            view.GetByteSize(),
            EBarrierQueueTransferPhase::None,
            VK_QUEUE_FAMILY_IGNORED,
            VK_QUEUE_FAMILY_IGNORED,
            VK_PIPELINE_STAGE_2_HOST_BIT,
            VK_ACCESS_2_HOST_WRITE_BIT,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT
        );
    }

    void Visit(const UploadBufferCmd* cmd) {
        auto data_span  = cmd->Data();
        auto tmp_buffer = temporary_buffer_allocator.AllocateUploadBuffer(cmd->ByteSize(), 16);
        device.CopyData(tmp_buffer, data_span.data(), data_span.size_bytes());
        cmd->staging_buffer = tmp_buffer;

        UploadDependency(cmd->staging_buffer);
    }

    void Visit(const UploadTextureCmd* cmd) {
        const auto data_span  = cmd->Data();
        auto*      vk_texture = reinterpret_cast<VulkanTexture*>(cmd->Handle());
        // The staging buffer can be larger than this upload's slice. Validate
        // the supplied data before allocating or copying into that slice.
        ValidateTextureTransferDataSize(*vk_texture, cmd->Size(), data_span.size_bytes());
        auto tmp_buffer = temporary_buffer_allocator.AllocateUploadBuffer(data_span.size_bytes(), 16);
        device.CopyData(tmp_buffer, data_span.data(), data_span.size_bytes());
        cmd->staging_buffer = tmp_buffer;

        UploadDependency(cmd->staging_buffer);
    }

    void Visit(const CopyBackBufferCmd* cmd) {
        auto tmp_buffer      = temporary_buffer_allocator.AllocateReadbackBuffer(cmd->ByteSize(), 16);
        cmd->staging_buffer = tmp_buffer;
    }

    void Visit(const CopyBackTextureCmd* cmd) {
        auto* vk_texture = reinterpret_cast<VulkanTexture*>(cmd->Handle());
        ValidateTextureTransferDataSize(*vk_texture, cmd->Size(), cmd->ByteSize());
        auto tmp_buffer      = temporary_buffer_allocator.AllocateReadbackBuffer(cmd->ByteSize(), 16);
        cmd->staging_buffer = tmp_buffer;
    }

    void Visit(const BarrierCmd* cmd) {
        if (!cmd->HasExplicitBarriers()) {
            throw std::invalid_argument("Vulkan requires fully specified barriers");
        }

        if (cmd->GetSrcQueue() != current_queue || cmd->GetDstQueue() != current_queue) {
            LOG_CRITICAL(
                "Explicit BarrierCmd queue affinity mismatch: command={} "
                "current={}",
                static_cast<uint32>(cmd->GetSrcQueue()),
                static_cast<uint32>(current_queue)
            );
            throw std::logic_error("explicit barrier recorded on the wrong queue");
        }

        const auto resolve_transfer = [&](const BarrierQueueTransfer& transfer) {
            std::pair<uint32, uint32> families{
                VK_QUEUE_FAMILY_IGNORED,
                VK_QUEUE_FAMILY_IGNORED,
            };
            if (transfer.phase == EBarrierQueueTransferPhase::None) {
                if (transfer.external) {
                    throw std::invalid_argument("Vulkan external ownership barrier requires a phase");
                }
                return families;
            }
            if (transfer.phase != EBarrierQueueTransferPhase::Release &&
                transfer.phase != EBarrierQueueTransferPhase::Acquire) {
                throw std::invalid_argument("Vulkan ownership barrier carries an unknown phase");
            }
            if (transfer.external) {
                const bool release  = transfer.phase == EBarrierQueueTransferPhase::Release;
                const auto managed  = release ? transfer.src_queue : transfer.dst_queue;
                const auto external = release ? transfer.dst_queue : transfer.src_queue;
                if (managed != current_queue || external != EQueueType::Ignore) {
                    throw std::invalid_argument("Vulkan external ownership barrier endpoint mismatch");
                }
                const auto family = device.GetQueueFamilyIndex(managed);
                if (family == VK_QUEUE_FAMILY_IGNORED) {
                    throw std::invalid_argument("Vulkan external ownership barrier has no native queue");
                }
                return release ? std::pair{family, uint32(VK_QUEUE_FAMILY_EXTERNAL)} :
                                 std::pair{uint32(VK_QUEUE_FAMILY_EXTERNAL), family};
            }
            if ((transfer.src_queue != EQueueType::Graphics && transfer.src_queue != EQueueType::Compute &&
                 transfer.src_queue != EQueueType::Copy) ||
                (transfer.dst_queue != EQueueType::Graphics && transfer.dst_queue != EQueueType::Compute &&
                 transfer.dst_queue != EQueueType::Copy) ||
                transfer.src_queue == transfer.dst_queue) {
                throw std::invalid_argument(
                    "Vulkan ownership barrier requires distinct managed "
                    "Graphics/Compute/Copy endpoints"
                );
            }
            const EQueueType expected_queue =
                transfer.phase == EBarrierQueueTransferPhase::Release ? transfer.src_queue : transfer.dst_queue;
            if (current_queue != expected_queue) {
                throw std::logic_error("Vulkan ownership barrier recorded on the wrong endpoint");
            }
            families.first  = device.GetQueueFamilyIndex(transfer.src_queue);
            families.second = device.GetQueueFamilyIndex(transfer.dst_queue);
            if (families.first == VK_QUEUE_FAMILY_IGNORED || families.second == VK_QUEUE_FAMILY_IGNORED ||
                families.first == families.second) {
                throw std::invalid_argument("Vulkan ownership barrier requires two distinct queue families");
            }
            return families;
        };

        for (const ExplicitBufferBarrier& barrier : cmd->ExplicitBuffers()) {
            if (barrier.publish_external_state && barrier.src_state == barrier.dst_state &&
                !BarrierStateWrites(barrier.src_state) && barrier.queue_transfer.phase == EBarrierQueueTransferPhase::None) {
                continue; // Accepted export evidence only; no GPU dependency is needed.
            }
            if (barrier.src_state.texture_layout != ETextureLayout::TEXTURE_LAYOUT_UNDEFINED ||
                barrier.dst_state.texture_layout != ETextureLayout::TEXTURE_LAYOUT_UNDEFINED) {
                throw std::invalid_argument("explicit buffer barrier cannot carry a texture layout");
            }
            const auto [src_family, dst_family] = resolve_transfer(barrier.queue_transfer);
            barriers.Append(
                reinterpret_cast<VulkanBuffer*>(barrier.handle),
                barrier.offset,
                barrier.byte_size,
                barrier.queue_transfer.phase,
                src_family,
                dst_family,
                VulkanEnumTranslator::METoVkPipelineStageFlags2(barrier.src_state.stage),
                VulkanEnumTranslator::METoVkAccessFlags2(barrier.src_state.access),
                VulkanEnumTranslator::METoVkPipelineStageFlags2(barrier.dst_state.stage),
                VulkanEnumTranslator::METoVkAccessFlags2(barrier.dst_state.access)
            );
        }
        for (const ExplicitTextureBarrier& barrier : cmd->ExplicitTextures()) {
            if (barrier.publish_external_state && barrier.src_state == barrier.dst_state &&
                !BarrierStateWrites(barrier.src_state) && barrier.queue_transfer.phase == EBarrierQueueTransferPhase::None) {
                continue;
            }
            const VkImageLayout src_layout = VulkanEnumTranslator::METoVKImageLayout(barrier.src_state.texture_layout);
            const VkImageLayout dst_layout = VulkanEnumTranslator::METoVKImageLayout(barrier.dst_state.texture_layout);
            if (src_layout == VK_IMAGE_LAYOUT_MAX_ENUM || dst_layout == VK_IMAGE_LAYOUT_MAX_ENUM) {
                throw std::invalid_argument("explicit texture barrier carries an unsupported layout");
            }
            const auto [src_family, dst_family] = resolve_transfer(barrier.queue_transfer);
            barriers.Append(
                reinterpret_cast<VulkanTexture*>(barrier.handle),
                VulkanEnumTranslator::METoVKImageAspectFlags(barrier.texture_aspects),
                barrier.mip_level,
                barrier.mip_count,
                barrier.array_layer,
                barrier.array_count,
                barrier.queue_transfer.phase,
                src_family,
                dst_family,
                VulkanEnumTranslator::METoVkPipelineStageFlags2(barrier.src_state.stage),
                VulkanEnumTranslator::METoVkAccessFlags2(barrier.src_state.access),
                src_layout,
                VulkanEnumTranslator::METoVkPipelineStageFlags2(barrier.dst_state.stage),
                VulkanEnumTranslator::METoVkAccessFlags2(barrier.dst_state.access),
                dst_layout
            );
        }
    }
};

void RecordCompiledCommands(
    VulkanDevice&         device,
    VulkanCommandContext& context,
    std::span<const UniquePtr<Command>> commands,
    VulkanCommandVisitor& visitor,
    EQueueType            queue,
    bool                  suppress_timestamp_queries = false
) {
    VulkanCommandPreparation preparation{device, context.GetTemporaryBufferAllocator(), queue};
    for (const auto& command : commands) {
        if (suppress_timestamp_queries && command->Type() == Command::EType::Query) {
            continue;
        }
        // Only private staging allocations and explicit barriers are prepared.
        // Shader arguments, attachments and bindless membership are not scanned.
        switch (command->Type()) {
            case Command::EType::UploadBuffer:
                preparation.Visit(static_cast<const UploadBufferCmd*>(command.get()));
                break;
            case Command::EType::UploadTexture:
                preparation.Visit(static_cast<const UploadTextureCmd*>(command.get()));
                break;
            case Command::EType::CopyBackBuffer:
                preparation.Visit(static_cast<const CopyBackBufferCmd*>(command.get()));
                break;
            case Command::EType::CopyBackTexture:
                preparation.Visit(static_cast<const CopyBackTextureCmd*>(command.get()));
                break;
            case Command::EType::Barrier:
                preparation.Visit(static_cast<const BarrierCmd*>(command.get()));
                break;
            default:
                break;
        }
        preparation.barriers.Flush(visitor.GetCommandList());
        visitor.VisitCmd(command.get());
        const BufferView readback = command->Type() == Command::EType::CopyBackBuffer ?
                                        static_cast<const CopyBackBufferCmd*>(command.get())->staging_buffer :
                                    command->Type() == Command::EType::CopyBackTexture ?
                                        static_cast<const CopyBackTextureCmd*>(command.get())->staging_buffer :
                                        BufferView{};
        if (readback.GetBuffer()) {
            preparation.barriers.Append(
                ResourceCast(readback.GetBuffer()),
                readback.GetByteOffset(),
                readback.GetByteSize(),
                EBarrierQueueTransferPhase::None,
                VK_QUEUE_FAMILY_IGNORED,
                VK_QUEUE_FAMILY_IGNORED,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_HOST_BIT,
                VK_ACCESS_2_HOST_READ_BIT
            );
            preparation.barriers.Flush(visitor.GetCommandList());
        }
    }
}

void VulkanCommandRecorder::RecordCopyCommands(
    VulkanCommandContext& context,
    VulkanCommandList&    native,
    CmdSubmit&            submit,
    bool                  suppress_timestamp_queries
) {
    VulkanCommandVisitor  visitor(device, context, native, submit.cached_args);
    VK_CHECK_RESULT(native.Begin());
    native.BeginLabel("Copy", {0.0f, 1.0f, 1.0f, 1.0f});
    RecordCompiledCommands(device, context, submit.cmds, visitor, EQueueType::Copy, suppress_timestamp_queries);
    native.EndLabel();
    VK_CHECK_RESULT(native.End());
}

namespace {

struct VulkanCommandRecordingFailure {
    std::string_view reason;
    VkResult         result;
};

struct QueryRequirements {
    uint32 timestamps{0};
    uint32 occlusions{0};
};

QueryRequirements ValidateRecordingRequest(VulkanDevice& device, std::span<const UniquePtr<Command>> commands, EQueueType queue) {
    size_t timestamps = 0;
    size_t occlusions = 0;
    for (const auto& command : commands) {
        if (!command || command->Type() != Command::EType::Query) {
            continue;
        }
        const auto& query = static_cast<const QueryCmd&>(*command);
        timestamps += query.IsTimestamp();
        occlusions += query.IsOcclusion() && query.IsBegin();
    }
    if (timestamps != 0 && device.GetTimestampValidBits(queue) == 0) {
        throw VulkanCommandRecordingFailure{
            "queue family does not support timestamp queries", VK_ERROR_FEATURE_NOT_PRESENT
        };
    }
    if (occlusions != 0 && queue != EQueueType::Graphics) {
        throw VulkanCommandRecordingFailure{
            "occlusion queries require the Graphics queue", VK_ERROR_FEATURE_NOT_PRESENT
        };
    }
    if (timestamps > std::numeric_limits<uint32>::max() || occlusions > std::numeric_limits<uint32>::max()) {
        throw VulkanCommandRecordingFailure{"query capacity exceeds uint32", VK_ERROR_OUT_OF_POOL_MEMORY};
    }

    return {static_cast<uint32>(timestamps), static_cast<uint32>(occlusions)};
}

void PrepareQueryPools(
    VulkanCommandList&       list,
    const QueryRequirements& queries,
    EQueueType               queue,
    uint64                   timeline
) {
#if MOER_VULKAN_TEST_SUPPORT
    if (queries.timestamps != 0) {
        if (const auto* override = GetVulkanScriptedQueryPreparationOverrideForTesting()) {
            VkResult result = override->callback(override->context, queue, timeline, queries.timestamps);
            // A scripted preparation failure must not masquerade as device loss.
            if (result == VK_ERROR_DEVICE_LOST) {
                result = VK_ERROR_FEATURE_NOT_PRESENT;
            }
            if (result != VK_SUCCESS) {
                throw VulkanCommandRecordingFailure{"scripted timestamp query preparation rejection", result};
            }
        }
    }
#endif
    // Reserve before Begin(): preparation failure must not follow native side effects.
    list.Queries().EnsureQueryCapacity(queries.timestamps, queries.occlusions);
}

// Ordinary commands can be recorded on a worker. A serial SDK command
// defers its entire private buffer until the graph owner seals the stream.
enum class RecordingTime { Worker, Seal, Backend };

RecordingTime SelectRecordingTime(std::span<const UniquePtr<Command>> commands, EQueueType queue) {
    RecordingTime time = RecordingTime::Worker;
    size_t access_depth = 0;
    for (const auto& cmd : commands) {
        if (!cmd) return RecordingTime::Backend;
        switch (cmd->Type()) {
            case Command::EType::Scope:
                if (static_cast<const ScopeCmd&>(*cmd).QueryTimestamp()) return RecordingTime::Backend;
                break;
            case Command::EType::ShaderDispatch:
                if (static_cast<const DispatchCmd&>(*cmd).ProfileSectionName() != "Other")
                    return RecordingTime::Backend;
                break;
            case Command::EType::Custom: {
                const auto* custom = dynamic_cast<const VulkanCustomDispatchCmd*>(cmd.get());
                if (!custom || custom->GetQueueType() != queue || !custom->PreservesCompiledResourceStates())
                    return RecordingTime::Backend;
                if (custom->TranslationClass() != ERHITranslateExecutionClass::Parallel) {
                    if (!custom->CanRecordAtSeal()) return RecordingTime::Backend;
                    time = RecordingTime::Seal;
                }
                break;
            }
            // Borrowed host pointers have no immutable ownership contract.
            case Command::EType::UploadBuffer:
                if (!static_cast<const UploadBufferCmd&>(*cmd).OwnsData()) return RecordingTime::Backend;
                break;
            case Command::EType::UploadTexture:
                if (!static_cast<const UploadTextureCmd&>(*cmd).OwnsData()) return RecordingTime::Backend;
                break;
            case Command::EType::Barrier:
                if (!static_cast<const BarrierCmd&>(*cmd).HasExplicitBarriers()) return RecordingTime::Backend;
                break;
            // Readback callbacks are private to this buffer until Completion.
            // AS commands retain their geometry and instance snapshots. Scratch
            // slices are private or synchronized by PrepareBuildBuffers.
            case Command::EType::CopyBackBuffer:
            case Command::EType::CopyBackTexture:
                break;
            case Command::EType::BuildAccel:
            case Command::EType::BuildTLAS:
            case Command::EType::SetDrawState:
            case Command::EType::MultiDraw:
                if (queue != EQueueType::Graphics) return RecordingTime::Backend;
                break;
            case Command::EType::ClearResource:
            case Command::EType::Query:
            case Command::EType::BufferToBuffer:
            case Command::EType::BufferToTexture:
            case Command::EType::TextureToBuffer:
            case Command::EType::TextureToTexture:
                break;
            case Command::EType::ResourceAccessScope:
                if (static_cast<const ResourceAccessScopeCmd&>(*cmd).begin) ++access_depth;
                else if (access_depth) --access_depth;
                else return RecordingTime::Backend;
                break;
            default: return RecordingTime::Backend;
        }
    }
    return access_depth == 0 ? time : RecordingTime::Backend;
}

} // namespace

// One writer per task. Each translated range retains the same workspace until handoff.
class VulkanTranslationWorker final : public RHITranslationWorker,
                                     public std::enable_shared_from_this<VulkanTranslationWorker> {
public:
    VulkanTranslationWorker(VulkanDevice& device, EQueueType queue) : RHITranslationWorker(queue), device(device) {}

    std::unique_ptr<RHIRecordedCommands> Translate(
        Array<UniquePtr<Command>>&        commands,
        TCachedArgArray&                  arguments,
        std::span<RHIPassRecordingSample> samples
    ) override;

    void HandOff(VulkanRecordingBatch& batch) {
        if (!workspace) throw std::logic_error("translation workspace already submitted");
        batch.contexts.emplace_back(std::move(workspace));
        sealed = true;
    }

private:
    VulkanCommandContext& Acquire() {
        if (sealed) throw std::logic_error("translation workspace already submitted");
        if (!workspace) workspace = device.GetCommandRecorder(queue).AcquireContext();
        return *workspace;
    }

    VulkanDevice& device;
    UniquePtr<VulkanCommandContext> workspace;
    bool sealed = false;
};

std::shared_ptr<RHITranslationWorker> VulkanDevice::CreateTranslationWorker(EQueueType queue) {
    if (queue != EQueueType::Graphics && queue != EQueueType::Compute) return {};
    return std::make_shared<VulkanTranslationWorker>(*this, queue);
}

// An unpublished range has no queue timeline or externally visible side effects.
// If another producer fails, regular CommandList destruction abandons this CB.
struct VulkanRecordedCommands : RHIRecordedCommands {
    explicit VulkanRecordedCommands(VulkanDevice& owner) : device(owner) {}
    ~VulkanRecordedCommands() override {
        if (lease) device.GetGlobalDescriptorHeap().RecycleDescriptorBufferLease(std::move(lease));
    }
    VulkanDevice&                          device;
    std::shared_ptr<VulkanTranslationWorker> batch;
    VulkanCommandList*                     list = nullptr;
    VulkanDescriptorBufferLease            lease;
    VulkanResourceStateValidator::Program  resource_program;
    RHITranslationWorker& Translator() const override { return *batch; }
};

// A delayed range owns just its original commands and argument indices. SDK
// ranges have a reserved list. Queue-only ranges get their list at submission.
struct VulkanDelayedRecording final : VulkanRecordedCommands {
    using VulkanRecordedCommands::VulkanRecordedCommands;
    Array<UniquePtr<Command>> commands;
    TCachedArgArray           arguments;
    VulkanCommandContext*     pending = nullptr;

    void Seal() override {
        if (!list) return;
        auto* context = std::exchange(pending, nullptr);
        if (!context) throw std::logic_error("serial recording already consumed");
        if (list->Begin() != VK_SUCCESS) throw std::runtime_error("serial command buffer begin failed");
        VulkanCommandVisitor visitor(device, *context, *list, arguments);
        RecordCompiledCommands(device, *context, commands, visitor, batch->queue);
        if (list->End() != VK_SUCCESS) throw std::runtime_error("serial command buffer end failed");
        static std::once_flag logged;
        std::call_once(logged, [] {
            LOG_INFO("[Vulkan][RecordingRanges] recorded serial commands at final seal");
        });
    }

};

std::unique_ptr<RHIRecordedCommands> VulkanTranslationWorker::Translate(
    Array<UniquePtr<Command>>&        source,
    TCachedArgArray&                  arguments,
    std::span<RHIPassRecordingSample> samples
) {
    if (device.IsFaulted()) throw std::runtime_error("device fault during range translation");
    const std::span<const UniquePtr<Command>> commands(source);
    const auto time = SelectRecordingTime(commands, queue);
    MOER_PROFILE_SCOPE("Vulkan.TranslateReadyRange");
    std::unique_ptr<VulkanRecordedCommands> result;
    VulkanDelayedRecording* delayed = nullptr;
    if (time == RecordingTime::Worker) {
        result = std::make_unique<VulkanRecordedCommands>(device);
    } else {
        if (!SupportsCommandRange(commands, arguments.size(), queue)) {
            throw std::logic_error("unsupported command in recording range");
        }
        auto range = std::make_unique<VulkanDelayedRecording>(device);
        delayed = range.get();
        result = std::move(range);
    }
    result->batch = shared_from_this();
    result->resource_program = VulkanResourceStateValidator::Compile(commands, arguments);
    if (delayed) {
        delayed->commands.swap(source);
        delayed->arguments.swap(arguments);
        if (time == RecordingTime::Backend) return result;
    }
    const auto queries = ValidateRecordingRequest(device, commands, queue);
    if (device.GetDescriptorMode() == VulkanDescriptorMode::Heap)
        result->lease = device.GetGlobalDescriptorHeap().CreateDescriptorBufferLease();
    auto descriptors = PrepareDescriptorRecordingPlan(device, commands, result->lease);
    if (!descriptors) throw std::runtime_error("descriptor range does not fit available storage");

    auto& context = Acquire();
    auto& native = context.AcquireCommandList();
    result->list = &native;
    native.Queries().EnsureQueryCapacity(queries.timestamps, queries.occlusions);
    native.SetDescriptorRecordingPlan(std::move(descriptors));
    if (delayed) {
        delayed->pending = &context;
        return result;
    }
    if (native.Begin() != VK_SUCCESS) throw std::runtime_error("early command buffer begin failed");
    VulkanCommandVisitor visitor(device, context, native, arguments);
    size_t first = 0;
    for (auto& sample : samples) {
        if (sample.command_end < first || sample.command_end > commands.size())
            throw std::logic_error("invalid per-pass recording interval");
        const auto start = std::chrono::steady_clock::now();
        RecordCompiledCommands(
            device, context, commands.subspan(first, sample.command_end - first), visitor, queue
        );
        sample.translation_us = std::chrono::duration<double, std::micro>(
            std::chrono::steady_clock::now() - start
        ).count();
        first = sample.command_end;
    }
    if (first < commands.size())
        RecordCompiledCommands(device, context, commands.subspan(first), visitor, queue);
    if (native.End() != VK_SUCCESS) throw std::runtime_error("early command buffer end failed");
    return result;
}

struct VulkanCommandRecorder::RecordingRange {
    std::span<const UniquePtr<Command>>                commands;
    QueryRequirements                                 queries{};
    std::shared_ptr<const VulkanDescriptorRecordingPlan> descriptors;
    VulkanRecordedCommands*                             prepared{nullptr};
    const TCachedArgArray* arguments{nullptr};
    VulkanCommandContext*                               context{nullptr};
};

void VulkanCommandRecorder::RecordCommands(VulkanPendingSubmission& pending) {
    assert(GetCurrentRHIThreadRole() == ERHIThreadRole::Translate);
    if (device.IsFaulted()) {
        RejectRecording(pending, {EVulkanOperationStatus::Rejected, device.GetFirstFaultResult()}, "device is faulted");
        return;
    }

    Array<RecordingRange> ranges;
    try {
        auto& submit = pending.submit;
        if (submit.recordings.empty()) {
            if (!SupportsCompiledCommands(submit, queue_type)) {
                throw VulkanCommandRecordingFailure{
                    "unsupported portable command or inferred barrier", VK_ERROR_FEATURE_NOT_PRESENT
                };
            }
            pending.resource_state_program = VulkanResourceStateValidator::Compile(submit);
            ranges.push_back({submit.cmds, ValidateRecordingRequest(device, submit.cmds, queue_type)});
        } else {
            // Queue-level timestamps are outside the already complete graph recording.
            if (!submit.cmds.empty() || !submit.cached_args.empty()) {
                throw std::logic_error("mixed native and portable submission");
            }
            ranges.reserve(submit.recordings.size() + 2);
            if (submit.BeginsProfilingFrame()) ranges.emplace_back();
            auto& program = pending.resource_state_program;
            for (auto& recording : submit.recordings) {
                auto* native = dynamic_cast<VulkanRecordedCommands*>(recording.get());
                if (!native || &native->device != &device || native->batch->queue != queue_type) {
                    throw std::logic_error("native recording targets a different device or queue");
                }
                auto& part = native->resource_program;
                if (program.empty()) program.swap(part);
                else program.insert(program.end(), std::make_move_iterator(part.begin()), std::make_move_iterator(part.end()));
                if (native->list) {
                    ranges.push_back({.prepared = native});
                } else {
                    auto& late = dynamic_cast<VulkanDelayedRecording&>(*native);
                    ranges.push_back({
                        .commands = late.commands,
                        .queries = ValidateRecordingRequest(device, late.commands, queue_type),
                        .arguments = &late.arguments
                    });
                }
            }
            if (submit.EndsProfilingFrame()) ranges.emplace_back();
        }
    } catch (const VulkanCommandRecordingFailure& failure) {
        RejectRecording(pending, {EVulkanOperationStatus::Rejected, failure.result}, failure.reason);
        return;
    } catch (const std::logic_error& error) {
        RejectRecording(pending, {EVulkanOperationStatus::Rejected, VK_ERROR_FEATURE_NOT_PRESENT}, error.what());
        return;
    } catch (const std::bad_alloc& error) {
        RejectRecording(pending, {EVulkanOperationStatus::Rejected, VK_ERROR_OUT_OF_HOST_MEMORY}, error.what());
        return;
    }

    bool descriptors_ready = true;
    try {
        VulkanDescriptorBufferLease lease;
        pending.descriptor_leases.reserve(ranges.size());
        for (auto& range : ranges) {
            if (range.prepared || range.commands.empty()) continue;
            if (!lease && device.GetDescriptorMode() == VulkanDescriptorMode::Heap) {
                lease = device.GetGlobalDescriptorHeap().CreateDescriptorBufferLease();
                pending.descriptor_leases.push_back(lease);
            }
            range.descriptors = PrepareDescriptorRecordingPlan(device, range.commands, lease);
            if (!range.descriptors) {
                descriptors_ready = false;
                break;
            }
        }
    } catch (const std::bad_alloc&) {
        RejectRecording(
            pending,
            {EVulkanOperationStatus::Rejected, VK_ERROR_OUT_OF_HOST_MEMORY},
            "descriptor reservation metadata allocation failed"
        );
        return;
    }
    if (!descriptors_ready) {
        RejectRecording(
            pending,
            device.IsFaulted() ? VulkanOperationResult{EVulkanOperationStatus::Faulted, device.GetFirstFaultResult()} :
                                 VulkanOperationResult{EVulkanOperationStatus::Rejected, VK_ERROR_OUT_OF_POOL_MEMORY},
            "descriptor batch does not fit available storage"
        );
        return;
    }

    // Only side-effect-free commands may have been recorded by RDG workers.
    try {
        PrepareRecordingBatch(pending, ranges);
    } catch (const VulkanCommandRecordingFailure& failure) {
        RejectRecording(pending, {EVulkanOperationStatus::Rejected, failure.result}, failure.reason);
        return;
    } catch (const std::exception& error) {
        const bool faulted = device.IsFaulted();
        RejectRecording(
            pending,
            {faulted ? EVulkanOperationStatus::Faulted : EVulkanOperationStatus::Rejected,
             faulted ? device.GetFirstFaultResult() : VK_ERROR_OUT_OF_POOL_MEMORY},
            error.what()
        );
        return;
    } catch (...) {
        const bool faulted = device.IsFaulted();
        RejectRecording(
            pending,
            {faulted ? EVulkanOperationStatus::Faulted : EVulkanOperationStatus::Rejected,
             faulted ? device.GetFirstFaultResult() : VK_ERROR_OUT_OF_POOL_MEMORY},
            "query pool preparation failed"
        );
        return;
    }

    const auto fail_recording = [&](std::string_view reason, VkResult result) {
        // Native recording can have CPU-side effects. Do not replay this request.
        device.TryLatchFirstFault(pending.context, result, false, false, true);
        RejectRecording(pending, {EVulkanOperationStatus::Rejected, result}, reason);
        pending.deferred_releases = TakeDeferredReleases();
    };
    double elapsed_ms = 0.0;
    try {
        elapsed_ms = RecordPreparedCommands(pending, ranges);
    } catch (const VulkanCommandRecordingFailure& failure) {
        fail_recording(failure.reason, failure.result);
        return;
    } catch (const std::exception& error) {
        fail_recording(error.what(), VK_ERROR_OUT_OF_POOL_MEMORY);
        return;
    } catch (...) {
        fail_recording("unknown-recording-exception", VK_ERROR_UNKNOWN);
        return;
    }

    pending.deferred_releases   = TakeDeferredReleases();
    pending.has_native_commands = !pending.submit.cmds.empty() || !pending.submit.recordings.empty();
    profiler->FinishRecording(pending.submit, elapsed_ms);
}

// Reserve every query pool before recording any command with CPU side effects.
// Within a wave each task owns one pool exclusively. After the join the next
// wave can take fresh buffers from those pools without resetting anything.
void VulkanCommandRecorder::PrepareRecordingBatch(
    VulkanPendingSubmission& pending, Array<RecordingRange>& ranges
) {
    auto& batch = pending.recordings;
    batch.lists.reserve(ranges.size());
    Array<VulkanTranslationWorker*> adopted;
    for (auto& range : ranges) {
        if (!range.prepared) continue;
        auto& early = *range.prepared;
        if (early.lease) pending.descriptor_leases.push_back(std::move(early.lease));
        auto* producer_batch = early.batch.get();
        if (std::find(adopted.begin(), adopted.end(), producer_batch) == adopted.end()) {
            producer_batch->HandOff(batch);
            adopted.push_back(producer_batch);
        }
    }

    for (auto& range : ranges) {
        if (range.prepared) {
            batch.lists.push_back(range.prepared->list);
            continue;
        }
        if (batch.contexts.empty()) batch.contexts.emplace_back(AcquireContext());
        range.context = batch.contexts.front().get();
        auto& list = batch.Append(*range.context);
        PrepareQueryPools(list, range.queries, queue_type, pending.timeline);
    }
}

double VulkanCommandRecorder::RecordPreparedCommands(
    VulkanPendingSubmission& pending, Array<RecordingRange>& ranges
) {
    const CmdSubmit& submit = pending.submit;
    if (submit.cmds.empty() && submit.recordings.empty()) return 0.0;
    const bool complete_profiling_frame = submit.ProfilingPhase() == ERHIProfilingPhase::Complete;
    Timer timer;
    for (size_t index = 0; index < ranges.size(); ++index) {
        const auto& range = ranges[index];
        if (range.prepared) continue;
        auto& context = *range.context;
        auto& command_list = *pending.recordings.lists[index];
        VulkanCommandVisitor visitor(
            device, context, command_list, range.arguments ? *range.arguments : submit.cached_args,
            &profiler->storage, submit.EmitsProfilingQueries()
        );
        command_list.SetDescriptorRecordingPlan(range.descriptors);
        const VkResult begin_result = command_list.Begin();
        if (begin_result != VK_SUCCESS) {
            throw VulkanCommandRecordingFailure{"command-buffer-begin-failed", begin_result};
        }
        if (index == 0 && submit.BeginsProfilingFrame()) {
            profiler->storage.CollectProfiling(command_list.GetHandle());

            {
                std::unique_lock<std::mutex> profiler_lock(profiler->mutex);
                profiler->cached_entry = profiler->storage.GetProfilerEntry();
            }
            profiler->storage.BeginProfilerSession(command_list, "Graphics Exec");

            if (complete_profiling_frame) {
                profiler->ResetSplitFrame();
                timer.Start();
            } else {
                profiler->BeginSplitFrame();
            }
        }

        const std::string_view queue_label = !submit.debug_label.empty()        ? std::string_view(submit.debug_label) :
                                             queue_type == EQueueType::Graphics ? "Graphics Exec" :
                                             queue_type == EQueueType::Compute  ? "Compute Exec" :
                                                                                  "Copy Exec";
        const float4           queue_label_color =
            !submit.debug_label.empty() ? submit.debug_label_color : float4{1.0f, 0.0f, 0.0f, 1.0f};
        command_list.BeginLabel(queue_label, queue_label_color);
        RecordCompiledCommands(device, context, range.commands, visitor, queue_type);
        if (index + 1 == ranges.size() && submit.EndsProfilingFrame()) {
            profiler->storage.EndProfilerSession(command_list, "Graphics Exec");
        }
        command_list.EndLabel();
        const VkResult end_result = command_list.End();
        if (end_result != VK_SUCCESS) {
            throw VulkanCommandRecordingFailure{"command-buffer-end-failed", end_result};
        }
    }
    for (const auto& lease : pending.descriptor_leases)
        device.GetGlobalDescriptorHeap().FlushDescriptorWrites(lease);
    const auto ready = std::count_if(ranges.begin(), ranges.end(), [](const auto& range) {
        return range.prepared != nullptr;
    });
    if (ready) {
        static std::once_flag logged;
        std::call_once(logged, [&] {
            LOG_INFO("[Vulkan][RecordingRanges] adopted {} buffers from frontend workers, buffers={} contexts={}",
                     ready, pending.recordings.lists.size(), pending.recordings.contexts.size());
        });
    }

    if (complete_profiling_frame) {
        timer.Stop();
        return timer.ElapsedMilliseconds();
    }
    return 0.0;
}

} // namespace Moer::Render
