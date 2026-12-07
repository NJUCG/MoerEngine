#ifndef MOER_RHI_DRAW_COMMANDS_H
#define MOER_RHI_DRAW_COMMANDS_H

#include "misc/STL.h"
#include "misc/Types.h"
#include "rhi/RHICommand.h"
#include "rhi/RHICommon.h"
#include "rhi/RHIResource.h"
#include "shader/ShaderPipeline.h"

#include <functional>
#include <span>
#include <string_view>
#include <variant>

namespace Moer::Render {

struct UpdateBindlessArrayCmd : public Command {
private:
    UpdateBindlessArrayCmd() : Command(EType::UpdateBindlessArray) {}
    mutable BindlessArrayRef        array;
    mutable std::atomic_bool         updates_handed_off{false};
    std::shared_ptr<std::atomic_bool> updates_finalized{
        std::make_shared<std::atomic_bool>(false)
    };
    Array<BindlessArray::UpdateCmd> update_cmds;
    Array<byte>                     array_data;
    Array<std::pair<uint32, uint32>> array_indices_dat;
    Array<byte>                     buffer_data;
    Array<std::pair<uint32, uint32>> buffer_indices_dat;
    Array<byte>                     texture_data;
    Array<std::pair<uint32, uint32>> texture_indices_dat;

public:
    ~UpdateBindlessArrayCmd() override {
        if (array && !updates_handed_off.load(std::memory_order_acquire)) {
            try {
                array->DiscardUpdateCommand(update_cmds);
            } catch (...) {
                // Destructors must not turn a dropped command list into a
                // process termination. Backends keep membership ownership
                // alive independently, so a failed rollback remains safe.
            }
        }
    }

    UpdateBindlessArrayCmd(
        BindlessArrayRef                   _array,
        Array<BindlessArray::UpdateCmd>&&  _update_cmds,
        Array<byte>&&                      _array_data,
        Array<std::pair<uint32, uint32>>&& _array_indices_dat,
        Array<byte>&&                      _buffer_data,
        Array<std::pair<uint32, uint32>>&& _buffer_indices_dat,
        Array<byte>&&                      _texture_data,
        Array<std::pair<uint32, uint32>>&& _texture_indices_dat,
        std::string_view                   _name = typenames[uint32(EType::UpdateBindlessArray)]
    ) :
        Command(EType::UpdateBindlessArray, _name),
        array(_array),
        update_cmds(_update_cmds),
        array_data(std::move(_array_data)),
        array_indices_dat(std::move(_array_indices_dat)),
        buffer_data(std::move(_buffer_data)),
        buffer_indices_dat(std::move(_buffer_indices_dat)),
        texture_data(std::move(_texture_data)),
        texture_indices_dat(std::move(_texture_indices_dat)) {

        // assert(texture_updates.size() < 20 && "too many textures");
    }
    auto* Handle() const {
        return array.Get();
    }
    EQueueType GetQueueType() const override {
        return EQueueType::Graphics;
    }
    const auto& UpdateCommands() const {
        return update_cmds;
    }
    bool HandOffUpdates() const {
        bool expected = false;
        return updates_handed_off.compare_exchange_strong(
            expected, true, std::memory_order_acq_rel, std::memory_order_acquire
        );
    }
    bool UpdatesHandedOff() const {
        return updates_handed_off.load(std::memory_order_acquire);
    }
    const auto& UpdateFinalizationToken() const {
        return updates_finalized;
    }
    const auto& ArrayIndicesData() const {
        return array_indices_dat;
    }
    const auto& BufferIndicesData() const {
        return buffer_indices_dat;
    }
    const auto& TextureIndicesData() const {
        return texture_indices_dat;
    }
    size_t ArrayDataSize() const {
        return array_data.size();
    }
    size_t BufferDataSize() const {
        return buffer_data.size();
    }
    size_t TextureDataSize() const {
        return texture_data.size();
    }

    auto StealArrayData() const {
        return std::move(array_data);
    }
    auto StealArrayIndicesData() const {
        return std::move(array_indices_dat);
    }
    auto StealBufferIndicesData() const {
        return std::move(buffer_indices_dat);
    }
    auto StealTextureIndicesData() const {
        return std::move(texture_indices_dat);
    }
    auto StealBufferData() const {
        return std::move(buffer_data);
    }
    auto StealTextureData() const {
        return std::move(texture_data);
    }

    bool HasUpdates() const {
        return !array_indices_dat.empty();
    }
    bool HasBufferUpdates() const {
        return !buffer_indices_dat.empty();
    }
    bool HasTextureUpdates() const {
        return !texture_indices_dat.empty();
    }
};

using TClearResource = std::variant<BufferView, TextureView>;
using TClearVar      = std::variant<uint32, float4>;
struct ClearResourceCmd : public Command {
private:
    ClearResourceCmd() : Command(EType::ClearResource) {}

public:
    ClearResourceCmd(
        BufferView       _buffer,
        uint32           _value,
        std::string_view _name = typenames[uint32(EType::ClearResource)]
    ) :
        Command(EType::ClearResource, _name),
        resource(_buffer),
        clear_value(_value) {}
    ClearResourceCmd(
        TextureView      _texture,
        float4           _value,
        std::string_view _name = typenames[uint32(EType::ClearResource)]
    ) :
        Command(EType::ClearResource, _name),
        resource(_texture),
        clear_value(_value) {}
    ClearResourceCmd(
        TextureView      _texture,
        uint32           _value,
        std::string_view _name = typenames[uint32(EType::ClearResource)]
    ) :
        Command(EType::ClearResource, _name),
        resource(_texture),
        clear_value(_value) {}

    EQueueType GetQueueType() const override {
        return EQueueType::Graphics;
    }
    const auto& Resource() const {
        return resource;
    }
    const auto& ClearValue() const {
        return clear_value;
    }

    bool IsBuffer() const {
        return std::holds_alternative<BufferView>(resource);
    }
    bool IsTexture() const {
        return std::holds_alternative<TextureView>(resource);
    }

    const auto& Buffer() const {
        return std::get<BufferView>(resource);
    }
    const auto& Texture() const {
        return std::get<TextureView>(resource);
    }

    const auto& UIntValue() const {
        return std::get<uint32>(clear_value);
    }
    const auto& Float4Value() const {
        return std::get<float4>(clear_value);
    }

    bool IsUInt() const {
        return std::holds_alternative<uint32>(clear_value);
    }
    bool IsFloat4() const {
        return std::holds_alternative<float4>(clear_value);
    }

    uint64 UnderlyingHandle() const {
        if (IsBuffer()) {
            return uint64(Buffer().GetBuffer());
        }
        return uint64(Texture().texture);
    }

private:
    TClearResource resource;
    TClearVar      clear_value;
};

struct BufferRange {
    uint64 min;
    uint64 max;
    BufferRange(uint64 _offset, uint64 _size) : min(_offset), max(_offset + _size) {}
    BufferRange() : min(0), max(0) {}
    void Merge(const BufferRange& _other) {
        min = std::min(min, _other.min);
        max = std::max(max, _other.max);
    }
};
inline void MergeBufferRange(
    UnorderedMap<Buffer*, BufferRange>& _ranges,
    Buffer*                             _buffer,
    uint64                              _offset,
    uint64                              _size
) {
    BufferRange range(_offset, _size);
    if (auto it = _ranges.find(_buffer); it == _ranges.end()) {
        _ranges.emplace(_buffer, range);
    } else {
        it->second.Merge(range);
    }
}

inline void MergeBufferViewRange(UnorderedMap<Buffer*, BufferRange>& _ranges, const BufferView& _view) {
    MergeBufferRange(_ranges, _view.GetBuffer(), _view.GetByteOffset(), _view.GetByteSize());
}

inline void IterateArgs(
    const ArrayArguments&                         _args,
    std::function<void(const TArg&, uint32 _idx)> _func,
    std::function<void(const TArg&, uint32 _idx)> _bdls_post_func
) {
    int bdls_idx = -1;
    for (int i = 0; i < _args.args.size(); i++) {
        if (std::holds_alternative<BindlessArrayRef>(_args.args[i])) {
            bdls_idx = i;
            continue;
        }
        _func(_args.args[i], i);
    }

    if (bdls_idx != -1) {
        _bdls_post_func(_args.args[bdls_idx], bdls_idx);
    }
}

struct SetDrawStateCmd : public Command {
public:
private:
    PipelineHandle                     pipeline{};
    RenderPassInfo                     render_pass_info;
    Array<MeshDrawData>                mesh_data;
    ArrayArguments                     args;
    UnorderedMap<Buffer*, BufferRange> vertex_buffers;
    UnorderedMap<Buffer*, BufferRange> index_buffers;
    UnorderedMap<Buffer*, BufferRange> indirect_buffers;
    UnorderedMap<Buffer*, BufferRange> draw_count_buffers;

    SetDrawStateCmd(ArrayArguments&& _args) : Command(EType::SetDrawState), args(std::move(_args)) {}

public:
    SetDrawStateCmd(
        PipelineHandle&       _pipeline,
        ArrayArguments&&      _args,
        RenderPassInfo&&      _info,
        Array<MeshDrawData>&& _draw_data,
        std::string_view      _name = typenames[uint32(EType::SetDrawState)]
    ) :
        Command(EType::SetDrawState, _name),
        args(std::move(_args)),
        pipeline(_pipeline),
        render_pass_info(std::move(_info)),
        mesh_data(std::move(_draw_data)) {
        // Keep this scan command-owned and synchronous. A rejected submission may destroy the
        // command immediately, while the dedicated RHI worker is not a registered TaskGraph waiter.
        for (const auto& mesh : mesh_data) {
            for (const auto& vtx_view : mesh.vtx_views) {
                MergeBufferRange(vertex_buffers, vtx_view.buffer, vtx_view.offset, vtx_view.buffer->GetByteSize());
            }
            if (std::holds_alternative<IndexBuffer>(mesh.idx_view)) {
                MergeBufferViewRange(index_buffers, std::get<IndexBuffer>(mesh.idx_view).buffer);
            }
            if (mesh.indirect_draw_param.has_value()) {
                if (mesh.indirect_draw_param->count_buffer.has_value()) {
                    MergeBufferViewRange(draw_count_buffers, mesh.indirect_draw_param->count_buffer.value());
                }
                MergeBufferViewRange(indirect_buffers, mesh.indirect_draw_param->buffer);
            }
        }
    }

    EQueueType GetQueueType() const override {
        return EQueueType::Graphics;
    }

    auto& Pipeline() const {
        return pipeline;
    }
    const auto& RenderPassInfo() const {
        return render_pass_info;
    }
    const auto& DrawData() const {
        return mesh_data;
    }
    const auto& Args() const {
        return args;
    }

    void IterateArgs(
        std::function<void(const TArg&, uint32 _idx)> _func,
        std::function<void(const TArg&, uint32 _idx)> _bdls_post_func
    ) const {
        Moer::Render::IterateArgs(args, std::move(_func), std::move(_bdls_post_func));
    }
    const auto& VertexBuffers() const {
        return vertex_buffers;
    }
    const auto& IndexBuffers() const {
        return index_buffers;
    }
    const auto& IndirectBuffers() const {
        return indirect_buffers;
    }

    const auto& DrawCountBuffers() const {
        return draw_count_buffers;
    }
};

//Between BeginRendering() And EndRendering()
struct MultiDrawCmd : public Command {
public:
    MultiDrawCmd(DrawBatch&& _batch, RenderPassInfo&& _info, std::string_view _name) :
        Command(EType::MultiDraw, _name),
        draw_batch(std::move(_batch)),
        render_pass_info(std::move(_info)) {

        // See SetDrawStateCmd: the resource summary must not outlive its owning command.
        for (const auto& mesh : draw_batch.draw_cmds) {
            if (std::holds_alternative<Array<MeshDrawData>>(mesh.mesh_dispatch_data)) {
                for (const auto& mesh_data : std::get<Array<MeshDrawData>>(mesh.mesh_dispatch_data)) {
                    if (mesh_data.indirect_draw_param.has_value()) {
                        if (mesh_data.indirect_draw_param->count_buffer.has_value()) {
                            MergeBufferViewRange(indirect_buffers, mesh_data.indirect_draw_param->count_buffer.value());
                        }
                        MergeBufferViewRange(indirect_buffers, mesh_data.indirect_draw_param->buffer);
                    }
                    for (const auto& vtx_view : mesh_data.vtx_views) {
                        MergeBufferRange(
                            vertex_buffers, vtx_view.buffer, vtx_view.offset, vtx_view.buffer->GetByteSize()
                        );
                    }
                    if (std::holds_alternative<IndexBuffer>(mesh_data.idx_view)) {
                        MergeBufferViewRange(index_buffers, std::get<IndexBuffer>(mesh_data.idx_view).buffer);
                    }
                }
            } else if (std::holds_alternative<Array<DispatchMeshData>>(mesh.mesh_dispatch_data)) {
                for (const auto& mesh_data : std::get<Array<DispatchMeshData>>(mesh.mesh_dispatch_data)) {
                    if (std::holds_alternative<IndirectDrawParam>(mesh_data.draw_param)) {
                        const auto& indirect_view = std::get<IndirectDrawParam>(mesh_data.draw_param);
                        if (indirect_view.count_buffer.has_value()) {
                            MergeBufferViewRange(indirect_buffers, indirect_view.count_buffer.value());
                        }
                        MergeBufferViewRange(indirect_buffers, indirect_view.buffer);
                    }
                }
            }
        }
    }
    EQueueType GetQueueType() const override {
        return EQueueType::Graphics;
    }

    [[nodiscard]] bool CachedArgumentReferencesAreValid(
        size_t _cache_size
    ) const noexcept override {
        for (const DrawBatchElement& draw : draw_batch.draw_cmds) {
            if (std::holds_alternative<ArrayArgReference>(draw.args) &&
                std::get<ArrayArgReference>(draw.args).handle >= _cache_size) {
                return false;
            }
        }
        return true;
    }

    void RebaseCachedArgumentReferences(uint32 _offset) noexcept override {
        if (_offset == 0) {
            return;
        }
        for (DrawBatchElement& draw : draw_batch.draw_cmds) {
            if (std::holds_alternative<ArrayArgReference>(draw.args)) {
                std::get<ArrayArgReference>(draw.args).handle += _offset;
            }
        }
    }

public:
    DrawBatch      draw_batch;
    RenderPassInfo render_pass_info;

public:
    const auto& VertexBuffers() const {
        return vertex_buffers;
    }

    const auto& IndexBuffers() const {
        return index_buffers;
    }

    const auto& IndirectBuffers() const {
        return indirect_buffers;
    }

    const auto& RenderPassInfo() const {
        return render_pass_info;
    }

private:
    UnorderedMap<Buffer*, BufferRange> vertex_buffers;
    UnorderedMap<Buffer*, BufferRange> index_buffers;
    UnorderedMap<Buffer*, BufferRange> indirect_buffers;
};

struct DispatchIndirectParam {
    BufferView indirect;
};

struct DispatchCmd : public Command {
public:
    using DispatchParam = std::variant<uint3, DispatchIndirectParam>;

private:
    PipelineHandle   pipeline{};
    DispatchParam    param;
    std::string_view profile_section_name{"Other"};
    TShaderArgArray  args;
    DispatchCmd(ArrayArguments&& _args) : Command(EType::ShaderDispatch), args(std::move(_args)) {}

public:
    DispatchCmd(
        TShaderArgArray&& _args,
        PipelineHandle&   _handle,
        uint3             _param,
        ProfileSection    _profile_section,
        std::string_view  _name = typenames[uint32(EType::ShaderDispatch)]
    ) :
        Command(EType::ShaderDispatch, _name),
        param(_param),
        pipeline(_handle),
        profile_section_name(_profile_section.name),
        args(std::move(_args)) {}
    DispatchCmd(
        TShaderArgArray&& _args,
        PipelineHandle&   _handle,
        BufferView        _indirect,
        ProfileSection    _profile_section,
        std::string_view  _name = typenames[uint32(EType::ShaderDispatch)]
    ) :
        Command(EType::ShaderDispatch, _name),
        pipeline(_handle),
        param(DispatchIndirectParam{_indirect}),
        profile_section_name(_profile_section.name),
        args(std::move(_args)) {}

    EQueueType GetQueueType() const override {
        return EQueueType::Compute;
    }

    [[nodiscard]] bool CachedArgumentReferencesAreValid(
        size_t _cache_size
    ) const noexcept override {
        return !std::holds_alternative<ArrayArgReference>(args) ||
               std::get<ArrayArgReference>(args).handle < _cache_size;
    }

    void RebaseCachedArgumentReferences(uint32 _offset) noexcept override {
        if (_offset != 0 &&
            std::holds_alternative<ArrayArgReference>(args)) {
            std::get<ArrayArgReference>(args).handle += _offset;
        }
    }

    const auto& Args(const TCachedArgArray& _args_cache) const {
        if (std::holds_alternative<ArrayArguments>(args)) {
            return std::get<ArrayArguments>(args);
        }
        return _args_cache[std::get<ArrayArgReference>(args).handle];
    }
    auto& Pipeline() const {
        return pipeline;
    }
    auto Param() const {
        return param;
    }
    std::string_view ProfileSectionName() const {
        return profile_section_name;
    }
};

struct TraceRayCmd : public Command {
public:
    using TraceRayParam = std::variant<uint3, BufferView>;

private:
    PipelineHandle pipeline{};
    TraceRayParam  param;
    ArrayArguments args;
    TraceRayCmd(ArrayArguments&& _args) : Command(EType::TraceRay), args(std::move(_args)) {}

public:
    TraceRayCmd(
        ArrayArguments&& _args,
        PipelineHandle   _handle,
        uint3            _param,
        std::string_view _name = typenames[uint32(EType::TraceRay)]
    ) :
        Command(EType::TraceRay, _name),
        param(_param),
        pipeline(_handle),
        args(std::move(_args)) {}
    TraceRayCmd(
        ArrayArguments&& _args,
        PipelineHandle   _handle,
        BufferView       _param,
        std::string_view _name = typenames[uint32(EType::TraceRay)]
    ) :
        Command(EType::TraceRay, _name),
        pipeline(_handle),
        param(_param),
        args(std::move(_args)) {}

    EQueueType GetQueueType() const override {
        return EQueueType::Graphics;
    }

    const auto& Args() const {
        return args;
    }
    const auto& Pipeline() const {
        return pipeline;
    }
    auto Param() const {
        return param;
    }
    void IterateArgs(const std::function<void(const TArg&, uint32)>& visit) const {
        if (!pipeline.IsValid()) {
            return;
        }
        const uint64 active_argument_bits = pipeline.GetState()->GetActiveArgumentBits();
        for (uint32 index = 0; index < args.args.size() && index < 64; ++index) {
            if (active_argument_bits & (uint64(1) << index)) {
                visit(args.args[index], index);
            }
        }
    }
};

struct BuildAccelerationStructuresCmd : public Command {
private:
    BuildAccelerationStructuresCmd() : Command(EType::BuildAccel) {}

public:
    BuildAccelerationStructuresCmd(
        const Array<AccelerationStructureBuildParam>& _params,
        std::string_view                              _name = typenames[uint32(EType::BuildAccel)]
    ) :
        Command(EType::BuildAccel, _name),
        params(_params) {
        Preprocess();
    }
    BuildAccelerationStructuresCmd(
        Array<AccelerationStructureBuildParam>&& _params,
        std::string_view                         _name = typenames[uint32(EType::BuildAccel)]
    ) :
        Command(EType::BuildAccel, _name),
        params(std::move(_params)) {
        Preprocess();
    }

    EQueueType GetQueueType() const override {
        return EQueueType::Compute;
    }

    const auto& Params() const {
        return params;
    }

    auto& Scratch() const {
        return scratch_buffer;
    }

    auto& VtxBuffers() const {
        return vtx_buffers;
    }

    auto& IdxBuffers() const {
        return idx_buffers;
    }

private:
    void Preprocess() {
        // Fault rejection can destroy this command without visiting its resource getters.
        for (const auto& param : params) {
            // vertex and index buffers
            for (const auto& segment : param.geometry->GetInfo().segments) {
                if (segment.vertex_buffer) {
                    vtx_buffers.insert(segment.vertex_buffer);
                }
                if (segment.index_buffer) {
                    idx_buffers.insert(segment.index_buffer);
                }
            }
        }
    }
    Array<AccelerationStructureBuildParam> params;
    mutable BufferView                     scratch_buffer{};
    UnorderedSet<Buffer*>                  vtx_buffers;
    UnorderedSet<Buffer*>                  idx_buffers;
};

struct UpdateRaytracingSceneCmd : public Command {
private:
    UpdateRaytracingSceneCmd() : Command(EType::BuildTLAS) {}

public:
    UpdateRaytracingSceneCmd(
        UnorderedMap<uint64, uint32>&& _related_geoms,
        RaytracingSceneRef             _scene,
        BufferRef                      _instance_buffer,
        BufferRef                      _scratch_buffer,
        RaytracingTlasRef              _tlas,
        Array<RaytracingGeometryRef>&& _geometry_refs,
        Array<uint32>&&                _instances_to_update,
        Array<byte>&&                  _instance_data,
        uint32                         _instance_cnt,
        bool                           _full_refit,
        std::string_view               _name = typenames[uint32(EType::BuildTLAS)]
    ) :
        related_geometries(std::move(_related_geoms)),
        scene(std::move(_scene)),
        instance_buffer(std::move(_instance_buffer)),
        scratch_buffer(std::move(_scratch_buffer)),
        tlas(std::move(_tlas)),
        geometry_refs(std::move(_geometry_refs)),

        instance_to_update_ids(std::move(_instances_to_update)),
        instance_data(std::move(_instance_data)),
        instance_cnt(_instance_cnt),
        b_full_refit(_full_refit),
        Command(EType::BuildTLAS, _name) {}

    EQueueType GetQueueType() const override {
        return EQueueType::Compute;
    }

    const auto& InstancesToUpdate() const {
        return instance_to_update_ids;
    }
    const auto& InstanceData() const {
        return instance_data;
    }

    auto StealInstancesToUpdate() const {
        return std::move(instance_to_update_ids);
    }
    auto StealInstanceData() const {
        return std::move(instance_data);
    }

    auto SceneHandle() const {
        return uint64(scene.Get());
    }

    uint64 InstanceBufferHandle() const {
        return uint64(instance_buffer.Get());
    }
    uint64 ScratchBufferHandle() const {
        return uint64(scratch_buffer.Get());
    }
    uint64 TlasHandle() const {
        return uint64(tlas.Get());
    }

    uint32 InstanceCount() const {
        return instance_cnt;
    }

    bool HasGeometry(uint64 _handle) const {
        return related_geometries.find(_handle) != related_geometries.end();
    }

    const auto& RelatedGeometries() const {
        return related_geometries;
    }

    const RaytracingSceneRef& Scene() const {
        return scene;
    }
    const BufferRef& InstanceBuffer() const {
        return instance_buffer;
    }
    const BufferRef& ScratchBuffer() const {
        return scratch_buffer;
    }
    const RaytracingTlasRef& Tlas() const {
        return tlas;
    }
    const Array<RaytracingGeometryRef>& GeometryRefs() const {
        return geometry_refs;
    }

    bool ForceUpdate() const {
        return b_full_refit;
    }

private:
    Array<uint32> instance_to_update_ids;
    Array<byte> instance_data;

    RaytracingSceneRef            scene;
    BufferRef                     instance_buffer;
    BufferRef                     scratch_buffer;
    RaytracingTlasRef             tlas;
    Array<RaytracingGeometryRef> geometry_refs;

    bool                         b_full_refit = false;
    uint32                       instance_cnt = 0;
    UnorderedMap<uint64, uint32> related_geometries;
};

// Backend-neutral query boundary. The token is copied into both boundaries so
// every translated command buffer retains the same completion identity
// independently of CommandList/CmdSubmit movement.

} // namespace Moer::Render

#endif // MOER_RHI_DRAW_COMMANDS_H
