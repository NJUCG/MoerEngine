#pragma once

#include "misc/Types.h"
#include "rendergraph/RenderGraph.h"

#include <memory_resource>
#include <span>
#include <string>
#include <unordered_set>
#include <vector>

namespace Moer::Render {

/** Internal compiler for RenderGraph declarations. */
class RenderGraphCompiler {
public:
    explicit RenderGraphCompiler(RenderGraph& graph, RenderGraph::DependencyDiagnostics diagnostics) :
        graph(graph), diagnostics(diagnostics) {}

    bool Compile();

private:
    struct NormalizedAccess {
        RenderGraph::ResourceHandle resource{};
        RenderGraph::AccessMode     mode = RenderGraph::AccessMode::Read;
        RenderGraph::ResourceRange  range{};
        RenderGraph::ResourceState  state{};
        bool                        explicit_state = false;
    };

    struct NormalizedStateDeclaration {
        RenderGraph::ResourceRange range{};
        RenderGraph::ResourceState state{};
        RenderGraph::QueueRole     queue = RenderGraph::QueueRole::None;
        RenderGraph::AccessMode    boundary_access = RenderGraph::AccessMode::None;
    };

    struct AtomicCell {
        explicit AtomicCell(std::pmr::memory_resource* memory) : readers(memory) {}

        RenderGraph::ResourceRange range{};
        // Mutable compile-time history; never referenced by a compiled barrier.
        std::pmr::vector<RenderGraph::CompiledBarrierSource> readers;
        uint32                                          last_writer = RenderGraph::InvalidIndex;
        RenderGraph::CompiledBarrierSource last_writer_source{};
        uint32                                          last_access                   = RenderGraph::InvalidIndex;
        uint32                                          availability_established_pass = RenderGraph::InvalidIndex;
        uint32                                          ownership_established_pass    = RenderGraph::InvalidIndex;
        uint32                                          version                       = RenderGraph::InvalidVersion;
        RenderGraph::ResourceState state{};
        RenderGraph::ExecutionDomain last_domain{
            RenderGraph::QueueRole::None,
            RenderGraph::GpuWorkType::None
        };
        RenderGraph::AccessMode last_mode = RenderGraph::AccessMode::None;
        bool                       initialized = false;
        bool                       state_known = false;
        bool                       has_explicit_initial_state = false;
    };

    struct CellUsage {
        bool                       read  = false;
        bool                       write = false;
        bool                       explicit_state = false;
        RenderGraph::ResourceState state{};
    };

    bool ValidateQueueTopology();
    bool NormalizeDeclarations();
    bool BuildAtomicCells();
    bool BuildSemanticDependencies();
    bool BuildFinalBarriers();
    void AuditStatePlanCompleteness();
    bool BuildExecutionOrder();
    void BuildQueuePlan();
    void BuildFrontendRecordUnits();
    void BuildFrontendDispatchGroups();
    void BuildLifetimes();
    void BuildTransientAliasPlan();
    bool ValidateTransientAliasPlan();

    bool NormalizeRange(
        const RenderGraph::ResourceDeclaration& resource,
        const RenderGraph::ResourceRange&       requested,
        RenderGraph::ResourceRange&             normalized
    );
    bool ValidateExecutionDomain(uint32 pass_index);
    bool ValidateAccessState(
        uint32                                  pass_index,
        const RenderGraph::ResourceDeclaration& resource,
        const RenderGraph::ResourceRange&       range,
        RenderGraph::AccessMode                 mode,
        const RenderGraph::ResourceState&       state,
        bool                                    explicit_state
    );
    bool MergeCellState(
        uint32                                  pass_index,
        const RenderGraph::ResourceDeclaration& resource,
        CellUsage&                              usage,
        const NormalizedAccess&                 access
    );
    struct BarrierDesc {
        uint32                                          resource_index = RenderGraph::InvalidIndex;
        const AtomicCell*                               cell           = nullptr;
        RenderGraph::PassHandle                         dst_pass{};
        RenderGraph::ResourceState                      next_state{};
        RenderGraph::ExecutionDomain                    next_domain{};
        RenderGraph::AccessMode                         next_mode            = RenderGraph::AccessMode::None;
        bool                                            state_transition     = false;
        bool                                            memory_dependency    = false;
        bool                                            queue_ownership      = false;
        bool                                            import_boundary      = false;
        bool                                            export_boundary      = false;
        bool                                            source_state_unknown = false;
        std::vector<RenderGraph::CompiledBarrierSource> sources{};
    };

    void AddBarrier(BarrierDesc desc);
    template<typename MakeReason>
    void AddEdge(uint32 src, uint32 dst, MakeReason&& make_reason);
    void SortEdges();
    bool Fail(std::string message);

    [[nodiscard]] static bool
    RangesOverlap(const RenderGraph::ResourceRange& lhs, const RenderGraph::ResourceRange& rhs);

    RenderGraph& graph;
    RenderGraph::DependencyDiagnostics diagnostics;
    // Compiler-only storage dies after Compile; CompiledPlan owns its allocations separately.
    // Declared first so all scratch containers are destroyed before their memory resource.
    std::pmr::monotonic_buffer_resource scratch_memory;
    std::pmr::unordered_set<uint64> edge_keys{&scratch_memory};
    // Rank in the selected execution order, shared by lifetime and alias analysis.
    std::pmr::vector<uint32> execution_position{&scratch_memory};
    // polymorphic_allocator propagates this resource to the nested PMR vectors.
    std::pmr::vector<std::pmr::vector<NormalizedAccess>> normalized_accesses{&scratch_memory};
    std::pmr::vector<std::pmr::vector<NormalizedStateDeclaration>> normalized_initial_states{&scratch_memory};
    std::pmr::vector<std::pmr::vector<NormalizedStateDeclaration>> normalized_final_states{&scratch_memory};
    std::pmr::vector<std::pmr::vector<AtomicCell>> resource_cells{&scratch_memory};
    std::pmr::vector<uint32>                                       resource_version_counts{&scratch_memory};
    std::pmr::vector<bool> resource_ever_written{std::pmr::polymorphic_allocator<bool>{&scratch_memory}};
};

} // namespace Moer::Render
