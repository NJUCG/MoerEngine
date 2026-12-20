#include "rendergraph/RenderGraphResourcePool.h"
#include "misc/Types.h"
#include "rendergraph/RenderGraph.h"
#include "rendergraph/RenderGraphLowering.h"

#include <algorithm>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace Moer::Render;

class TestSuite {
public:
    void Check(bool condition, std::string_view test, std::string_view message) {
        if (condition) {
            return;
        }
        ++failures;
        std::cerr << "[FAIL] " << test << ": " << message << '\n';
    }

    [[nodiscard]] int FailureCount() const {
        return failures;
    }

private:
    int failures = 0;
};

class FakeTexture final : public Texture {
public:
    explicit FakeTexture(const RGTransientTextureDesc& desc) :
        Texture(MakeInfo(desc)) {}

    Moer::uint32 GetMipByteSize(Moer::uint32) const override {
        return 4;
    }

    void SetName(std::string_view value) override {
        name.assign(value);
    }

private:
    static TextureInfo MakeInfo(const RGTransientTextureDesc& desc) {
        TextureInfo info{};
        info.dimension    = desc.dimension;
        info.usage        = desc.usage;
        info.format       = desc.format;
        info.extent       = {static_cast<int>(desc.extent.x), static_cast<int>(desc.extent.y)};
        info.depth        = static_cast<Moer::uint16>(desc.extent.z);
        info.array_size   = static_cast<Moer::uint16>(desc.PhysicalLayerCount());
        info.num_mips     = static_cast<Moer::uint8>(desc.mip_count);
        info.aspect_flags = desc.aspect_flags;
        return info;
    }

    std::string name{};
};

class FakeBuffer final : public Buffer {
public:
    explicit FakeBuffer(const RGTransientBufferDesc& desc) :
        Buffer(BufferInfo{
            desc.element_count,
            desc.stride,
            desc.usage,
            desc.format
        }) {}

    void SetName(std::string_view value) override {
        name.assign(value);
    }

private:
    std::string name{};
};

struct FactoryProbe {
    Moer::uint32 textures = 0;
    Moer::uint32 buffers  = 0;

    RenderGraphResourcePool MakePool(Moer::uint32 retire_after_idle_frames = 3) {
        return RenderGraphResourcePool(
            retire_after_idle_frames,
            [this](std::string_view, const RGTransientTextureDesc& desc) {
                ++textures;
                return TextureRef{MoerNew(FakeTexture)(desc)};
            },
            [this](std::string_view, const RGTransientBufferDesc& desc) {
                ++buffers;
                return BufferRef{MoerNew(FakeBuffer)(desc)};
            }
        );
    }
};

const RGTransientBufferDesc kBufferDesc{
    .element_count = 64,
    .stride        = 4,
    .usage         = EBufferUsageFlags::TRANSFER_DST |
                     EBufferUsageFlags::TRANSFER_SRC,
};

const RGTransientTextureDesc kTextureDesc{
    .dimension     = ETextureDimension::TEX_2D,
    .extent        = Extent3D(16, 16, 1),
    .format        = PF_R8G8B8A8_UNORM,
    .usage         = ETextureUsageFlags::TRANSFER_DST |
                     ETextureUsageFlags::TRANSFER_SRC,
    .aspect_flags  = ETextureAspectFlags::COLOR,
    .mip_count     = 1,
    .array_size    = 1,
};

void InvokeCallbacks(Moer::Array<std::function<void()>>& callbacks) {
    for (auto& callback : callbacks) {
        if (callback) {
            callback();
        }
    }
    callbacks.clear();
}

void CompleteSource(RHIRecordingSource& source) {
    CmdSubmit submit = source.command_list->FinishRecording();
    InvokeCallbacks(submit.callbacks);
    InvokeCallbacks(submit.success_callbacks);
    source.command_list.reset();
}

void CompleteSources(Moer::Array<RHIRecordingSource>& sources) {
    for (auto& source : sources) {
        CompleteSource(source);
    }
    sources.clear();
}

void TestTextureAspectDescriptorValidation(TestSuite& suite) {
    constexpr std::string_view test =
        "transient texture aspects match the physical format";
    auto depth_stencil = kTextureDesc;
    depth_stencil.format = PF_D32_SFLOAT_S8_UINT;
    depth_stencil.usage  = ETextureUsageFlags::DEPTH_STENCIL_ATTACHMENT;
    depth_stencil.aspect_flags =
        ETextureAspectFlags::DEPTH_SLICE |
        ETextureAspectFlags::STENCIL_SLICE;
    suite.Check(
        depth_stencil.IsValid(),
        test,
        "a complete depth-stencil descriptor was rejected"
    );

    auto depth_only_view = depth_stencil;
    depth_only_view.aspect_flags = ETextureAspectFlags::DEPTH_SLICE;
    suite.Check(
        depth_only_view.IsValid(),
        test,
        "a depth-only view of a depth-stencil format was rejected"
    );

    auto stencil = kTextureDesc;
    stencil.format       = PF_S8_UINT;
    stencil.usage        = ETextureUsageFlags::DEPTH_STENCIL_ATTACHMENT;
    stencil.aspect_flags = ETextureAspectFlags::STENCIL_SLICE;
    suite.Check(
        stencil.IsValid(),
        test,
        "a stencil-only descriptor was rejected"
    );

    auto stencil_on_depth = depth_stencil;
    stencil_on_depth.format       = PF_D32_SFLOAT;
    stencil_on_depth.aspect_flags = ETextureAspectFlags::STENCIL_SLICE;
    suite.Check(
        !stencil_on_depth.IsValid(),
        test,
        "a stencil aspect was accepted for a depth-only format"
    );

    auto color_as_depth = kTextureDesc;
    color_as_depth.aspect_flags = ETextureAspectFlags::DEPTH_SLICE;
    suite.Check(
        !color_as_depth.IsValid(),
        test,
        "a color format was accepted with a depth aspect"
    );
}

void RejectSources(Moer::Array<RHIRecordingSource>& sources) {
    for (auto& source : sources) {
        auto callbacks =
            source.command_list->DrainOrdinaryCallbacksForRejection();
        InvokeCallbacks(callbacks);
        source.command_list.reset();
    }
    sources.clear();
}

void TestPoolReuseAndIdleRetirement(TestSuite& suite) {
    constexpr std::string_view test = "pool reuse and idle retirement";
    FactoryProbe probe{};
    auto         pool = probe.MakePool(1);

    BufferRef first = pool.AcquireBuffer("First", kBufferDesc);
    Buffer*   first_identity = first.Get();
    BufferRef concurrent = pool.AcquireBuffer("Concurrent", kBufferDesc);
    suite.Check(
        first_identity != concurrent.Get() && probe.buffers == 2,
        test,
        "an in-use allocation was reused"
    );

    first = {};
    BufferRef reused = pool.AcquireBuffer("Reused", kBufferDesc);
    suite.Check(
        reused.Get() == first_identity && probe.buffers == 2,
        test,
        "an idle descriptor-exact allocation was not reused"
    );

    concurrent = {};
    reused     = {};
    pool.Tick();
    suite.Check(pool.BufferCount() == 2, test, "pool retired resources one frame too early");
    pool.Tick();
    suite.Check(pool.BufferCount() == 0, test, "pool did not retire idle resources");
}

void TestActiveTransientLifetimeIsCompletionOwned(TestSuite& suite) {
    constexpr std::string_view test =
        "active transient lifetime is completion owned";
    FactoryProbe probe{};
    auto         pool = probe.MakePool();
    RenderGraphTransientAllocator allocator(pool);
    Buffer* recorded_identity = nullptr;
    Moer::Array<RHIRecordingSource> published{};

    RenderGraph graph("TransientCompletionOwnership");
    const auto transient = graph.CreateTransientBuffer("Scratch", kBufferDesc);
    graph.AddRecordPass(
        "WriteScratch",
        [=](RenderGraph::PassBuilder& builder) {
            builder.Write(
                       transient,
                       RenderGraph::BufferAccessType::TransferDestination
            )
                .SideEffect();
        },
        [&](CommandList&) {
            recorded_identity = graph.GetPhysicalBuffer(transient).Get();
        },
        RenderGraph::PassRecordPolicy::Serial
    );

    const bool compiled = graph.Compile();
    suite.Check(compiled, test, graph.GetCompileError());
    const auto& compiled_resource =
        graph.GetCompiledPlan().resources[transient.handle.resource_id];
    suite.Check(
        compiled_resource.transient_slot !=
                RenderGraph::InvalidIndex &&
            compiled_resource.first_use == 0 &&
            compiled_resource.last_use == 0,
        test,
        "compiler did not publish a transient allocation slot/lifetime"
    );

    const bool executed = graph.ExecuteFrontendRecordingPlan(
        {},
        false,
        [&](Moer::Array<RHIRecordingSource>&& sources) {
            published = std::move(sources);
        },
        RenderGraph::ActiveRecordingOptions{
            .enabled             = true,
            .transient_allocator = &allocator,
        }
    );
    suite.Check(executed, test, graph.GetCompileError());
    suite.Check(
        recorded_identity != nullptr && published.size() == 1,
        test,
        "transient pass did not receive its physical allocation"
    );
    suite.Check(
        !graph.GetPhysicalBuffer(transient).IsValid(),
        test,
        "non-exported graph ownership was not released after recording"
    );
    suite.Check(
        pool.BufferCount() == 1 && pool.AvailableBufferCount() == 0,
        test,
        "pool exposed an in-flight completion-owned allocation"
    );

    CompleteSources(published);
    suite.Check(
        pool.AvailableBufferCount() == 1,
        test,
        "completion callbacks did not return the allocation to the pool"
    );
    BufferRef reused = pool.AcquireBuffer("NextFrame", kBufferDesc);
    suite.Check(
        reused.Get() == recorded_identity && probe.buffers == 1,
        test,
        "the next completed frame did not reuse the physical allocation"
    );
}

void TestRejectedProducerRetiresThroughOrdinaryCallbacks(TestSuite& suite) {
    constexpr std::string_view test =
        "rejected producer retires through ordinary callbacks";
    FactoryProbe probe{};
    auto         pool = probe.MakePool();
    RenderGraphTransientAllocator allocator(pool);
    Moer::Array<RHIRecordingSource> published{};

    RenderGraph graph("TransientRejectedProducer");
    const auto transient = graph.CreateTransientBuffer("Scratch", kBufferDesc);
    graph.AddRecordPass(
        "FailScratch",
        [=](RenderGraph::PassBuilder& builder) {
            builder.Write(
                       transient,
                       RenderGraph::BufferAccessType::TransferDestination
            )
                .SideEffect();
        },
        [](CommandList&) {
            throw std::runtime_error("injected record failure");
        },
        RenderGraph::PassRecordPolicy::Serial
    );

    const bool compiled = graph.Compile();
    suite.Check(compiled, test, graph.GetCompileError());
    const bool executed = graph.ExecuteFrontendRecordingPlan(
        {},
        false,
        [&](Moer::Array<RHIRecordingSource>&& sources) {
            published = std::move(sources);
        },
        RenderGraph::ActiveRecordingOptions{
            .enabled             = true,
            .transient_allocator = &allocator,
        }
    );
    suite.Check(!executed, test, "injected record failure unexpectedly committed");
    suite.Check(
        published.size() == 1 && pool.AvailableBufferCount() == 0,
        test,
        "failed producer lost completion ownership before rejection cleanup"
    );

    RejectSources(published);
    suite.Check(
        pool.AvailableBufferCount() == 1,
        test,
        "ordinary rejection callbacks did not retire the allocation"
    );
}

void TestUnusedTransientDoesNotAllocate(TestSuite& suite) {
    constexpr std::string_view test = "unused transient does not allocate";
    FactoryProbe probe{};
    auto         pool = probe.MakePool();
    RenderGraphTransientAllocator allocator(pool);
    Moer::Array<RHIRecordingSource> published{};

    RenderGraph graph("UnusedTransient");
    (void)graph.CreateTransientBuffer("Unused", kBufferDesc);
    BufferRef imported_physical = MoerNew(FakeBuffer)(kBufferDesc);
    const auto imported = graph.ImportBuffer(
        "Imported",
        imported_physical,
        RenderGraph::BufferDesc{.byte_size = kBufferDesc.ByteSize()}
    );
    graph.SetInitialState(
        imported,
        RenderGraph::BufferBoundary::Undefined,
        RenderGraph::QueueRole::Ignore,
        RenderGraph::AccessMode::None
    );
    graph.AddRecordPass(
        "SideEffectOnly",
        [=](RenderGraph::PassBuilder& builder) {
            builder.Write(
                       imported,
                       RenderGraph::BufferAccessType::TransferDestination
            )
                .SideEffect();
        },
        [](CommandList&) {},
        RenderGraph::PassRecordPolicy::Serial
    );
    graph.Export(
        imported,
        RenderGraph::BufferAccessType::TransferSource,
        RenderGraph::QueueRole::Graphics,
        RenderGraph::AccessMode::Read
    );

    const bool compiled = graph.Compile();
    suite.Check(compiled, test, graph.GetCompileError());
    const bool executed = graph.ExecuteFrontendRecordingPlan(
        {},
        false,
        [&](Moer::Array<RHIRecordingSource>&& sources) {
            published = std::move(sources);
        },
        RenderGraph::ActiveRecordingOptions{
            .enabled             = true,
            .transient_allocator = &allocator,
        }
    );
    suite.Check(executed, test, graph.GetCompileError());
    suite.Check(
        probe.buffers == 0 && pool.BufferCount() == 0,
        test,
        "unused transient resource was physically allocated"
    );
    CompleteSources(published);
}

void TestNonOverlappingBuffersAliasUntilEveryCompletion(TestSuite& suite) {
    constexpr std::string_view test =
        "non-overlapping buffers alias until every completion";
    FactoryProbe probe{};
    auto         pool = probe.MakePool();
    RenderGraphTransientAllocator allocator(pool);
    Moer::Array<RHIRecordingSource> published{};
    Buffer* first_identity  = nullptr;
    Buffer* second_identity = nullptr;

    RenderGraph graph("TransientBufferAlias");
    const auto first  = graph.CreateTransientBuffer("First", kBufferDesc);
    const auto second = graph.CreateTransientBuffer("Second", kBufferDesc);
    const auto  first_pass = graph.AddRecordPass(
        "WriteFirst",
        [=](RenderGraph::PassBuilder& builder) {
            builder.Write(
                       first,
                       RenderGraph::BufferAccessType::TransferDestination
            )
                .SideEffect();
        },
        [&](CommandList&) {
            first_identity = graph.GetPhysicalBuffer(first).Get();
        },
        RenderGraph::PassRecordPolicy::ParallelAllowed
    );
    const auto second_pass = graph.AddRecordPass(
        "WriteSecond",
        [=](RenderGraph::PassBuilder& builder) {
            builder.Write(
                       second,
                       RenderGraph::BufferAccessType::TransferDestination
            )
                // This fixture requires two independent completion owners.
                .SideEffect().TranslateSerialControl();
        },
        [&](CommandList&) {
            second_identity = graph.GetPhysicalBuffer(second).Get();
        },
        RenderGraph::PassRecordPolicy::ParallelAllowed
    );

    suite.Check(graph.Compile() && !graph.GetCompiledPlan().dependency_reasons &&
                    !graph.GetCompiledPlan().alias_boundaries.empty(),
                test, "transient alias validation must succeed without captured reasons");
    const bool compiled = graph.Compile(RenderGraph::DependencyDiagnostics::Enabled);
    suite.Check(compiled, test, graph.GetCompileError());
    if (!compiled) {
        return;
    }

    const auto& plan = graph.GetCompiledPlan();
    const auto first_slot =
        plan.resources[first.handle.resource_id].transient_slot;
    const auto second_slot =
        plan.resources[second.handle.resource_id].transient_slot;
    suite.Check(
        first_slot != RenderGraph::InvalidIndex &&
            first_slot == second_slot && plan.alias_boundaries.size() == 1,
        test,
        "compiler did not color non-overlapping descriptor-exact buffers into one slot"
    );

    if (!plan.alias_boundaries.empty()) {
        const auto& alias = plan.alias_boundaries.front();
        suite.Check(
                alias.predecessor_resource == first.handle &&
                alias.successor_resource == second.handle &&
                alias.primary_src_pass == first_pass &&
                alias.source_frontier ==
                    std::vector<RenderGraph::PassHandle>{first_pass} &&
                alias.dst_pass == second_pass &&
                alias.barrier_index < plan.barriers.size(),
            test,
            "compiled alias boundary does not name the expected resources and passes"
        );
        if (alias.barrier_index < plan.barriers.size()) {
            const auto& barrier = plan.barriers[alias.barrier_index];
            suite.Check(
                barrier.transient_alias &&
                    barrier.src_pass == first_pass &&
                    barrier.dst_pass == second_pass &&
                    barrier.before_state ==
                        RenderGraph::ResourceState{RenderGraph::BufferAccessType::TransferDestination} &&
                    barrier.after_state ==
                        RenderGraph::ResourceState{RenderGraph::BufferAccessType::TransferDestination} &&
                    barrier.memory_dependency &&
                    barrier.execution_dependency &&
                    !barrier.discard_previous_contents &&
                    barrier.sources.size() == 1,
                test,
                "alias boundary was not lowered to a predecessor-aware memory barrier"
            );
        }
    }

    const bool has_alias_edge = std::any_of(
        plan.edges.begin(),
        plan.edges.end(),
        [&](const RenderGraph::CompiledEdge& edge) {
            return edge.src == first_pass && edge.dst == second_pass &&
                   std::any_of(
                       plan.GetDependencyReasons(edge.src, edge.dst).begin(),
                       plan.GetDependencyReasons(edge.src, edge.dst).end(),
                       [](const RenderGraph::CompiledDependencyReason& entry) {
                           return entry.reason.kind ==
                                  RenderGraph::EdgeReasonKind::TransientAlias;
                       }
                   );
        }
    );
    suite.Check(
        has_alias_edge,
        test,
        "alias reuse did not become a formal compiled dependency"
    );

    const bool executed = graph.ExecuteFrontendRecordingPlan(
        {},
        false,
        [&](Moer::Array<RHIRecordingSource>&& sources) {
            published = std::move(sources);
        },
        RenderGraph::ActiveRecordingOptions{
            .enabled             = true,
            .transient_allocator = &allocator,
        }
    );
    suite.Check(executed, test, graph.GetCompileError());
    suite.Check(
        first_identity != nullptr && first_identity == second_identity &&
            probe.buffers == 1 && published.size() == 2,
        test,
        "logical aliases did not receive one physical buffer"
    );
    suite.Check(
        pool.AvailableBufferCount() == 0,
        test,
        "aliased allocation became reusable before completion"
    );

    if (published.size() == 2) {
        CompleteSource(published[0]);
        suite.Check(
            pool.AvailableBufferCount() == 0,
            test,
            "first owner completion released an allocation still owned by its alias"
        );
        CompleteSource(published[1]);
        suite.Check(
            pool.AvailableBufferCount() == 1,
            test,
            "allocation did not return after every aliased owner completed"
        );
    }
    published.clear();
}

void TestUnsafeAliasCasesRemainDistinct(TestSuite& suite) {
    constexpr std::string_view overlap_test =
        "overlapping transient lifetimes remain distinct";
    {
        FactoryProbe probe{};
        auto         pool = probe.MakePool();
        RenderGraphTransientAllocator allocator(pool);
        RenderGraph graph("OverlappingTransientBuffers");
        const auto first  = graph.CreateTransientBuffer("First", kBufferDesc);
        const auto second = graph.CreateTransientBuffer("Second", kBufferDesc);
        graph.AddRecordPass(
            "WriteFirst",
            [=](RenderGraph::PassBuilder& builder) {
                builder.Write(
                           first,
                           RenderGraph::BufferAccessType::TransferDestination
                )
                    .SideEffect();
            },
            [](CommandList&) {},
            RenderGraph::PassRecordPolicy::Serial
        );
        graph.AddRecordPass(
            "WriteSecond",
            [=](RenderGraph::PassBuilder& builder) {
                builder.Write(
                           second,
                           RenderGraph::BufferAccessType::TransferDestination
                )
                    .SideEffect();
            },
            [](CommandList&) {},
            RenderGraph::PassRecordPolicy::Serial
        );
        graph.AddRecordPass(
            "ReadFirst",
            [=](RenderGraph::PassBuilder& builder) {
                builder.Read(
                           first,
                           RenderGraph::BufferAccessType::TransferSource
                )
                    .SideEffect();
            },
            [](CommandList&) {},
            RenderGraph::PassRecordPolicy::Serial
        );

        const bool compiled = graph.Compile();
        suite.Check(compiled, overlap_test, graph.GetCompileError());
        if (compiled) {
            const auto& plan = graph.GetCompiledPlan();
            suite.Check(
                plan.resources[first.handle.resource_id].transient_slot !=
                    plan.resources[second.handle.resource_id].transient_slot &&
                    plan.alias_boundaries.empty(),
                overlap_test,
                "overlapping lifetimes were assigned one physical slot"
            );
            std::string error{};
            suite.Check(
                allocator.Prepare(graph, error),
                overlap_test,
                error
            );
            suite.Check(
                graph.GetPhysicalBuffer(first).Get() !=
                        graph.GetPhysicalBuffer(second).Get() &&
                    pool.BufferCount() == 2,
                overlap_test,
                "allocator collapsed distinct overlapping slots"
            );
            allocator.ReleaseNonExported(graph);
        }
    }

    constexpr std::string_view descriptor_test =
        "incompatible transient descriptors remain distinct";
    {
        RenderGraph graph("IncompatibleTransientBuffers");
        auto larger_desc = kBufferDesc;
        larger_desc.element_count *= 2;
        const auto first  = graph.CreateTransientBuffer("First", kBufferDesc);
        const auto second = graph.CreateTransientBuffer("Second", larger_desc);
        graph.AddRecordPass(
            "WriteFirst",
            [=](RenderGraph::PassBuilder& builder) {
                builder.Write(
                           first,
                           RenderGraph::BufferAccessType::TransferDestination
                )
                    .SideEffect();
            },
            [](CommandList&) {},
            RenderGraph::PassRecordPolicy::Serial
        );
        graph.AddRecordPass(
            "WriteSecond",
            [=](RenderGraph::PassBuilder& builder) {
                builder.Write(
                           second,
                           RenderGraph::BufferAccessType::TransferDestination
                )
                    .SideEffect();
            },
            [](CommandList&) {},
            RenderGraph::PassRecordPolicy::Serial
        );

        const bool compiled = graph.Compile();
        suite.Check(compiled, descriptor_test, graph.GetCompileError());
        if (compiled) {
            const auto& plan = graph.GetCompiledPlan();
            suite.Check(
                plan.resources[first.handle.resource_id].transient_slot !=
                    plan.resources[second.handle.resource_id].transient_slot &&
                    plan.alias_boundaries.empty(),
                descriptor_test,
                "descriptor-incompatible resources shared a transient slot"
            );
        }
    }

    constexpr std::string_view export_test =
        "exported transient resources do not alias";
    {
        RenderGraph graph("ExportedTransientBuffer");
        const auto exported =
            graph.CreateTransientBuffer("Exported", kBufferDesc);
        const auto later = graph.CreateTransientBuffer("Later", kBufferDesc);
        graph.AddRecordPass(
            "WriteExported",
            [=](RenderGraph::PassBuilder& builder) {
                builder.Write(
                           exported,
                           RenderGraph::BufferAccessType::TransferDestination
                )
                    .SideEffect();
            },
            [](CommandList&) {},
            RenderGraph::PassRecordPolicy::Serial
        );
        graph.AddRecordPass(
            "WriteLater",
            [=](RenderGraph::PassBuilder& builder) {
                builder.Write(
                           later,
                           RenderGraph::BufferAccessType::TransferDestination
                )
                    .SideEffect();
            },
            [](CommandList&) {},
            RenderGraph::PassRecordPolicy::Serial
        );
        graph.Export(
            exported,
            RenderGraph::BufferAccessType::TransferSource,
            RenderGraph::QueueRole::Graphics,
            RenderGraph::AccessMode::Read
        );

        const bool compiled = graph.Compile();
        suite.Check(compiled, export_test, graph.GetCompileError());
        if (compiled) {
            const auto& plan = graph.GetCompiledPlan();
            suite.Check(
                plan.resources[exported.handle.resource_id].transient_slot !=
                    plan.resources[later.handle.resource_id].transient_slot &&
                    plan.alias_boundaries.empty(),
                export_test,
                "an exported resource was reused by a later transient"
            );
        }
    }

    constexpr std::string_view reference_test =
        "opaque transient references disable aliasing";
    {
        RenderGraph graph("ReferencedTransientBuffer");
        const auto referenced =
            graph.CreateTransientBuffer("Referenced", kBufferDesc);
        const auto later =
            graph.CreateTransientBuffer("Later", kBufferDesc);
        graph.AddRecordPass(
            "WriteReferenced",
            [=](RenderGraph::PassBuilder& builder) {
                builder.Write(
                           referenced,
                           RenderGraph::BufferAccessType::TransferDestination
                )
                    .SideEffect();
            },
            [](CommandList&) {},
            RenderGraph::PassRecordPolicy::Serial
        );
        graph.AddRecordPass(
            "ReferenceOnly",
            [=](RenderGraph::PassBuilder& builder) {
                builder.Reference(referenced).SideEffect();
            },
            [](CommandList&) {},
            RenderGraph::PassRecordPolicy::Serial
        );
        graph.AddRecordPass(
            "WriteLater",
            [=](RenderGraph::PassBuilder& builder) {
                builder.Write(
                           later,
                           RenderGraph::BufferAccessType::TransferDestination
                )
                    .SideEffect();
            },
            [](CommandList&) {},
            RenderGraph::PassRecordPolicy::Serial
        );

        const bool compiled = graph.Compile();
        suite.Check(compiled, reference_test, graph.GetCompileError());
        if (compiled) {
            const auto& plan = graph.GetCompiledPlan();
            suite.Check(
                plan.resources[referenced.handle.resource_id].transient_slot !=
                    plan.resources[later.handle.resource_id].transient_slot &&
                    plan.alias_boundaries.empty(),
                reference_test,
                "opaque Reference lifetime was reused by a later transient"
            );
        }
    }
}

void TestNonOverlappingTexturesAlias(TestSuite& suite) {
    constexpr std::string_view test =
        "non-overlapping textures use one descriptor-exact allocation";
    FactoryProbe probe{};
    auto         pool = probe.MakePool();
    RenderGraphTransientAllocator allocator(pool);
    RenderGraph graph("TransientTextureAlias");
    const auto first  = graph.CreateTransientTexture("First", kTextureDesc);
    const auto second = graph.CreateTransientTexture("Second", kTextureDesc);
    graph.AddRecordPass(
        "WriteFirst",
        [=](RenderGraph::PassBuilder& builder) {
            builder.Write(
                       first,
                       RenderGraph::TextureAccessType::TransferDestination
            )
                .SideEffect();
        },
        [](CommandList&) {},
        RenderGraph::PassRecordPolicy::Serial
    );
    graph.AddRecordPass(
        "WriteSecond",
        [=](RenderGraph::PassBuilder& builder) {
            builder.Write(
                       second,
                       RenderGraph::TextureAccessType::TransferDestination
            )
                .SideEffect();
        },
        [](CommandList&) {},
        RenderGraph::PassRecordPolicy::Serial
    );

    const bool compiled = graph.Compile();
    suite.Check(compiled, test, graph.GetCompileError());
    if (!compiled) {
        return;
    }
    const auto& plan = graph.GetCompiledPlan();
    suite.Check(
        plan.resources[first.handle.resource_id].transient_slot ==
                plan.resources[second.handle.resource_id].transient_slot &&
            plan.alias_boundaries.size() == 1,
        test,
        "compiler did not alias compatible whole textures"
    );
    std::string error{};
    suite.Check(allocator.Prepare(graph, error), test, error);
    suite.Check(
        graph.GetPhysicalTexture(first).Get() ==
                graph.GetPhysicalTexture(second).Get() &&
            probe.textures == 1,
        test,
        "allocator did not materialize the texture alias slot once"
    );
    allocator.ReleaseNonExported(graph);
}

void TestAliasBarrierCoversCompleteReaderFrontier(TestSuite& suite) {
    constexpr std::string_view test =
        "alias barrier covers complete reader frontier";
    RenderGraph graph("TransientAliasReaderFrontier");
    const auto first  = graph.CreateTransientBuffer("First", kBufferDesc);
    const auto second = graph.CreateTransientBuffer("Second", kBufferDesc);
    graph.AddRecordPass(
        "WriteFirst",
        [=](RenderGraph::PassBuilder& builder) {
            builder.ExecuteOn(
                       RenderGraph::QueueRole::Graphics,
                       RenderGraph::GpuWorkType::Transfer
            )
                .Write(
                    first,
                    RenderGraph::BufferAccessType::TransferDestination
                )
                .SideEffect();
        },
        [](CommandList&) {},
        RenderGraph::PassRecordPolicy::Serial
    );
    const auto ray_reader = graph.AddRecordPass(
        "RayReadFirst",
        [=](RenderGraph::PassBuilder& builder) {
            builder.ExecuteOn(
                       RenderGraph::QueueRole::Graphics,
                       RenderGraph::GpuWorkType::RayTracing
            )
                .Read(
                    first,
                    RenderGraph::BufferAccessType::ShaderRead
                )
                .SideEffect();
        },
        [](CommandList&) {},
        RenderGraph::PassRecordPolicy::Serial
    );
    const auto graphics_reader = graph.AddRecordPass(
        "GraphicsReadFirst",
        [=](RenderGraph::PassBuilder& builder) {
            builder.ExecuteOn(
                       RenderGraph::QueueRole::Graphics,
                       RenderGraph::GpuWorkType::Graphics
            )
                .Read(
                    first,
                    RenderGraph::BufferAccessType::ShaderRead
                )
                .SideEffect();
        },
        [](CommandList&) {},
        RenderGraph::PassRecordPolicy::Serial
    );
    const auto successor = graph.AddRecordPass(
        "WriteSecond",
        [=](RenderGraph::PassBuilder& builder) {
            builder.ExecuteOn(
                       RenderGraph::QueueRole::Graphics,
                       RenderGraph::GpuWorkType::Transfer
            )
                .Write(
                    second,
                    RenderGraph::BufferAccessType::TransferDestination
                )
                .SideEffect();
        },
        [](CommandList&) {},
        RenderGraph::PassRecordPolicy::Serial
    );

    const bool compiled = graph.Compile(RenderGraph::DependencyDiagnostics::Enabled);
    suite.Check(compiled, test, graph.GetCompileError());
    if (!compiled) {
        return;
    }
    const auto& plan = graph.GetCompiledPlan();
    suite.Check(
        plan.alias_boundaries.size() == 1,
        test,
        "reader-frontier graph did not produce an alias boundary"
    );
    if (plan.alias_boundaries.empty()) {
        return;
    }
    const auto& alias = plan.alias_boundaries.front();
    suite.Check(
        alias.barrier_index < plan.barriers.size(),
        test,
        "alias boundary references an invalid barrier"
    );
    if (alias.barrier_index >= plan.barriers.size()) {
        return;
    }

    const auto& barrier = plan.barriers[alias.barrier_index];
    const auto has_source = [&](RenderGraph::PassHandle pass) {
        return std::any_of(
            barrier.sources.begin(),
            barrier.sources.end(),
            [&](const RenderGraph::CompiledBarrierSource& source) {
                return source.pass == pass;
            }
        );
    };
    suite.Check(
        barrier.sources.size() == 2 && has_source(ray_reader) &&
            has_source(graphics_reader) &&
            barrier.src_pass == graphics_reader,
        test,
        "alias barrier dropped a live reader scope from its source frontier"
    );

    const auto has_alias_edge = [&](RenderGraph::PassHandle source) {
        return std::any_of(
            plan.edges.begin(),
            plan.edges.end(),
            [&](const RenderGraph::CompiledEdge& edge) {
                return edge.src == source && edge.dst == successor &&
                       std::any_of(
                           plan.GetDependencyReasons(edge.src, edge.dst).begin(),
                           plan.GetDependencyReasons(edge.src, edge.dst).end(),
                           [](const RenderGraph::CompiledDependencyReason& entry) {
                               return entry.reason.kind ==
                                      RenderGraph::EdgeReasonKind::TransientAlias;
                           }
                       );
            }
        );
    };
    suite.Check(
        has_alias_edge(ray_reader) && has_alias_edge(graphics_reader),
        test,
        "alias dependency edges do not cover every reader frontier source"
    );

    FactoryProbe probe{};
    auto         pool = probe.MakePool();
    RenderGraphTransientAllocator allocator(pool);
    std::string allocation_error{};
    suite.Check(
        allocator.Prepare(graph, allocation_error),
        test,
        allocation_error
    );
    RenderGraphLowering::LoweredPlan lowered{};
    std::string lowering_error{};
    suite.Check(
        RenderGraphLowering::Lower(graph, lowered, lowering_error),
        test,
        lowering_error
    );
    const auto before = lowered.Before(successor);
    const auto lowered_alias = std::find_if(
        before.begin(),
        before.end(),
        [](const RenderGraphLowering::LoweredInstruction& instruction) {
            return instruction.transient_alias;
        }
    );
    suite.Check(
        lowered_alias != before.end(),
        test,
        "lowering dropped the alias barrier"
    );
    if (lowered_alias != before.end()) {
        const Moer::uint32 stages =
            static_cast<Moer::uint32>(lowered_alias->source.stages);
        const Moer::uint32 ray_stage = static_cast<Moer::uint32>(
            ERHIPipelineStageFlags::PS_RAY_TRACING_SHADER
        );
        const Moer::uint32 graphics_stage = static_cast<Moer::uint32>(
            ERHIPipelineStageFlags::PS_ALL_GRAPHICS
        );
        suite.Check(
            (stages & ray_stage) != 0 &&
                (stages & graphics_stage) != 0,
            test,
            "lowering did not merge every reader pipeline stage"
        );
    }
    allocator.ReleaseNonExported(graph);
}

void TestAliasChainUsesOneSlot(TestSuite& suite) {
    constexpr std::string_view test = "alias chain preserves semantic dependencies and final levels";
    RenderGraph graph("TransientAliasChain");
    const auto first  = graph.CreateTransientBuffer("First", kBufferDesc);
    const auto second = graph.CreateTransientBuffer("Second", kBufferDesc);
    const auto third  = graph.CreateTransientBuffer("Third", kBufferDesc);
    const auto add_write = [&](std::string_view name, RenderGraph::BufferHandle buffer,
                               RenderGraph::PassHandle dependency = {}) {
        return graph.AddRecordPass(
            name,
            [=](RenderGraph::PassBuilder& builder) {
                builder.ExecuteOn(RenderGraph::QueueRole::Graphics, RenderGraph::GpuWorkType::Transfer)
                    .Write(buffer, RenderGraph::BufferAccessType::TransferDestination)
                    .SideEffect();
                if (dependency.IsValid()) {
                    builder.DependsOn(dependency);
                }
            },
            [](CommandList&) {},
            RenderGraph::PassRecordPolicy::Serial
        );
    };
    const auto add_read = [&](std::string_view name, RenderGraph::BufferHandle buffer) {
        return graph.AddRecordPass(
            name,
            [=](RenderGraph::PassBuilder& builder) {
                builder.ExecuteOn(RenderGraph::QueueRole::Graphics, RenderGraph::GpuWorkType::Transfer)
                    .Read(buffer, RenderGraph::BufferAccessType::TransferSource);
            },
            [](CommandList&) {},
            RenderGraph::PassRecordPolicy::Serial
        );
    };
    const auto write_first = add_write("WriteFirst", first);
    const auto read_first = add_read("ReadFirst", first);
    const auto write_second = add_write("WriteSecond", second, read_first);
    const auto late_branch = graph.AddRecordPass(
        "LateBranch",
        [=](RenderGraph::PassBuilder& builder) { builder.DependsOn(write_first).SideEffect(); },
        [](CommandList&) {},
        RenderGraph::PassRecordPolicy::Serial
    );
    const auto read_second = add_read("ReadSecond", second);
    const auto write_third = add_write("WriteThird", third);

    const bool compiled = graph.Compile(RenderGraph::DependencyDiagnostics::Enabled);
    suite.Check(compiled, test, graph.GetCompileError());
    if (!compiled) {
        return;
    }
    const auto& plan = graph.GetCompiledPlan();
    const auto dependency_levels = plan.BuildDependencyLevels();
    const Moer::uint32 slot = plan.resources[first.handle.resource_id].transient_slot;
    suite.Check(
        slot != RenderGraph::InvalidIndex &&
            plan.resources[second.handle.resource_id].transient_slot == slot &&
            plan.resources[third.handle.resource_id].transient_slot == slot &&
            plan.alias_boundaries.size() == 2,
        test,
        "compiler did not build the expected adjacent alias chain"
    );

    const auto has_reason = [&](RenderGraph::PassHandle src, RenderGraph::PassHandle dst,
                                RenderGraph::EdgeReasonKind kind) {
        return std::any_of(plan.edges.begin(), plan.edges.end(), [&](const auto& edge) {
            return edge.src == src && edge.dst == dst &&
                   std::any_of(plan.GetDependencyReasons(edge.src, edge.dst).begin(), plan.GetDependencyReasons(edge.src, edge.dst).end(), [&](const auto& entry) {
                       return entry.reason.kind == kind;
                   });
        });
    };
    // The late branch changes canonical edge order before alias planning. The
    // first alias augments an existing edge; the next alias adds a new edge.
    suite.Check(
        has_reason(read_first, write_second, RenderGraph::EdgeReasonKind::Explicit) &&
            has_reason(read_first, write_second, RenderGraph::EdgeReasonKind::TransientAlias) &&
            has_reason(read_second, write_third, RenderGraph::EdgeReasonKind::TransientAlias) &&
            has_reason(write_first, late_branch, RenderGraph::EdgeReasonKind::Explicit) &&
            !has_reason(write_first, late_branch, RenderGraph::EdgeReasonKind::TransientAlias),
        test,
        "alias insertion must preserve semantic reasons and attach each alias reason to its own edge"
    );

    const std::vector<std::vector<RenderGraph::PassHandle>> expected_levels{
        {write_first}, {read_first, late_branch}, {write_second}, {read_second}, {write_third}
    };
    suite.Check(dependency_levels.size() == expected_levels.size(), test,
                "the alias-only successor must follow the complete preceding chain");
    for (Moer::uint32 level = 0; level < expected_levels.size(); ++level) {
        if (level < dependency_levels.size()) {
            suite.Check(dependency_levels[level].passes == expected_levels[level], test,
                        "final dependency levels must include both semantic and alias edges");
        }

    }

    const std::string dump = graph.Dump();
    const bool recompiled = graph.Compile(RenderGraph::DependencyDiagnostics::Enabled);
    suite.Check(recompiled, test, graph.GetCompileError());
    suite.Check(recompiled && graph.Dump() == dump, test,
                "recompilation must rebuild the same execution, alias and dependency plan");
}

void TestAliasFollowsReverseDeclarationDependency(TestSuite& suite) {
    constexpr std::string_view test = "alias reuse follows compiled order across a reverse dependency";
    RenderGraph graph("ReverseDependencyAlias");
    const auto first = graph.CreateTransientBuffer("First", kBufferDesc);
    const auto second = graph.CreateTransientBuffer("Second", kBufferDesc);
    std::optional<RenderGraph::PassBuilder> first_builder;
    const auto write_first = graph.AddRecordPass(
        "WriteFirst",
        [&](RenderGraph::PassBuilder& builder) {
            builder.ExecuteOn(RenderGraph::QueueRole::Graphics, RenderGraph::GpuWorkType::Transfer)
                .Write(first, RenderGraph::BufferAccessType::TransferDestination);
            first_builder.emplace(builder);
        },
        [](CommandList&) {},
        RenderGraph::PassRecordPolicy::Serial
    );
    const auto write_second = graph.AddRecordPass(
        "WriteSecond",
        [=](RenderGraph::PassBuilder& builder) {
            builder.ExecuteOn(RenderGraph::QueueRole::Graphics, RenderGraph::GpuWorkType::Transfer)
                .Write(second, RenderGraph::BufferAccessType::TransferDestination);
        },
        [](CommandList&) {},
        RenderGraph::PassRecordPolicy::Serial
    );
    first_builder->DependsOn(write_second);

    const bool compiled = graph.Compile(RenderGraph::DependencyDiagnostics::Enabled);
    suite.Check(compiled, test, graph.GetCompileError());
    if (!compiled) {
        return;
    }
    const auto& plan = graph.GetCompiledPlan();
    const auto& first_resource = plan.resources[first.handle.resource_id];
    const auto& second_resource = plan.resources[second.handle.resource_id];
    suite.Check(
        plan.execution_order == std::vector<RenderGraph::PassHandle>{write_second, write_first} &&
            second_resource.first_use == 0 && second_resource.last_use == 0 &&
            first_resource.first_use == 1 && first_resource.last_use == 1 &&
            first_resource.transient_slot != RenderGraph::InvalidIndex &&
            first_resource.transient_slot == second_resource.transient_slot,
        test,
        "lifetimes and shared allocation must follow execution positions, not declaration indices"
    );
    suite.Check(
        plan.alias_boundaries.size() == 1 &&
            plan.alias_boundaries.front().predecessor_resource == second.handle &&
            plan.alias_boundaries.front().successor_resource == first.handle &&
            plan.alias_boundaries.front().source_frontier ==
                std::vector<RenderGraph::PassHandle>{write_second} &&
            plan.alias_boundaries.front().dst_pass == write_first,
        test,
        "the later declared resource must retire before its earlier declared successor reuses the slot"
    );
    const auto has_reason = [&](RenderGraph::EdgeReasonKind kind) {
        return plan.edges.size() == 1 && plan.edges.front().src == write_second &&
               plan.edges.front().dst == write_first &&
               std::any_of(plan.GetDependencyReasons(write_second, write_first).begin(), plan.GetDependencyReasons(write_second, write_first).end(),
                           [&](const auto& entry) { return entry.reason.kind == kind; });
    };
    suite.Check(has_reason(RenderGraph::EdgeReasonKind::Explicit) &&
                    has_reason(RenderGraph::EdgeReasonKind::TransientAlias),
                test, "alias planning must augment the existing reverse explicit edge");

    const std::string dump = graph.Dump();
    const bool recompiled = graph.Compile(RenderGraph::DependencyDiagnostics::Enabled);
    suite.Check(recompiled && graph.Dump() == dump, test,
                "recompilation must preserve the reverse execution and alias plan");
    if (!recompiled) {
        return;
    }

    FactoryProbe probe{};
    auto pool = probe.MakePool();
    RenderGraphTransientAllocator allocator(pool);
    std::string error;
    const bool prepared = allocator.Prepare(graph, error);
    suite.Check(prepared, test, error);
    if (!prepared) {
        return;
    }
    suite.Check(probe.buffers == 1 && graph.GetPhysicalBuffer(first).Get() ==
                    graph.GetPhysicalBuffer(second).Get(),
                test, "reverse dependency aliases must share one physical allocation");
    RenderGraphLowering::LoweredPlan lowered;
    const bool lowered_ok = RenderGraphLowering::Lower(graph, lowered, error);
    suite.Check(lowered_ok, test, error);
    if (lowered_ok) {
        const auto before = lowered.Before(write_first);
        suite.Check(std::any_of(before.begin(), before.end(), [&](const auto& instruction) {
            return instruction.transient_alias && instruction.src_pass == write_second &&
                   instruction.dst_pass == write_first &&
                   plan.barriers[instruction.barrier_index].sources.size() == 1 &&
                   plan.barriers[instruction.barrier_index].sources.front().pass == write_second;
        }), test, "lowering must place the alias barrier before its successor in compiled order");
    }
    allocator.ReleaseNonExported(graph);
}

void TestRecordReferenceRetainsCompletionLifetime(TestSuite& suite) {
    constexpr std::string_view test =
        "recorded reference retains completion lifetime";
    FactoryProbe probe{};
    auto         pool = probe.MakePool();
    RenderGraphTransientAllocator allocator(pool);
    RenderGraph graph("RecordReferenceLifetime");
    const auto transient =
        graph.CreateTransientBuffer("Referenced", kBufferDesc);
    graph.AddRecordPass(
        "WriteReferenced",
        [=](RenderGraph::PassBuilder& builder) {
            builder.Write(
                       transient,
                       RenderGraph::BufferAccessType::TransferDestination
            )
                .SideEffect();
        },
        [](Moer::Render::CommandList&) {},
        RenderGraph::PassRecordPolicy::Serial
    );
    graph.AddRecordPass(
        "ReferenceOnly",
        [=](RenderGraph::PassBuilder& builder) {
            builder.Reference(transient).SideEffect();
        },
        [](Moer::Render::CommandList&) {},
        RenderGraph::PassRecordPolicy::Serial
    );

    const bool compiled = graph.Compile();
    suite.Check(compiled, test, graph.GetCompileError());
    Moer::Array<Moer::Render::RHIRecordingSource> sources;
    const bool executed = compiled && graph.ExecuteFrontendRecordingPlan(
        {},
        false,
        [&](Moer::Array<Moer::Render::RHIRecordingSource>&& batch) { sources = std::move(batch); },
        RenderGraph::ActiveRecordingOptions{
            .enabled                  = true,

            .transient_allocator      = &allocator,
        }
    );
    suite.Check(executed, test, graph.GetCompileError());
    suite.Check(
        !graph.GetPhysicalBuffer(transient).IsValid() &&
            pool.BufferCount() == 1 &&
            pool.AvailableBufferCount() == 0,
        test,
        "reference-only recorded pass did not transfer ownership to Completion"
    );
    if (executed) {
        CmdSubmit submit = sources.front().command_list->FinishRecording();
        suite.Check(submit.lifetime && submit.lifetime->resources.size() == 1, test,
                    "barriers, declared access and opaque references must share one RHI owner");
        InvokeCallbacks(submit.callbacks);
        suite.Check(
            pool.AvailableBufferCount() == 0,
            test,
            "ordinary callbacks released a reference before the success tail"
        );
        InvokeCallbacks(submit.success_callbacks);
        submit.lifetime.reset();
        suite.Check(
            pool.AvailableBufferCount() == 1,
            test,
            "success Completion did not retire the reference-only lifetime"
        );
    }
}

void TestTransientExecutionContractsAndRollback(TestSuite& suite) {
    constexpr std::string_view reference_producer_test =
        "referenced transient requires a producer";
    {
        RenderGraph graph("UnproducedReferencedTransient");
        const auto transient =
            graph.CreateTransientBuffer("Scratch", kBufferDesc);
        graph.AddRecordPass(
            "ReferenceOnly",
            [=](RenderGraph::PassBuilder& builder) {
                builder.Reference(transient).SideEffect();
            },
            [](CommandList&) {},
            RenderGraph::PassRecordPolicy::Serial
        );
        const bool compiled = graph.Compile();
        suite.Check(
            !compiled &&
                graph.GetCompileError().find("no producer") !=
                    std::string::npos,
            reference_producer_test,
            "opaque Reference accepted an uninitialized transient"
        );
    }

    constexpr std::string_view disabled_test =
        "allocation-backed transient rejects inactive recording";
    {
        RenderGraph graph("InactiveTransientRecording");
        const auto transient =
            graph.CreateTransientBuffer("Scratch", kBufferDesc);
        graph.AddRecordPass(
            "WriteScratch",
            [=](RenderGraph::PassBuilder& builder) {
                builder.Write(
                           transient,
                           RenderGraph::BufferAccessType::TransferDestination
                )
                    .SideEffect();
            },
            [](CommandList&) {},
            RenderGraph::PassRecordPolicy::Serial
        );
        const bool compiled = graph.Compile();
        suite.Check(compiled, disabled_test, graph.GetCompileError());
        const bool executed = compiled && graph.ExecuteFrontendRecordingPlan();
        suite.Check(
            !executed &&
                graph.GetCompileError().find("active recording") !=
                    std::string::npos &&
                !graph.GetPhysicalBuffer(transient).IsValid(),
            disabled_test,
            "inactive recording exposed an unallocated transient"
        );
    }

    constexpr std::string_view serial_test =
        "default destination materializes an allocation-backed transient";
    {
        FactoryProbe probe{};
        auto         pool = probe.MakePool();
        RenderGraphTransientAllocator allocator(pool);
        bool callback_ran = false;
        RenderGraph graph("SerialTransientExecute");
        const auto transient =
            graph.CreateTransientBuffer("Scratch", kBufferDesc);
        graph.AddRecordPass(
            "WriteScratch",
            [=](RenderGraph::PassBuilder& builder) {
                builder.Write(
                           transient,
                           RenderGraph::BufferAccessType::TransferDestination
                )
                    .SideEffect();
            },
            [&](Moer::Render::CommandList&) {
                callback_ran = true;
            },
            RenderGraph::PassRecordPolicy::Serial
        );
        const bool compiled = graph.Compile();
        suite.Check(compiled, serial_test, graph.GetCompileError());
        CommandList merged(EQueueType::Graphics);
        const bool executed = compiled && graph.RecordAndMergeFrontendCommands(merged, false, {}, &allocator);
        suite.Check(
            executed && callback_ran && pool.BufferCount() == 1 && !graph.GetPhysicalBuffer(transient),
            serial_test, graph.GetCompileError()
        );
    }

    constexpr std::string_view rollback_test =
        "lowering failure rolls back transient bindings";
    {
        FactoryProbe probe{};
        auto         pool = probe.MakePool();
        RenderGraphTransientAllocator allocator(pool);
        RenderGraph graph("TransientLoweringRollback");
        const auto transient =
            graph.CreateTransientBuffer("ComputeScratch", kBufferDesc);
        graph.AddRecordPass(
            "ComputeWrite",
            [=](RenderGraph::PassBuilder& builder) {
                builder.ExecuteOn(
                           RenderGraph::QueueRole::Compute,
                           RenderGraph::GpuWorkType::Compute
                )
                    .Write(
                        transient,
                        RenderGraph::BufferAccessType::Storage
                    )
                    .SideEffect();
            },
            [](CommandList&) {},
            RenderGraph::PassRecordPolicy::Serial
        );
        const bool compiled = graph.Compile();
        suite.Check(compiled, rollback_test, graph.GetCompileError());
        const bool executed = compiled && graph.ExecuteFrontendRecordingPlan(
            {},
            false,
            {},
            RenderGraph::ActiveRecordingOptions{
                .enabled             = true,
                .transient_allocator = &allocator,
            }
        );
        suite.Check(
            !executed &&
                graph.GetCompileError().find("Graphics") !=
                    std::string::npos &&
                !graph.GetPhysicalBuffer(transient).IsValid() &&
                pool.BufferCount() == 1 &&
                pool.AvailableBufferCount() == 1,
            rollback_test,
            "failure after Prepare retained a non-exported physical binding"
        );
    }
}


void TestMergedTransientLifetime(TestSuite& suite, bool parallel) {
    constexpr std::string_view test = "merged transient owners follow the destination through completion";
    FactoryProbe probe{};
    auto pool = probe.MakePool();
    RenderGraphTransientAllocator allocator(pool);
    RenderGraph graph("MergedTransientLifetime");
    const auto first = graph.CreateTransientBuffer("First", kBufferDesc);
    const auto second = graph.CreateTransientBuffer("Second", kBufferDesc);
    const auto image = graph.CreateTransientTexture("Image", kTextureDesc);
    const void* first_identity = nullptr;
    const void* second_identity = nullptr;
    const auto producer = graph.AddRecordPass(
        "FirstUse",
        [=](RenderGraph::PassBuilder& builder) {
            builder.ExecuteOn(RenderGraph::QueueRole::Graphics, RenderGraph::GpuWorkType::Transfer)
                .Write(first, RenderGraph::BufferAccessType::TransferDestination)
                .Write(image, RenderGraph::TextureAccessType::TransferDestination)
                .SideEffect();
        },
        [&](CommandList& commands) {
            const auto buffer = graph.GetPhysicalBuffer(first);
            first_identity = buffer.Get();
            commands.ClearResource(buffer->GetView(), 1u);
            commands.ClearResource(graph.GetPhysicalTexture(image)->GetView(), Moer::Vector4f(0));
        },
        RenderGraph::PassRecordPolicy::ParallelAllowed
    );
    graph.AddRecordPass(
        "AliasAndReference",
        [=](RenderGraph::PassBuilder& builder) {
            builder.ExecuteOn(RenderGraph::QueueRole::Graphics, RenderGraph::GpuWorkType::Transfer)
                .DependsOn(producer)
                .Write(second, RenderGraph::BufferAccessType::TransferDestination)
                .Reference(image)
                .SideEffect();
        },
        [&](CommandList& commands) {
            const auto buffer = graph.GetPhysicalBuffer(second);
            second_identity = buffer.Get();
            commands.ClearResource(buffer->GetView(), 2u);
        },
        RenderGraph::PassRecordPolicy::ParallelAllowed
    );
    const bool compiled = graph.Compile();
    suite.Check(compiled, test, graph.GetCompileError());
    CommandList destination(EQueueType::Graphics);
    const bool recorded = compiled && graph.RecordAndMergeFrontendCommands(destination, parallel, {}, &allocator);
    suite.Check(recorded, test, graph.GetCompileError());
    suite.Check(first_identity && first_identity == second_identity, test,
        "non-overlapping logical buffers did not share their compiled transient slot");
    suite.Check(!graph.GetPhysicalBuffer(first) && !graph.GetPhysicalBuffer(second) && !graph.GetPhysicalTexture(image),
        test, "merged recording left non-exported physical bindings in the graph");
    suite.Check(pool.BufferCount() == 1 && pool.TextureCount() == 1 &&
        pool.AvailableBufferCount() == 0 && pool.AvailableTextureCount() == 0,
        test, "an unsubmitted destination did not retain all transient owners");
    if (!recorded) return;
    auto submit = destination.FinishRecording();
    InvokeCallbacks(submit.callbacks);
    InvokeCallbacks(submit.success_callbacks);
    suite.Check(pool.AvailableBufferCount() == 0 && pool.AvailableTextureCount() == 0,
        test, "ordinary/success callbacks retired resources before the completion lifetime");
    submit.lifetime.reset();
    suite.Check(pool.AvailableBufferCount() == 1 && pool.AvailableTextureCount() == 1,
        test, "completion did not make transient resources reusable");
}

enum class MergedFailure { Allocation, Lowering, Recording, Commit };

void TestMergedTransientRollback(TestSuite& suite, MergedFailure failure) {
    constexpr std::string_view test = "failed merged transients leave the destination unchanged";
    Moer::uint32 allocations = 0;
    RenderGraphResourcePool pool(3, {},
        [&](std::string_view, const RGTransientBufferDesc& desc) {
            if (++allocations == 2 && failure == MergedFailure::Allocation)
                throw std::runtime_error("injected allocation failure");
            return BufferRef{MoerNew(FakeBuffer)(desc)};
        });
    RenderGraphTransientAllocator allocator(pool);
    RenderGraph graph("MergedTransientRollback");
    const auto first = graph.CreateTransientBuffer("First", kBufferDesc);
    auto other_desc = kBufferDesc;
    other_desc.element_count *= 2;
    const auto second = graph.CreateTransientBuffer("Second", other_desc);
    BufferRef imported_owner;
    RenderGraph::BufferHandle imported;
    if (failure == MergedFailure::Lowering) {
        imported_owner = BufferRef{MoerNew(FakeBuffer)(kBufferDesc)};
        imported = graph.ImportBuffer("MissingFinalState", imported_owner, {.byte_size = imported_owner->GetByteSize()});
        graph.SetInitialState(imported, RenderGraph::BufferAccessType::TransferSource,
            RenderGraph::QueueRole::Graphics, RenderGraph::AccessMode::Read);
    }
    bool callback_ran = false;
    graph.AddRecordPass(
        "WriteScratch",
        [=](RenderGraph::PassBuilder& builder) {
            builder.ExecuteOn(RenderGraph::QueueRole::Graphics, RenderGraph::GpuWorkType::Transfer)
                .Write(first, RenderGraph::BufferAccessType::TransferDestination)
                .Write(second, RenderGraph::BufferAccessType::TransferDestination)
                .SideEffect();
            if (imported.IsValid()) builder.Read(imported, RenderGraph::BufferAccessType::TransferSource);
        },
        [&](CommandList& commands) {
            callback_ran = true;
            commands.ClearResource(graph.GetPhysicalBuffer(first)->GetView(), 1u);
            commands.AddCallback([] {});
            if (failure == MergedFailure::Recording) throw std::runtime_error("injected record failure");
            if (failure == MergedFailure::Commit) {
                // Legal in each stream; the duplicate is detected only when
                // the fully recorded private stream is appended to destination.
                commands.PushScopeWithTimeScope("DuplicateMergeScope");
                commands.PopScopeWithTimeScope();
            }
        },
        RenderGraph::PassRecordPolicy::ParallelAllowed
    );
    const bool compiled = graph.Compile();
    suite.Check(compiled, test, graph.GetCompileError());
    CommandList destination(EQueueType::Graphics);
    int preserved = 0;
    destination.AddCallback([&] { ++preserved; });
    if (failure == MergedFailure::Commit) {
        destination.PushScopeWithTimeScope("DuplicateMergeScope");
        destination.PopScopeWithTimeScope();
    }
    const bool recorded = compiled && graph.RecordAndMergeFrontendCommands(destination, true, {}, &allocator);
    suite.Check(!recorded, test, "injected failure was accepted");
    suite.Check(callback_ran == (failure == MergedFailure::Recording || failure == MergedFailure::Commit),
        test, "allocation/lowering failure reached recording, or recording failure never ran");
    suite.Check(!graph.GetPhysicalBuffer(first) && !graph.GetPhysicalBuffer(second), test,
        "failure retained a partially allocated transient graph binding");
    suite.Check(pool.BufferCount() == (failure == MergedFailure::Allocation ? 1u : 2u) &&
        pool.AvailableBufferCount() == pool.BufferCount(), test,
        "failed private streams retained transient owners");
    auto submit = destination.FinishRecording();
    suite.Check(submit.callbacks.size() == 1, test, "a failed graph appended its callback prefix");
    suite.Check(submit.cmds.size() == (failure == MergedFailure::Commit ? 2u : 0u), test,
        "a failed graph appended its command prefix");
    InvokeCallbacks(submit.callbacks);
    suite.Check(preserved == 1, test, "the existing destination callback was lost or duplicated");
}

} // namespace

int main() {
    TestSuite suite{};
    TestTextureAspectDescriptorValidation(suite);
    TestPoolReuseAndIdleRetirement(suite);
    TestActiveTransientLifetimeIsCompletionOwned(suite);
    TestRejectedProducerRetiresThroughOrdinaryCallbacks(suite);
    TestUnusedTransientDoesNotAllocate(suite);
    TestNonOverlappingBuffersAliasUntilEveryCompletion(suite);
    TestUnsafeAliasCasesRemainDistinct(suite);
    TestNonOverlappingTexturesAlias(suite);
    TestAliasBarrierCoversCompleteReaderFrontier(suite);
    TestAliasChainUsesOneSlot(suite);
    TestAliasFollowsReverseDeclarationDependency(suite);
    TestRecordReferenceRetainsCompletionLifetime(suite);
    TestTransientExecutionContractsAndRollback(suite);
    TestMergedTransientLifetime(suite, false);
    TestMergedTransientLifetime(suite, true);
    for (auto failure : {MergedFailure::Allocation, MergedFailure::Lowering, MergedFailure::Recording, MergedFailure::Commit})
        TestMergedTransientRollback(suite, failure);

    if (suite.FailureCount() != 0) {
        std::cerr << suite.FailureCount()
                  << " render graph resource pool contract(s) failed\n";
        return 1;
    }
    std::cout << "Render graph resource pool contracts passed\n";
    return 0;
}
