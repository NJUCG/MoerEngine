#include "VulkanCommandVisitor.h"
#include "VulkanDynamicRendering.h"
#include "profile/ProfileScope.h"
#include "taskgraph/TaskGraph.h"

#include <chrono>
#include <latch>
#include <mutex>

namespace Moer::Render {

// Validate before native recording or consuming command payloads. Build/update
// commands retain their backend-private protocols; application dependencies
// must already be compiled into the submission.
bool VulkanCommandRecorder::SupportsCompiledCommands(const CmdSubmit& submit, EQueueType queue) {
    for (const auto& command : submit.cmds) {
        // Merged lists may have rebased cached argument indices since early recording.
        if (!command || !command->CachedArgumentReferencesAreValid(submit.cached_args.size())) {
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
                const auto& custom = static_cast<const VulkanCustomDispatchCmd&>(*command);
                if (custom.GetQueueType() != queue || !custom.PreservesCompiledResourceStates()) {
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

// Restrict speculative recording to commands that only mutate private storage.
bool CanRecordIndependently(std::span<const UniquePtr<Command>> commands, bool legacy_profiling) {
    for (const auto& cmd : commands) {
        if (!cmd) return false;
        switch (cmd->Type()) {
            case Command::EType::Scope:
                if (legacy_profiling && static_cast<const ScopeCmd&>(*cmd).QueryTimestamp()) return false;
                break;
            case Command::EType::ShaderDispatch:
                if (legacy_profiling && static_cast<const DispatchCmd&>(*cmd).ProfileSectionName() != "Other")
                    return false;
                break;
            case Command::EType::Custom: {
                const auto* custom = dynamic_cast<const VulkanCustomDispatchCmd*>(cmd.get());
                if (!custom || custom->TranslationClass() != ERHITranslateExecutionClass::Parallel ||
                    custom->GetQueueType() != EQueueType::Graphics || !custom->PreservesCompiledResourceStates())
                    return false;
                break;
            }
            // Borrowed host pointers have no immutable ownership contract.
            case Command::EType::UploadBuffer:
                if (!static_cast<const UploadBufferCmd&>(*cmd).OwnsData()) return false;
                break;
            case Command::EType::UploadTexture:
                if (!static_cast<const UploadTextureCmd&>(*cmd).OwnsData()) return false;
                break;
            case Command::EType::Barrier:
                if (!static_cast<const BarrierCmd&>(*cmd).HasExplicitBarriers()) return false;
                break;
            // Readback callbacks are private to this buffer until Completion.
            // AS commands retain their geometry and instance snapshots. Scratch
            // slices are private or synchronized by PrepareBuildBuffers.
            case Command::EType::CopyBackBuffer:
            case Command::EType::CopyBackTexture:
            case Command::EType::BuildAccel:
            case Command::EType::BuildTLAS:
            case Command::EType::SetDrawState:
            case Command::EType::MultiDraw:
            case Command::EType::ClearResource:
            case Command::EType::Query:
            case Command::EType::ResourceAccessScope:
            case Command::EType::BufferToBuffer:
            case Command::EType::BufferToTexture:
            case Command::EType::TextureToBuffer:
            case Command::EType::TextureToTexture:
                break;
            default: return false;
        }
    }
    return true;
}

template<typename Record>
void RecordIndependentRanges(size_t begin, size_t end, const Record& record) {
    if (end - begin == 1) {
        record(begin);
        return;
    }
    MOER_PROFILE_SCOPE("Vulkan.ParallelRecordRanges");
    std::latch joined(static_cast<std::ptrdiff_t>(end - begin));
    Array<std::exception_ptr> failures(end - begin);
    const auto run = [&](size_t index) noexcept {
        try {
            RHIThreadRoleScope translate(ERHIThreadRole::Translate);
            MOER_PROFILE_SCOPE("Vulkan.RecordRange");
            record(index);
        } catch (...) {
            failures[index - begin] = std::current_exception();
        }
        joined.count_down();
    };

    // The coordinator participates. A task allocation failure leaves only
    // unlaunched work to do locally, never replay a partially recorded range.
    size_t index = begin + 1;
    try {
        for (; index < end; ++index) {
            (void)LambdaTask::Dispatch([&run, index] { run(index); }, EThread::AnyThread_NormalPri);
        }
    } catch (...) {
        for (; index < end; ++index) run(index);
    }
    run(begin);
    joined.wait();
    for (const auto& failure : failures) {
        if (failure) std::rethrow_exception(failure);
    }
    static std::once_flag logged;
    std::call_once(logged, [=] {
        LOG_INFO("[Vulkan][RecordingRanges] parallel translation ranges={} ordered_submit=true", end - begin);
    });
}

} // namespace

// Producer tasks borrow one context exclusively. A returned context can append
// another buffer immediately, but the storage remains owned by this submission.
class VulkanTranslationBatch final : public RHITranslationBatch,
                                     public std::enable_shared_from_this<VulkanTranslationBatch> {
public:
    explicit VulkanTranslationBatch(VulkanDevice& device) : device(device) {}

    std::unique_ptr<RHIRecordedCommands> TryTranslate(
        std::span<const UniquePtr<Command>> commands,
        const TCachedArgArray&              arguments,
        std::span<RHIPassRecordingSample>   samples
    ) override;

    void HandOff(VulkanRecordingBatch& batch) {
        std::lock_guard lock(mutex);
        if (sealed || available.size() != contexts.size()) {
            throw std::logic_error("translation batch must be joined and submitted exactly once");
        }
        sealed = true;
        available.clear();
        if (batch.contexts.empty()) {
            batch.contexts = std::move(contexts);
        } else {
            for (auto& context : contexts) batch.contexts.emplace_back(std::move(context));
            contexts.clear();
        }
    }

private:
    VulkanCommandContext& Acquire() {
        {
            std::lock_guard lock(mutex);
            if (sealed) throw std::logic_error("translation batch already submitted");
            if (!available.empty()) {
                auto* context = available.back();
                available.pop_back();
                return *context;
            }
        }
        // Driver allocation need not hold up a worker returning its context.
        auto context = device.GetCommandRecorder(EQueueType::Graphics).AcquireContext();
        std::lock_guard lock(mutex);
        if (sealed) throw std::logic_error("translation batch already submitted");
        return *contexts.emplace_back(std::move(context));
    }

    VulkanDevice& device;
    std::mutex mutex;
    Array<UniquePtr<VulkanCommandContext>> contexts;
    Array<VulkanCommandContext*> available;
    bool sealed = false;
};

std::shared_ptr<RHITranslationBatch> VulkanDevice::CreateGraphicsTranslationBatch() {
    return std::make_shared<VulkanTranslationBatch>(*this);
}

// An unpublished range has no queue timeline or externally visible side effects.
// If another producer fails, regular CommandList destruction abandons this CB.
struct VulkanRecordedCommands final : RHIRecordedCommands {
    explicit VulkanRecordedCommands(VulkanDevice& owner) : device(owner) {}
    ~VulkanRecordedCommands() override {
        if (lease) device.GetGlobalDescriptorHeap().RecycleDescriptorBufferLease(std::move(lease));
    }
    VulkanDevice&                          device;
    std::shared_ptr<VulkanTranslationBatch> batch;
    VulkanCommandList*                     list = nullptr;
    VulkanDescriptorBufferLease            lease;
    VulkanResourceStateValidator::Program  resource_program;
    const Command*                         first_command = nullptr;
    const Command*                         last_command  = nullptr;
    size_t                                 command_count = 0;

    bool Matches(const VulkanDevice& owner, std::span<const UniquePtr<Command>> commands) const {
        // Merging moves the pointer array but preserves the sealed command objects.
        return &device == &owner && commands.size() == command_count && !commands.empty() &&
               commands.front().get() == first_command && commands.back().get() == last_command;
    }
};

std::unique_ptr<RHIRecordedCommands> VulkanTranslationBatch::TryTranslate(
    std::span<const UniquePtr<Command>> commands,
    const TCachedArgArray&              arguments,
    std::span<RHIPassRecordingSample>   samples
) {
    if (device.IsFaulted() || commands.empty() || !CanRecordIndependently(commands, true)) return {};
    MOER_PROFILE_SCOPE("Vulkan.TranslateReadyRange");
    auto result = std::make_unique<VulkanRecordedCommands>(device);
    result->resource_program = VulkanResourceStateValidator::Compile(commands, arguments);
    result->first_command    = commands.front().get();
    result->last_command     = commands.back().get();
    result->command_count    = commands.size();
    const auto queries = ValidateRecordingRequest(device, commands, EQueueType::Graphics);
    result->batch            = shared_from_this();
    if (device.GetDescriptorMode() == VulkanDescriptorMode::Heap)
        result->lease = device.GetGlobalDescriptorHeap().CreateDescriptorBufferLease();
    auto descriptors = PrepareDescriptorRecordingPlan(device, commands, result->lease);
    if (!descriptors) return {}; // Normal submission preflight handles capacity failure.

    auto& context = Acquire();
    auto& native = context.AcquireCommandList();
    result->list = &native;
    native.Queries().EnsureQueryCapacity(queries.timestamps, queries.occlusions);
    native.SetDescriptorRecordingPlan(std::move(descriptors));
    if (native.Begin() != VK_SUCCESS) throw std::runtime_error("early command buffer begin failed");
    VulkanCommandVisitor visitor(device, context, native, arguments);
    size_t first = 0;
    for (auto& sample : samples) {
        if (sample.command_end < first || sample.command_end > commands.size())
            throw std::logic_error("invalid per-pass recording interval");
        const auto start = std::chrono::steady_clock::now();
        RecordCompiledCommands(
            device, context, commands.subspan(first, sample.command_end - first), visitor, EQueueType::Graphics
        );
        sample.translation_us = std::chrono::duration<double, std::micro>(
            std::chrono::steady_clock::now() - start
        ).count();
        first = sample.command_end;
    }
    if (first < commands.size())
        RecordCompiledCommands(device, context, commands.subspan(first), visitor, EQueueType::Graphics);
    if (native.End() != VK_SUCCESS) throw std::runtime_error("early command buffer end failed");
    {
        std::lock_guard lock(mutex);
        available.push_back(&context);
    }
    return result;
}

struct VulkanCommandRecorder::RecordingRange {
    std::span<const UniquePtr<Command>>                commands;
    QueryRequirements                                 queries{};
    std::shared_ptr<const VulkanDescriptorRecordingPlan> descriptors;
    bool                                                parallel{false};
    VulkanRecordedCommands*                             prepared{nullptr};
    VulkanCommandContext*                               context{nullptr};
    size_t                                              wave_end{0};
};

void VulkanCommandRecorder::RecordCommands(VulkanPendingSubmission& pending) {
    assert(GetCurrentRHIThreadRole() == ERHIThreadRole::Translate);
    if (device.IsFaulted()) {
        RejectRecording(pending, {EVulkanOperationStatus::Rejected, device.GetFirstFaultResult()}, "device is faulted");
        return;
    }

    Array<RecordingRange> ranges;
    try {
        VulkanResourceStateValidator::Compiler resource_compiler(pending.submit.cached_args);
        const std::span<const UniquePtr<Command>> commands(pending.submit.cmds);
        // A source in a cross-queue wave can itself be running on a TaskGraph
        // worker. Never recursively dispatch and block the worker pool there.
        const bool parallel = pending.submit.async_queue_scope == 0 && !pending.submit.translation_ranges.empty() &&
                              TaskGraph::IsInitialized() && TaskGraph::GetInterface().GetWorkerThreadCount() > 1;
        const auto append = [&](size_t begin, size_t end, RHITranslationRange* range = nullptr) {
            const auto part = commands.subspan(begin, end - begin);
            if (range && range->recording) {
                auto* early = dynamic_cast<VulkanRecordedCommands*>(range->recording.get());
                if (!early || !early->Matches(device, part)) {
                    throw std::logic_error("pretranslated command buffer does not match its range");
                }
                resource_compiler.Append(part, &early->resource_program);
                // Query capacity and descriptor storage were prepared with the native buffer.
                ranges.push_back({.commands = part, .prepared = early});
                return;
            }
            resource_compiler.Append(part);
            const bool can_dispatch = parallel && range &&
                                      CanRecordIndependently(part, pending.submit.EmitsProfilingQueries());
            ranges.push_back({part, ValidateRecordingRequest(device, part, queue_type), {}, can_dispatch});
        };
        size_t cursor = 0;
        if (queue_type == EQueueType::Graphics) {
            for (auto& range : pending.submit.translation_ranges) {
                if (range.begin < cursor || range.begin >= range.end || range.end > commands.size())
                    throw std::logic_error("invalid RDG translation range");
                // Prefix, control passes and UI can surround the parallel ranges.
                if (cursor < range.begin) append(cursor, range.begin);
                append(range.begin, range.end, &range);
                cursor = range.end;
            }
        }
        if (cursor < commands.size() || ranges.empty()) append(cursor, commands.size());
        pending.resource_state_program = std::move(resource_compiler).Finish();
        // Profile in an existing serial prefix/suffix when possible. Only add a
        // control buffer if the edge is an independent business range.
        if (pending.submit.BeginsProfilingFrame() && (ranges.front().prepared || ranges.front().parallel))
            ranges.insert(ranges.begin(), RecordingRange{});
        if (pending.submit.EndsProfilingFrame() && (ranges.back().prepared || ranges.back().parallel))
            ranges.emplace_back();
        if (!SupportsCompiledCommands(pending.submit, queue_type)) {
            throw VulkanCommandRecordingFailure{
                "compiled submission contains an unsupported command or inferred barrier", VK_ERROR_FEATURE_NOT_PRESENT
            };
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
    pending.has_native_commands = !pending.submit.cmds.empty();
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
    Array<VulkanTranslationBatch*> adopted;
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

    const size_t width = TaskGraph::IsInitialized() ?
        std::max<size_t>(1, TaskGraph::GetInterface().GetWorkerThreadCount()) : 1;
    for (size_t begin = 0; begin < ranges.size();) {
        size_t end = begin + 1;
        if (ranges[begin].parallel) {
            while (end < ranges.size() && end - begin < width && ranges[end].parallel) ++end;
        }
        ranges[begin].wave_end = end;
        for (size_t i = begin; i < end; ++i) {
            auto& range = ranges[i];
            if (range.prepared) {
                batch.lists.push_back(range.prepared->list);
                continue;
            }
            const size_t slot = i - begin;
            if (slot == batch.contexts.size()) batch.contexts.emplace_back(AcquireContext());
            range.context = batch.contexts[slot].get();
            auto& list = batch.Append(*range.context);
            PrepareQueryPools(list, range.queries, queue_type, pending.timeline);
        }
        begin = end;
    }
}

double VulkanCommandRecorder::RecordPreparedCommands(
    VulkanPendingSubmission& pending, Array<RecordingRange>& ranges
) {
    const CmdSubmit& submit = pending.submit;
    if (submit.cmds.empty()) return 0.0;
    const bool complete_profiling_frame = submit.ProfilingPhase() == ERHIProfilingPhase::Complete;
    Timer timer;
    const auto record = [&](size_t index) {
        const auto& range = ranges[index];
        if (range.prepared) return;
        auto& context = *range.context;
        auto& command_list = *pending.recordings.lists[index];
        VulkanCommandVisitor visitor(
            device, context, command_list, submit.cached_args, &profiler->storage, submit.EmitsProfilingQueries()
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
    };
    for (size_t begin = 0; begin < ranges.size();) {
        const size_t end = ranges[begin].wave_end;
        RecordIndependentRanges(begin, end, record);
        begin = end;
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
