#include "rendergraph/RenderGraphLowering.h"
#include "misc/Types.h"
#include "rendergraph/RenderGraphInternal.h"

#include <algorithm>
#include <limits>
#include <sstream>
#include <utility>

namespace Moer::Render {

using RenderGraphDetail::AppendJoined;
using RenderGraphDetail::ToBarrierState;
using RenderGraphDetail::ToRHIQueue;

namespace {

void AppendRange(std::ostringstream& stream, const RenderGraph::ResourceRange& range) {
    if (const auto* texture = std::get_if<RenderGraph::TextureRange>(&range)) {
        stream << "aspect=" << static_cast<uint32>(texture->aspects)
               << ",mip=" << texture->mip_first << "+" << texture->mip_count
               << ",layer=" << texture->layer_first << "+" << texture->layer_count;
    } else if (const auto* buffer = std::get_if<RenderGraph::BufferRange>(&range)) {
        stream << "offset=" << buffer->offset << ",size=" << buffer->size;
    } else {
        stream << "token[all]";
    }
}

void AppendInstruction(
    std::ostringstream&                                  stream,
    const RenderGraphLowering::LoweredInstruction& instruction
) {
    stream << "kind=" << static_cast<uint32>(instruction.instruction_kind)
           << " barrier=" << instruction.barrier_index
           << " correlation=" << instruction.correlation_id
           << " resource=" << instruction.resource.resource_id << " ";
    AppendRange(stream, instruction.range);
    stream << " src_stage=" << static_cast<uint32>(instruction.source.stages)
           << " src_access=" << static_cast<uint32>(instruction.source.access)
           << " src_layout=" << static_cast<uint32>(instruction.source.layout)
           << " dst_stage=" << static_cast<uint32>(instruction.destination.stages)
           << " dst_access=" << static_cast<uint32>(instruction.destination.access)
           << " dst_layout=" << static_cast<uint32>(instruction.destination.layout)
           << " discard=" << instruction.discard_previous_contents
           << " import=" << instruction.import_boundary
           << " export=" << instruction.export_boundary
           << " transient_alias=" << instruction.transient_alias
           << " queue_acquire=" << instruction.queue_acquire
           << " transfer_src_role="
           << static_cast<uint32>(instruction.transfer_source.role)
           << " transfer_src_native="
           << instruction.transfer_source.native_queue_id
           << " transfer_src_family="
           << instruction.transfer_source.family_id
           << " transfer_dst_role="
           << static_cast<uint32>(instruction.transfer_destination.role)
           << " transfer_dst_native="
           << instruction.transfer_destination.native_queue_id
           << " transfer_dst_family="
           << instruction.transfer_destination.family_id;
}

} // namespace

bool RenderGraphLowering::MaterializeInstruction(
    const RenderGraphLowering::LoweredInstruction& instruction,
    std::optional<BarrierCreateInfo>&              output,
    std::string&                                   error
) {
    output.reset();
    // Keep validation and boundary evidence even when no GPU synchronization
    // is necessary. In particular, equal states do not eliminate write hazards.
    const bool read_only_boundary =
        instruction.instruction_kind == InstructionKind::Barrier &&
        (instruction.import_boundary || instruction.export_boundary) &&
        instruction.before_access == RenderGraph::AccessMode::Read &&
        instruction.after_access == RenderGraph::AccessMode::Read &&
        instruction.before_state == instruction.after_state &&
        !instruction.state_transition && !instruction.memory_dependency &&
        !instruction.execution_dependency && !instruction.discard_previous_contents &&
        !instruction.transient_alias && !instruction.queue_acquire;
    BarrierCreateInfo barrier{};
    auto materialize_transfer = [&]() {
        if (instruction.instruction_kind !=
                RenderGraphLowering::InstructionKind::QueueRelease &&
            instruction.instruction_kind !=
                RenderGraphLowering::InstructionKind::QueueAcquire) {
            barrier.queue_transfer = {};
            return true;
        }
        const auto src_queue = ToRHIQueue(instruction.transfer_source.role);
        const auto dst_queue =
            ToRHIQueue(instruction.transfer_destination.role);
        if ((src_queue != EQueueType::Graphics &&
             src_queue != EQueueType::Compute &&
             src_queue != EQueueType::Copy) ||
            (dst_queue != EQueueType::Graphics &&
             dst_queue != EQueueType::Compute &&
             dst_queue != EQueueType::Copy) ||
            src_queue == dst_queue ||
            instruction.transfer_source.family_id ==
                instruction.transfer_destination.family_id) {
            error =
                "queue ownership instruction has invalid logical or family endpoints";
            return false;
        }
        barrier.queue_transfer =
            instruction.instruction_kind ==
                    RenderGraphLowering::InstructionKind::QueueRelease ?
                BarrierQueueTransfer::Release(src_queue, dst_queue) :
                BarrierQueueTransfer::Acquire(src_queue, dst_queue);
        return true;
    };

    if (instruction.resource_kind == RenderGraph::ResourceKind::Texture) {
        const auto& binding = instruction.physical.texture;
        const auto& range   = std::get<RenderGraph::TextureRange>(instruction.range);
        if (!binding.IsValid() || instruction.texture_aspects == ETextureAspectFlags::NONE) {
            error = "texture instruction has no physical binding or aspect";
            return false;
        }
        constexpr uint32 max_view_index = std::numeric_limits<uint8>::max();
        if (range.mip_count == 0 || range.layer_count == 0 ||
            range.mip_first > max_view_index || range.mip_count > max_view_index ||
            range.layer_first > max_view_index || range.layer_count > max_view_index ||
            range.mip_first + range.mip_count > binding->GetNumMips() ||
            range.layer_first + range.layer_count > binding->GetNumArray()) {
            error = "texture instruction range cannot be represented by an RHI TextureView";
            return false;
        }

        if (read_only_boundary && !instruction.export_boundary) {
            return true;
        }
        TextureView view(binding);
        view.mip_level   = static_cast<uint8>(range.mip_first);
        view.num_mips    = static_cast<uint8>(range.mip_count);
        view.array_layer = static_cast<uint8>(range.layer_first);
        view.num_array   = static_cast<uint8>(range.layer_count);
        barrier = BarrierCreateInfo::Transition(
            view,
            ToBarrierState(instruction.source, true),
            ToBarrierState(instruction.destination, true),
            instruction.texture_aspects
        );
        barrier.publish_external_state = instruction.export_boundary;
        // Read-only exports publish visibility established by the first read
        // transition, including the external scope; no second GPU barrier is needed.
        if (read_only_boundary) {
            barrier.src_state = barrier.dst_state;
        }
        if (!materialize_transfer()) { return false; }
        output = std::move(barrier);
        return true;
    }

    if (instruction.resource_kind == RenderGraph::ResourceKind::Buffer) {
        const auto& binding = instruction.physical.buffer;
        const auto& range   = std::get<RenderGraph::BufferRange>(instruction.range);
        if (!binding.IsValid() || range.size == 0 || range.offset > binding->GetByteSize() ||
            range.size > binding->GetByteSize() - range.offset) {
            error = "buffer instruction has no physical binding or has an invalid range";
            return false;
        }
        if (read_only_boundary && !instruction.export_boundary) {
            return true;
        }
        barrier = BarrierCreateInfo::Transition(
            BufferView(binding.Get(), range.offset, range.size, 1),
            ToBarrierState(instruction.source, false),
            ToBarrierState(instruction.destination, false)
        );
        barrier.publish_external_state = instruction.export_boundary;
        if (read_only_boundary) {
            barrier.src_state = barrier.dst_state;
        }
        if (!materialize_transfer()) { return false; }
        output = std::move(barrier);
        return true;
    }

    error = "token instruction cannot be materialized as an RHI barrier";
    return false;
}

void RenderGraphLowering::LoweredPlan::Clear() {
    prologue.clear();
    passes.clear();
    queue_syncs.clear();
}

const RenderGraphLowering::PassInstructions*
RenderGraphLowering::LoweredPlan::FindPass(RenderGraph::PassHandle pass) const {
    const auto found = std::find_if(
        passes.begin(),
        passes.end(),
        [&](const PassInstructions& candidate) { return candidate.pass == pass; }
    );
    return found == passes.end() ? nullptr : &*found;
}

std::span<const RenderGraphLowering::LoweredInstruction>
RenderGraphLowering::LoweredPlan::Before(RenderGraph::PassHandle pass) const {
    const auto* instructions = FindPass(pass);
    return instructions == nullptr ? std::span<const LoweredInstruction>{} :
                                     std::span<const LoweredInstruction>{instructions->before};
}

std::span<const RenderGraphLowering::LoweredInstruction>
RenderGraphLowering::LoweredPlan::After(RenderGraph::PassHandle pass) const {
    const auto* instructions = FindPass(pass);
    return instructions == nullptr ? std::span<const LoweredInstruction>{} :
                                     std::span<const LoweredInstruction>{instructions->after};
}

std::span<const RenderGraphLowering::PhysicalBinding>
RenderGraphLowering::LoweredPlan::Keepalive(RenderGraph::PassHandle pass) const {
    const auto* instructions = FindPass(pass);
    return instructions == nullptr ? std::span<const PhysicalBinding>{} :
                                     std::span<const PhysicalBinding>{instructions->keepalive};
}


std::string RenderGraphLowering::LoweredPlan::Dump() const {
    std::ostringstream stream;
    stream << "lowered prologue=" << prologue.size() << " passes=" << passes.size()
           << " queue_syncs=" << queue_syncs.size() << "\n";
    for (const auto& sync : queue_syncs) {
        stream << "sync=" << sync.correlation_id
               << " signal_pass=" << sync.signal_pass.pass_id
               << " wait_pass=" << sync.wait_pass.pass_id
               << " signal_native=" << sync.signal_queue.native_queue_id
               << " wait_native=" << sync.wait_queue.native_queue_id
               << " signal_batch=" << sync.signal_batch
               << " wait_batch=" << sync.wait_batch
               << " synthetic_ownership_join="
               << sync.synthetic_ownership_join
               << " ownership_joins=[";
        AppendJoined(stream, sync.ownership_join_barriers, ",");
        stream << "] ownership_transfers=[";
        AppendJoined(stream, sync.ownership_transfer_barriers, ",");
        stream << "]\n";
    }
    for (const auto& instruction : prologue) {
        stream << "prologue ";
        AppendInstruction(stream, instruction);
        stream << "\n";
    }
    for (const auto& pass : passes) {
        stream << "pass=" << pass.pass.pass_id << " keepalive=[";
        AppendJoined(stream, pass.keepalive, ",", [](std::ostream& out, const PhysicalBinding& binding) {
            out << binding.resource.resource_id;
        });
        stream << "] before=" << pass.before.size() << " after=" << pass.after.size() << "\n";
        for (const auto& instruction : pass.before) {
            stream << "  before ";
            AppendInstruction(stream, instruction);
            stream << "\n";
        }
        for (const auto& instruction : pass.after) {
            stream << "  after ";
            AppendInstruction(stream, instruction);
            stream << "\n";
        }
    }
    return stream.str();
}

} // namespace Moer::Render
