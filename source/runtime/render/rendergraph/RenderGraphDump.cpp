#include "rendergraph/RenderGraph.h"
#include "misc/Types.h"
#include "rendergraph/RenderGraphInternal.h"

#include <algorithm>
#include <sstream>
#include <string>

namespace Moer::Render {

namespace {

using RenderGraphDetail::AppendJoined;

const char* ToString(RenderGraph::ResourceKind kind) {
    switch (kind) {
        case RenderGraph::ResourceKind::Texture:
            return "texture";
        case RenderGraph::ResourceKind::Buffer:
            return "buffer";
        case RenderGraph::ResourceKind::Token:
            return "token";
    }
    return "unknown";
}

const char* ToString(RenderGraph::AccessMode mode) {
    switch (mode) {
        case RenderGraph::AccessMode::Unknown:
            return "unknown";
        case RenderGraph::AccessMode::None:
            return "none";
        case RenderGraph::AccessMode::Read:
            return "R";
        case RenderGraph::AccessMode::Write:
            return "W";
        case RenderGraph::AccessMode::ReadWrite:
            return "RW";
    }
    return "?";
}

const char* ToString(RenderGraph::EdgeReasonKind kind) {
    switch (kind) {
        case RenderGraph::EdgeReasonKind::Explicit:
            return "explicit";
        case RenderGraph::EdgeReasonKind::ReadAfterWrite:
            return "RAW";
        case RenderGraph::EdgeReasonKind::WriteAfterRead:
            return "WAR";
        case RenderGraph::EdgeReasonKind::WriteAfterWrite:
            return "WAW";
        case RenderGraph::EdgeReasonKind::StateTransition:
            return "state";
        case RenderGraph::EdgeReasonKind::QueueOwnership:
            return "ownership";
        case RenderGraph::EdgeReasonKind::TransientAlias:
            return "transient-alias";
    }
    return "unknown";
}

const char* ToString(RenderGraph::QueueRole queue) {
    switch (queue) {
        case RenderGraph::QueueRole::Ignore:
            return "none";
        case RenderGraph::QueueRole::Graphics:
            return "graphics";
        case RenderGraph::QueueRole::Compute:
            return "compute";
        case RenderGraph::QueueRole::Copy:
            return "copy";
    }
    return "unknown";
}

const char* ToString(RenderGraph::GpuWorkType work) {
    switch (work) {
        case RenderGraph::GpuWorkType::None:
            return "none";
        case RenderGraph::GpuWorkType::Graphics:
            return "graphics";
        case RenderGraph::GpuWorkType::Compute:
            return "compute";
        case RenderGraph::GpuWorkType::RayTracing:
            return "raytracing";
        case RenderGraph::GpuWorkType::External:
            return "external";
        case RenderGraph::GpuWorkType::Transfer:
            return "transfer";
    }
    return "unknown";
}

const char* ToString(RenderGraph::PassRecordPolicy execution) {
    switch (execution) {
        case RenderGraph::PassRecordPolicy::Serial:
            return "serial";
        case RenderGraph::PassRecordPolicy::ParallelAllowed:
            return "parallel-allowed";
    }
    return "unknown";
}

const char* ToString(ERHITranslateExecutionClass execution) {
    switch (execution) {
        case ERHITranslateExecutionClass::Parallel:
            return "parallel";
        case ERHITranslateExecutionClass::SerialControl:
            return "serial-control";
    }
    return "unknown";
}

const char* ToString(RenderGraph::TextureAccessType state) {
    switch (state) {
        case RenderGraph::TextureAccessType::Unspecified:
            return "unspecified";
        case RenderGraph::TextureAccessType::TransferSource:
            return "transfer-src";
        case RenderGraph::TextureAccessType::TransferDestination:
            return "transfer-dst";
        case RenderGraph::TextureAccessType::Sampled:
            return "sampled";
        case RenderGraph::TextureAccessType::External:
            return "external";
        case RenderGraph::TextureAccessType::Storage:
            return "storage";
        case RenderGraph::TextureAccessType::ColorAttachment:
            return "color-attachment";
        case RenderGraph::TextureAccessType::DepthStencilAttachment:
            return "depth-stencil-attachment";
    }
    return "unknown";
}

const char* ToString(RenderGraph::BufferAccessType state) {
    switch (state) {
        case RenderGraph::BufferAccessType::Unspecified:
            return "unspecified";
        case RenderGraph::BufferAccessType::TransferSource:
            return "transfer-src";
        case RenderGraph::BufferAccessType::TransferDestination:
            return "transfer-dst";
        case RenderGraph::BufferAccessType::VertexBuffer:
            return "vertex-buffer";
        case RenderGraph::BufferAccessType::IndexBuffer:
            return "index-buffer";
        case RenderGraph::BufferAccessType::IndirectArgument:
            return "indirect-argument";
        case RenderGraph::BufferAccessType::ShaderRead:
            return "shader-read";
        case RenderGraph::BufferAccessType::Storage:
            return "storage";
        case RenderGraph::BufferAccessType::AccelerationStructureBuildInput:
            return "as-build-input";
        case RenderGraph::BufferAccessType::AccelerationStructureRead:
            return "as-read";
        case RenderGraph::BufferAccessType::AccelerationStructureWrite:
            return "as-write";
    }
    return "unknown";
}

const char* ToString(RenderGraph::TextureBoundary state) {
    switch (state) {
        case RenderGraph::TextureBoundary::Undefined:
            return "undefined";
    }
    return "unknown";
}

const char* ToString(RenderGraph::BufferBoundary state) {
    switch (state) {
        case RenderGraph::BufferBoundary::Undefined:
            return "undefined";
    }
    return "unknown";
}

void AppendState(std::ostringstream& stream, const RenderGraph::ResourceState& state) {
    std::visit([&](auto value) {
        if constexpr (std::is_same_v<decltype(value), std::monostate>) {
            stream << "logical";
        } else {
            stream << ToString(value);
        }
    },
               state);
}

void AppendTextureAspects(std::ostringstream& stream, RenderGraph::TextureAspect aspects) {
    const auto mask   = static_cast<uint8>(aspects);
    bool       wrote  = false;
    auto       append = [&](RenderGraph::TextureAspect aspect, const char* name) {
        if ((mask & static_cast<uint8>(aspect)) == 0) {
            return;
        }
        if (wrote) {
            stream << '|';
        }
        stream << name;
        wrote = true;
    };
    append(RenderGraph::TextureAspect::Color, "color");
    append(RenderGraph::TextureAspect::Depth, "depth");
    append(RenderGraph::TextureAspect::Stencil, "stencil");
    if (!wrote) {
        stream << "none";
    }
}

void AppendCount(std::ostringstream& stream, uint64 count, uint64 remaining) {
    if (count == remaining) {
        stream << "remaining";
    } else {
        stream << count;
    }
}

void AppendRange(std::ostringstream& stream, const RenderGraph::ResourceRange& range) {
    if (const auto* texture = std::get_if<RenderGraph::TextureRange>(&range)) {
        stream << "texture[aspect=";
        AppendTextureAspects(stream, texture->aspects);
        stream << " mip=" << texture->mip_first << '+';
        AppendCount(stream, texture->mip_count, RenderGraph::RemainingTextureRange);
        stream << " layer=" << texture->layer_first << '+';
        AppendCount(stream, texture->layer_count, RenderGraph::RemainingTextureRange);
        stream << ']';
    } else if (const auto* buffer = std::get_if<RenderGraph::BufferRange>(&range)) {
        stream << "buffer[offset=" << buffer->offset << " size=";
        AppendCount(stream, buffer->size, RenderGraph::RemainingBufferRange);
        stream << ']';
    } else {
        stream << "token[all]";
    }
}

void AppendVersion(std::ostringstream& stream, uint32 version) {
    if (version == RenderGraph::InvalidVersion) {
        stream << "none";
    } else {
        stream << 'v' << version;
    }
}

} // namespace

std::string RenderGraph::Dump() const {
    std::ostringstream stream;
    stream << "graph='" << name
           << "' frontend=typed-rdg mode=compiled barrier_plan=explicit "
              "sync_plan=queue-dag external_endpoints=unbound state_plan="
           << (compiled_plan.state_plan_complete ? "complete" : "incomplete") << " compiled="
           << (compiled ? "true" : "false") << " executed=" << (executed ? "true" : "false")
           << " passes=" << passes.size() << " resources=" << resources.size();
    if (!compile_error.empty()) {
        stream << " error='" << compile_error << "'";
    }
    stream << '\n';

    stream << "queue_topology:";
    for (const QueueRole role : {QueueRole::Graphics, QueueRole::Compute, QueueRole::Copy}) {
        const auto binding = queue_topology.Resolve(role);
        stream << ' ' << ToString(role) << "=native" << binding.native_queue_id << "/family"
               << binding.family_id;
    }
    stream << '\n';

    stream << "passes:\n";
    const bool has_execution_order = compiled_plan.execution_order.size() == passes.size();
    for (uint32 item_index = 0; item_index < passes.size(); ++item_index) {
        const uint32 pass_index =
            has_execution_order ? compiled_plan.execution_order[item_index].pass_id : item_index;
        const auto& pass = passes[pass_index];
        stream << "  [" << item_index << "] " << pass.name << " declared=" << pass_index
               << " scheduled=" << (has_execution_order ? "true" : "false")
               << " queue=" << ToString(pass.domain.queue)
               << " work=" << ToString(pass.domain.work)
               << " cpu=" << ToString(pass.record_policy)
               << " translate=" << ToString(pass.translate_execution_class)
               << " side_effect=" << (pass.side_effect ? "true" : "false") << " accesses=[";
        AppendJoined(stream, pass.accesses, ", ", [&](std::ostream& out, const AccessDeclaration& access) {
            out << ToString(access.mode) << ':'
                << (IsValidResource(access.resource) ? resources[access.resource.resource_id].name : "invalid")
                << '(';
            AppendRange(static_cast<std::ostringstream&>(out), access.range);
            out << " state=";
            AppendState(static_cast<std::ostringstream&>(out), access.state);
            out << ')';
        });
        stream << "] references=[";
        AppendJoined(stream, pass.references, ", ", [&](std::ostream& out, ResourceHandle reference) {
            out << (IsValidResource(reference) ? resources[reference.resource_id].name : "invalid");
        });
        stream << "]\n";
    }

    stream << "resources:\n";
    for (uint32 index = 0; index < resources.size(); ++index) {
        const auto& resource = resources[index];
        stream << "  [" << index << "] " << resource.name << " kind=" << ToString(resource.kind)
               << " lifetime=" << (resource.imported ? "imported" : "transient");
        if (resource.kind == ResourceKind::Texture && resource.typed_desc) {
            stream << " desc=[mips=" << resource.texture_desc.mip_count
                   << " layers=" << resource.texture_desc.layer_count << " aspects=";
            AppendTextureAspects(stream, resource.texture_desc.aspects);
            stream << " sharing="
                   << (resource.texture_desc.sharing_mode == SharingMode::Exclusive ?
                           "exclusive" :
                           "concurrent")
                   << ']';
        } else if (resource.kind == ResourceKind::Buffer && resource.typed_desc) {
            stream << " desc=[bytes=" << resource.buffer_desc.byte_size << " sharing="
                   << (resource.buffer_desc.sharing_mode == SharingMode::Exclusive ?
                           "exclusive" :
                           "concurrent")
                   << ']';
        }
        uint32 first_use      = InvalidIndex;
        uint32 last_use       = InvalidIndex;
        uint32 version_count  = 0;
        uint32 transient_slot = InvalidIndex;
        if (index < compiled_plan.resources.size()) {
            const auto& compiled_resource = compiled_plan.resources[index];
            first_use                     = compiled_resource.first_use;
            last_use                      = compiled_resource.last_use;
            version_count                 = compiled_resource.version_count;
            transient_slot                = compiled_resource.transient_slot;
        }
        stream << " first=";
        if (first_use == InvalidIndex) {
            stream << "unused";
        } else {
            stream << first_use;
        }
        stream << " last=";
        if (last_use == InvalidIndex) {
            stream << "unused";
        } else {
            stream << last_use;
        }
        stream << " versions=" << version_count
               << " exported=" << (resource.exported ? "true" : "false")
               << " aliases=[";
        auto aliases = resource.aliases;
        std::sort(aliases.begin(), aliases.end());
        AppendJoined(stream, aliases, ", ");
        stream << "] slot=";
        if (transient_slot == InvalidIndex) {
            stream << "none";
        } else {
            stream << transient_slot;
        }
        stream << " initial_states=" << resource.initial_states.size()
               << " final_states=" << resource.final_states.size() << "\n";
    }

    stream << "compiled_accesses:\n";
    for (const auto& access : compiled_plan.accesses) {
        stream << "  " << passes[access.pass.pass_id].name << ' ' << ToString(access.mode) << ':'
               << resources[access.resource.resource_id].name << ' ';
        AppendRange(stream, access.range);
        stream << " state=";
        AppendState(stream, access.state);
        stream << " domain=" << ToString(access.domain.queue) << '/' << ToString(access.domain.work);
        stream << " version=";
        AppendVersion(stream, access.input_version);
        stream << "->";
        AppendVersion(stream, access.output_version);
        stream << '\n';
    }

    stream << "edges:\n";
    for (const auto& edge : compiled_plan.edges) {
        stream << "  " << passes[edge.src.pass_id].name << " -> " << passes[edge.dst.pass_id].name
               << " reasons=[";
        if (!compiled_plan.dependency_reasons) {
            stream << "not captured";
        }
        const auto reasons = compiled_plan.GetDependencyReasons(edge.src, edge.dst);
        AppendJoined(stream, reasons, ", ", [&](std::ostream& out, const CompiledDependencyReason& entry) {
            const auto& reason = entry.reason;
            out << ToString(reason.kind);
            if (reason.resource.IsValid()) {
                out << ':' << resources[reason.resource.resource_id].name << '@';
                AppendRange(static_cast<std::ostringstream&>(out), reason.range);
                out << ' ';
                AppendVersion(static_cast<std::ostringstream&>(out), reason.input_version);
                out << "->";
                AppendVersion(static_cast<std::ostringstream&>(out), reason.output_version);
            }
        });
        stream << "]\n";
    }

    auto append_pass_endpoint = [&](PassHandle pass, bool import_boundary, bool export_boundary) {
        if (pass.IsValid() && pass.graph_id == graph_id && pass.pass_id < passes.size()) {
            stream << passes[pass.pass_id].name;
        } else if (import_boundary) {
            stream << "<import>";
        } else if (export_boundary) {
            stream << "<export>";
        } else {
            stream << "<initial>";
        }
    };

    stream << "barriers:\n";
    for (uint32 barrier_index = 0; barrier_index < compiled_plan.barriers.size(); ++barrier_index) {
        const auto& barrier = compiled_plan.barriers[barrier_index];
        stream << "  [" << barrier_index << "] " << resources[barrier.resource.resource_id].name << '@';
        AppendRange(stream, barrier.range);
        stream << ' ';
        append_pass_endpoint(barrier.src_pass, barrier.import_boundary, false);
        stream << '(' << ToString(barrier.src_domain.queue) << '/'
               << ToString(barrier.src_domain.work) << ' ';
        AppendState(stream, barrier.before_state);
        stream << ' ' << ToString(barrier.before_access) << ") -> ";
        append_pass_endpoint(barrier.dst_pass, false, barrier.export_boundary);
        stream << '(' << ToString(barrier.dst_domain.queue) << '/'
               << ToString(barrier.dst_domain.work) << ' ';
        AppendState(stream, barrier.after_state);
        stream << ' ' << ToString(barrier.after_access) << ") flags=[";
        bool wrote_flag = false;
        auto append_flag = [&](bool enabled, const char* flag) {
            if (!enabled) {
                return;
            }
            if (wrote_flag) {
                stream << ',';
            }
            stream << flag;
            wrote_flag = true;
        };
        append_flag(barrier.execution_dependency, "execution");
        append_flag(barrier.memory_dependency, "memory");
        append_flag(barrier.state_transition, "transition");
        append_flag(barrier.queue_dependency, "queue");
        append_flag(barrier.queue_ownership, "ownership");
        append_flag(barrier.discard_previous_contents, "discard");
        append_flag(barrier.import_boundary, "import");
        append_flag(barrier.export_boundary, "export");
        append_flag(barrier.source_state_unknown, "unknown-src");
        append_flag(barrier.transient_alias, "transient-alias");
        if (!wrote_flag) {
            stream << "none";
        }
        stream << "] sources=[";
        AppendJoined(stream, barrier.sources, ",", [&](std::ostream& out, const CompiledBarrierSource& source) {
            append_pass_endpoint(source.pass, false, false);
            out << '(' << ToString(source.domain.queue) << '/'
                << ToString(source.domain.work) << ' ';
            AppendState(static_cast<std::ostringstream&>(out), source.state);
            out << ' ' << ToString(source.access) << ')';
        });
        stream << "]\n";
    }

    stream << "alias_boundaries:\n";
    for (const auto& alias : compiled_plan.alias_boundaries) {
        stream << "  slot=" << alias.transient_slot << ' '
               << resources[alias.predecessor_resource.resource_id].name << " -> "
               << resources[alias.successor_resource.resource_id].name << " passes="
               << passes[alias.primary_src_pass.pass_id].name << "->"
               << passes[alias.dst_pass.pass_id].name
               << " frontier=[";
        AppendJoined(stream, alias.source_frontier, ",", [&](std::ostream& out, PassHandle pass) {
            out << passes[pass.pass_id].name;
        });
        stream << "] barrier=" << alias.barrier_index << '\n';
    }

    stream << "barrier_placements:\n  prologue=[";
    AppendJoined(stream, compiled_plan.prologue_barriers, ",");
    stream << "] epilogue=[";
    AppendJoined(stream, compiled_plan.epilogue_barriers, ",");
    stream << "]\n";

    stream << "queue_batches:\n";
    for (const auto& batch : compiled_plan.queue_batches) {
        stream << "  [" << batch.id << "] " << ToString(batch.queue.queue) << " native="
               << batch.queue.native_queue_id << " family=" << batch.queue.family_id
               << " available=" << (batch.queue.available ? "true" : "false")
               << " passes=[";
        AppendJoined(stream, batch.passes, ",", [&](std::ostream& out, PassHandle pass) {
            out << passes[pass.pass_id].name;
        });
        stream << "] post=[";
        AppendJoined(stream, batch.post_barriers, ",");
        stream << "] waits=[";
        AppendJoined(stream, batch.wait_syncs, ",");
        stream << "] signals=[";
        AppendJoined(stream, batch.signal_syncs, ",");
        stream << "]\n";
    }

    stream << "queue_syncs:\n";
    for (const auto& sync : compiled_plan.queue_syncs) {
        stream << "  [" << sync.id << "] batch" << sync.signal_batch << " -> batch"
               << sync.wait_batch << " mode=" << (sync.gpu_wait_required ? "gpu" : "host-fifo")
               << " edges=[";
        AppendJoined(stream, sync.dependency_edges, ",");
        stream << "] barriers=[";
        AppendJoined(stream, sync.barriers, ",");
        stream << "]\n";
    }

    stream << "pass_barriers:\n";
    for (const auto& placement : compiled_plan.pass_barriers) {
        stream << "  " << passes[placement.pass.pass_id].name << " before=[";
        AppendJoined(stream, placement.before, ",");
        stream << "]\n";
    }

    const auto dependency_levels = compiled_plan.BuildDependencyLevels();
    stream << "dependency_levels:\n";
    for (uint32 level_index = 0; level_index < dependency_levels.size(); ++level_index) {
        stream << "  [" << level_index << "] [";
        AppendJoined(stream, dependency_levels[level_index].passes, ", ", [&](std::ostream& out, PassHandle pass) {
            out << passes[pass.pass_id].name;
        });
        stream << "]\n";
    }

    stream << "frontend_record_units:\n";
    for (const auto& unit : compiled_plan.frontend_record_units) {
        stream << "  [" << unit.source_index << "] queue="
               << ToString(unit.target_queue.queue) << "/native"
               << unit.target_queue.native_queue_id << "/family"
               << unit.target_queue.family_id << " record="
               << ToString(unit.record_policy) << " native="
               << ToString(unit.native_translate_class)
               << " pass=" << passes[unit.pass.pass_id].name
               << " record_workload=" << unit.recording_workload << '\n';
    }
    return stream.str();
}

} // namespace Moer::Render
