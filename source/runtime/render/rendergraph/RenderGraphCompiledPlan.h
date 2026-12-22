#pragma once

#include "RenderAPI.h"
#include "rendergraph/RenderGraphTypes.h"
#include "rhi/RHISubmissionTopology.h"

#include <optional>
#include <span>
#include <vector>

namespace Moer::Render::RenderGraphTypes {

enum class EdgeReasonKind : uint8 {
    Explicit,
    ReadAfterWrite,
    WriteAfterRead,
    WriteAfterWrite,
    /** State/data availability established by a prior pass. */
    StateTransition,
    QueueOwnership,
    /**
     * Two non-overlapping logical transient resources reuse one physical
     * whole-object allocation. This is an execution dependency, not a CPU
     * recording dependency: immutable command lists may still be recorded
     * in parallel and are submitted in compiled order.
     */
    TransientAlias,
};

struct CompiledAccess {
    PassHandle      pass{};
    ResourceHandle  resource{};
    AccessMode      mode = AccessMode::Read;
    ResourceRange   range{};
    ResourceState   state{};
    ExecutionDomain domain{};
    uint32          input_version  = InvalidVersion;
    uint32          output_version = InvalidVersion;
};

struct CompiledEdgeReason {
    EdgeReasonKind kind = EdgeReasonKind::Explicit;
    ResourceHandle resource{};
    ResourceRange  range{};
    uint32         input_version  = InvalidVersion;
    uint32         output_version = InvalidVersion;

    friend bool operator==(const CompiledEdgeReason&, const CompiledEdgeReason&) = default;
};

struct CompiledEdge {
    PassHandle src{};
    PassHandle dst{};

    friend bool operator==(const CompiledEdge&, const CompiledEdge&) = default;
};

enum class DependencyDiagnostics {
    Disabled,
    Enabled
};

/** Optional explanations, sorted by edge endpoints and then reason. */
struct CompiledDependencyReason {
    CompiledEdge       edge{};
    CompiledEdgeReason reason{};

    friend bool operator==(const CompiledDependencyReason&, const CompiledDependencyReason&) = default;
};

struct CompiledResource {
    ResourceHandle resource{};
    uint32         first_use     = InvalidIndex;
    uint32         last_use      = InvalidIndex;
    uint32         version_count = 0;
    /** Compiler-assigned whole-object transient allocation slot. */
    uint32 transient_slot = InvalidIndex;
    bool   imported       = false;
    bool   exported       = false;
};

struct CompiledDependencyLevel {
    std::vector<PassHandle> passes{};
};

/**
 * One stable pass identity in compiled order. Execution may place multiple
 * units in one frontend stream; native translation batching remains separate.
 */
struct CompiledFrontendRecordUnit {
    uint32                      source_index = 0;
    QueueBinding                target_queue{};
    PassHandle                  pass{};
    PassRecordPolicy            record_policy      = PassRecordPolicy::ParallelAllowed;
    uint32                      recording_workload = 1;
    ERHITranslateExecutionClass native_translate_class{ERHITranslateExecutionClass::Parallel};
    bool external = false;
};

/**
 * Contiguous frontend recording units that may be dispatched together.
 * GPU resource hazards do not split a group because immutable frontend
 * command streams can be recorded concurrently and assembled later in
 * compiled order. CPU preparation must use AddSetupPass contracts, not
 * GPU graph edges to communicate between recording callbacks.
 */
struct CompiledFrontendDispatchGroup {
    uint32           first_unit    = 0;
    uint32           unit_count    = 0;
    PassRecordPolicy record_policy = PassRecordPolicy::ParallelAllowed;
};

/**
 * One canonical synchronization decision for one atomic resource cell.
 * Lowering materializes queue_ownership as one paired release/acquire;
 * RDG compilation itself remains backend-neutral.
 */
struct CompiledBarrierSource {
    PassHandle      pass{};
    ResourceState   state{};
    AccessMode      access = AccessMode::None;
    ExecutionDomain domain{QueueRole::Ignore, GpuWorkType::None};

    friend bool operator==(const CompiledBarrierSource&, const CompiledBarrierSource&) = default;
};

struct CompiledBarrier {
    ResourceHandle resource{};
    ResourceRange  range{};
    /** Representative predecessor; sources is authoritative. Invalid for an external/undefined boundary. */
    PassHandle src_pass{};
    PassHandle dst_pass{};
    /** Current tracked state at the destination boundary, independent of source fan-in. */
    ResourceState before_state{};
    ResourceState after_state{};
    /** Representative source scope; sources is authoritative when it is non-empty. */
    AccessMode      before_access = AccessMode::None;
    AccessMode      after_access  = AccessMode::None;
    ExecutionDomain src_domain{QueueRole::Ignore, GpuWorkType::None};
    ExecutionDomain dst_domain{QueueRole::Ignore, GpuWorkType::None};
    bool            state_transition          = false;
    bool            memory_dependency         = false;
    bool            execution_dependency      = false;
    bool            queue_dependency          = false;
    bool            queue_ownership           = false;
    bool            discard_previous_contents = false;
    bool            import_boundary           = false;
    bool            export_boundary           = false;
    bool            source_state_unknown      = false;
    /** Whole-object transient reuse boundary between two logical resources. */
    bool transient_alias = false;
    /** Authoritative synchronization frontier whose scopes must be represented by lowering. */
    std::vector<CompiledBarrierSource> sources{};
};

/**
 * Compiler-selected reuse of one descriptor-exact physical transient slot.
 *
 * This models whole RHI-object reuse. It is intentionally distinct from
 * placed-resource / shared-heap aliasing.
 */
struct CompiledAliasBoundary {
    uint32         transient_slot = InvalidIndex;
    ResourceHandle predecessor_resource{};
    ResourceHandle successor_resource{};
    /** Latest source for compact diagnostics; source_frontier is authoritative. */
    PassHandle              primary_src_pass{};
    std::vector<PassHandle> source_frontier{};
    PassHandle              dst_pass{};
    uint32                  barrier_index = InvalidIndex;
};

struct CompiledQueueSync {
    uint32              id = 0;
    PassHandle          signal_pass{};
    PassHandle          wait_pass{};
    QueueBinding        signal_queue{};
    QueueBinding        wait_queue{};
    uint32              signal_batch      = InvalidIndex;
    uint32              wait_batch        = InvalidIndex;
    bool                gpu_wait_required = false;
    std::vector<uint32> dependency_edges{};
    std::vector<uint32> barriers{};
};

struct CompiledPassBarriers {
    PassHandle          pass{};
    std::vector<uint32> before{};
};

struct CompiledQueueBatch {
    uint32                  id = 0;
    QueueBinding            queue{};
    std::vector<PassHandle> passes{};
    /**
     * Correlated release placement hints after this batch. pass_barriers and
     * prologue/epilogue remain the canonical boundaries; export transitions are
     * deliberately epilogue-only.
     */
    std::vector<uint32> post_barriers{};
    std::vector<uint32> wait_syncs{};
    std::vector<uint32> signal_syncs{};
};

/**
 * Immutable compiler output. frontend_record_units is the executable CPU
 * ownership schedule; barriers, queue_batches, and queue_syncs are the
 * active Graphics/Compute/Copy lowering contract. Queue syncs describe
 * managed internal pass/batch edges only. External import/export/present
 * synchronization endpoints remain intentionally absent.
 */
struct CompiledPlan {
    /** Stable topological execution order. CPU recording policy is described separately below. */
    std::vector<PassHandle> execution_order{};
    /** Minimal hazard, explicit, state, and ownership frontier without fake serial edges. */
    std::vector<CompiledEdge> edges{};
    /** Absent unless requested before Compile; never used to execute or validate the plan. */
    std::optional<std::vector<CompiledDependencyReason>> dependency_reasons{};
    [[nodiscard]] RENDER_API std::span<const CompiledDependencyReason>
    GetDependencyReasons(PassHandle src, PassHandle dst) const;
    /** Atomic subresource/range accesses with logical input/output versions. */
    std::vector<CompiledAccess>   accesses{};
    std::vector<CompiledResource> resources{};
    /** Diagnostic waves derived on demand from a successfully compiled graph. */
    [[nodiscard]] RENDER_API std::vector<CompiledDependencyLevel> BuildDependencyLevels() const;
    /** Stable one-pass frontend sources with explicit thread-safety classification. */
    std::vector<CompiledFrontendRecordUnit> frontend_record_units{};
    /** CPU-class dispatch groups; GPU dependency edges never split them. */
    std::vector<CompiledFrontendDispatchGroup> frontend_dispatch_groups{};
    /** Canonical state/memory/ownership decisions, prior to backend-specific lowering. */
    std::vector<CompiledBarrier> barriers{};
    /** Descriptor-exact, non-overlapping whole-object transient reuse boundaries. */
    std::vector<CompiledAliasBoundary> alias_boundaries{};
    /** Multi-queue batches and their GPU wait/signal relationships. */
    std::vector<CompiledQueueBatch>   queue_batches{};
    std::vector<CompiledQueueSync>    queue_syncs{};
    std::vector<CompiledPassBarriers> pass_barriers{};
    /** Boundary requirements only; active lowering binds external synchronization separately. */
    std::vector<uint32> prologue_barriers{};
    std::vector<uint32> epilogue_barriers{};
    /**
     * False when a participating physical cell has no logical state. True means
     * the logical state model is complete; lowering still validates physical bindings.
     */
    bool state_plan_complete = true;

    void Clear() {
        execution_order.clear();
        edges.clear();
        dependency_reasons.reset();
        accesses.clear();
        resources.clear();
        frontend_record_units.clear();
        frontend_dispatch_groups.clear();
        barriers.clear();
        alias_boundaries.clear();
        queue_batches.clear();
        queue_syncs.clear();
        pass_barriers.clear();
        prologue_barriers.clear();
        epilogue_barriers.clear();
        state_plan_complete = true;
    }
};

} // namespace Moer::Render::RenderGraphTypes
