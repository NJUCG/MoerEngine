#ifndef RHI_RESOURCE_H
#define RHI_RESOURCE_H

#include "PixelFormat.h"
#include "math/Base.h"
#include "math/Matrix.h"
#include "misc/CountableRef.h"
#include "misc/Hash.h"
#include "misc/STL.h"
#include "misc/Traits.h"
#include "misc/Types.h"
#include "rhi/RHICommon.h"
#include "rhi/RHIPipelineState.h"
#include "rhi/RHIWindowSurface.h"

#include <atomic>
#include <cassert>
#include <compare>
#include <initializer_list>
#include <optional>
#include <span>
#include <stdint.h>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace Moer::Render {
inline constexpr std::string_view kDefaultResourceName = "NoName";
class Texture;
class Buffer;
class Fence;
class Sampler;
class DepthBuffer;
class Swapchain;
class BindlessArray;
class RaytracingGeometry;
class RaytracingScene;
class RaytracingTlas;
using TextureRef            = CountableRef<Texture>;
using BufferRef             = CountableRef<Buffer>;
using FenceRef              = CountableRef<Fence>;
using SamplerRef            = CountableRef<Sampler>;
using DepthBufferRef        = CountableRef<DepthBuffer>;
using SwapchainRef          = CountableRef<Swapchain>;
using BindlessArrayRef      = CountableRef<BindlessArray>;
using RaytracingGeometryRef = CountableRef<RaytracingGeometry>;
using RaytracingSceneRef    = CountableRef<RaytracingScene>;
using RaytracingTlasRef     = CountableRef<RaytracingTlas>;

struct TextureWithHandle {
    TextureRef  tex;
    uint32        hdl;         //主Handle
    Array<uint32> mip_handles; //每个Mip的Handle

    uint2  GetSize(uint32 mip = 0) const;
    uint32 GetSizeX(uint32 mip = 0) const;
    uint32 GetSizeY(uint32 mip = 0) const;
    Rect2D GetRect2D(uint32 mip = 0) const;
    uint32 GetMipHandle(uint32 mip) const;
};

struct DepthBufferWithHandle {
    DepthBufferRef tex;
    uint32         hdl = 0;

    uint2 GetSize();
};

struct BufferWithHandle {
    BufferRef buf;
    uint32    hdl = 0;
};

// 如果texture的名字不是编译期决定的，则需要找一个地方存名字。否则string_view会出现悬垂指针
struct DepthBufferWithHandleAndName {
    DepthBufferRef tex;
    uint32         hdl = 0;
    std::string    name;
};

}; // namespace Moer::Render

class Shader;

#pragma region utils definition

struct VertexAttribute {
    EVertexFormat format;
};

struct VertexBinding {
    EVertexInputRate input_rate = EVertexInputRate::VIR_VERTEX;

    Moer::Array<VertexAttribute> vertex_elements;

    VertexBinding() = default;

    template<typename... TAttributes>
        requires(std::is_same_v<std::remove_cvref_t<TAttributes>, VertexAttribute> && ...)
    VertexBinding(TAttributes&&... attributes) : vertex_elements({std::forward<TAttributes>(attributes)...}) {}
};

struct VertexElement {
    VertexElement() = default;

    VertexElement(
        Moer::uint8      _binding_index,
        Moer::uint8      _offset,
        EVertexFormat    _format,
        Moer::uint8      _attribute_index,
        Moer::uint16     _stride,
        EVertexInputRate _input_rate
    ) :
        binding_index(_binding_index),
        offset(_offset),
        format(_format),
        attribute_index(_attribute_index),
        stride(_stride),
        input_rate(_input_rate) {}

    bool operator==(const VertexElement& other) const {
        return binding_index == other.binding_index && offset == other.offset && format == other.format &&
               attribute_index == other.attribute_index && stride == other.stride &&
               input_rate == other.input_rate;
    }
    Moer::uint8                  binding_index;
    Moer::uint8                  offset;
    EVertexFormat               format;
    Moer::uint8                  attribute_index;
    Moer::uint16                 stride;
    EnumInByte<EVertexInputRate> input_rate;
    Moer::uint8                  reserve_byte;
};

static_assert(sizeof(VertexElement) == 8, "VertexElement doesn't match cache line size");

#pragma endregion

class RENDER_API RHIResource {
public:
    explicit RHIResource(ERHIResourceType type = ERHIResourceType::RRT_NONE) : type(type) {}
    virtual ~RHIResource() = default;

public:
    Moer::uint32 AddRef() {
        //first AddRef() happens before DeRef
        Moer::int32 ref_count = flags.AddRef(std::memory_order_acquire);
        assert(ref_count > 0);
        return ref_count;
    };

    Moer::uint32 DeRef() {
        Moer::int32 ref_count = flags.DeRef(std::memory_order_release);
        assert(ref_count >= 0);
        if (ref_count == 0) {
            Destroy();
        }
        return (Moer::uint32)ref_count;
    };
    //only for look-up purposes, don't care about sequences
    Moer::uint32 GetRefCount() const {
        return (Moer::uint32)flags.GetRefCount(std::memory_order_relaxed);
    }

    /**
     * Acquire-loads the intrusive count before reporting sole ownership.
     *
     * This is the synchronization query for pools that reuse a resource after
     * another thread drops its last external reference with DeRef(release).
     */
    [[nodiscard]] bool IsUniquelyReferenced() const {
        return flags.GetRefCount(std::memory_order_acquire) == 1;
    }

    bool IsValid() const {
        return flags.IsValid(std::memory_order_relaxed);
    }

    ERHIResourceType GetResourceType() const {
        return type;
    }

protected:
    virtual void Destroy();

private:
    struct ResourceAtomicFlags {
        std::atomic<Moer::uint32> packed;

        static constexpr Moer::uint32 s_mark_for_delete_mask = 1 << 31;
        static constexpr Moer::uint32 s_is_deleting_mask     = 1 << 30;
        static constexpr Moer::uint32 s_ref_count_mask       = s_is_deleting_mask - 1;

    public:
        Moer::int32 AddRef(std::memory_order memory_order) {
            Moer::uint32 current_packed = packed.fetch_add(1, memory_order);
            assert((current_packed & s_is_deleting_mask) == 0 && "resource is deleting");
            Moer::int32 num_ref = (current_packed & s_ref_count_mask) + 1;
            assert(num_ref < s_mark_for_delete_mask);
            return num_ref;
        }

        Moer::int32 DeRef(std::memory_order memory_order) {
            Moer::uint32 current_packed = packed.fetch_sub(1, memory_order);
            assert((current_packed & s_is_deleting_mask) == 0 && "resource is deleting");
            Moer::int32 num_ref = (current_packed & s_ref_count_mask) - 1;
            assert(num_ref >= 0);
            return num_ref;
        }

        bool IsValid(std::memory_order memory_order) {
            Moer::uint32 current_packed = packed.load(memory_order);
            return (current_packed & s_mark_for_delete_mask) == 0 && (current_packed & s_ref_count_mask) > 0;
        }

        Moer::int32 GetRefCount(std::memory_order memory_order) {
            return packed.load(memory_order) & s_ref_count_mask;
        }
    };

    ERHIResourceType type;
    //for const resource state change
    mutable ResourceAtomicFlags flags;
};

#pragma region new api
namespace Moer::Render {

struct VertexElement {
    EVertexFormat format;
};

struct VertexBinding {
    VertexBinding() = default;
    VertexBinding(std::initializer_list<VertexElement> _elements, EVertexInputRate _vet) :
        vertex_elements(_elements),
        input_rate(_vet) {}
    VertexBinding(VertexElement&& element, EVertexInputRate _vet) :
        vertex_elements({std::move(element)}),
        input_rate(_vet) {}

    Moer::Array<VertexElement> vertex_elements;
    EVertexInputRate           input_rate = VIR_VERTEX;
};

struct VertexStream {
    Moer::Array<VertexBinding> bindings;
    void                       Emplace(VertexBinding&& binding) {
        bindings.emplace_back(std::move(binding));
    }
    void EmplacePerVertex(std::initializer_list<VertexElement> elements) {
        bindings.emplace_back(elements, VIR_VERTEX);
    }
    void EmplacePerInstance(std::initializer_list<VertexElement> elements) {
        bindings.emplace_back(elements, VIR_INSTANCE);
    }
};

struct Sampler {
    Sampler(
        ESamplerFilter          _filter,
        ESamplerAddressMode     _address_mode,
        ESamplerCompareFunction _compare_function = ESamplerCompareFunction::SCF_NEVER
    ) :
        filter(_filter),
        address_mode(_address_mode),
        compare_function(_compare_function) {}
    ESamplerFilter          filter;
    ESamplerAddressMode     address_mode;
    ESamplerCompareFunction compare_function;
};

// Both APIs number the same immutable sampler set. A sampled texture is a
// compact data payload, not an allocation in a combined descriptor table.
inline uint32 SamplerIndex(Sampler sampler) {
    static_assert(uint32(SF_Num) * SAM_Num * SCF_Num <= 256);
    return uint32(sampler.filter) + SF_Num * (uint32(sampler.address_mode) + SAM_Num * uint32(sampler.compare_function));
}

inline constexpr uint32 TextureIndex(uint32 sampled) { return sampled & 0x00ffffffu; }
inline constexpr uint32 TextureSamplerIndex(uint32 sampled) { return sampled >> 24; }
inline constexpr uint32 SampledTexture(uint32 texture, uint32 sampler) { return texture | (sampler << 24); }

class BufferView {
public:
    BufferView() = default;
    RENDER_API BufferView(Buffer* buffer, EPixelFormat fmt = PF_UNDEFINED);

    BufferView(
        Buffer*      _buffer,
        uint64       _byte_offset,
        uint64       _num_elements,
        uint32       _stride,
        EPixelFormat _fmt = PF_UNDEFINED
    ) :
        buffer(_buffer),
        byte_offset(_byte_offset),
        num_elements(_num_elements),
        stride(_stride),
        format(_fmt) {};
    uint32 GetNumElements() const {
        return num_elements;
    }
    uint32 GetStride() const {
        return stride;
    }
    uint64 GetByteOffset() const {
        return byte_offset;
    }
    uint64 GetByteSize() const {
        return num_elements * stride;
    }
    class Buffer* GetBuffer() const {
        return buffer;
    }

    class Buffer* buffer;
    uint64        byte_offset;
    uint64        num_elements;
    uint32        stride;
    EPixelFormat  format = PF_UNDEFINED;
};

struct BufferInfo {
    uint64            size;
    uint32            stride;
    EBufferUsageFlags usage;
    EPixelFormat      format = PF_UNDEFINED;

    BufferInfo() = default;

    BufferInfo(uint64 _size, uint32 _stride, EBufferUsageFlags _usage, EPixelFormat _fmt = PF_UNDEFINED) :
        size(_size),
        stride(_stride),
        usage(_usage),
        format(_fmt) {}

    static BufferInfo GetNull() {
        return {0, 0, EBufferUsageFlags::NONE};
    }

    bool IsNull() const {
        return usage == EBufferUsageFlags::NONE && size == stride && size == 0;
    }
};

class Buffer : public RHIResource {
public:
    /**
	 * @brief Construct a new RHIBuffer object
	 *
	 * @param _info
	 */
    Buffer(const BufferInfo& _info) : RHIResource(RRT_BUFFER), info(_info) {}

    uint32 GetNumElement() const {
        return info.size;
    }
    uint64 GetByteSize() const {
        return info.size * info.stride;
    }
    uint32 GetStride() const {
        return info.stride;
    }
    EBufferUsageFlags GetUsage() const {
        return info.usage;
    }
    EPixelFormat GetFormat() const {
        return info.format;
    }
    const std::string_view GetName() const {
        return debug_name.has_value() ? std::string_view(*debug_name) : kDefaultResourceName;
    }

    RENDER_API BufferView GetView(uint64 byte_offset = 0, uint64 byte_size = UINT64_MAX);
    RENDER_API BufferView GetView(EPixelFormat fmt, uint64 byte_offset = 0, uint64 byte_size = UINT64_MAX);
    virtual RENDER_API void SetName(const std::string_view name) = 0;
    // Owning readback requires both payload materialization and a backend
    // completion path capable of publishing Ready. Backends must opt in
    // explicitly so CommandList never returns a Future that is guaranteed to
    // fail after recording.
    [[nodiscard]] virtual bool SupportsOwningReadback() const noexcept {
        return false;
    }

protected:
    /**
	 * @brief Create an empty RHIBuffer, do nothing in rhi backend
	 *
	 */
    Buffer() : RHIResource(RRT_BUFFER) {}
    std::optional<std::string> debug_name;

protected:
    BufferInfo info;
};

struct RENDER_API TextureView {
public:
    TextureView() = default;
    TextureView(class Texture*);
    TextureView(TextureRef);
    TextureView(Texture* texture, EPixelFormat fmt, uint8 mip_idx, uint8 mip_cnt);
    class Texture* texture;
    EPixelFormat   format;
    uint3          offset{};
    uint3          extent{};
    uint8          mip_level = 0;
    uint8          num_mips;
    uint8          array_layer = 0;
    uint8          num_array;
    Texture*       GetTexture() const {
        return texture;
    }
    TextureView Slice(uint32 layer, uint32 count = 1) const;
};

template<typename TTexture>
struct TextureSubresourceKeyT {
    TTexture* texture{nullptr};
    uint8     mip_level{0};
    uint8     mip_count{1};
    uint8     array_layer{0};
    uint8     array_count{1};

    bool operator==(const TextureSubresourceKeyT&) const = default;
};

template<typename TTexture>
struct TextureSubresourceKeyHashT {
    size_t operator()(const TextureSubresourceKeyT<TTexture>& key) const {
        size_t hash = std::hash<uint64>()(reinterpret_cast<uint64>(key.texture));
        hash ^= std::hash<uint32>()(
                    (uint32(key.mip_level) << 24) | (uint32(key.mip_count) << 16) |
                    (uint32(key.array_layer) << 8) | uint32(key.array_count)
                ) +
                0x9e3779b9 + (hash << 6) + (hash >> 2);
        return hash;
    }
};

using TextureSubresourceKey     = TextureSubresourceKeyT<Texture>;
using TextureSubresourceKeyHash = TextureSubresourceKeyHashT<Texture>;

inline constexpr uint8 kRemainingSubresource = 0xFF;

inline void ValidateSubresourceRange(
    Texture* texture,
    uint8    mip_level,
    uint8    mip_count,
    uint8    array_layer,
    uint8    array_count
);

struct TextureInfo {
    TextureInfo() = default;

    TextureInfo(ETextureDimension dimension) : dimension(dimension) {}

    TextureInfo(
        ETextureDimension  _dimension,
        ETextureUsageFlags _usage,
        EPixelFormat       _format,
        EClearAttachment   _clear_attachment,
        Extent3D           _extent,
        uint8              _num_mips    = 1u,
        uint8              _array_size  = 1u,
        uint8              _num_samples = 1u
    ) :
        dimension(_dimension),
        usage(_usage),
        format(_format),
        clear_attachment(_clear_attachment),
        extent(_extent.x, _extent.y),
        depth(_extent.z == 0 ? 1 : _extent.z),
        num_mips(_num_mips),
        array_size(_array_size),
        num_samples(_num_samples) {}

    ETextureUsageFlags usage = ETextureUsageFlags::UNDEFINED;

    Moer::Vector2i extent = Moer::Vector2i(1, 1);

    /** Depth of the texture if the dimension is 3D. */
    uint16 depth = 1;

    /** The number of array elements in the texture. (Keep at 1 if dimension is 3D). */
    uint16 array_size = 1;

    /** Number of mips in the texture mip-map chain. */
    uint8 num_mips = 1;

    /** Number of samples in the texture. >1 for MSAA. */
    uint8 num_samples = 1;

    /** Texture dimension to use when creating the RHI texture. */
    ETextureDimension dimension = ETextureDimension::TEX_2D;

    /** Pixel format used to create RHI texture. */
    EPixelFormat format = PF_UNDEFINED;

    /** Texture format used when creating the UAV. PF_Unknown means to use the default one (same as Format). */
    EPixelFormat uav_format = PF_UNDEFINED;

    RHIClearAttachment clear_attachment;

    ETextureAspectFlags aspect_flags = ETextureAspectFlags::COLOR;

    std::optional<std::string> debug_name;

    bool operator==(const TextureInfo& other) const {
        return dimension == other.dimension && usage == other.usage && format == other.format &&
               uav_format == other.uav_format && extent == other.extent && depth == other.depth &&
               array_size == other.array_size && num_mips == other.num_mips &&
               num_samples == other.num_samples && clear_attachment == other.clear_attachment;
    }
};

class Texture : public RHIResource {
public:
    Texture(const TextureInfo& _info) : RHIResource(RRT_TEXTURE), info(_info) {}

    uint32 GetNumMips() const {
        return info.num_mips;
    }
    uint32 GetNumArray() const {
        return info.array_size;
    }
    uint32 GetNumSamples() const {
        return info.num_samples;
    }
    uint32 GetDepth() const {
        return info.depth;
    }
    uint32 GetWidth() const {
        return info.extent.x;
    }
    uint32 GetHeight() const {
        return info.extent.y;
    }
    EPixelFormat GetFormat() const {
        return info.format;
    }
    ETextureDimension GetDimension() const {
        return info.dimension;
    }
    ETextureUsageFlags GetUsage() const {
        return info.usage;
    }
    ETextureAspectFlags GetAspectFlags() const {
        return info.aspect_flags;
    }
    uint3 GetExtent() const {
        return uint3(info.extent.x, info.extent.y, info.depth);
    }
    virtual uint32         GetMipByteSize(uint32 mip_idx) const = 0;
    const std::string_view GetName() const {
        return debug_name.has_value() ? std::string_view(*debug_name) : kDefaultResourceName;
    }
    RENDER_API TextureView  GetView(uint8 mip_idx = 0u, uint8 mip_num = 1u);
    RENDER_API TextureView  GetView(EPixelFormat format, uint8 mip_idx = 0u, uint8 mip_num = 1u);
    virtual RENDER_API void SetName(const std::string_view name) = 0;
    [[nodiscard]] virtual bool SupportsOwningReadback() const noexcept {
        return false;
    }

protected:
    std::optional<std::string> debug_name;

private:
    friend DepthBuffer;
    TextureInfo info;
};

inline void ValidateSubresourceRange(
    Texture* texture,
    uint8    mip_level,
    uint8    _mip_count,
    uint8    array_layer,
    uint8    array_count
) {
    assert(texture && "ValidateSubresourceRange requires a valid texture");
    uint8 max_mips   = texture->GetNumMips();
    uint8 max_arrays = texture->GetNumArray();
    uint8 mip_count  = _mip_count == kRemainingSubresource ? uint8(max_mips - mip_level) : _mip_count;
    uint8 arr_count = array_count == kRemainingSubresource ? uint8(max_arrays - array_layer) : array_count;

    assert(mip_level < max_mips && "mip_level out of range");
    assert(mip_count >= 1 && "mip_count must be >= 1");
    assert(mip_level + mip_count <= max_mips && "mip range out of bounds");

    assert(array_layer < max_arrays && "array_layer out of range");
    assert(arr_count >= 1 && "array_count must be >= 1");
    assert(array_layer + arr_count <= max_arrays && "array range out of bounds");
}

class DepthBuffer : public RHIResource {
    friend class RenderDevice;
    DepthBuffer(TextureRef _tex) : RHIResource(RRT_DEPTH), tex_handle(_tex) {}

public:
    uint32 GetNumMips() const {
        return tex_handle->GetNumMips();
    }
    uint32 GetNumArray() const {
        return tex_handle->GetNumArray();
    }
    uint32 GetDepth() const {
        return tex_handle->GetDepth();
    }
    uint32 GetWidth() const {
        return tex_handle->GetWidth();
    }
    uint32 GetHeight() const {
        return tex_handle->GetHeight();
    }
    EPixelFormat GetFormat() const {
        return tex_handle->GetFormat();
    }
    ETextureDimension GetDimension() const {
        return tex_handle->GetDimension();
    }
    ETextureUsageFlags GetUsage() const {
        return tex_handle->GetUsage();
    }
    ETextureAspectFlags GetAspectFlags() const {
        return tex_handle->GetAspectFlags();
    }
    uint3 GetExtent() const {
        return tex_handle->GetExtent();
    }
    const std::string_view GetName() const {
        return tex_handle->GetName();
    }
    RENDER_API TextureView GetView() {
        return tex_handle->GetView();
    }
    RENDER_API void SetName(const std::string_view name) {
        tex_handle->SetName(name);
    }

    TextureRef CastToTextureRef() {
        return tex_handle;
    }

private:
    TextureRef tex_handle;
};

struct VertexBuffer {
    Buffer* buffer;
    uint64  offset{0};
};
struct IndexBuffer {
    BufferView        buffer;
    EIndexElementType stride;
};

struct ImportTexture {
    TextureView   texture;
    ETextureState state;
};

struct ExportTexture {
    TextureView   texture;
    ETextureState state;
};

struct ImportBuffer {
    BufferView   buffer;
    EBufferState state;
};

struct ExportBuffer {
    BufferView   buffer;
    EBufferState state;
};

struct BindlessSnapshot;

// A registration keeps the view alive until unbound. Commands also retain
// the membership they captured, independently of subsequent registrations.
class RENDER_API BindlessArray : public RHIResource {
public:
    struct TextureUpdateInfo {
        TextureRef   texture;
        Sampler      sampler;
        EPixelFormat format;
        uint32        array_idx;
        uint32        slot;
        uint8        mip_level;
        uint8        num_mips;
        uint8        array_layer;
        uint8        array_count;
        uint64        array_generation;
        uint64        slot_generation;
        uint64        command_token;
        bool         free;
    };

    struct BufferUpdateInfo {
        BufferRef    buffer;
        uint32       array_idx;
        uint32       slot;
        EPixelFormat format;
        uint64       array_generation;
        uint64       slot_generation;
        uint64       command_token;
        bool         free;
        uint64       byte_offset{0};
        uint64       byte_size{0};
    };

    struct InvalidUpdateInfo {
        uint32 array_idx;
    };

    using UpdateCmd = std::variant<TextureUpdateInfo, BufferUpdateInfo, InvalidUpdateInfo>;

    BindlessArray();
    virtual ~BindlessArray() = default;

    virtual uint32 AllocateTexture(const TextureView& view) {
        return AllocateSampledTexture(view, Sampler(SF_LINEAR, SAM_REPEAT));
    }
    virtual uint32 AllocateSampledTexture(const TextureView& texture, Sampler sampler) = 0;
    virtual uint32 AllocateBuffer(BufferView buffer)                             = 0;

    virtual void UnbindTexture(uint32 handle) = 0;
    virtual void UnbindBuffer(uint32 handle)  = 0;

    virtual std::shared_ptr<const BindlessSnapshot> CaptureViews() { return {}; }

protected:
    friend class CommandList;
    friend class UpdateBindlessArrayCmd;

    // Bindless membership changes travel through the command stream. A backend
    // finalizes or discards each update when submission succeeds or is dropped.
    virtual UniquePtr<struct Command> CreateUpdateCommand() = 0;
    virtual void DiscardUpdateCommand(const Array<UpdateCmd>&) {}
};

struct ArrayArgReference {
    uint32 handle;

    uint32 operator()() const {
        return handle;
    }

    bool operator==(const ArrayArgReference&) const = default;
    auto operator<=>(const ArrayArgReference&) const = default;

    ArrayArgReference() = default;
    ArrayArgReference(uint32 handle) : handle(handle) {}
    ArrayArgReference(const ArrayArgReference& other) : handle(other.handle) {}
    ArrayArgReference(ArrayArgReference&& other) : handle(other.handle) {
        other.handle = 0;
    }
    ArrayArgReference& operator=(const ArrayArgReference& other) {
        handle = other.handle;
        return *this;
    }
    ArrayArgReference& operator=(ArrayArgReference&& other) {
        handle        = other.handle;
        other.handle = 0;
        return *this;
    }
    ArrayArgReference& operator=(uint32 _handle) {
        handle = _handle;
        return *this;
    }
    operator uint32() const {
        return handle;
    }
    operator bool() const {
        return handle != 0;
    }
};

/// <summary>
/// HWRayTracing
/// </summary>

// geometry segment in raytracing geometry

struct RaytracingSizeInfos {
    uint64 build_scratch_size;
    uint64 update_scratch_size;
    uint64 result_size;
};
struct RaytracingSegment {
    uint32 vertex_offset;
    uint32 index_offset;

    uint32 first_vertex;
    uint32 vertex_count;
    uint32 vertex_stride;
    uint32 first_primitive;
    uint32 primitive_count;

    BufferRef vertex_buffer = nullptr;
    BufferRef index_buffer  = nullptr;

    ERayTracingGeometryType  type             = RTGT_TRIANGLES;
    ERayTracingGeometryFlags flags            = ERayTracingGeometryFlags::NONE;
    bool                     b_force_opaque   = false;
    bool                     b_cull_back_face = false;
    bool                     b_flip_face      = false;
};
struct RaytracingGeometryInfo {
    Array<RaytracingSegment> segments = {};

    EIndexElementType index_type    = EIndexElementType::IET_UINT32;
    EVertexFormat     vertex_format = EVertexFormat::Float3;

    ERayTracingAccelerationStructureBuildFlags build_flags = ERayTracingAccelerationStructureBuildFlags::NONE;
};
class RaytracingGeometry : public RHIResource {
public:
    RaytracingGeometry(const RaytracingGeometryInfo& _info) :
        info(_info),
        RHIResource(RRT_RAYTRACING_GEOMETRY) {}

    const RaytracingGeometryInfo& GetInfo() const {
        return info;
    }
    virtual Buffer* GetUnderlyingBuffer() const {
        return nullptr;
    }

protected:
    RaytracingGeometryInfo info;
};

struct AccelerationStructureBuildParam {
    RaytracingGeometryRef geometry;
    ERaytracingBuildMode  mode;
};

struct RaytracingMaterial {
    uint64 handle;
    uint64 sbt_offset;
};

struct RaytracingInstance {
    struct Flag {
        uint32 need_update : 1 = false;
        uint32 need_create : 1 = true;
    };

    RaytracingGeometry* geom; //src geom reference
    RaytracingMaterial  material_ref;
    Matrix3x4f          transform;

    const uint32  array_idx;   //index in scene array
    const uint32  instance_id; //raw data idx in soa representation
    uint32        segment_idx  = 0;
    uint32        custom_index = 0;
    RTVisibleMask visible_mask = RTVM_ALL;
    Flag          flag;
};

class RaytracingTlas : public RHIResource {
public:
    RaytracingTlas() : RHIResource(RRT_RAYTRACING_TLAS) {}
    virtual ~RaytracingTlas() = default;
    virtual Buffer* GetUnderlyingBuffer() const {
        return nullptr;
    }
};

//container for scene TLAS and rt instances
class RaytracingScene : public RHIResource {
public:
    RaytracingScene() : RHIResource(RRT_RAYTRACING_SCENE) {}
    virtual ~RaytracingScene() = default;

public:
    virtual RaytracingInstance& AddInstance()                 = 0;
    virtual void                FreeInstance(uint32 array_idx) = 0;
    virtual void                MarkModified(uint32 array_idx) = 0;
    virtual UniquePtr<Command>  UpdateScene()                 = 0;
    virtual void                AdvanceFrame()                = 0;


    virtual RaytracingTlasRef GetTlas() const     = 0;
    virtual RaytracingTlasRef GetPrevTlas() const = 0;

    RENDER_API RaytracingInstance&       GetInstance(uint32 array_idx);
    RENDER_API const RaytracingInstance& GetInstance(uint32 array_idx) const;
    RENDER_API uint32                    GetInstanceCount() const;

protected:
    Array<RaytracingInstance> instances;
};
// Value-based synchronization timeline for CPU waits and queue wait/signal
// dependencies. Backends may use a timeline semaphore rather than a native
// fence. Submission acceptance and rejection are tracked separately from
// successful completion of a value.
class Fence : public RHIResource {
public:
    Fence() : RHIResource(RRT_GPU_FENCE) {}
    virtual uint64 GetValue() const = 0;

    // Wait for GPU completion. False means rejected/failed, not completed.
    // CPU callbacks and resource retirement have separate completion boundaries.
    virtual bool Wait(uint64 value) = 0;

    // Native-submission acceptance is intentionally distinct from GPU
    // completion. A renderer history transaction may advance as soon as its
    // signal-owning submit has reached the native queue, but must not advance
    // merely because the frontend handoff accepted the CmdSubmit.
    virtual void               MarkSubmitted(uint64 value) = 0;
    [[nodiscard]] virtual bool WaitSubmitted(
        uint64                  value,
        const std::atomic_bool* continue_waiting = nullptr
    )                                                          = 0;
    [[nodiscard]] virtual bool IsRejected(uint64 value) const = 0;

    // Terminalize a timeline value which can no longer be published because
    // its owning submission was rejected before reaching a GPU queue. This is
    // deliberately distinct from host-signalling the value: treating rejected
    // producer work as successfully complete could let dependent GPU work read
    // resources which were never written.
    virtual void Reject(uint64 value) noexcept = 0;
};
} // namespace Moer::Render

#pragma region graphic pipeline definitions

struct RHIColorAttachmentInfo {
    RHIBlendAttachmentInfo blend_state_info;
    RHIClearAttachment     clear_attachment;
    EPixelFormat           pixel_format;
    ETextureUsageFlags     usage_flags;

    template<
        Moer::Render::Blend     blend_mode = Moer::Render::Blend::NONE,
        Moer::Render::ClearMode clear_mode = Moer::Render::ClearMode::COLOR>
    static RHIColorAttachmentInfo Preset(
        EPixelFormat       pixel_format,
        ETextureUsageFlags usage_flags = ETextureUsageFlags::COLOR_ATTACHMENT
    ) {
        RHIColorAttachmentInfo info;
        info.blend_state_info = RHIBlendAttachmentInfo::Preset<blend_mode>();
        info.clear_attachment = RHIClearAttachment::Preset<clear_mode>();
        info.pixel_format     = pixel_format;
        info.usage_flags      = usage_flags;
        return info;
    }

    RHIColorAttachmentInfo& SetBlendStateInfo(RHIBlendAttachmentInfo&& _blend_state_info) {
        blend_state_info = _blend_state_info;
        return *this;
    }

    bool operator==(const RHIColorAttachmentInfo&) const = default;
};

namespace Moer::Render {
class PipelineState : public RHIResource {
public:
    explicit PipelineState(uint64 active_argument_bits = 0) :
        RHIResource(RRT_PIPELINE_STATE),
        active_argument_bits(active_argument_bits) {}

    uint64 GetActiveArgumentBits() const {
        return active_argument_bits;
    }

private:
    const uint64 active_argument_bits;
};

// Shared ownership, like BufferRef and TextureRef. Recorded work may outlive
// the ShaderPipeline that selected this state (including hot replacement).
class PipelineHandle {
public:
    PipelineHandle() = default;
    explicit PipelineHandle(PipelineState* state) : state(state) {}

    PipelineState* GetState() const {
        return state;
    }

    bool IsValid() const {
        return state != nullptr;
    }

    bool operator==(const PipelineHandle&) const = default;

private:
    CountableRef<PipelineState> state;
};

struct SingleShaderInfo {
    std::string_view         name;
    std::string_view         entry_point;
    std::span<uint8>         shader_data;
    EShaderType              shader_type;
    ShaderParametersInfoMap* shader_param_map = nullptr;
    uint3                   compute_local_size{0, 0, 0};
};

enum EShaderArgType : uint8 {
    SDA_Buffer,
    SDA_ConstantBuffer,
    SDA_Texture,
    SDA_Sampler,
    SDA_Constant,
    SDA_BindlessArray,
    SDA_TLAS,
    SDA_Reference,
    SDA_Num
};

struct ShaderArgCppInfo {
    uint32         array_size;
    EShaderArgType type;
};

struct PipelineArgumentInfo {
    std::string_view name;
    ShaderArgCppInfo cpp_info;
};

struct ShaderConstantArgumentLayout {
    uint32 argument_index = 0;
    uint32 byte_offset    = 0;
    uint32 byte_size      = 0;
};

// C++ argument declarations and their generated constant layout travel together.
class PipelineArgumentMetadata {
public:
    PipelineArgumentMetadata()                                = default;
    PipelineArgumentMetadata(const PipelineArgumentMetadata&) = default;

    PipelineArgumentMetadata(PipelineArgumentMetadata&& other) noexcept {
        Swap(other);
    }

    PipelineArgumentMetadata& operator=(PipelineArgumentMetadata other) noexcept {
        Swap(other);
        return *this;
    }

    std::span<const PipelineArgumentInfo> GetArguments() const {
        return arguments;
    }

    std::span<const ShaderConstantArgumentLayout> GetConstantLayouts() const {
        return constant_layouts;
    }

    uint32 GetConstantByteSize() const {
        return constant_byte_size;
    }

private:
    template<typename TPipeline, typename... Args>
    friend struct ShaderArgs;

    PipelineArgumentMetadata(
        std::span<const PipelineArgumentInfo>         arguments,
        std::span<const ShaderConstantArgumentLayout> constant_layouts,
        uint32                                        constant_byte_size
    ) :
        arguments(arguments.begin(), arguments.end()),
        constant_layouts(constant_layouts.begin(), constant_layouts.end()),
        constant_byte_size(constant_byte_size) {}

    void Swap(PipelineArgumentMetadata& other) noexcept {
        arguments.swap(other.arguments);
        constant_layouts.swap(other.constant_layouts);
        std::swap(constant_byte_size, other.constant_byte_size);
    }

    Array<PipelineArgumentInfo>         arguments;
    Array<ShaderConstantArgumentLayout> constant_layouts;
    uint32                              constant_byte_size = 0;
};

struct PipelineShaderInfo {
    Array<SingleShaderInfo>  shaders;
    PipelineArgumentMetadata argument_metadata;
};

struct GfxPsoCreateInfo {
    GfxPsoCreateInfo(
        RHIRasterizeInfo              _rasterizer_info,
        VertexStream                  _vertex_stream,
        Array<RHIColorAttachmentInfo> _color_attachments_info,
        RHIDepthStencilStateInfo      _depth_stencil_info,
        EPixelFormat                  _depth_stencil_format,
        EPrimitiveTopology            _primitive_topology = EPrimitiveTopology::TRIANGLE_LIST,
        RHIMultisampleStateInfo       _multisample_info   = RHIMultisampleStateInfo::Preset(),
        uint8                         _multi_view_count   = 1
    ) :
        rasterizer_info(std::move(_rasterizer_info)),
        vertex_stream(std::move(_vertex_stream)),
        multisample_info(std::move(_multisample_info)),
        depth_stencil_info(std::move(_depth_stencil_info)),
        primitive_topology(_primitive_topology),
        depth_stencil_format(_depth_stencil_format),
        color_attachments_info(std::move(_color_attachments_info)),
        color_attachment_count(static_cast<uint32>(color_attachments_info.size())),
        multi_view_count(_multi_view_count) {}

    GfxPsoCreateInfo(
        RHIRasterizeInfo              rasterizer_info,
        VertexStream                  vertex_stream,
        Array<RHIColorAttachmentInfo> color_attachments_info
    ) :
        GfxPsoCreateInfo(
            std::move(rasterizer_info),
            std::move(vertex_stream),
            std::move(color_attachments_info),
            RHIDepthStencilStateInfo::Preset(),
            PF_UNDEFINED
        ) {}

    GfxPsoCreateInfo& SetPatchControlPoints(uint32 control_points) {
        patch_control_points = control_points;
        return *this;
    }

    GfxPsoCreateInfo& SetViewMask(uint32 mask) {
        view_mask = mask;
        return *this;
    }

    RHIRasterizeInfo         rasterizer_info;
    VertexStream             vertex_stream;
    RHIMultisampleStateInfo  multisample_info;
    RHIDepthStencilStateInfo depth_stencil_info;

    EPrimitiveTopology primitive_topology;
    // Required when primitive_topology is PATCH_LIST. Kept explicit instead of assuming triangle
    // patches so the RHI contract remains valid for future isoline/quad tessellation passes.
    uint32 patch_control_points = 0;
    // Byte stride of one HS output control point when a backend materializes
    // patch data in a buffer (for example, Metal's compute tessellation stage).
    uint32 patch_control_point_stride = 0;

    EPixelFormat                  depth_stencil_format;
    Array<RHIColorAttachmentInfo> color_attachments_info;

    uint32 color_attachment_count;

    uint8 multi_view_count = 1;

    // Vulkan multiview view mask. This is intentionally independent from
    // multi_view_count, which controls the number of dynamic viewports/scissors.
    uint32 view_mask = 0;
};
}; // namespace Moer::Render

enum EAttachmentAction : Moer::uint8 {
    /* for inner definition use, do not use directly */
    INNER_DEPTH_MASK_OFFSET = 4,
#define MAKE_COLOR_ACTION_MASK(LOAD, STORE)                                              \
    ((Moer::uint8)EAttachmentLoadOp::LOAD << (Moer::uint32)EAttachmentStoreOp::NumBits | \
     (Moer::uint8)EAttachmentStoreOp::STORE)
    AC_NO_LOAD_NO_STORE = MAKE_COLOR_ACTION_MASK(NONE, NONE),
    AC_LOAD_NO_STORE    = MAKE_COLOR_ACTION_MASK(LOAD, NONE),
    AC_LOAD_STORE       = MAKE_COLOR_ACTION_MASK(LOAD, STORE),
    AC_CLEAR_NO_STORE   = MAKE_COLOR_ACTION_MASK(CLEAR, NONE),
    AC_NO_LOAD_STORE    = MAKE_COLOR_ACTION_MASK(NONE, STORE),
    AC_CLEAR_STORE      = MAKE_COLOR_ACTION_MASK(CLEAR, STORE),
    AC_CLEAR_RESOLVE    = MAKE_COLOR_ACTION_MASK(CLEAR, MULTISAMPLE_RESOLVE),
    AC_LOAD_RESOLVE     = MAKE_COLOR_ACTION_MASK(LOAD, MULTISAMPLE_RESOLVE),
#undef MAKE_COLOR_ACTION_MASK

#define MAKE_DEPTH_STENCIL_MASK(DEPTH, STENCIL)                                       \
    ((Moer::uint8)EAttachmentAction::DEPTH << (Moer::uint32)INNER_DEPTH_MASK_OFFSET | \
     (Moer::uint8)EAttachmentAction::STENCIL)
    AC_DS_NO_LOAD_NO_STORE   = MAKE_DEPTH_STENCIL_MASK(AC_NO_LOAD_NO_STORE, AC_NO_LOAD_NO_STORE),
    AC_DS_STORE              = MAKE_DEPTH_STENCIL_MASK(AC_NO_LOAD_STORE, AC_NO_LOAD_STORE),
    AC_DS_DEPTH_STORE        = MAKE_DEPTH_STENCIL_MASK(AC_NO_LOAD_STORE, AC_NO_LOAD_NO_STORE),
    AC_DS_STENCIL_STORE      = MAKE_DEPTH_STENCIL_MASK(AC_NO_LOAD_NO_STORE, AC_NO_LOAD_STORE),
    AC_DS_CLEAR_STORE        = MAKE_DEPTH_STENCIL_MASK(AC_CLEAR_STORE, AC_CLEAR_STORE),
    AC_DS_LOAD_STORE         = MAKE_DEPTH_STENCIL_MASK(AC_LOAD_STORE, AC_LOAD_STORE),
    AC_DS_LOAD_STORE_DEPTH   = MAKE_DEPTH_STENCIL_MASK(AC_LOAD_STORE, AC_NO_LOAD_NO_STORE),
    AC_DS_LOAD_DEPTH         = MAKE_DEPTH_STENCIL_MASK(AC_LOAD_NO_STORE, AC_NO_LOAD_NO_STORE),
    AC_DS_LOAD_STORE_STENCIL = MAKE_DEPTH_STENCIL_MASK(AC_LOAD_NO_STORE, AC_LOAD_STORE),

    AC_DS_CLEAR_NO_STORE                 = MAKE_DEPTH_STENCIL_MASK(AC_CLEAR_NO_STORE, AC_CLEAR_NO_STORE),
    AC_DS_LOAD_NO_STORE                  = MAKE_DEPTH_STENCIL_MASK(AC_LOAD_NO_STORE, AC_LOAD_NO_STORE),
    AC_DS_CLEAR_STORE_DEPTH              = MAKE_DEPTH_STENCIL_MASK(AC_CLEAR_STORE, AC_CLEAR_NO_STORE),
    AC_DS_CLEAR_STORE_STENCIL            = MAKE_DEPTH_STENCIL_MASK(AC_CLEAR_NO_STORE, AC_CLEAR_STORE),
    AC_DS_CLEAR_RESOLVE_DEPTH            = MAKE_DEPTH_STENCIL_MASK(AC_CLEAR_RESOLVE, AC_CLEAR_NO_STORE),
    AC_DS_CLEAR_RESOLVE_STENCIL          = MAKE_DEPTH_STENCIL_MASK(AC_CLEAR_NO_STORE, AC_CLEAR_RESOLVE),
    AC_DS_LOAD_DEPTH_CLEAR_STENCIL_STORE = MAKE_DEPTH_STENCIL_MASK(AC_LOAD_STORE, AC_CLEAR_STORE),
    AC_DS_CLEAR_STENCIL_STORE_STENCIL    = MAKE_DEPTH_STENCIL_MASK(AC_NO_LOAD_NO_STORE, AC_CLEAR_STORE)
#undef MAKE_DEPTH_STENCIL_MASK
};

FORCEINLINE EAttachmentAction GetDepthAction(EAttachmentAction depth_stencil_action) {
    return (EAttachmentAction)(depth_stencil_action >> (Moer::uint32)INNER_DEPTH_MASK_OFFSET);
}
FORCEINLINE EAttachmentAction GetStencilAction(EAttachmentAction depth_stencil_action) {
    return (EAttachmentAction)(depth_stencil_action & ((1 << (Moer::uint32)INNER_DEPTH_MASK_OFFSET) - 1));
}
FORCEINLINE EAttachmentLoadOp GetLoadOp(EAttachmentAction load_store_action) {
    return (EAttachmentLoadOp)(load_store_action >> (Moer::uint32)EAttachmentStoreOp::NumBits);
}
FORCEINLINE EAttachmentStoreOp GetStoreOp(EAttachmentAction load_store_action) {
    return (EAttachmentStoreOp)(load_store_action & ((1 << (Moer::uint32)EAttachmentStoreOp::NumBits)) - 1);
}

namespace Moer::Render {
struct ColorAttachment {
    Texture*          target;
    EAttachmentAction action      = AC_CLEAR_STORE;
    float4            clear_color = {0, 0, 0, 0};
    uint32            mip_level   = 0;
    uint32            array_layer = 0;
    uint32            array_count = 1;
};

// 聚合初始化会触发零初始化，但构造函数不会，所以必须设置默认值
struct DepthAttachment {
    Texture*          target{nullptr};
    uint32            array_layer   = 0;
    uint32            array_count   = 1;
    uint32            mip_level     = 0;
    EAttachmentAction action        = AC_DS_CLEAR_STORE;
    float             clear_depth   = 0.f;
    uint32            clear_stencil = 0;
    bool              Valid() const {
        return target != nullptr;
    }
    DepthAttachment() = default;
    DepthAttachment(Texture* tex) : target(tex) {}
    DepthAttachment(const TextureView& _view) :
        target(_view.GetTexture()),
        array_layer(_view.array_layer),
        array_count(_view.num_array),
        mip_level(_view.mip_level) {}
};

struct RenderPassInfo {
    Array<ColorAttachment> color_attachments;
    DepthAttachment        depth_attachment;
    Rect2D                 render_area;
    uint32                 viewport_cnt = 1;
    uint32                 view_mask    = 0;
};

struct SwapchainCreateInfo {
    // The source retains the platform window while the backend owns its
    // presentation objects (VkSurfaceKHR, CAMetalLayer/drawables, etc.).
    SwapchainSurfaceInfo surface;
    Extent2D             size;
    uint32               back_buffer_sz         = 2;
    EPixelFormat         preferred_format       = PF_R8G8B8A8_SRGB;
    bool                 force_surface_recreate = false;
};

class RENDER_API Swapchain : public RHIResource {
protected:
    Swapchain() : RHIResource(RRT_SWAPCHAIN) {};

public:
    [[nodiscard]] virtual bool Recreate(const SwapchainCreateInfo&) = 0;
    virtual ~Swapchain()                                            = default;
    [[nodiscard]] virtual bool IsPresentationReady() const noexcept = 0;
    [[nodiscard]] virtual WindowSurfaceIdentity GetCommittedSurfaceIdentity() const noexcept = 0;

public:
    EPixelFormat format;
    Extent2D     size;

};
} // namespace Moer::Render

#pragma endregion

#endif // !RHI_RESOURCE_H
