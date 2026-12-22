#pragma once

#include "RenderAPI.h"
#include "misc/STL.h"
#include "misc/Types.h"
#include "rendergraph/RenderGraphCompiledPlan.h"
#include "rendergraph/RenderGraphResourcePool.h"
#include "rendergraph/RenderGraphTypes.h"
#include "rhi/RHICommandSubmission.h"

#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Moer::Render {

class RenderGraphRecordingProfile;

/**
 * Typed RDG frontend with parallel command recording enabled by default.
 *
 * The compiler owns typed resource declarations, subresource-aware hazards,
 * logical resource versions, stable dependency analysis and lifetimes. Its
 * default execution remains backend-tracked for compatibility; the active
 * path lowers a complete supported state plan into authoritative RHI barriers.
 * Record callbacks may use independent CommandLists by default. Submission
 * preserves the compiled order even when workers finish out of order.
 */
class RENDER_API RenderGraph {
public:
    // Re-export vocabulary and compiled IR types under RenderGraph scope.
    static constexpr uint32 InvalidIndex          = RenderGraphTypes::InvalidIndex;
    static constexpr uint64 InvalidGraphId        = RenderGraphTypes::InvalidGraphId;
    static constexpr uint32 RemainingTextureRange = RenderGraphTypes::RemainingTextureRange;
    static constexpr uint64 RemainingBufferRange  = RenderGraphTypes::RemainingBufferRange;
    static constexpr uint32 InvalidVersion        = RenderGraphTypes::InvalidVersion;

    using ResourceKind                  = RenderGraphTypes::ResourceKind;
    using TextureAspect                 = RenderGraphTypes::TextureAspect;
    using SharingMode                   = RenderGraphTypes::SharingMode;
    using TextureDesc                   = RenderGraphTypes::TextureDesc;
    using BufferDesc                    = RenderGraphTypes::BufferDesc;
    using TextureRange                  = RenderGraphTypes::TextureRange;
    using BufferRange                   = RenderGraphTypes::BufferRange;
    using ResourceRange                 = RenderGraphTypes::ResourceRange;
    using ResourceHandle                = RenderGraphTypes::ResourceHandle;
    template<ResourceKind Kind>
    using TypedResourceHandle           = RenderGraphTypes::TypedResourceHandle<Kind>;
    using TextureHandle                 = RenderGraphTypes::TextureHandle;
    using BufferHandle                  = RenderGraphTypes::BufferHandle;
    using TokenHandle                   = RenderGraphTypes::TokenHandle;
    using PassHandle                    = RenderGraphTypes::PassHandle;
    using SetupPassHandle               = RenderGraphTypes::SetupPassHandle;
    using SetupPassSafety               = RenderGraphTypes::SetupPassSafety;
    using AccessMode                    = RenderGraphTypes::AccessMode;
    using QueueRole                     = RenderGraphTypes::QueueRole;
    using GpuWorkType                   = RenderGraphTypes::GpuWorkType;
    using QueueBinding                  = RenderGraphTypes::QueueBinding;
    using QueueTopology                 = RenderGraphTypes::QueueTopology;
    using ExecutionDomain               = RenderGraphTypes::ExecutionDomain;
    using PassRecordPolicy              = RenderGraphTypes::PassRecordPolicy;
    using TextureAccessType             = RenderGraphTypes::TextureAccessType;
    using BufferAccessType              = RenderGraphTypes::BufferAccessType;
    using TextureBoundary               = RenderGraphTypes::TextureBoundary;
    using BufferBoundary                = RenderGraphTypes::BufferBoundary;
    using TextureBoundaryState          = RenderGraphTypes::TextureBoundaryState;
    using BufferBoundaryState           = RenderGraphTypes::BufferBoundaryState;
    using ResourceState                 = RenderGraphTypes::ResourceState;
    using EdgeReasonKind                = RenderGraphTypes::EdgeReasonKind;
    using CompiledAccess                = RenderGraphTypes::CompiledAccess;
    using CompiledEdgeReason            = RenderGraphTypes::CompiledEdgeReason;
    using CompiledEdge                  = RenderGraphTypes::CompiledEdge;
    using DependencyDiagnostics         = RenderGraphTypes::DependencyDiagnostics;
    using CompiledDependencyReason      = RenderGraphTypes::CompiledDependencyReason;
    using CompiledResource              = RenderGraphTypes::CompiledResource;
    using CompiledDependencyLevel       = RenderGraphTypes::CompiledDependencyLevel;
    using CompiledFrontendRecordUnit    = RenderGraphTypes::CompiledFrontendRecordUnit;
    using CompiledFrontendDispatchGroup = RenderGraphTypes::CompiledFrontendDispatchGroup;
    using CompiledBarrierSource         = RenderGraphTypes::CompiledBarrierSource;
    using CompiledBarrier               = RenderGraphTypes::CompiledBarrier;
    using CompiledAliasBoundary         = RenderGraphTypes::CompiledAliasBoundary;
    using CompiledQueueSync             = RenderGraphTypes::CompiledQueueSync;
    using CompiledPassBarriers          = RenderGraphTypes::CompiledPassBarriers;
    using CompiledQueueBatch            = RenderGraphTypes::CompiledQueueBatch;
    using CompiledPlan                  = RenderGraphTypes::CompiledPlan;

    [[nodiscard]] static constexpr ResourceKind GetRangeKind(const ResourceRange& range) {
        return RenderGraphTypes::GetRangeKind(range);
    }
    [[nodiscard]] static constexpr ResourceRange WholeResourceRange(ResourceKind kind) {
        return RenderGraphTypes::WholeResourceRange(kind);
    }
    [[nodiscard]] static constexpr ResourceKind GetStateKind(const ResourceState& state) {
        return RenderGraphTypes::GetStateKind(state);
    }
    [[nodiscard]] static constexpr ResourceState UnspecifiedResourceState(ResourceKind kind) {
        return RenderGraphTypes::UnspecifiedResourceState(kind);
    }
    [[nodiscard]] static constexpr bool IsUnspecified(const ResourceState& state) {
        return RenderGraphTypes::IsUnspecified(state);
    }
    [[nodiscard]] static constexpr bool IsUndefined(const ResourceState& state) {
        return RenderGraphTypes::IsUndefined(state);
    }

    class RENDER_API PassBuilder {
    public:
        // Legacy whole-resource declarations remain available for compatibility tests.
        PassBuilder& Read(ResourceHandle resource, std::string_view range = "all");
        PassBuilder& Write(ResourceHandle resource, std::string_view range = "all");

        PassBuilder& Read(TextureHandle resource, TextureRange range = {});
        PassBuilder& Write(TextureHandle resource, TextureRange range = {});
        PassBuilder& ReadWrite(TextureHandle resource, TextureRange range = {});
        PassBuilder& Read(TextureHandle resource, TextureAccessType type, TextureRange range = {});
        PassBuilder& Write(TextureHandle resource, TextureAccessType type, TextureRange range = {});
        PassBuilder& ReadWrite(TextureHandle resource, TextureAccessType type, TextureRange range = {});

        PassBuilder& Read(BufferHandle resource, BufferRange range = {});
        PassBuilder& Write(BufferHandle resource, BufferRange range = {});
        PassBuilder& ReadWrite(BufferHandle resource, BufferRange range = {});
        PassBuilder& Read(BufferHandle resource, BufferAccessType type, BufferRange range = {});
        PassBuilder& Write(BufferHandle resource, BufferAccessType type, BufferRange range = {});
        PassBuilder& ReadWrite(BufferHandle resource, BufferAccessType type, BufferRange range = {});

        PassBuilder& Read(TokenHandle resource);
        PassBuilder& Write(TokenHandle resource);
        PassBuilder& ReadWrite(TokenHandle resource);

        /**
         * Declares that a CPU callback observes only the resource identity and
         * extends its logical graph lifetime. Reference does not itself own the
         * physical object or declare a GPU content access, version, barrier, or
         * queue dependency; the callback must capture an owning ref and record
         * passes must still declare their real GPU reads.
         */
        PassBuilder& Reference(ResourceHandle resource);
        template<ResourceKind Kind>
        PassBuilder& Reference(TypedResourceHandle<Kind> resource) {
            return Reference(resource.Untyped());
        }

        /** GPU dependency independent of declaration order; must not conflict with resource dependencies. */
        PassBuilder& DependsOn(PassHandle dependency);
        PassBuilder& SideEffect();
        PassBuilder& ExecuteOn(QueueRole queue, GpuWorkType work);
        /** Relative CPU recording work (default 1), typically draw/dispatch count; must be positive. */
        PassBuilder& RecordWorkload(uint32 units);
        /**
         * Makes backend translation of this recorded source a stable CPU
         * frontier. The callback still owns an ordinary graph CommandList;
         * this policy is for external mutable integrations that must not
         * translate concurrently with earlier or later sources.
         */
        PassBuilder& TranslateSerialControl();

    private:
        PassBuilder(RenderGraph& graph, uint32 pass_index) : graph(graph), pass_index(pass_index) {}

        RenderGraph& graph;
        uint32       pass_index;

        friend class RenderGraph;
    };

    struct ExecutedPassInfo {
        PassHandle                  handle{};
        std::string_view            name{};
        ExecutionDomain             domain{};
        bool                        side_effect{false};
        PassRecordPolicy            record_policy = PassRecordPolicy::ParallelAllowed;
        ERHITranslateExecutionClass translate_execution_class{ERHITranslateExecutionClass::Parallel};
    };

    using SetupCallback  = std::function<void(PassBuilder&)>;
    using RecordCallback = std::function<void(CommandList&)>;

    /**
     * Called once for each actual stream, with all its passes in compiled order.
     * May attach submit metadata; CommandList, producer gate and transaction
     * gate ownership are immutable. It must not wait on RHI work. Signals cover
     * the complete stream; a pass-specific receipt belongs to its containing stream.
     */
    using RecordingSourceSetupCallback =
        std::function<void(std::span<const ExecutedPassInfo>, RHIRecordingSource&)>;
    /**
     * Admission-only callback invoked before the corresponding producers
     * start. It may move the immutable pending sources into a nonblocking
     * handoff, but must not mutate/seal their CommandLists, replace or complete
     * their producer/transaction gates, wait on those gates, or call blocking
     * RHI lifecycle operations such as Sync. Producer completion is joined by
     * ExecuteFrontendRecordingPlan; active lowering releases every published
     * group through one graph-wide commit gate only after the whole graph succeeds.
     */
    using FrontendSourcePublisher = std::function<void(Array<RHIRecordingSource>&&)>;

    /**
     * Materializes the compiled queue plan, exact resource ranges and barriers,
     * and allocates transients from the Completion-owned pool. With enabled=false,
     * only logical/frontend recording is performed for a custom publisher.
     * Direct submission always requires physical lowering.
     */
    struct ActiveRecordingOptions {
        bool enabled = false;

        /** Defaults to the global completion-safe pool/allocator. */
        RenderGraphTransientAllocator* transient_allocator = nullptr;
    };

    /**
     * Optional modern GPU profiling seam for ExecuteFrontendRecordingPlan.
     *
     * Binds once per actual stream, using its first pass's info and compiled
     * source_order. Every pass still gets its own marker in that stream.
     * The graph assigns source_order before any producer is dispatched. A false callback
     * result is a bounded profiling drop: it suppresses legacy timing for that
     * CommandList generation and does not fail graph execution.
     * Throwing, changing CommandList recording state, or returning a value that
     * disagrees with HasGpuScopeRecorder() fails before source publication.
     */
    struct GpuProfilingOptions {
        using TryBindSource =
            std::function<bool(const ExecutedPassInfo&, CommandList&, RHIQueueBinding, uint64 source_order)>;

        TryBindSource try_bind_source{};
        uint64        source_order_base = 0;
    };

    // Graph lifetime and default execution options.
    static QueueTopology DeviceQueueTopology();
    static const ActiveRecordingOptions& DefaultActiveRecordingOptions();
    static const GpuProfilingOptions&    DefaultGpuProfilingOptions();

    explicit RenderGraph(std::string_view name = "RenderGraph");
    RenderGraph(std::string_view name, QueueTopology topology);
    ~RenderGraph();

    RenderGraph(const RenderGraph&)            = delete;
    RenderGraph& operator=(const RenderGraph&) = delete;
    RenderGraph(RenderGraph&&)                 = delete;
    RenderGraph& operator=(RenderGraph&&)      = delete;

    // Resource declaration and physical binding queries.
    /** Legacy import API. Prefer the typed imports below for new code. */
    ResourceHandle Import(std::string_view name, ResourceKind kind, const void* physical_identity = nullptr);

    TextureHandle ImportTexture(std::string_view name, const void* physical_identity, TextureDesc desc);
    BufferHandle  ImportBuffer(std::string_view name, const void* physical_identity, BufferDesc desc);
    /**
     * Strong physical imports used by active lowering. The graph keeps the
     * resource alive through compilation, recording and lowered-plan handoff.
     * The raw-pointer overloads above remain declaration-only compatibility
     * APIs and are deliberately rejected by active lowering.
     */
    TextureHandle ImportTexture(std::string_view name, TextureRef texture, TextureDesc desc);
    BufferHandle  ImportBuffer(std::string_view name, BufferRef buffer, BufferDesc desc);
    TokenHandle   ImportToken(std::string_view name, const void* physical_identity = nullptr);

    /** Legacy transient API. Prefer the typed declarations below for new code. */
    ResourceHandle CreateTransient(std::string_view name, ResourceKind kind);
    TextureHandle  CreateTransientTexture(std::string_view name, TextureDesc desc);
    BufferHandle   CreateTransientBuffer(std::string_view name, BufferDesc desc);
    /**
     * Allocation-backed transient declarations. The compiler shape is derived
     * from the physical descriptor so range validation and pool keys cannot
     * drift apart.
     */
    TextureHandle
    CreateTransientTexture(std::string_view name, const RGTransientTextureDesc& allocation_desc);
    BufferHandle
                CreateTransientBuffer(std::string_view name, const RGTransientBufferDesc& allocation_desc);
    TokenHandle CreateTransientToken(std::string_view name);

    /**
     * Valid during the declaring pass callback after active allocation.
     * Retaining a physical ref beyond that callback is an RDG lifetime escape;
     * declare PassBuilder::Reference wherever the object must remain live.
     */
    [[nodiscard]] TextureRef GetPhysicalTexture(TextureHandle resource) const;
    [[nodiscard]] BufferRef  GetPhysicalBuffer(BufferHandle resource) const;

    // Boundary states and exports.
    void Export(ResourceHandle resource);
    template<ResourceKind Kind>
    void Export(TypedResourceHandle<Kind> resource) {
        Export(resource.Untyped());
    }

    /**
     * Boundary owner_queue identifies the queue family that owns the resource before/after the
     * graph. It is not the execution domain of the external access; external work and
     * synchronization endpoints remain unbound in the compiled plan.
     */
    void SetInitialState(
        TextureHandle        resource,
        TextureBoundaryState state,
        QueueRole            owner_queue,
        AccessMode           last_access = AccessMode::Unknown,
        TextureRange         range       = {}
    );
    void SetInitialState(
        BufferHandle        resource,
        BufferBoundaryState state,
        QueueRole           owner_queue,
        AccessMode          last_access = AccessMode::Unknown,
        BufferRange         range       = {}
    );
    void Export(
        TextureHandle        resource,
        TextureBoundaryState final_state,
        QueueRole            owner_queue,
        AccessMode           next_access = AccessMode::Read,
        TextureRange         range       = {}
    );
    void Export(
        BufferHandle        resource,
        BufferBoundaryState final_state,
        QueueRole           owner_queue,
        AccessMode          next_access = AccessMode::Read,
        BufferRange         range       = {}
    );

    // CPU setup pass scheduling and GPU record pass registration.
    /**
     * Schedules one graph-owned, CPU-only preparation callback. Independent
     * setup passes may run concurrently; declared dependencies are completed
     * first. Every setup pass is joined before graph compilation begins and
     * publishes one immutable result for later recording callbacks.
     */
    template<typename Input, typename Prepare>
        requires RGSetupCallable<Input, Prepare>
    auto AddSetupPass(
        std::string_view                 name,
        Input&&                          immutable_input,
        Prepare&&                        prepare,
        std::span<const SetupPassHandle> dependencies = {},
        SetupPassSafety                  safety       = SetupPassSafety::Restricted
    ) -> RGPreparedValue<RGSetupResult<Input, Prepare>>;

    /** Explicit escape hatch for CPU preparation that must use the RHI. */
    template<typename Input, typename Prepare>
        requires RGSetupCallable<Input, Prepare>
    auto AddUnsafeSetupPass(
        std::string_view                 name,
        Input&&                          immutable_input,
        Prepare&&                        prepare,
        std::span<const SetupPassHandle> dependencies = {}
    ) -> RGPreparedValue<RGSetupResult<Input, Prepare>> {
        return AddSetupPass(
            name,
            std::forward<Input>(immutable_input),
            std::forward<Prepare>(prepare),
            dependencies,
            SetupPassSafety::Unsafe
        );
    }

    // A host launch between two graphics submissions. The callback runs once,
    // after release submission is accepted. It must wait on release before
    // accessing the images, enqueue the acquire signal and publish acceptance
    // before returning. Throw on failure to prevent submission of the suffix.
    struct ExternalPass {
        RHIRecordingFencePoint release;
        RHIRecordingFencePoint acquire;
        std::function<void()> execute;
    };
    PassHandle AddExternalPass(std::string_view name, const SetupCallback& setup, ExternalPass external);

    // The last section stays open for the caller's frame tail and Present.
    struct RENDER_API GraphicsExecution {
        bool profile_frame = false;
        RHIRecordingFencePoint wait;
        CmdSubmit FinishRecording(CommandList& commands);
        void SubmitBeforeExternal(CommandList& commands, const ExternalPass& external);
    };
    bool ExecuteGraphicsPlan(
        CommandList& commands,
        GraphicsExecution& execution,
        bool parallel_recording_enabled = true,
        const GpuProfilingOptions& gpu_profiling = DefaultGpuProfilingOptions(),
        RenderGraphRecordingProfile* recording_profile = nullptr
    );

    /** Callbacks record from prepared inputs by default. Use Serial only for
     * caller-thread work or CPU state that cannot be isolated before dispatch. */
    PassHandle AddRecordPass(
        std::string_view     name,
        const SetupCallback& setup,
        RecordCallback       record,
        PassRecordPolicy     policy = PassRecordPolicy::ParallelAllowed
    );

    /**
     * Declares a command-recording pass from one graph-owned immutable
     * parameter object. DeclareRGAccess() expands the typed access fields into
     * this graph's existing PassBuilder contract; policy_setup remains the
     * explicit home for queue, GPU work type and side-effect policy.
     */
    template<RGParameterAccessProvider Parameters, typename Record>
        requires std::invocable<Record&, CommandList&, const std::remove_cvref_t<Parameters>&>
    PassHandle AddRecordPass(
        std::string_view name,
        Parameters&&     parameters,
        SetupCallback    policy_setup,
        Record&&         record,
        PassRecordPolicy policy = PassRecordPolicy::ParallelAllowed
    );

    // Compilation, frontend recording execution, and diagnostics.
    /**
     * Compiles declarations without emitting barriers or recording RHI commands.
     * Resource versions follow declaration order; execution follows the compiled dependencies.
     */
    // Dump always includes execution metadata. Full edge reasons require Enabled here;
    // Dump never recompiles a graph to recover uncaptured explanations.
    bool Compile(DependencyDiagnostics diagnostics = DependencyDiagnostics::Disabled);

    /**
     * Records compatible consecutive passes into shared private streams and
     * publishes sources in compiled order. GPU hazards do not order CPU recording; Serial policy joins the
     * previous group before executing on the caller. Every producer is joined
     * before returning, including failures.
     */
    bool ExecuteFrontendRecordingPlan(
        const RecordingSourceSetupCallback& configure_recording_source = {},
        bool                                parallel_recording_enabled = true,
        const FrontendSourcePublisher&      publish_frontend_sources   = {},
        const ActiveRecordingOptions&       active_recording           = DefaultActiveRecordingOptions(),
        const GpuProfilingOptions&          gpu_profiling              = DefaultGpuProfilingOptions(),
        RenderGraphRecordingProfile*         recording_profile          = nullptr
    );

    /**
     * Records serial regions into shared private CommandLists, partitions
     * parallel regions by recording workload, joins all producers, then appends those frontend
     * streams to one caller-owned Graphics CommandList in compiled order.
     * The destination retains the lowered import, pass and export barriers.
     *
     * Compiled recording also materializes transient slots from the existing
     * completion-safe allocator. Their graph bindings are released after recording;
     * the appended stream retains their owners until completion. Multi-queue
     * execution remains on ExecuteFrontendRecordingPlan's RHI handoff path.
     */
    bool RecordAndMergeFrontendCommands(
        CommandList&                   command_list,
        bool                           parallel_recording_enabled = true,
        const GpuProfilingOptions&     gpu_profiling              = DefaultGpuProfilingOptions(),
        RenderGraphTransientAllocator* transient_allocator        = nullptr,
        RenderGraphRecordingProfile*   recording_profile           = nullptr
    );

    [[nodiscard]] bool IsCompiled() const {
        return compiled;
    }

    [[nodiscard]] const std::string& GetCompileError() const {
        return compile_error;
    }

    /** Returns immutable compiler metadata; see CompiledPlan's contract. */
    [[nodiscard]] const CompiledPlan& GetCompiledPlan() const {
        return compiled_plan;
    }

    [[nodiscard]] const QueueTopology& GetQueueTopology() const {
        return queue_topology;
    }

    /** Deterministic text dump of passes, typed accesses, edges, versions and lifetimes. */
    [[nodiscard]] std::string Dump() const;

private:
    friend class RenderGraphCompiler;
    friend class RenderGraphLowering;
    friend class RenderGraphTransientAllocator;
    friend class RenderGraphAsyncSetupTestAccess;

    enum class SetupFaultForTesting : uint8 {
        None               = 0,
        BatchOwnerCreate   = 1 << 0,
        BatchRuntimeCreate = 1 << 1,
        TaskDispatchThrows = 1 << 2,
        FailureDiagnostic  = 1 << 3,
    };

    enum class GpuProfileBindOutcome : uint8 {
        Bound,
        Dropped,
        Failed,
    };

    struct AccessDeclaration {
        ResourceHandle resource{};
        AccessMode     mode = AccessMode::Read;
        ResourceRange  range{};
        ResourceState  state{};
        bool           typed          = false;
        bool           explicit_state = false;
    };

    struct StateDeclaration {
        ResourceRange range{};
        ResourceState state{};
        QueueRole     queue           = QueueRole::Ignore;
        AccessMode    boundary_access = AccessMode::None;

        friend bool operator==(const StateDeclaration&, const StateDeclaration&) = default;
    };

    struct ResourceDeclaration {
        std::string                           name{};
        std::vector<std::string>              aliases{};
        ResourceKind                          kind              = ResourceKind::Token;
        const void*                           physical_identity = nullptr;
        TextureRef                            physical_texture{};
        BufferRef                             physical_buffer{};
        TextureDesc                           texture_desc{};
        BufferDesc                            buffer_desc{};
        std::optional<RGTransientTextureDesc> transient_texture_desc{};
        std::optional<RGTransientBufferDesc>  transient_buffer_desc{};
        bool                                  typed_desc              = false;
        bool                                  imported                = false;
        bool                                  exported                = false;
        bool                                  whole_resource_exported = false;
        std::vector<StateDeclaration>         initial_states{};
        std::vector<StateDeclaration>         final_states{};
    };

    struct PassDeclaration {
        std::string                    name{};
        std::vector<AccessDeclaration> accesses{};
        std::vector<ResourceHandle>    references{};
        std::vector<PassHandle>        explicit_dependencies{};
        RecordCallback                 record{};
        std::shared_ptr<ExternalPass>  external{};
        ExecutionDomain                domain{};
        bool                           side_effect        = false;
        PassRecordPolicy               record_policy      = PassRecordPolicy::ParallelAllowed;
        uint32                         recording_workload = 1;
        ERHITranslateExecutionClass    translate_execution_class{ERHITranslateExecutionClass::Parallel};
    };

    struct SetupPassDeclaration {
        std::string                           name{};
        std::vector<uint32>                   dependencies{};
        SetupPassSafety                       safety = SetupPassSafety::Restricted;
        std::function<void()>                 execute{};
        std::function<void(std::string_view)> fail{};
        std::function<void(std::string_view)> annotate_failure{};
    };

    struct SetupBatchState;
    struct RecordingTimings;
    bool RecordPlan(
        CommandList* destination,
        GraphicsExecution* graphics_execution,
        const RecordingSourceSetupCallback& configure_recording_source,
        bool parallel_recording_enabled,
        const FrontendSourcePublisher& publish_frontend_sources,
        const ActiveRecordingOptions& active_recording,
        const GpuProfilingOptions& gpu_profiling,
        RenderGraphRecordingProfile* recording_profile
    );

    // Internal declaration and boundary helpers.
    ResourceHandle ImportInternal(
        std::string_view   name,
        ResourceKind       kind,
        const void*        physical_identity,
        const TextureDesc* texture_desc,
        const BufferDesc*  buffer_desc
    );
    ResourceHandle CreateTransientInternal(
        std::string_view   name,
        ResourceKind       kind,
        const TextureDesc* texture_desc,
        const BufferDesc*  buffer_desc
    );
    void AddAccess(
        uint32         pass_index,
        ResourceHandle resource,
        AccessMode     mode,
        ResourceRange  range,
        ResourceState  state,
        bool           typed,
        bool           explicit_state
    );
    void AddStateDeclaration(
        ResourceHandle resource,
        ResourceRange  range,
        ResourceState  state,
        QueueRole      queue,
        AccessMode     boundary_access,
        bool           initial
    );
    bool MarkExported(ResourceHandle resource, bool whole_resource);
    void ReleaseNonExportedTransientBindings() noexcept;
    void AddDependency(uint32 pass_index, PassHandle dependency);
    void AddReference(uint32 pass_index, ResourceHandle resource);
    void MarkSideEffect(uint32 pass_index);
    void SetExecutionDomain(uint32 pass_index, QueueRole queue, GpuWorkType work);
    void SetPassTranslateExecutionClass(uint32 pass_index, ERHITranslateExecutionClass execution_class);

    // Async setup pass orchestration.
    SetupPassHandle RegisterSetupPass(
        std::string_view                      setup_name,
        std::span<const SetupPassHandle>      dependencies,
        SetupPassSafety                       safety,
        std::function<void()>                 execute,
        std::function<void(std::string_view)> fail,
        std::function<void(std::string_view)> annotate_failure
    );
    void DispatchSetupPassesAsync();
    void FailUndispatchedSetupPasses(std::string_view reason) noexcept;
    bool WaitSetupPasses(std::string& error) noexcept;

    // Compile state and execution metadata helpers.
    bool InvalidateCompile();
    bool FailCompile(std::string message);

    [[nodiscard]] ExecutedPassInfo MakeExecutedPassInfo(PassHandle pass) const;
    GpuProfileBindOutcome          BindGpuProfileSource(
        const GpuProfilingOptions& options,
        const ExecutedPassInfo&    pass_info,
        CommandList&               command_list,
        RHIQueueBinding            queue_binding,
        uint64                     source_order
    );

    [[nodiscard]] bool IsValidResource(ResourceHandle resource) const;
    [[nodiscard]] bool IsValidPass(PassHandle pass) const;

    struct ResourceNameHash {
        using is_transparent = void;

        size_t operator()(std::string_view value) const noexcept {
            return std::hash<std::string_view>{}(value);
        }
    };

    // Graph identity and declared topology/resources/passes.
    std::string                      name{};
    uint64                           graph_id = InvalidGraphId;
    QueueTopology                    queue_topology{};
    std::vector<ResourceDeclaration> resources{};
    // Graph-local declaration indexes. Names include aliases; only imports
    // have a physical identity while declarations remain mutable.
    std::unordered_map<std::string, uint32, ResourceNameHash, std::equal_to<>> resource_names{};
    std::unordered_map<const void*, uint32>                                    imported_resource_ids{};
    std::vector<PassDeclaration>                                               passes{};

    // Async CPU setup pass state and test fault injection hooks.
    std::vector<SetupPassDeclaration> setup_passes{};
    SharedPtr<SetupBatchState>        setup_batch{};
    bool                              setup_dispatched          = false;
    bool                              setup_failed_before_batch = false;
    uint8                             setup_faults_for_testing  = 0;

    // Compilation diagnostics, compiled IR, and execution flags.
    CompiledPlan             compiled_plan{};
    std::vector<std::string> declaration_errors{};
    std::string              compile_error{};
    bool                     compiled = false;
    bool                     executed = false;
};

} // namespace Moer::Render

#include "RenderGraphPassParameters.h"
#include "RenderGraphSetup.h"
