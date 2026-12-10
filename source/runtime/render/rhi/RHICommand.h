#ifndef MOER_ENGINE_RHI_COMMAND_H
#define MOER_ENGINE_RHI_COMMAND_H

#include "RHI.h"
#include "RHICommandDrawData.h"
#include "RenderAPI.h"
#include "math/Base.h"
#include "misc/STL.h"
#include "misc/Traits.h"
#include "misc/Types.h"
#include "rhi/RHIBarrier.h"
#include "rhi/RHICmdSubmit.h"
#include "rhi/RHICommandBase.h"
#include "rhi/RHICommandQueue.h"
#include "rhi/RHICommon.h"
#include "rhi/RHICompletion.h"
#include "rhi/RHIGpuScope.h"
#include "rhi/RHIPresentReceipt.h"
#include "rhi/RHIProfileData.h"
#include "rhi/RHIQuery.h"
#include "rhi/RHIReadback.h"
#include "rhi/RHIResource.h"
#include "rhi/RHISubmissionTopology.h"
#include "shader/ShaderPipeline.h"
#include <functional>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace Moer::Render {

struct IndirectDrawParam {
    BufferView                buffer;
    std::optional<BufferView> count_buffer;

    //when count_buffer is not null, count is the max count of draw calls
    uint32 count;
    uint32 stride;
};

struct MeshDrawData {
    // 注意！为了性能，MeshDrawData内没有记录任何关于vtx_views的顶点布局信息。
    // vtx_views的数量与顺序应该在外部代码进行维护！MeshDrawData没有任何保护措施！
    // 关于内部顺序：buffer顺序应当按照EVertexAttributes枚举值的顺序排列。例如，PositionBuffer应该在NormalBuffer之前。（最自然的顺序）
    Array<VertexBuffer>               vtx_views;
    std::variant<IndexBuffer, uint32> idx_view = 0u;

    Array<SingleDrawParam>           draw_params;
    std::optional<IndirectDrawParam> indirect_draw_param;

public:
    MeshDrawData()                                   = default;
    MeshDrawData(MeshDrawData&&) noexcept            = default;
    MeshDrawData& operator=(MeshDrawData&&) noexcept = default;
    MeshDrawData(const MeshDrawData&)                = default;
    MeshDrawData& operator=(const MeshDrawData&)     = default;

    // For better performance
    MeshDrawData(Array<VertexBuffer> _vtx_views, IndexBuffer _index_buffer) :
        vtx_views(std::move(_vtx_views)),
        idx_view(std::move(_index_buffer)) {}

    MeshDrawData(std::span<VertexBuffer> _vtx_views, IndexBuffer index_buffer) : idx_view(index_buffer) {
        vtx_views.assign(_vtx_views.begin(), _vtx_views.end());
    }

    MeshDrawData(std::span<VertexBuffer> _vtx_views, uint32 index_cnt) : idx_view(index_cnt) {
        vtx_views.assign(_vtx_views.begin(), _vtx_views.end());
    }

    void EmplaceDrawIndexed(
        uint32 first_index,
        uint32 index_cnt,
        uint32 first_vertex,
        uint32 first_instance,
        uint32 instance_cnt = 1
    ) {

        draw_params.emplace_back(
            SingleDrawParam{index_cnt, instance_cnt, first_index, first_vertex, first_instance}
        );
    }

    void DrawIndirect(BufferView buffer, uint32 count, uint32 stride) {
        indirect_draw_param = IndirectDrawParam{buffer, std::nullopt, count, stride};
    }

    void DrawIndirect(BufferView buffer, BufferView count_buffer, uint32 max_cnt, uint32 stride) {
        indirect_draw_param = IndirectDrawParam{buffer, count_buffer, max_cnt, stride};
    }

    void EmplaceDraw(uint32 vertex_cnt, uint32 first_vertex, uint32 first_instance, uint32 instance_cnt = 1) {

        draw_params.emplace_back(
            SingleDrawParam{vertex_cnt, instance_cnt, 0, first_vertex, first_instance}
        );
    }
    void Reserve(uint32 size) {
        draw_params.reserve(size);
    }
};

//Mesh Shader
struct DispatchMeshData {
    std::variant<IndirectDrawParam, Vector3ui> draw_param;

    static DispatchMeshData Dispatch(Vector3ui group_count) {
        return DispatchMeshData{group_count};
    }

    static DispatchMeshData DispatchIndirect(BufferView buffer, uint32 count, uint32 stride) {
        return DispatchMeshData{IndirectDrawParam{buffer, std::nullopt, count, stride}};
    }

    static DispatchMeshData
    DispatchIndirectCount(BufferView buffer, BufferView count_buffer, uint32 max_cnt, uint32 stride) {
        return DispatchMeshData{IndirectDrawParam{buffer, count_buffer, max_cnt, stride}};
    }
};

// Delimits one compiled recording scope. This is validation metadata, not a
// native command or an implicit transition. An end marker has begin == false.
struct ResourceAccessScopeCmd final : Command {
    Array<RHIResourceAccess> accesses;
    bool                     begin;
    ResourceAccessScopeCmd(std::span<const RHIResourceAccess> values, bool begin_scope, std::string_view label) :
        Command(EType::ResourceAccessScope, label),
        accesses(values.begin(), values.end()),
        begin(begin_scope) {}
    EQueueType GetQueueType() const override {
        return EQueueType::Ignore;
    }
};

struct DrawBatchElement {
    PipelineHandle                                             handle;
    std::variant<Array<MeshDrawData>, Array<DispatchMeshData>> mesh_dispatch_data;
    TShaderArgArray                                            args;

    DrawBatchElement()                                       = default;
    DrawBatchElement(DrawBatchElement&&) noexcept            = default;
    DrawBatchElement& operator=(DrawBatchElement&&) noexcept = default;
    DrawBatchElement(const DrawBatchElement&)                = default;
    DrawBatchElement& operator=(const DrawBatchElement&)     = default;

    void RegisterDrawDatas(Array<MeshDrawData>&& mesh_data) {
        mesh_dispatch_data = std::move(mesh_data);
    }

    void RegisterDrawData(MeshDrawData&& mesh_data) {
        if (std::holds_alternative<Array<DispatchMeshData>>(mesh_dispatch_data)) {
            mesh_dispatch_data = Array<MeshDrawData>{};
        }
        std::get<Array<MeshDrawData>>(mesh_dispatch_data).emplace_back(std::move(mesh_data));
    }

    void RegisterMeshDispatch(Array<DispatchMeshData>&& dispatch_data) {
        mesh_dispatch_data = std::move(dispatch_data);
    }

    void RegisterMeshDispatch(DispatchMeshData&& dispatch_data) {
        if (std::holds_alternative<Array<MeshDrawData>>(mesh_dispatch_data)) {
            mesh_dispatch_data = Array<DispatchMeshData>{};
        }
        std::get<Array<DispatchMeshData>>(mesh_dispatch_data).emplace_back(std::move(dispatch_data));
    }
};
//Contains Array of DrawCmdData with Same RenderTargets and depth
struct DrawBatch {
    Array<DrawBatchElement> draw_cmds;

    template<typename TPipeline, typename... Ts>
    DrawBatchElement& Emplace(PipelineHandle handle, Ts&&... args) {
        DrawBatchElement& cmd = draw_cmds.emplace_back();
        cmd.args              = std::move(TPipeline::SetArgs(std::forward<Ts>(args)...));
        cmd.handle            = handle;

        return cmd;
    }

    DrawBatchElement& Emplace(PipelineHandle handle, ArrayArgReference reference) {
        DrawBatchElement& cmd = draw_cmds.emplace_back();
        cmd.args              = reference;
        cmd.handle            = handle;

        return cmd;
    }

    DrawBatchElement& Emplace(ArrayArguments&& args, PipelineHandle handle) {
        DrawBatchElement& cmd = draw_cmds.emplace_back();
        cmd.args              = std::move(args);
        cmd.handle            = handle;

        return cmd;
    }
};

class CommandList {

public:
    // A graph-managed recorder owns this lease while user code is allowed to
    // append commands. Submit() and rejection draining fail before mutating
    // the list until the lease is released, so an untrusted record callback
    // cannot split or publish a partially lowered command stream.
    class RENDER_API ManagedRecordingLease final {
    public:
        ManagedRecordingLease() = default;
        ~ManagedRecordingLease();

        ManagedRecordingLease(const ManagedRecordingLease&)            = delete;
        ManagedRecordingLease& operator=(const ManagedRecordingLease&) = delete;

        ManagedRecordingLease(ManagedRecordingLease&& other) noexcept;
        ManagedRecordingLease& operator=(ManagedRecordingLease&& other) noexcept;

        void Release() noexcept;
        [[nodiscard]] bool IsActive() const noexcept {
            return command_list != nullptr;
        }

    private:
        friend class CommandList;
        explicit ManagedRecordingLease(CommandList& command_list) noexcept :
            command_list(&command_list) {}

        CommandList* command_list{nullptr};
    };

    // Allocation-only first half of a rejection transaction. Batch owners
    // construct one for every sibling before mutating any CommandList, so an
    // allocation failure leaves the complete transaction untouched.
    struct RecordingRejectionPreparation {
        GpuCompletionCancellationDomain completion_domain{};
        QueryCancellationDomain         query_domain{};
    };

    CommandList(const CommandList&)            = delete;
    CommandList& operator=(const CommandList&) = delete;

    RENDER_API CommandList(CommandList&& other);
    RENDER_API CommandList& operator=(CommandList&& other);

public:
    struct RENDER_API DrawDispatcher {
        DrawDispatcher(RasterPipeline& pso, CommandList& cmd_list);

        DrawDispatcher(RasterPipeline& pso, CommandList& cmd_list, ArrayArguments&& args);

        DrawDispatcher& SetViewMask(uint32 mask) {
            view_mask = mask;
            return *this;
        }

        // Unnamed Draw overloads
        template<typename... TRenderTarget>
        void Draw(
            Rect2D                rect,
            Array<MeshDrawData>&& mesh_data,
            DepthAttachment       depth,
            TRenderTarget&&... render_targets
        ) {
            SubmitDraw(
                std::nullopt, rect, std::move(mesh_data), depth, std::forward<TRenderTarget>(render_targets)...
            );
        }

        template<typename... TRenderTarget>
        void Draw(Rect2D rect, Array<MeshDrawData>&& mesh_data, TRenderTarget&&... render_targets) {
            SubmitDraw(
                std::nullopt,
                rect,
                std::move(mesh_data),
                DepthAttachment{},
                std::forward<TRenderTarget>(render_targets)...
            );
        }

        template<typename... TRenderTarget>
        void Draw(
            Rect2D                   rect,
            std::span<VertexBuffer>  vtx,
            IndexBuffer              idx,
            Array<SingleDrawParam>&& draw_params,
            DepthAttachment          depth,
            TRenderTarget&&... render_targets
        ) {
            SubmitDraw(
                std::nullopt,
                rect,
                MakeSingleMeshDraw(std::move(draw_params), vtx, idx),
                depth,
                std::forward<TRenderTarget>(render_targets)...
            );
        }

        template<typename... TRenderTarget>
        void Draw(
            Rect2D                   rect,
            std::span<VertexBuffer>  vtx,
            IndexBuffer              idx,
            Array<SingleDrawParam>&& draw_params,
            TRenderTarget&&... render_targets
        ) {
            SubmitDraw(
                std::nullopt,
                rect,
                MakeSingleMeshDraw(std::move(draw_params), vtx, idx),
                DepthAttachment{},
                std::forward<TRenderTarget>(render_targets)...
            );
        }

        template<typename... TRenderTarget>
        void Draw(
            Rect2D                   rect,
            std::span<VertexBuffer>  vtx,
            uint32                   vtx_cnt,
            Array<SingleDrawParam>&& draw_params,
            DepthAttachment          depth,
            TRenderTarget&&... render_targets
        ) {
            SubmitDraw(
                std::nullopt,
                rect,
                MakeSingleMeshDraw(std::move(draw_params), vtx, vtx_cnt),
                depth,
                std::forward<TRenderTarget>(render_targets)...
            );
        }

        // Named Draw overloads
        template<typename... TRenderTarget>
        void Draw(
            std::string_view      name,
            Rect2D                rect,
            Array<MeshDrawData>&& mesh_data,
            DepthAttachment       depth,
            TRenderTarget&&... render_targets
        ) {
            SubmitDraw(name, rect, std::move(mesh_data), depth, std::forward<TRenderTarget>(render_targets)...);
        }

        template<typename... TRenderTarget>
        void Draw(
            std::string_view      name,
            Rect2D                rect,
            Array<MeshDrawData>&& mesh_data,
            TRenderTarget&&... render_targets
        ) {
            SubmitDraw(
                name,
                rect,
                std::move(mesh_data),
                DepthAttachment{},
                std::forward<TRenderTarget>(render_targets)...
            );
        }

        template<typename... TRenderTarget>
        void Draw(
            std::string_view         name,
            Rect2D                   rect,
            std::span<VertexBuffer>  vtx,
            IndexBuffer              idx,
            Array<SingleDrawParam>&& draw_params,
            DepthAttachment          depth,
            TRenderTarget&&... render_targets
        ) {
            SubmitDraw(
                name,
                rect,
                MakeSingleMeshDraw(std::move(draw_params), vtx, idx),
                depth,
                std::forward<TRenderTarget>(render_targets)...
            );
        }

        template<typename... TRenderTarget>
        void Draw(
            std::string_view         name,
            Rect2D                   rect,
            std::span<VertexBuffer>  vtx,
            IndexBuffer              idx,
            Array<SingleDrawParam>&& draw_params,
            TRenderTarget&&... render_targets
        ) {
            SubmitDraw(
                name,
                rect,
                MakeSingleMeshDraw(std::move(draw_params), vtx, idx),
                DepthAttachment{},
                std::forward<TRenderTarget>(render_targets)...
            );
        }

        template<typename... TRenderTarget>
        void Draw(
            std::string_view         name,
            Rect2D                   rect,
            Array<SingleDrawParam>&& draw_params,
            DepthAttachment          depth,
            TRenderTarget&&... render_targets
        ) {
            SubmitDraw(
                name,
                rect,
                MakeSingleMeshDraw(std::move(draw_params)),
                depth,
                std::forward<TRenderTarget>(render_targets)...
            );
        }

        template<typename... TRenderTarget>
        void Draw(
            std::string_view         name,
            Rect2D                   rect,
            Array<SingleDrawParam>&& draw_params,
            TRenderTarget&&... render_targets
        ) {
            SubmitDraw(
                name,
                rect,
                MakeSingleMeshDraw(std::move(draw_params)),
                DepthAttachment{},
                std::forward<TRenderTarget>(render_targets)...
            );
        }

        template<typename... TRenderTarget>
        void Draw(
            std::string_view         name,
            Rect2D                   rect,
            std::span<VertexBuffer>  vtx,
            uint32                   vtx_cnt,
            Array<SingleDrawParam>&& draw_params,
            DepthAttachment          depth,
            TRenderTarget&&... render_targets
        ) {
            SubmitDraw(
                name,
                rect,
                MakeSingleMeshDraw(std::move(draw_params), vtx, vtx_cnt),
                depth,
                std::forward<TRenderTarget>(render_targets)...
            );
        }

        template<typename... TRenderTarget>
        void Draw(
            std::string_view         name,
            Rect2D                   rect,
            std::span<VertexBuffer>  vtx,
            uint32                   vtx_cnt,
            Array<SingleDrawParam>&& draw_params,
            TRenderTarget&&... render_targets
        ) {
            SubmitDraw(
                name,
                rect,
                MakeSingleMeshDraw(std::move(draw_params), vtx, vtx_cnt),
                DepthAttachment{},
                std::forward<TRenderTarget>(render_targets)...
            );
        }

        template<typename... TRenderTarget>
        void DrawIndirect(
            std::string_view        name,
            Rect2D                  rect,
            std::span<VertexBuffer> vtx,
            IndexBuffer             idx,
            BufferView              indirect_buffer,
            BufferView              count_buffer,
            uint32                  stride,
            uint32                  max_cnt,
            DepthAttachment         depth,
            TRenderTarget&&... render_targets
        ) {
            Array<MeshDrawData> mesh_data;
            mesh_data.emplace_back(vtx, idx);
            mesh_data.back().DrawIndirect(indirect_buffer, count_buffer, max_cnt, stride);
            SubmitDraw(name, rect, std::move(mesh_data), depth, std::forward<TRenderTarget>(render_targets)...);
        }

        RasterPipeline& pso;
        CommandList&    cmd_list;
        ArrayArguments  args;

    private:
        template<typename... TMeshArgs>
        static Array<MeshDrawData> MakeSingleMeshDraw(Array<SingleDrawParam>&& draw_params, TMeshArgs&&... mesh_args) {
            Array<MeshDrawData> mesh_data;
            mesh_data.emplace_back(std::forward<TMeshArgs>(mesh_args)...);
            mesh_data.back().draw_params = std::move(draw_params);
            return mesh_data;
        }

        template<typename... TRenderTarget>
        void SubmitDraw(
            std::optional<std::string_view> name,
            Rect2D                          rect,
            Array<MeshDrawData>&&           mesh_data,
            DepthAttachment                 depth,
            TRenderTarget&&... render_targets
        ) {
            RenderPassInfo pass_info({std::forward<TRenderTarget>(render_targets)...}, depth, rect);
            pass_info.view_mask = view_mask;
            cmd_list.SetRenderCmds(pso.handle, std::move(args), std::move(pass_info), std::move(mesh_data), name);
        }

        uint32 view_mask = 0;
    };

    struct RENDER_API MultiDrawDispatcher {
        template<typename... TRenderTarget>
        MultiDrawDispatcher(
            CommandList&     _cmd_list,
            std::string_view _name,
            Rect2D           _rect,
            TRenderTarget... _attachments
        ) :
            cmd_list(_cmd_list),
            name(_name) {
            pass_info =
                RenderPassInfo({std::forward<TRenderTarget>(_attachments)...}, DepthAttachment{}, _rect);
        }

        template<typename... TRenderTarget>
        MultiDrawDispatcher(
            CommandList&     _cmd_list,
            std::string_view _name,
            Rect2D           _rect,
            DepthAttachment  _depth,
            TRenderTarget... _attachments
        ) :
            cmd_list(_cmd_list),
            name(_name) {
            pass_info = RenderPassInfo({std::forward<TRenderTarget>(_attachments)...}, _depth, _rect);
        }

        CommandList& cmd_list;

        MultiDrawDispatcher& AcceptDrawBatch(DrawBatch&& _draw_batch) {
            draw_batch = std::move(_draw_batch);
            return *this;
        }
        MultiDrawDispatcher& SetViewMask(uint32 mask) {
            pass_info.view_mask = mask;
            return *this;
        }
        void Dispatch() {
            cmd_list.SetMultiRenderCmds(std::move(pass_info), std::move(draw_batch), name);
        }

    private:
        RenderPassInfo   pass_info;
        DrawBatch        draw_batch;
        std::string_view name;
    };

    struct RENDER_API ComputeDispatcher {
        void Dispatch(
            Vector2ui        group_count,
            std::string_view name    = Command::typenames[(uint32)Command::EType::ShaderDispatch],
            ProfileSection   section = ProfileSection("Other")
        ) {
            Dispatch(uint3(group_count, 1), name, section);
        }
        void Dispatch(
            Vector3ui        group_count,
            std::string_view name    = Command::typenames[(uint32)Command::EType::ShaderDispatch],
            ProfileSection   section = ProfileSection("Other")
        );
        void Dispatch(
            uint32           group_cnt,
            std::string_view name    = Command::typenames[(uint32)Command::EType::ShaderDispatch],
            ProfileSection   section = ProfileSection("Other")
        ) {
            Dispatch(Vector3ui(group_cnt, 1, 1), name, section);
        }
        void DispatchIndirect(
            BufferView,
            std::string_view name    = Command::typenames[(uint32)Command::EType::ShaderDispatch],
            ProfileSection   section = ProfileSection("Other")
        );
        ComputeDispatcher(ComputePipeline& pso, CommandList& cmd_list, ArrayArguments&& args);
        ComputeDispatcher(ComputePipeline& pso, CommandList& cmd_list);
        ComputeDispatcher(ComputePipeline& pso, CommandList& cmd_list, ArrayArgReference args);

        ComputePipeline& pso;
        CommandList&     cmd_list;
        TShaderArgArray  args;
    };
    friend class VulkanCommandQueue;

public:
    RENDER_API CommandList();
    RENDER_API explicit CommandList(EQueueType queue_type);
    RENDER_API ~CommandList();

    template<is_shader_pipeline TGfxPso, typename... TArgs>
    DrawDispatcher Gfx(TGfxPso& pso, TArgs&&... args) {
        if constexpr (sizeof...(TArgs) > 0) {
            ArrayArguments&& bound_args = pso.SetArgs(args...);
            return DrawDispatcher(pso, *this, std::move(bound_args));
        }
        return DrawDispatcher(pso, *this);
    }

    template<typename... TRenderTarget>
    MultiDrawDispatcher Gfx(std::string_view name, Rect2D rect, TRenderTarget&&... attachments) {
        return MultiDrawDispatcher(*this, name, rect, std::forward<TRenderTarget>(attachments)...);
    }

    template<typename... TRenderTarget>
    MultiDrawDispatcher
    Gfx(std::string_view name, Rect2D rect, DepthAttachment depth, TRenderTarget&&... attachments) {
        return MultiDrawDispatcher(*this, name, rect, depth, std::forward<TRenderTarget>(attachments)...);
    }

    template<typename TComputePso, typename... TArgs>
        requires(TComputePso::InnerArgs::arg_size == sizeof...(TArgs))
    ComputeDispatcher Compute(TComputePso& pso, TArgs&&... args) {
        if constexpr (sizeof...(TArgs) > 0) {
            ArrayArguments&& bound_args = pso.SetArgs(args...);
            return ComputeDispatcher(pso, *this, std::move(bound_args));
        }
        return ComputeDispatcher(pso, *this);
    };

    template<typename TComputePso>
    ComputeDispatcher Compute(TComputePso& pso, ArrayArgReference arg_ref) {
        return ComputeDispatcher(pso, *this, arg_ref);
    };

    RENDER_API void CopyFrom(
        BufferView       src,
        BufferView       dst,
        std::string_view name = Command::typenames[(uint32)Command::EType::BufferToBuffer]
    );
    RENDER_API void CopyFrom(
        TextureView      src,
        TextureView      dst,
        std::string_view name = Command::typenames[(uint32)Command::EType::TextureToTexture]
    );
    RENDER_API void CopyFrom(
        TextureView      src,
        BufferView       dst,
        std::string_view name = Command::typenames[(uint32)Command::EType::TextureToBuffer]
    );
    RENDER_API void CopyFrom(
        BufferView       src,
        TextureView      dst,
        std::string_view name = Command::typenames[(uint32)Command::EType::BufferToTexture]
    );
    RENDER_API void CopyFrom(
        std::span<byte>  data,
        BufferView       dst,
        std::string_view name = Command::typenames[(uint32)Command::EType::UploadBuffer]
    );
    RENDER_API void CopyFrom(
        std::span<const byte> data,
        BufferView            dst,
        std::string_view      name = Command::typenames[(uint32)Command::EType::UploadBuffer]
    );
    RENDER_API void CopyFrom(
        std::span<byte>  data,
        TextureView      dst,
        std::string_view name = Command::typenames[(uint32)Command::EType::UploadTexture]
    );
    RENDER_API void CopyFrom(
        std::span<const byte> data,
        TextureView           dst,
        std::string_view      name = Command::typenames[(uint32)Command::EType::UploadTexture]
    );
    RENDER_API void CopyFrom(
        Array<byte>&&    data,
        BufferView       dst,
        std::string_view name = Command::typenames[(uint32)Command::EType::UploadBuffer]
    );
    RENDER_API void CopyFrom(
        Array<byte>&&    data,
        TextureView      dst,
        std::string_view name = Command::typenames[(uint32)Command::EType::UploadTexture]
    );
    RENDER_API void CopyFrom(
        BufferView       src,
        std::span<byte>  data,
        std::string_view name = Command::typenames[(uint32)Command::EType::CopyBackBuffer]
    );
    RENDER_API void CopyFrom(
        TextureView      src,
        std::span<byte>  data,
        std::string_view name = Command::typenames[(uint32)Command::EType::CopyBackTexture]
    );

    // Owning host readback. The returned Future does not expose native
    // synchronization or mapped staging memory; Ready means the GPU copy has
    // retired and an immutable CPU byte snapshot has been materialized.
    [[nodiscard]] RENDER_API ReadbackFuture Readback(
        BufferView       src,
        std::string_view name = Command::typenames[(uint32)Command::EType::CopyBackBuffer]
    );
    [[nodiscard]] RENDER_API ReadbackFuture Readback(
        TextureView      src,
        std::string_view name = Command::typenames[(uint32)Command::EType::CopyBackTexture]
    );

    RENDER_API void UpdateBindlessArray(BindlessArrayRef array);

    RENDER_API void ClearResource(BufferView buffer, uint32 value);
    RENDER_API void ClearResource(TextureView texture, float4 color);
    RENDER_API void ClearResource(TextureView texture, uint32 value);

    RENDER_API void PushScope(
        std::string_view name,
        float4           color = GpuMarkerPalette::Scope()
    );
    RENDER_API void PopScope();

    RENDER_API void PushScopeWithTimeScope(
        std::string_view name,
        float4           color = GpuMarkerPalette::Scope()
    );
    RENDER_API void PopScopeWithTimeScope();

    RENDER_API QueryToken BeginTimestampQuery(std::string_view name = "TimestampQuery");
    RENDER_API void EndTimestampQuery(const QueryToken& token);
    RENDER_API QueryToken BeginOcclusionQuery(std::string_view name = "OcclusionQuery");
    RENDER_API void EndOcclusionQuery(const QueryToken& token);

    // Binds one stable topology source for this recording generation before
    // any timed scope is recorded. Submit/rejection clears the recorder so
    // frame metadata cannot leak into a later generation. The recorder queue
    // must match this CommandList. Passing an empty recorder is an admission
    // error; omit this call entirely to retain the legacy profiling path.
    RENDER_API CommandList& SetGpuScopeRecorder(
        GpuScopeRecorder recorder
    );
    // Selects the modern profiling path for this recording generation even
    // when bounded source admission failed. Timed scopes remain visual
    // markers but must not fall back to the unrelated legacy query stream.
    RENDER_API CommandList&
    SuppressLegacyGpuProfilingForGeneration();
    [[nodiscard]] bool HasGpuScopeRecorder() const noexcept {
        return gpu_scope_recorder.IsBound();
    }
    [[nodiscard]] bool
    IsLegacyGpuProfilingSuppressedForGeneration() const noexcept {
        return suppress_legacy_gpu_profiling_this_generation;
    }

    template<typename Target, typename... Ts>
    static constexpr uint32 CountOf = (uint32(std::is_same_v<Target, Ts>) + ... + 0u);

    template<typename... T>
    void Barriers(EQueueType src_queue, EQueueType dst_queue, EPassType pass, T... args) {
        constexpr uint32 read_tex_cnt  = CountOf<ReadTexture, T...>;
        constexpr uint32 write_tex_cnt = CountOf<WriteTexture, T...>;
        constexpr uint32 read_buf_cnt  = CountOf<ReadBuffer, T...>;
        constexpr uint32 write_buf_cnt = CountOf<WriteBuffer, T...>;
        static_assert(read_tex_cnt + write_tex_cnt + read_buf_cnt + write_buf_cnt > 0, "no barriers");

        BeginBarriers(read_tex_cnt, write_tex_cnt, read_buf_cnt, write_buf_cnt, src_queue, dst_queue);
        (InnerBarrier(args, pass), ...);
        EndBarriers();
    }

    // Explicit barrier seam for an upper-level state compiler. Unlike the
    // legacy overload above, both sides of the dependency and the texture
    // layout/aspect are carried verbatim to the backend.
    RENDER_API void Barriers(
        std::span<const BarrierCreateInfo> barriers,
        EQueueType                         src_queue,
        EQueueType                         dst_queue
    );

    void Barriers(
        std::initializer_list<BarrierCreateInfo> barriers,
        EQueueType                               src_queue,
        EQueueType                               dst_queue
    ) {
        Barriers(
            std::span<const BarrierCreateInfo>(barriers.begin(), barriers.size()),
            src_queue,
            dst_queue
        );
    }

    void Barriers(std::span<const BarrierCreateInfo> barriers) {
        Barriers(barriers, queue_type, queue_type);
    }

    // Declarations include every possible bindless target, not only directly
    // bound arguments. Candidate completeness is the caller's contract; table
    // membership cannot establish which targets a GPU-selected index uses.
    // Storage descriptors expose capabilities; declarations specify which
    // bound subresources are actually read or written by this scope.
    // Nested scopes inherit resources not redeclared by the child scope.
    RENDER_API void BeginResourceAccesses(std::span<const RHIResourceAccess> accesses, std::string_view label);
    RENDER_API void EndResourceAccesses();

    void Barriers(std::initializer_list<BarrierCreateInfo> barriers) {
        Barriers(
            std::span<const BarrierCreateInfo>(barriers.begin(), barriers.size()),
            queue_type,
            queue_type
        );
    }

    void TextureBarriers(
        EQueueType            src_queue,
        EQueueType            dst_queue,
        EPassType             pass,
        Array<ReadTexture>&&  read_tex,
        Array<WriteTexture>&& write_tex
    ) {
        BeginBarriers(read_tex.size(), write_tex.size(), 0, 0, src_queue, dst_queue);
        for (auto& tex : read_tex) {
            InnerBarrier(tex, pass);
        }
        for (auto& tex : write_tex) {
            InnerBarrier(tex, pass);
        }
        EndBarriers();
    }

    void BufferBarriers(
        EQueueType           src_queue,
        EQueueType           dst_queue,
        EPassType            pass,
        Array<ReadBuffer>&&  read_buf,
        Array<WriteBuffer>&& write_buf
    ) {
        BeginBarriers(0, 0, read_buf.size(), write_buf.size(), src_queue, dst_queue);
        for (auto& buf : read_buf) {
            InnerBarrier(buf, pass);
        }
        for (auto& buf : write_buf) {
            InnerBarrier(buf, pass);
        }
        EndBarriers();
    }

    void TextureBarriers(
        EQueueType           src_queue,
        EQueueType           dst_queue,
        EPassType            pass,
        Array<ReadTexture>&& read_tex
    ) {
        BeginBarriers(read_tex.size(), 0, 0, 0, src_queue, dst_queue);
        for (auto& tex : read_tex) {
            InnerBarrier(tex, pass);
        }
        EndBarriers();
    }

    void TextureBarriers(
        EQueueType            src_queue,
        EQueueType            dst_queue,
        EPassType             pass,
        Array<WriteTexture>&& write_tex
    ) {
        BeginBarriers(0, write_tex.size(), 0, 0, src_queue, dst_queue);
        for (auto& tex : write_tex) {
            InnerBarrier(tex, pass);
        }
        EndBarriers();
    }

    RENDER_API void ImportResourcesFromQueue(
        EQueueType             src_queue,
        Array<ImportTexture>&& textures_to_import,
        Array<ImportBuffer>&&  buffers_to_import
    );
    RENDER_API void ExportResourcesToQueue(
        EQueueType             dst_queue,
        Array<ExportTexture>&& textures_to_export,
        Array<ExportBuffer>&&  buffers_to_export
    );

#pragma region[ raytracing ]

    RENDER_API void BuildAccelerationStructures(Array<AccelerationStructureBuildParam>&& params);

    RENDER_API void UpdateRaytracingScene(RaytracingSceneRef scene);
    RENDER_API void UpdateRaytracingScene(UniquePtr<Command>&& prepared_update);

#pragma endregion

#pragma region[ custom commands ]

    RENDER_API void AddCustomCommand(
        UniquePtr<Command>&& cmd,
        std::string_view     name = Command::typenames[(uint32)Command::EType::Custom]
    );

#pragma endregion

    RENDER_API void AddCallback(std::function<void()>&& callback);
    RENDER_API void AddSuccessCallback(std::function<void()>&& callback);

    // Creates a host-visible terminal handle for this recording generation.
    // The Future resolves only after the complete logical submission reaches
    // successful GPU retirement, or Error on any terminal rejection/fault.
    RENDER_API GpuCompletionFuture TrackGpuCompletion(
        std::string_view name = {}
    );
    /**
     * Attaches a native-submission acceptance marker to this CommandList.
     * Unlike CmdSubmit::Signal(), this form is available to independently
     * recorded graph sources before the graph seals their immutable submit.
     */
    RENDER_API void Signal(Fence* fence, uint64 signal_value);
    RENDER_API void Signal(const FenceRef& fence, uint64 signal_value);

    // Rejection-only seam for a terminal recording owner. It must never be
    // called while a producer can still mutate this CommandList.
    RENDER_API void RejectPendingSignals() noexcept;

    RENDER_API ArrayArgReference RegisterArgs(ArrayArguments&& args);

    // Direct command arguments are retained automatically. Custom commands
    // and bindless users must retain resources reachable only through opaque
    // handles. Owners survive rejection cleanup or GPU retirement callbacks.
    RENDER_API void RetainResource(RHIResource* resource);
    RENDER_API void KeepAlive(std::shared_ptr<const void> owner);

    // Terminal rejection-only ownership path. The producer must have stopped
    // mutating this CommandList before it is called. It destructively drops all
    // partial GPU commands, cached arguments, success callbacks and unclosed
    // scopes, returning only ordinary callbacks that must run for CPU/resource
    // cleanup. Unlike Submit(), this never creates a GPU-submittable payload.
    RENDER_API Array<std::function<void()>> DrainOrdinaryCallbacksForRejection();

    // Transaction-wide rejection first phase. It detaches signals and cleanup
    // callbacks, destroys the rejected GPU payload, and installs a fresh
    // generation without running externally re-entrant code. RHIExecutor
    // publishes and notifies only after every sibling crosses this boundary.
    [[nodiscard]] RENDER_API CmdSubmit
    PrepareRecordingRejectionDrain();
    [[nodiscard]] RENDER_API CmdSubmit
    PrepareRecordingRejectionDrain(
        RecordingRejectionPreparation&& preparation
    ) noexcept;

    RENDER_API CmdSubmit Submit();

    /**
     * Seals an independently recorded frontend list and appends its complete
     * payload to this list. No RHI/native submission is created. Command,
     * cached-argument, callback, query, completion and signal order is
     * preserved; the destination's eventual Submit() remains the sole native
     * submission boundary.
     *
     * Both lists must target the same queue and resource-state ownership
     * model, and neither may have an open query, marker, barrier batch or
     * graph-managed recording lease. Failure may consume the source but never
     * publishes it to RHI.
     */
    RENDER_API void AppendRecorded(CommandList&& source);

    // CommandList must remain at a stable address for the lifetime of the
    // returned lease.
    RENDER_API ManagedRecordingLease AcquireManagedRecordingLease();

    [[nodiscard]] bool HasManagedRecordingLease() const noexcept {
        return managed_recording_lease_count != 0;
    }

    RENDER_API bool IsEmpty() const;

    [[nodiscard]] uint64 GetSealGeneration() const noexcept {
        return seal_generation;
    }

    [[nodiscard]] QueryCancellationView GetQueryCancellationView() const noexcept {
        return query_cancellation_domain.GetView();
    }

    [[nodiscard]] GpuCompletionCancellationView
    GetGpuCompletionCancellationView() const noexcept {
        return gpu_completion_cancellation_domain.GetView();
    }

    [[nodiscard]] bool HasOpenQueries() const noexcept {
        return !active_query_stack.empty();
    }

    [[nodiscard]] bool HasOpenTimestampQueries() const noexcept {
        for (const QueryToken& token : active_query_stack) {
            if (token.Kind() == QueryKind::Timestamp) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] bool HasOpenOcclusionQueries() const noexcept {
        for (const QueryToken& token : active_query_stack) {
            if (token.Kind() == QueryKind::Occlusion) {
                return true;
            }
        }
        return false;
    }

    EQueueType GetQueueType() const noexcept {
        return queue_type;
    }

    CommandList& SetTranslateExecutionClass(
        ERHITranslateExecutionClass execution_class
    ) noexcept {
        translate_execution_class = execution_class;
        return *this;
    }

    CommandList& SetResourceStateOwnership(
        ERHIResourceStateOwnership ownership
    ) noexcept {
        resource_state_ownership = ownership;
        return *this;
    }

    bool HasExplicitResourceStateOwnership() const noexcept {
        return resource_state_ownership != ERHIResourceStateOwnership::BackendTracked;
    }

    ERHITranslateExecutionClass GetTranslateExecutionClass() const noexcept {
        return translate_execution_class;
    }

    ERHIResourceStateOwnership GetResourceStateOwnership() const noexcept {
        return resource_state_ownership;
    }

private:
    friend DrawDispatcher;
    friend ComputeDispatcher;
    friend class CommandQueue;

    RENDER_API void SetRenderCmds(
        PipelineHandle&  handle,
        ArrayArguments&& args,
        RenderPassInfo&&,
        Array<MeshDrawData>&&,
        std::optional<std::string_view> name = std::nullopt
    );
    RENDER_API void SetMultiRenderCmds(RenderPassInfo&&, DrawBatch&&, std::string_view name);

    RENDER_API void BeginBarriers(
        uint32     read_tex_cnt,
        uint32     write_tex_cnt,
        uint32     read_buf_cnt,
        uint32     write_buf_cnt,
        EQueueType src_queue,
        EQueueType dst_queue
    );
    RENDER_API void InnerBarrier(ReadBuffer buffer, EPassType pass) {
        InnerReadBuffer(buffer.buffer, buffer.state, pass);
    }
    RENDER_API void InnerBarrier(WriteBuffer buffer, EPassType pass) {
        InnerWriteBuffer(buffer.buffer, buffer.state, pass);
    }
    RENDER_API void InnerBarrier(ReadTexture texture, EPassType pass) {
        InnerReadTexture(
            texture.texture,
            texture.state,
            pass,
            texture.publish_external_state
        );
    }
    RENDER_API void InnerBarrier(WriteTexture texture, EPassType pass) {
        InnerWriteTexture(texture.texture, texture.state, pass);
    }

    RENDER_API void InnerReadBuffer(BufferView buffer, EBufferState state, EPassType pass);
    RENDER_API void InnerWriteBuffer(BufferView buffer, EBufferState state, EPassType pass);
    RENDER_API void InnerReadTexture(
        TextureView   texture,
        ETextureState state,
        EPassType     pass,
        bool          publish_external_state = false
    );
    RENDER_API void InnerWriteTexture(TextureView texture, ETextureState state, EPassType pass);
    RENDER_API void EndBarriers();

    RENDER_API void RejectPendingQueries(std::string_view reason) noexcept;
    RENDER_API void RejectPendingGpuCompletions(
        std::string_view reason
    ) noexcept;
    RENDER_API QueryToken BeginTimestampQueryWithCallback(
        std::string_view       name,
        QueryFuture::Callback  callback
    );

    void Retain(BufferView view) {
        RetainResource(view.GetBuffer());
    }
    void Retain(TextureView view) {
        RetainResource(view.GetTexture());
    }
    void Retain(const ArrayArguments& args);
    void Retain(const TShaderArgArray& args);
    void Retain(const RenderPassInfo& pass);
    void Retain(const MeshDrawData& draw);
    void Retain(const DispatchMeshData& draw);
    void Retain(const IndirectDrawParam& draw);

    // Recorded command stream, resource lifetime, and cached arguments for the current generation.
    std::shared_ptr<RHICommandLifetime> lifetime;
    Array<UniquePtr<Command>>           commands;
    Command*                            current_barriers{nullptr};
    TCachedArgArray                     cached_args;

    // Host callbacks, GPU completions, queries, and timeline signals owned by this generation.
    Array<std::function<void()>>    callbacks;
    Array<std::function<void()>>    success_callbacks;
    Array<GpuCompletionToken>       gpu_completion_tokens;
    GpuCompletionCancellationDomain gpu_completion_cancellation_domain;
    Array<QueryToken>               query_tokens;
    Array<QueryToken>               active_query_stack;
    QueryCancellationDomain         query_cancellation_domain;
    Array<SignalEvent>              signal_events;
    Array<FenceRef>                 signal_rejection_keepalives;

    // Queue target, submission contract, and managed-recording guard state.
    EQueueType                  queue_type{EQueueType::Graphics};
    ERHITranslateExecutionClass translate_execution_class{ERHITranslateExecutionClass::Parallel};
    ERHIResourceStateOwnership  resource_state_ownership{ERHIResourceStateOwnership::BackendTracked};
    // Monotonic mutation epoch for destructive sealing/draining operations.
    // Managed recorders snapshot it around user callbacks so a callback cannot
    // silently split or discard a graph-owned command stream.
    uint64 seal_generation{0};
    uint32 managed_recording_lease_count{0};
    uint64 query_owner_id{0};

    // Debug/profiling scope stack and modern GPU scope recorder state.
    struct ScopeState {
        std::string              name;
        float4                   color;
        bool                     timed_scope      = false;
        bool                     legacy_timestamp = false;
        QueryToken               timestamp_query{};
        GpuScopeCompletionTicket gpu_scope_ticket{};
        uint64                   previous_gpu_scope_id{0};
        uint32                   previous_gpu_scope_depth{0};
        bool                     suppresses_modern_children{false};
    };

    Stack<ScopeState>         scope_stack;
    UnorderedSet<std::string> timestamp_scope_names;
    GpuScopeRecorder          gpu_scope_recorder{};
    uint64                    active_gpu_scope_id{0};
    uint32                    active_gpu_scope_depth{0};
    uint32                    gpu_scope_suppression_depth{0};
    bool                      gpu_scope_recorder_bound_this_generation{false};
    bool                      suppress_legacy_gpu_profiling_this_generation{false};
};

// Non-copyable, non-movable RAII wrapper used by high-level render code. It guarantees that a
// visual/timestamp scope is closed on every return path and prevents a scope
// from leaking across CommandList::Submit(). Keeping the guard immobile also
// prevents a non-top scope from being moved and accidentally popping a nested
// marker.
class [[nodiscard]] ScopedGpuMarker {
public:
    ScopedGpuMarker(
        CommandList&  _cmd_list,
        std::string_view _name,
        float4        _color = GpuMarkerPalette::Scope(),
        EGpuMarkerMode _mode = EGpuMarkerMode::Label
    ) :
        cmd_list(&_cmd_list),
        mode(_mode) {
        if (mode == EGpuMarkerMode::Timestamp) {
            cmd_list->PushScopeWithTimeScope(_name, _color);
        } else {
            cmd_list->PushScope(_name, _color);
        }
    }

    ~ScopedGpuMarker() {
        Close();
    }

    ScopedGpuMarker(const ScopedGpuMarker&)            = delete;
    ScopedGpuMarker& operator=(const ScopedGpuMarker&) = delete;
    ScopedGpuMarker(ScopedGpuMarker&&)                 = delete;
    ScopedGpuMarker& operator=(ScopedGpuMarker&&)      = delete;

    void Close() noexcept {
        if (!cmd_list) {
            return;
        }
        if (mode == EGpuMarkerMode::Timestamp) {
            cmd_list->PopScopeWithTimeScope();
        } else {
            cmd_list->PopScope();
        }
        cmd_list = nullptr;
    }

private:
    CommandList*   cmd_list = nullptr;
    EGpuMarkerMode mode     = EGpuMarkerMode::Label;
};

} // namespace Moer::Render
#endif
