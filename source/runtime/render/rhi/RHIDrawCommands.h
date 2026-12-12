#ifndef MOER_RHI_DRAW_COMMANDS_H
#define MOER_RHI_DRAW_COMMANDS_H

#include "misc/STL.h"
#include "misc/Types.h"
#include "rhi/RHICommand.h"
#include "rhi/RHICommon.h"
#include "rhi/RHIResource.h"
#include "shader/ShaderPipeline.h"

#include <array>
#include <atomic>
#include <memory>
#include <string_view>
#include <utility>
#include <variant>

namespace Moer::Render {

struct UpdateBindlessArrayCmd : public Command {
    // The shuffle shader reads a source index and destination slot per entry.
    struct TableUpload {
        Array<byte>                  data;
        Array<std::array<uint32, 2>> indices;

        TableUpload() = default;
        TableUpload(uint32 count, uint64 stride) : data(count * stride), indices(count) {}
    };

private:
    BindlessArrayRef                  array;
    mutable std::atomic_bool          updates_handed_off{false};
    std::shared_ptr<std::atomic_bool> updates_finalized{std::make_shared<std::atomic_bool>(false)};
    Array<BindlessArray::UpdateCmd>   update_cmds;

public:
    // Vulkan stages these immutable snapshots during recording. Other backends
    // consume only the logical updates and leave the uploads empty.
    const TableUpload index_table;
    const TableUpload textures;
    const TableUpload buffers;

    UpdateBindlessArrayCmd(
        BindlessArrayRef                  _array,
        Array<BindlessArray::UpdateCmd>&& _update_cmds,
        TableUpload&&                     _index_table = {},
        TableUpload&&                     _textures    = {},
        TableUpload&&                     _buffers     = {}
    ) :
        Command(EType::UpdateBindlessArray),
        array(std::move(_array)),
        update_cmds(std::move(_update_cmds)),
        index_table(std::move(_index_table)),
        textures(std::move(_textures)),
        buffers(std::move(_buffers)) {}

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
};

using TClearResource = std::variant<BufferView, TextureView>;
using TClearVar      = std::variant<uint32, float4>;
struct ClearResourceCmd : public Command {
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

private:
    TClearResource resource;
    TClearVar      clear_value;
};

struct SetDrawStateCmd : public Command {
private:
    PipelineHandle      pipeline;
    RenderPassInfo      render_pass_info;
    Array<MeshDrawData> mesh_data;
    ArrayArguments      args;

public:
    SetDrawStateCmd(
        PipelineHandle&       _pipeline,
        ArrayArguments&&      _args,
        RenderPassInfo&&      _info,
        Array<MeshDrawData>&& _draw_data,
        std::string_view      _name = typenames[uint32(EType::SetDrawState)]
    ) :
        Command(EType::SetDrawState, _name),
        pipeline(_pipeline),
        render_pass_info(std::move(_info)),
        mesh_data(std::move(_draw_data)),
        args(std::move(_args)) {}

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
};

struct MultiDrawCmd : public Command {
    DrawBatch      draw_batch;
    RenderPassInfo render_pass_info;

    MultiDrawCmd(DrawBatch&& _batch, RenderPassInfo&& _info, std::string_view _name) :
        Command(EType::MultiDraw, _name),
        draw_batch(std::move(_batch)),
        render_pass_info(std::move(_info)) {}

    EQueueType GetQueueType() const override {
        return EQueueType::Graphics;
    }

    [[nodiscard]] bool CachedArgumentReferencesAreValid(
        size_t cache_size
    ) const noexcept override {
        for (const DrawBatchElement& draw : draw_batch.draw_cmds) {
            if (std::holds_alternative<ArrayArgReference>(draw.args) &&
                std::get<ArrayArgReference>(draw.args).handle >= cache_size) {
                return false;
            }
        }
        return true;
    }

    void RebaseCachedArgumentReferences(uint32 offset) noexcept override {
        if (offset == 0) {
            return;
        }
        for (DrawBatchElement& draw : draw_batch.draw_cmds) {
            if (std::holds_alternative<ArrayArgReference>(draw.args)) {
                std::get<ArrayArgReference>(draw.args).handle += offset;
            }
        }
    }

    const auto& RenderPassInfo() const {
        return render_pass_info;
    }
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
        size_t cache_size
    ) const noexcept override {
        return !std::holds_alternative<ArrayArgReference>(args) ||
               std::get<ArrayArgReference>(args).handle < cache_size;
    }

    void RebaseCachedArgumentReferences(uint32 offset) noexcept override {
        if (offset != 0 &&
            std::holds_alternative<ArrayArgReference>(args)) {
            std::get<ArrayArgReference>(args).handle += offset;
        }
    }

    const auto& Args(const TCachedArgArray& args_cache) const {
        if (std::holds_alternative<ArrayArguments>(args)) {
            return std::get<ArrayArguments>(args);
        }
        return args_cache[std::get<ArrayArgReference>(args).handle];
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
};

struct BuildAccelerationStructuresCmd : public Command {
    explicit BuildAccelerationStructuresCmd(
        Array<AccelerationStructureBuildParam>&& _params,
        std::string_view                         _name = typenames[uint32(EType::BuildAccel)]
    ) :
        Command(EType::BuildAccel, _name), params(std::move(_params)) {}

    EQueueType GetQueueType() const override {
        return EQueueType::Compute;
    }

    const auto& Params() const {
        return params;
    }

private:
    Array<AccelerationStructureBuildParam> params;
};

struct UpdateRaytracingSceneCmd : public Command {
    UpdateRaytracingSceneCmd(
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
        Command(EType::BuildTLAS, _name),
        instance_to_update_ids(std::move(_instances_to_update)),
        instance_data(std::move(_instance_data)),
        scene(std::move(_scene)),
        instance_buffer(std::move(_instance_buffer)),
        scratch_buffer(std::move(_scratch_buffer)),
        tlas(std::move(_tlas)),
        geometry_refs(std::move(_geometry_refs)),
        b_full_refit(_full_refit),
        instance_cnt(_instance_cnt) {}

    EQueueType GetQueueType() const override {
        return EQueueType::Compute;
    }

    const auto& InstancesToUpdate() const {
        return instance_to_update_ids;
    }
    const auto& InstanceData() const {
        return instance_data;
    }

    uint32 InstanceCount() const {
        return instance_cnt;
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
    Array<byte>   instance_data;

    RaytracingSceneRef            scene;
    BufferRef                     instance_buffer;
    BufferRef                     scratch_buffer;
    RaytracingTlasRef             tlas;
    Array<RaytracingGeometryRef>  geometry_refs;

    bool   b_full_refit;
    uint32 instance_cnt;
};

} // namespace Moer::Render

#endif // MOER_RHI_DRAW_COMMANDS_H
