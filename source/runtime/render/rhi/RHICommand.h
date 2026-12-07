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

    MeshDrawData(std::span<VertexBuffer> _vtx_views, IndexBuffer _index_buffer) : idx_view(_index_buffer) {
        vtx_views.assign(_vtx_views.begin(), _vtx_views.end());
    }

    MeshDrawData(std::span<VertexBuffer> _vtx_views, uint32 _index_cnt) : idx_view(_index_cnt) {
        vtx_views.assign(_vtx_views.begin(), _vtx_views.end());
    }

    void EmplaceDrawIndexed(
        uint32 _first_index,
        uint32 _index_cnt,
        uint32 _first_vertex,
        uint32 _first_instance,
        uint32 _instance_cnt = 1
    ) {

        draw_params.emplace_back(
            SingleDrawParam{_index_cnt, _instance_cnt, _first_index, _first_vertex, _first_instance}
        );
    }

    void DrawIndirect(BufferView _buffer, uint32 _count, uint32 _stride) {
        indirect_draw_param = IndirectDrawParam{_buffer, std::nullopt, _count, _stride};
    }

    void DrawIndirect(BufferView _buffer, BufferView _count_buffer, uint32 _max_cnt, uint32 _stride) {
        indirect_draw_param = IndirectDrawParam{_buffer, _count_buffer, _max_cnt, _stride};
    }

    void EmplaceDraw(uint32 _vertex_cnt, uint32 _first_vertex, uint32 _first_instance, uint32 _instance_cnt = 1) {

        draw_params.emplace_back(
            SingleDrawParam{_vertex_cnt, _instance_cnt, 0, _first_vertex, _first_instance}
        );
    }
    void Reserve(uint32 _size) {
        draw_params.reserve(_size);
    }
};

//Mesh Shader
struct DispatchMeshData {
    std::variant<IndirectDrawParam, Vector3ui> draw_param;

    static DispatchMeshData Dispatch(Vector3ui _group_count) {
        return DispatchMeshData{_group_count};
    }

    static DispatchMeshData DispatchIndirect(BufferView _buffer, uint32 _count, uint32 _stride) {
        return DispatchMeshData{IndirectDrawParam{_buffer, std::nullopt, _count, _stride}};
    }

    static DispatchMeshData
    DispatchIndirectCount(BufferView _buffer, BufferView _count_buffer, uint32 _max_cnt, uint32 _stride) {
        return DispatchMeshData{IndirectDrawParam{_buffer, _count_buffer, _max_cnt, _stride}};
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

    void RegisterDrawDatas(Array<MeshDrawData>&& _mesh_data) {
        mesh_dispatch_data = std::move(_mesh_data);
    }

    void RegisterDrawData(MeshDrawData&& _mesh_data) {
        if (std::holds_alternative<Array<DispatchMeshData>>(mesh_dispatch_data)) {
            mesh_dispatch_data = Array<MeshDrawData>{};
        }
        std::get<Array<MeshDrawData>>(mesh_dispatch_data).emplace_back(std::move(_mesh_data));
    }

    void RegisterMeshDispatch(Array<DispatchMeshData>&& _dispatch_data) {
        mesh_dispatch_data = std::move(_dispatch_data);
    }

    void RegisterMeshDispatch(DispatchMeshData&& _dispatch_data) {
        if (std::holds_alternative<Array<MeshDrawData>>(mesh_dispatch_data)) {
            mesh_dispatch_data = Array<DispatchMeshData>{};
        }
        std::get<Array<DispatchMeshData>>(mesh_dispatch_data).emplace_back(std::move(_dispatch_data));
    }
};
//Contains Array of DrawCmdData with Same RenderTargets and depth
struct DrawBatch {
    Array<DrawBatchElement> draw_cmds;

    template<typename TPipeline, typename... Ts>
    DrawBatchElement& Emplace(PipelineHandle _handle, Ts&&... _args) {
        DrawBatchElement& cmd = draw_cmds.emplace_back();
        cmd.args              = std::move(TPipeline::SetArgs(std::forward<Ts>(_args)...));
        cmd.handle            = _handle;

        return cmd;
    }

    DrawBatchElement& Emplace(PipelineHandle _handle, ArrayArgReference _reference) {
        DrawBatchElement& cmd = draw_cmds.emplace_back();
        cmd.args              = _reference;
        cmd.handle            = _handle;

        return cmd;
    }

    DrawBatchElement& Emplace(ArrayArguments&& _args, PipelineHandle _handle) {
        DrawBatchElement& cmd = draw_cmds.emplace_back();
        cmd.args              = std::move(_args);
        cmd.handle            = _handle;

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

        ManagedRecordingLease(ManagedRecordingLease&& _other) noexcept;
        ManagedRecordingLease& operator=(ManagedRecordingLease&& _other) noexcept;

        void Release() noexcept;
        [[nodiscard]] bool IsActive() const noexcept {
            return command_list != nullptr;
        }

    private:
        friend class CommandList;
        explicit ManagedRecordingLease(CommandList& _command_list) noexcept :
            command_list(&_command_list) {}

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

    RENDER_API CommandList(CommandList&& _other);
    RENDER_API CommandList& operator=(CommandList&& _other);

public:
    struct RENDER_API DrawDispatcher {
        DrawDispatcher(RasterPipeline& _pso, CommandList& _cmd_list);

        DrawDispatcher(RasterPipeline& _pso, CommandList& _cmd_list, ArrayArguments&& _args);

        DrawDispatcher& SetViewMask(uint32 mask) {
            view_mask = mask;
            return *this;
        }

        // Unnamed Draw overloads
        template<typename... TRenderTarget>
        void Draw(
            Rect2D                _rect,
            Array<MeshDrawData>&& _mesh_data,
            DepthAttachment       _depth,
            TRenderTarget&&... _render_targets
        ) {
            SubmitDraw(
                std::nullopt, _rect, std::move(_mesh_data), _depth, std::forward<TRenderTarget>(_render_targets)...
            );
        }

        template<typename... TRenderTarget>
        void Draw(Rect2D _rect, Array<MeshDrawData>&& _mesh_data, TRenderTarget&&... _render_targets) {
            SubmitDraw(
                std::nullopt,
                _rect,
                std::move(_mesh_data),
                DepthAttachment{},
                std::forward<TRenderTarget>(_render_targets)...
            );
        }

        template<typename... TRenderTarget>
        void Draw(
            Rect2D                   _rect,
            std::span<VertexBuffer>  _vtx,
            IndexBuffer              _idx,
            Array<SingleDrawParam>&& _draw_params,
            DepthAttachment          _depth,
            TRenderTarget&&... _render_targets
        ) {
            SubmitDraw(
                std::nullopt,
                _rect,
                MakeSingleMeshDraw(std::move(_draw_params), _vtx, _idx),
                _depth,
                std::forward<TRenderTarget>(_render_targets)...
            );
        }

        template<typename... TRenderTarget>
        void Draw(
            Rect2D                   _rect,
            std::span<VertexBuffer>  _vtx,
            IndexBuffer              _idx,
            Array<SingleDrawParam>&& _draw_params,
            TRenderTarget&&... _render_targets
        ) {
            SubmitDraw(
                std::nullopt,
                _rect,
                MakeSingleMeshDraw(std::move(_draw_params), _vtx, _idx),
                DepthAttachment{},
                std::forward<TRenderTarget>(_render_targets)...
            );
        }

        template<typename... TRenderTarget>
        void Draw(
            Rect2D                   _rect,
            std::span<VertexBuffer>  _vtx,
            uint32                   _vtx_cnt,
            Array<SingleDrawParam>&& _draw_params,
            DepthAttachment          _depth,
            TRenderTarget&&... _render_targets
        ) {
            SubmitDraw(
                std::nullopt,
                _rect,
                MakeSingleMeshDraw(std::move(_draw_params), _vtx, _vtx_cnt),
                _depth,
                std::forward<TRenderTarget>(_render_targets)...
            );
        }

        // Named Draw overloads
        template<typename... TRenderTarget>
        void Draw(
            std::string_view      _name,
            Rect2D                _rect,
            Array<MeshDrawData>&& _mesh_data,
            DepthAttachment       _depth,
            TRenderTarget&&... _render_targets
        ) {
            SubmitDraw(_name, _rect, std::move(_mesh_data), _depth, std::forward<TRenderTarget>(_render_targets)...);
        }

        template<typename... TRenderTarget>
        void Draw(
            std::string_view      _name,
            Rect2D                _rect,
            Array<MeshDrawData>&& _mesh_data,
            TRenderTarget&&... _render_targets
        ) {
            SubmitDraw(
                _name,
                _rect,
                std::move(_mesh_data),
                DepthAttachment{},
                std::forward<TRenderTarget>(_render_targets)...
            );
        }

        template<typename... TRenderTarget>
        void Draw(
            std::string_view         _name,
            Rect2D                   _rect,
            std::span<VertexBuffer>  _vtx,
            IndexBuffer              _idx,
            Array<SingleDrawParam>&& _draw_params,
            DepthAttachment          _depth,
            TRenderTarget&&... _render_targets
        ) {
            SubmitDraw(
                _name,
                _rect,
                MakeSingleMeshDraw(std::move(_draw_params), _vtx, _idx),
                _depth,
                std::forward<TRenderTarget>(_render_targets)...
            );
        }

        template<typename... TRenderTarget>
        void Draw(
            std::string_view         _name,
            Rect2D                   _rect,
            std::span<VertexBuffer>  _vtx,
            IndexBuffer              _idx,
            Array<SingleDrawParam>&& _draw_params,
            TRenderTarget&&... _render_targets
        ) {
            SubmitDraw(
                _name,
                _rect,
                MakeSingleMeshDraw(std::move(_draw_params), _vtx, _idx),
                DepthAttachment{},
                std::forward<TRenderTarget>(_render_targets)...
            );
        }

        template<typename... TRenderTarget>
        void Draw(
            std::string_view         _name,
            Rect2D                   _rect,
            Array<SingleDrawParam>&& _draw_params,
            DepthAttachment          _depth,
            TRenderTarget&&... _render_targets
        ) {
            SubmitDraw(
                _name,
                _rect,
                MakeSingleMeshDraw(std::move(_draw_params)),
                _depth,
                std::forward<TRenderTarget>(_render_targets)...
            );
        }

        template<typename... TRenderTarget>
        void Draw(
            std::string_view         _name,
            Rect2D                   _rect,
            Array<SingleDrawParam>&& _draw_params,
            TRenderTarget&&... _render_targets
        ) {
            SubmitDraw(
                _name,
                _rect,
                MakeSingleMeshDraw(std::move(_draw_params)),
                DepthAttachment{},
                std::forward<TRenderTarget>(_render_targets)...
            );
        }

        template<typename... TRenderTarget>
        void Draw(
            std::string_view         _name,
            Rect2D                   _rect,
            std::span<VertexBuffer>  _vtx,
            uint32                   _vtx_cnt,
            Array<SingleDrawParam>&& _draw_params,
            DepthAttachment          _depth,
            TRenderTarget&&... _render_targets
        ) {
            SubmitDraw(
                _name,
                _rect,
                MakeSingleMeshDraw(std::move(_draw_params), _vtx, _vtx_cnt),
                _depth,
                std::forward<TRenderTarget>(_render_targets)...
            );
        }

        template<typename... TRenderTarget>
        void Draw(
            std::string_view         _name,
            Rect2D                   _rect,
            std::span<VertexBuffer>  _vtx,
            uint32                   _vtx_cnt,
            Array<SingleDrawParam>&& _draw_params,
            TRenderTarget&&... _render_targets
        ) {
            SubmitDraw(
                _name,
                _rect,
                MakeSingleMeshDraw(std::move(_draw_params), _vtx, _vtx_cnt),
                DepthAttachment{},
                std::forward<TRenderTarget>(_render_targets)...
            );
        }

        template<typename... TRenderTarget>
        void DrawIndirect(
            std::string_view        _name,
            Rect2D                  _rect,
            std::span<VertexBuffer> _vtx,
            IndexBuffer             _idx,
            BufferView              _indirect_buffer,
            BufferView              _count_buffer,
            uint32                  _stride,
            uint32                  _max_cnt,
            DepthAttachment         _depth,
            TRenderTarget&&... _render_targets
        ) {
            Array<MeshDrawData> mesh_data;
            mesh_data.emplace_back(_vtx, _idx);
            mesh_data.back().DrawIndirect(_indirect_buffer, _count_buffer, _max_cnt, _stride);
            SubmitDraw(_name, _rect, std::move(mesh_data), _depth, std::forward<TRenderTarget>(_render_targets)...);
        }

        RasterPipeline& pso;
        CommandList&    cmd_list;
        ArrayArguments  args;

    private:
        template<typename... TMeshArgs>
        static Array<MeshDrawData> MakeSingleMeshDraw(Array<SingleDrawParam>&& _draw_params, TMeshArgs&&... _mesh_args) {
            Array<MeshDrawData> mesh_data;
            mesh_data.emplace_back(std::forward<TMeshArgs>(_mesh_args)...);
            mesh_data.back().draw_params = std::move(_draw_params);
            return mesh_data;
        }

        template<typename... TRenderTarget>
        void SubmitDraw(
            std::optional<std::string_view> _name,
            Rect2D                          _rect,
            Array<MeshDrawData>&&           _mesh_data,
            DepthAttachment                 _depth,
            TRenderTarget&&... _render_targets
        ) {
            RenderPassInfo pass_info({std::forward<TRenderTarget>(_render_targets)...}, _depth, _rect);
            pass_info.view_mask = view_mask;
            cmd_list.SetRenderCmds(pso.handle, std::move(args), std::move(pass_info), std::move(_mesh_data), _name);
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
        MultiDrawDispatcher& SetViewMask(uint32 _mask) {
            pass_info.view_mask = _mask;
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
            Vector2ui        _group_count,
            std::string_view _name    = Command::typenames[(uint32)Command::EType::ShaderDispatch],
            ProfileSection   _section = ProfileSection("Other")
        ) {
            Dispatch(uint3(_group_count, 1), _name, _section);
        }
        void Dispatch(
            Vector3ui        _group_count,
            std::string_view _name    = Command::typenames[(uint32)Command::EType::ShaderDispatch],
            ProfileSection   _section = ProfileSection("Other")
        );
        void Dispatch(
            uint32           _group_cnt,
            std::string_view _name    = Command::typenames[(uint32)Command::EType::ShaderDispatch],
            ProfileSection   _section = ProfileSection("Other")
        ) {
            Dispatch(Vector3ui(_group_cnt, 1, 1), _name, _section);
        }
        void DispatchIndirect(
            BufferView,
            std::string_view _name    = Command::typenames[(uint32)Command::EType::ShaderDispatch],
            ProfileSection   _section = ProfileSection("Other")
        );
        ComputeDispatcher(ComputePipeline& _pso, CommandList& _cmd_list, ArrayArguments&& _args);
        ComputeDispatcher(ComputePipeline& _pso, CommandList& _cmd_list);
        ComputeDispatcher(ComputePipeline& _pso, CommandList& _cmd_list, ArrayArgReference _args);

        ComputePipeline& pso;
        CommandList&     cmd_list;
        TShaderArgArray  args;
    };
    friend class VulkanCommandQueue;

public:
    RENDER_API CommandList();
    RENDER_API explicit CommandList(EQueueType _queue_type);
    RENDER_API ~CommandList();

    template<is_shader_pipeline TGfxPso, typename... TArgs>
    DrawDispatcher Gfx(TGfxPso& _pso, TArgs&&... _args) {
        if constexpr (sizeof...(TArgs) > 0) {
            ArrayArguments&& args = _pso.SetArgs(_args...);
            return DrawDispatcher(_pso, *this, std::move(args));
        }
        return DrawDispatcher(_pso, *this);
    }

    template<typename... TRenderTarget>
    MultiDrawDispatcher Gfx(std::string_view _name, Rect2D _rect, TRenderTarget&&... _attachments) {
        return MultiDrawDispatcher(*this, _name, _rect, std::forward<TRenderTarget>(_attachments)...);
    }

    template<typename... TRenderTarget>
    MultiDrawDispatcher
    Gfx(std::string_view _name, Rect2D _rect, DepthAttachment _depth, TRenderTarget&&... _attachments) {
        return MultiDrawDispatcher(*this, _name, _rect, _depth, std::forward<TRenderTarget>(_attachments)...);
    }

    template<typename TComputePso, typename... TArgs>
        requires(TComputePso::InnerArgs::arg_size == sizeof...(TArgs))
    ComputeDispatcher Compute(TComputePso& _pso, TArgs&&... _args) {
        if constexpr (sizeof...(TArgs) > 0) {
            ArrayArguments&& args = _pso.SetArgs(_args...);
            return ComputeDispatcher(_pso, *this, std::move(args));
        }
        return ComputeDispatcher(_pso, *this);
    };

    template<typename TComputePso>
    ComputeDispatcher Compute(TComputePso& _pso, ArrayArgReference _arg_ref) {
        return ComputeDispatcher(_pso, *this, _arg_ref);
    };

    RENDER_API void CopyFrom(
        BufferView       _src,
        BufferView       _dst,
        std::string_view _name = Command::typenames[(uint32)Command::EType::BufferToBuffer]
    );
    RENDER_API void CopyFrom(
        TextureView      _src,
        TextureView      _dst,
        std::string_view _name = Command::typenames[(uint32)Command::EType::TextureToTexture]
    );
    RENDER_API void CopyFrom(
        TextureView      _src,
        BufferView       _dst,
        std::string_view _name = Command::typenames[(uint32)Command::EType::TextureToBuffer]
    );
    RENDER_API void CopyFrom(
        BufferView       _src,
        TextureView      _dst,
        std::string_view _name = Command::typenames[(uint32)Command::EType::BufferToTexture]
    );
    RENDER_API void CopyFrom(
        std::span<byte>  _data,
        BufferView       _dst,
        std::string_view _name = Command::typenames[(uint32)Command::EType::UploadBuffer]
    );
    RENDER_API void CopyFrom(
        std::span<const byte> _data,
        BufferView            _dst,
        std::string_view      _name = Command::typenames[(uint32)Command::EType::UploadBuffer]
    );
    RENDER_API void CopyFrom(
        std::span<byte>  _data,
        TextureView      _dst,
        std::string_view _name = Command::typenames[(uint32)Command::EType::UploadTexture]
    );
    RENDER_API void CopyFrom(
        std::span<const byte> _data,
        TextureView           _dst,
        std::string_view      _name = Command::typenames[(uint32)Command::EType::UploadTexture]
    );
    RENDER_API void CopyFrom(
        Array<byte>&&    _data,
        BufferView       _dst,
        std::string_view _name = Command::typenames[(uint32)Command::EType::UploadBuffer]
    );
    RENDER_API void CopyFrom(
        Array<byte>&&    _data,
        TextureView      _dst,
        std::string_view _name = Command::typenames[(uint32)Command::EType::UploadTexture]
    );
    RENDER_API void CopyFrom(
        BufferView       _src,
        std::span<byte>  _data,
        std::string_view _name = Command::typenames[(uint32)Command::EType::CopyBackBuffer]
    );
    RENDER_API void CopyFrom(
        TextureView      _src,
        std::span<byte>  _data,
        std::string_view _name = Command::typenames[(uint32)Command::EType::CopyBackTexture]
    );

    // Owning host readback. The returned Future does not expose native
    // synchronization or mapped staging memory; Ready means the GPU copy has
    // retired and an immutable CPU byte snapshot has been materialized.
    [[nodiscard]] RENDER_API ReadbackFuture Readback(
        BufferView       _src,
        std::string_view _name = Command::typenames[(uint32)Command::EType::CopyBackBuffer]
    );
    [[nodiscard]] RENDER_API ReadbackFuture Readback(
        TextureView      _src,
        std::string_view _name = Command::typenames[(uint32)Command::EType::CopyBackTexture]
    );

    RENDER_API void UpdateBindlessArray(BindlessArrayRef _array);

    RENDER_API void ClearResource(BufferView _buffer, uint32 _value);
    RENDER_API void ClearResource(TextureView _texture, float4 _color);
    RENDER_API void ClearResource(TextureView _texture, uint32 _value);

    RENDER_API void PushScope(
        std::string_view _name,
        float4           _color = GpuMarkerPalette::Scope()
    );
    RENDER_API void PopScope();

    RENDER_API void PushScopeWithTimeScope(
        std::string_view _name,
        float4           _color = GpuMarkerPalette::Scope()
    );
    RENDER_API void PopScopeWithTimeScope();

    RENDER_API QueryToken BeginTimestampQuery(std::string_view _name = "TimestampQuery");
    RENDER_API void EndTimestampQuery(const QueryToken& _token);
    RENDER_API QueryToken BeginOcclusionQuery(std::string_view _name = "OcclusionQuery");
    RENDER_API void EndOcclusionQuery(const QueryToken& _token);

    // Binds one stable topology source for this recording generation before
    // any timed scope is recorded. Submit/rejection clears the recorder so
    // frame metadata cannot leak into a later generation. The recorder queue
    // must match this CommandList. Passing an empty recorder is an admission
    // error; omit this call entirely to retain the legacy profiling path.
    RENDER_API CommandList& SetGpuScopeRecorder(
        GpuScopeRecorder _recorder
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
    void Barriers(EQueueType _src_queue, EQueueType _dst_queue, EPassType _pass, T... _args) {
        constexpr uint32 read_tex_cnt  = CountOf<ReadTexture, T...>;
        constexpr uint32 write_tex_cnt = CountOf<WriteTexture, T...>;
        constexpr uint32 read_buf_cnt  = CountOf<ReadBuffer, T...>;
        constexpr uint32 write_buf_cnt = CountOf<WriteBuffer, T...>;
        static_assert(read_tex_cnt + write_tex_cnt + read_buf_cnt + write_buf_cnt > 0, "no barriers");

        BeginBarriers(read_tex_cnt, write_tex_cnt, read_buf_cnt, write_buf_cnt, _src_queue, _dst_queue);
        (InnerBarrier(_args, _pass), ...);
        EndBarriers();
    }

    // Explicit barrier seam for an upper-level state compiler. Unlike the
    // legacy overload above, both sides of the dependency and the texture
    // layout/aspect are carried verbatim to the backend.
    RENDER_API void Barriers(
        std::span<const BarrierCreateInfo> _barriers,
        EQueueType                         _src_queue,
        EQueueType                         _dst_queue
    );

    void Barriers(
        std::initializer_list<BarrierCreateInfo> _barriers,
        EQueueType                               _src_queue,
        EQueueType                               _dst_queue
    ) {
        Barriers(
            std::span<const BarrierCreateInfo>(_barriers.begin(), _barriers.size()),
            _src_queue,
            _dst_queue
        );
    }

    void Barriers(std::span<const BarrierCreateInfo> _barriers) {
        Barriers(_barriers, queue_type, queue_type);
    }

    // Declarations include every possible bindless target, not only directly
    // bound arguments. Candidate completeness is the caller's contract; table
    // membership cannot establish which targets a GPU-selected index uses.
    // Storage descriptors expose capabilities; declarations specify which
    // bound subresources are actually read or written by this scope.
    // Nested scopes inherit resources not redeclared by the child scope.
    RENDER_API void BeginResourceAccesses(std::span<const RHIResourceAccess> accesses, std::string_view label);
    RENDER_API void EndResourceAccesses();

    void Barriers(std::initializer_list<BarrierCreateInfo> _barriers) {
        Barriers(
            std::span<const BarrierCreateInfo>(_barriers.begin(), _barriers.size()),
            queue_type,
            queue_type
        );
    }

    void TextureBarriers(
        EQueueType            _src_queue,
        EQueueType            _dst_queue,
        EPassType             _pass,
        Array<ReadTexture>&&  _read_tex,
        Array<WriteTexture>&& _write_tex
    ) {
        BeginBarriers(_read_tex.size(), _write_tex.size(), 0, 0, _src_queue, _dst_queue);
        for (auto& tex : _read_tex) {
            InnerBarrier(tex, _pass);
        }
        for (auto& tex : _write_tex) {
            InnerBarrier(tex, _pass);
        }
        EndBarriers();
    }

    void BufferBarriers(
        EQueueType           _src_queue,
        EQueueType           _dst_queue,
        EPassType            _pass,
        Array<ReadBuffer>&&  _read_buf,
        Array<WriteBuffer>&& _write_buf
    ) {
        BeginBarriers(0, 0, _read_buf.size(), _write_buf.size(), _src_queue, _dst_queue);
        for (auto& buf : _read_buf) {
            InnerBarrier(buf, _pass);
        }
        for (auto& buf : _write_buf) {
            InnerBarrier(buf, _pass);
        }
        EndBarriers();
    }

    void TextureBarriers(
        EQueueType           _src_queue,
        EQueueType           _dst_queue,
        EPassType            _pass,
        Array<ReadTexture>&& _read_tex
    ) {
        BeginBarriers(_read_tex.size(), 0, 0, 0, _src_queue, _dst_queue);
        for (auto& tex : _read_tex) {
            InnerBarrier(tex, _pass);
        }
        EndBarriers();
    }

    void TextureBarriers(
        EQueueType            _src_queue,
        EQueueType            _dst_queue,
        EPassType             _pass,
        Array<WriteTexture>&& _write_tex
    ) {
        BeginBarriers(0, _write_tex.size(), 0, 0, _src_queue, _dst_queue);
        for (auto& tex : _write_tex) {
            InnerBarrier(tex, _pass);
        }
        EndBarriers();
    }

    RENDER_API void ImportResourcesFromQueue(
        EQueueType             _src_queue,
        Array<ImportTexture>&& _textures_to_import,
        Array<ImportBuffer>&&  _buffers_to_import
    );
    RENDER_API void ExportResourcesToQueue(
        EQueueType             _dst_queue,
        Array<ExportTexture>&& _textures_to_export,
        Array<ExportBuffer>&&  _buffers_to_export
    );

#pragma region[ raytracing ]

    RENDER_API void BuildAccelerationStructures(Array<AccelerationStructureBuildParam>&& _params);

    RENDER_API void UpdateRaytracingScene(RaytracingSceneRef _scene);
    RENDER_API void UpdateRaytracingScene(UniquePtr<Command>&& _prepared_update);

#pragma endregion

#pragma region[ custom commands ]

    RENDER_API void AddCustomCommand(
        UniquePtr<Command>&& _cmd,
        std::string_view     _name = Command::typenames[(uint32)Command::EType::Custom]
    );

#pragma endregion

    RENDER_API void AddCallback(std::function<void()>&& _callback);
    RENDER_API void AddSuccessCallback(std::function<void()>&& _callback);

    // Creates a host-visible terminal handle for this recording generation.
    // The Future resolves only after the complete logical submission reaches
    // successful GPU retirement, or Error on any terminal rejection/fault.
    RENDER_API GpuCompletionFuture TrackGpuCompletion(
        std::string_view _name = {}
    );
    /**
     * Attaches a native-submission acceptance marker to this CommandList.
     * Unlike CmdSubmit::Signal(), this form is available to independently
     * recorded graph sources before the graph seals their immutable submit.
     */
    RENDER_API void Signal(Fence* _fence, uint64 _signal_value);
    RENDER_API void Signal(const FenceRef& _fence, uint64 _signal_value);

    // Rejection-only seam for a terminal recording owner. It must never be
    // called while a producer can still mutate this CommandList.
    RENDER_API void RejectPendingSignals() noexcept;

    RENDER_API ArrayArgReference RegisterArgs(ArrayArguments&& _args);

    // Direct command arguments are retained automatically. Custom commands
    // and bindless users must retain resources reachable only through opaque
    // handles. Owners survive rejection cleanup or GPU retirement callbacks.
    RENDER_API void RetainResource(RHIResource* _resource);
    RENDER_API void KeepAlive(std::shared_ptr<const void> _owner);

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
        RecordingRejectionPreparation&& _preparation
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
    RENDER_API void AppendRecorded(CommandList&& _source);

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
        ERHITranslateExecutionClass _execution_class
    ) noexcept {
        translate_execution_class = _execution_class;
        return *this;
    }

    CommandList& SetResourceStateOwnership(
        ERHIResourceStateOwnership _ownership
    ) noexcept {
        resource_state_ownership = _ownership;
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
        PipelineHandle&  _handle,
        ArrayArguments&& _args,
        RenderPassInfo&&,
        Array<MeshDrawData>&&,
        std::optional<std::string_view> _name = std::nullopt
    );
    RENDER_API void SetMultiRenderCmds(RenderPassInfo&&, DrawBatch&&, std::string_view _name);

    RENDER_API void BeginBarriers(
        uint32     _read_tex_cnt,
        uint32     _write_tex_cnt,
        uint32     _read_buf_cnt,
        uint32     _write_buf_cnt,
        EQueueType _src_queue,
        EQueueType _dst_queue
    );
    RENDER_API void InnerBarrier(ReadBuffer _buffer, EPassType _pass) {
        InnerReadBuffer(_buffer.buffer, _buffer.state, _pass);
    }
    RENDER_API void InnerBarrier(WriteBuffer _buffer, EPassType _pass) {
        InnerWriteBuffer(_buffer.buffer, _buffer.state, _pass);
    }
    RENDER_API void InnerBarrier(ReadTexture _texture, EPassType _pass) {
        InnerReadTexture(
            _texture.texture,
            _texture.state,
            _pass,
            _texture.publish_external_state
        );
    }
    RENDER_API void InnerBarrier(WriteTexture _texture, EPassType _pass) {
        InnerWriteTexture(_texture.texture, _texture.state, _pass);
    }

    RENDER_API void InnerReadBuffer(BufferView _buffer, EBufferState _state, EPassType _pass);
    RENDER_API void InnerWriteBuffer(BufferView _buffer, EBufferState _state, EPassType _pass);
    RENDER_API void InnerReadTexture(
        TextureView   _texture,
        ETextureState _state,
        EPassType     _pass,
        bool          _publish_external_state = false
    );
    RENDER_API void InnerWriteTexture(TextureView _texture, ETextureState _state, EPassType _pass);
    RENDER_API void EndBarriers();

    RENDER_API void RejectPendingQueries(std::string_view _reason) noexcept;
    RENDER_API void RejectPendingGpuCompletions(
        std::string_view _reason
    ) noexcept;
    RENDER_API QueryToken BeginTimestampQueryWithCallback(
        std::string_view       _name,
        QueryFuture::Callback  _callback
    );

    void Retain(BufferView _view) {
        RetainResource(_view.GetBuffer());
    }
    void Retain(TextureView _view) {
        RetainResource(_view.GetTexture());
    }
    void Retain(const ArrayArguments& _args);
    void Retain(const TShaderArgArray& _args);
    void Retain(const RenderPassInfo& _pass);
    void Retain(const MeshDrawData& _draw);
    void Retain(const DispatchMeshData& _draw);
    void Retain(const IndirectDrawParam& _draw);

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
