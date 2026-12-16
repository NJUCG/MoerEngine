#ifndef FRAMEWORK_BINDLESS_COMMON_HLSL
#define FRAMEWORK_BINDLESS_COMMON_HLSL

#include "shared/ShaderConstants.h"

#if DXIL
#define MOER_LOAD_BINDLESS_INDEX(index) (index)
uint MoerTextureIndex(uint handle) { return handle & 0x00ffffffu; }
uint MoerTextureSamplerIndex(uint handle) { return handle >> 24; }
#else
uint MoerTextureIndex(uint handle) { return handle >> 8; }
uint MoerTextureSamplerIndex(uint handle) { return handle & 0xff; }
#if VULKAN
uint64_t MoerBindlessIndexTableAddress();
uint LoadBindlessIndex(uint index) {
  return vk::RawBufferLoad<uint>(MoerBindlessIndexTableAddress() + uint64_t(index) * 4, 4);
}
#define MOER_LOAD_BINDLESS_INDEX(index) LoadBindlessIndex(index)
#define MOER_BINDLESS_BUFFER_BINDINGS(BufferSpace) \
  [[vk::binding(0, BufferSpace)]] ByteAddressBuffer gbuffer__114514_bdls[];
#else
#define MOER_LOAD_BINDLESS_INDEX(index) g__array_114514_bdls[NonUniformResourceIndex(index)]
#define MOER_BINDLESS_BUFFER_BINDINGS(BufferSpace) \
  [[vk::binding(0, BufferSpace)]] StructuredBuffer<uint> g__array_114514_bdls; \
  [[vk::binding(1, BufferSpace)]] ByteAddressBuffer gbuffer__114514_bdls[];
#endif
#endif

#define DEBUG_MODE 1
#define NUM_STATIC_SAMPLERS 256
#define BINDLESS_SUFFIX _114514_bdls
#define BINDLESS_ARRAY_SUFFIX _array_114514_bdls
#define BINDLESS_NAME_SUFFIX _
#define CONCAT(x, y) x##y

// Vulkan and Metal both compile this path through SPIR-V. Keep VULKAN as a
// fallback for standalone shader compilation outside the engine.
#ifndef MOER_SPIRV_BINDLESS
#define MOER_SPIRV_BINDLESS VULKAN
#endif
#ifndef MOER_UNIFIED_RW_BINDING
#define MOER_UNIFIED_RW_BINDING VULKAN
#endif

struct RenderResourceHandle {
  // 23 bits for index, 2 bits to indicate resource type, 1 bit for writability,
  // 6 bits for version
  uint index;
  bool IsValid() { return index != ~0; }
  uint ResourceTag() { return (index >> 23) & ((1 << 2) - 1); }
  bool IsWritable() { return (index >> 25) && 1; }
  uint Version() { return (index >> 26) & ((1 << 6) - 1); }
  uint ReadIndex() {
#if DEBUG_MODE
    return index & ((1 << 23) - 1);
#else
    return index;
#endif
  }

#if MOER_UNIFIED_RW_BINDING
  uint WriteIndex() { return ReadIndex(); }
#else
  uint WriteIndex() { return ReadIndex() + 1; }
#endif
  void LogInfo() {
    printf("[hlsl] index: %d, ResourceTag: %d, IsWritable: %d, Version: %d, "
           "ReadIndex: %d, WriteIndex: %d\n",
           index, ResourceTag(), IsWritable() ? 1 : 0, Version(), ReadIndex(),
           WriteIndex());
  }
};

#define ITERATE_TEXTURE_TYPES(ITERATOR, ...)                                   \
  ITERATOR(int, ##__VA_ARGS__)                                                 \
  ITERATOR(uint, ##__VA_ARGS__)                                                \
  ITERATOR(float, ##__VA_ARGS__)                                               \
  ITERATOR(int2, ##__VA_ARGS__)                                                \
  ITERATOR(uint2, ##__VA_ARGS__)                                               \
  ITERATOR(float2, ##__VA_ARGS__)                                              \
  ITERATOR(int3, ##__VA_ARGS__)                                                \
  ITERATOR(uint3, ##__VA_ARGS__)                                               \
  ITERATOR(float3, ##__VA_ARGS__)                                              \
  ITERATOR(int4, ##__VA_ARGS__)                                                \
  ITERATOR(uint4, ##__VA_ARGS__)                                               \
  ITERATOR(float4, ##__VA_ARGS__)

// Integer textures support loads, but HLSL sampling methods require a
// floating-point texture.
#define ITERATE_SAMPLE_TEXTURE_TYPES(ITERATOR, ...)                            \
  ITERATOR(float, ##__VA_ARGS__)                                                \
  ITERATOR(float2, ##__VA_ARGS__)                                               \
  ITERATOR(float3, ##__VA_ARGS__)                                               \
  ITERATOR(float4, ##__VA_ARGS__)

struct ByteBufferHandle {
  uint internalIndex;
};

struct TlasHandle {
  uint internalIndex;
};
template <typename T> struct Texture1DHandle {
  uint internalIndex;
};

struct Texture1DHandleNative {
  uint internalIndex;
};

template <typename T> struct Texture2DHandle {
  uint internalIndex;
};

struct Texture2DHandleNative {
  uint internalIndex;
};

template <typename T> struct Texture3DHandle {
  uint internalIndex;
};

struct Texture3DHandleNative {
  uint internalIndex;
};

template <typename T> struct Texture1DSampleHandle {
  uint internalIndex;
};

struct Texture1DSampleHandleNative {
  uint internalIndex;
};

template <typename T> struct Texture2DSampleHandle {
  uint internalIndex;
};

struct Texture2DSampleHandleNative {
  uint internalIndex;
};

template <typename T> struct Texture3DSampleHandle {
  uint internalIndex;
};

struct Texture3DSampleHandleNative {
  uint internalIndex;
};

template <typename T> struct TextureCubeHandle {
  uint internalIndex;
};
struct TextureCubeHandleNative {
  uint internalIndex;
};
template <typename T> struct TextureCubeSampleHandle {
  uint internalIndex;
};
struct TextureCubeSampleHandleNative {
  uint internalIndex;
};

struct SamplerHeapHandle {
  uint internalIndex;
};

//========================================================
// TextureType<NativeType> fetch, Texture2D<float4>
//========================================================

#define INNER_GENERATE_TEXTURE_TYPE_FETCH(NativeType, TextureType)             \
  TextureType<NativeType> operator[](TextureType##Handle<NativeType> handle) { \
    uint tex_handle =                                                          \
      MOER_LOAD_BINDLESS_INDEX(handle.internalIndex);     \
    uint tex_idx = MoerTextureIndex(tex_handle);                                            \
    return ACCESS_GLOBAL_TEXTURE_HEAP(NativeType, TextureType, tex_idx);       \
  }

//========================================================
// TextureType fetch, Texture2D, Texture3D, TextureCube
//========================================================

#define INNER_GENERATE_TEXTURE_TYPE_FETCH_WITHOUT_TEMPLATE(TextureType)       \
  TextureType operator[](TextureType##HandleNative handle) {                  \
    uint tex_handle =                                                         \
      MOER_LOAD_BINDLESS_INDEX(handle.internalIndex);    \
    uint tex_idx = MoerTextureIndex(tex_handle);                                           \
    return ACCESS_GLOBAL_TEXTURE_HEAP_WITHOUT_TEMPLATE(TextureType, tex_idx); \
  }

//========================================================
// TextureType<NativeType> Sample, Texture2D<float4>
//========================================================

#define INNER_GENERATE_TEXTURE_TYPE_SAMPLE(NativeType, TextureType, CoordType, OffsetType) \
  NativeType Sample(TextureType##SampleHandle<NativeType> handle,                          \
                    CoordType                             uv,                              \
                    OffsetType                            offset) {                        \
    uint tex_handle =                                                                      \
      MOER_LOAD_BINDLESS_INDEX(handle.internalIndex);                 \
    uint                    tex_idx     = MoerTextureIndex(tex_handle);                                 \
    uint                    sampler_idx = MoerTextureSamplerIndex(tex_handle);                               \
    TextureType<NativeType> tex =                                                          \
      ACCESS_GLOBAL_TEXTURE_HEAP(NativeType, TextureType, tex_idx);                        \
    return tex.Sample(                                                                     \
      ACCESS_GLOBAL_SAMPLER_HEAP(sampler_idx), uv, offset);                                \
  }

//========================================================
// TextureType Sample, Texture2D, Texture3D
//========================================================

#define INNER_GENERATE_TEXTURE_TYPE_SAMPLE_WITHOUT_TEMPLATE(                               \
  TextureType, CoordType, OffsetType)                                                      \
  float4 Sample(TextureType##SampleHandleNative handle, CoordType uv, OffsetType offset) { \
    uint tex_handle =                                                                      \
      MOER_LOAD_BINDLESS_INDEX(handle.internalIndex);                 \
    uint        tex_idx     = MoerTextureIndex(tex_handle);                                             \
    uint        sampler_idx = MoerTextureSamplerIndex(tex_handle);                                           \
    TextureType tex =                                                                      \
      ACCESS_GLOBAL_TEXTURE_HEAP_WITHOUT_TEMPLATE(TextureType, tex_idx);                   \
    return tex.Sample(                                                                     \
      ACCESS_GLOBAL_SAMPLER_HEAP(sampler_idx), uv, offset);                                \
  }

//========================================================
// TextureType<NativeType> SampleLevel, Texture2D<float4>
//========================================================

#define INNER_GENERATE_TEXTURE_TYPE_SAMPLE_LEVEL(NativeType, TextureType, CoordType, OffsetType) \
  NativeType SampleLevel(TextureType##SampleHandle<NativeType> handle,                           \
                         CoordType                             uv,                               \
                         OffsetType                            offset,                           \
                         float                                 level) {                          \
    uint tex_handle =                                                                            \
      MOER_LOAD_BINDLESS_INDEX(handle.internalIndex);                       \
    uint                    tex_idx     = MoerTextureIndex(tex_handle);                                       \
    uint                    sampler_idx = MoerTextureSamplerIndex(tex_handle);                                     \
    TextureType<NativeType> tex =                                                                \
      ACCESS_GLOBAL_TEXTURE_HEAP(NativeType, TextureType, tex_idx);                              \
    return tex.SampleLevel(                                                                      \
      ACCESS_GLOBAL_SAMPLER_HEAP(sampler_idx), uv, level, offset);                               \
  }

//========================================================
// TextureType SampleLevel, Texture2D, Texture3D
//========================================================

#define INNER_GENERATE_TEXTURE_TYPE_SAMPLE_LEVEL_WITHOUT_TEMPLATE(                                           \
  TextureType, CoordType, OffsetType)                                                                        \
  float4 SampleLevel(TextureType##SampleHandleNative handle, CoordType uv, OffsetType offset, float level) { \
    uint tex_handle =                                                                                        \
      MOER_LOAD_BINDLESS_INDEX(handle.internalIndex);                                   \
    uint        tex_idx     = MoerTextureIndex(tex_handle);                                                               \
    uint        sampler_idx = MoerTextureSamplerIndex(tex_handle);                                                             \
    TextureType tex =                                                                                        \
      ACCESS_GLOBAL_TEXTURE_HEAP_WITHOUT_TEMPLATE(TextureType, tex_idx);                                     \
    return tex.SampleLevel(                                                                                  \
      ACCESS_GLOBAL_SAMPLER_HEAP(sampler_idx), uv, level, offset);                                           \
  }

//========================================================
// TextureType<NativeType> SampleGrad, Texture2D<float4>
//========================================================

#define INNER_GENERATE_TEXTURE_TYPE_SAMPLE_GRAD(NativeType, TextureType, CoordType, OffsetType) \
  NativeType SampleGrad(TextureType##SampleHandle<NativeType> handle,                           \
                        CoordType                             uv,                               \
                        OffsetType                            offset,                           \
                        CoordType                             grad_x,                           \
                        CoordType                             grad_y) {                         \
    uint tex_handle =                                                                           \
      MOER_LOAD_BINDLESS_INDEX(handle.internalIndex);                      \
    uint                    tex_idx     = MoerTextureIndex(tex_handle);                                      \
    uint                    sampler_idx = MoerTextureSamplerIndex(tex_handle);                                    \
    TextureType<NativeType> tex =                                                               \
      ACCESS_GLOBAL_TEXTURE_HEAP(NativeType, TextureType, tex_idx);                             \
    return tex.SampleGrad(                                                                      \
      ACCESS_GLOBAL_SAMPLER_HEAP(sampler_idx), uv, grad_x, grad_y, offset);                     \
  }

//========================================================
// TextureType SampleGrad, Texture2D, Texture3D
//========================================================

#define INNER_GENERATE_TEXTURE_TYPE_SAMPLE_GRAD_WITHOUT_TEMPLATE(                                                                  \
  TextureType, CoordType, OffsetType)                                                                                              \
  float4 SampleGrad(TextureType##SampleHandleNative handle, CoordType uv, OffsetType offset, CoordType grad_x, CoordType grad_y) { \
    uint tex_handle =                                                                                                              \
      MOER_LOAD_BINDLESS_INDEX(handle.internalIndex);                                                         \
    uint        tex_idx     = MoerTextureIndex(tex_handle);                                                                                     \
    uint        sampler_idx = MoerTextureSamplerIndex(tex_handle);                                                                                   \
    TextureType tex =                                                                                                              \
      ACCESS_GLOBAL_TEXTURE_HEAP_WITHOUT_TEMPLATE(TextureType, tex_idx);                                                           \
    return tex.SampleGrad(                                                                                                         \
      ACCESS_GLOBAL_SAMPLER_HEAP(sampler_idx), uv, grad_x, grad_y, offset);                                                        \
  }

#define DEFINE_FETCH_TEXTURE_TYPE_AND_FORMATS(TextureType, CoordType, OffsetType)                     \
  ITERATE_TEXTURE_TYPES(INNER_GENERATE_TEXTURE_TYPE_FETCH, TextureType)                               \
  ITERATE_SAMPLE_TEXTURE_TYPES(INNER_GENERATE_TEXTURE_TYPE_SAMPLE, TextureType, CoordType, OffsetType)       \
  ITERATE_SAMPLE_TEXTURE_TYPES(INNER_GENERATE_TEXTURE_TYPE_SAMPLE_LEVEL, TextureType, CoordType, OffsetType) \
  ITERATE_SAMPLE_TEXTURE_TYPES(INNER_GENERATE_TEXTURE_TYPE_SAMPLE_GRAD, TextureType, CoordType, OffsetType)  \
  INNER_GENERATE_TEXTURE_TYPE_FETCH_WITHOUT_TEMPLATE(TextureType)                                     \
  INNER_GENERATE_TEXTURE_TYPE_SAMPLE_WITHOUT_TEMPLATE(TextureType, CoordType, OffsetType)             \
  INNER_GENERATE_TEXTURE_TYPE_SAMPLE_LEVEL_WITHOUT_TEMPLATE(                                          \
    TextureType, CoordType, OffsetType)                                                               \
  INNER_GENERATE_TEXTURE_TYPE_SAMPLE_GRAD_WITHOUT_TEMPLATE(                                           \
    TextureType, CoordType, OffsetType)

//========================================================
// TextureType TextureCube
//========================================================

#define INNER_GENERATE_TEXTURE_CUBE_SAMPLE(NativeType, TextureType, CoordType)     \
  NativeType Sample(TextureType##SampleHandle<NativeType> handle,                  \
                    CoordType                             uv) {                    \
    uint tex_handle =                                                              \
      MOER_LOAD_BINDLESS_INDEX(handle.internalIndex);         \
    uint                    tex_idx     = MoerTextureIndex(tex_handle);                         \
    uint                    sampler_idx = MoerTextureSamplerIndex(tex_handle);                       \
    TextureType<NativeType> tex =                                                  \
      ACCESS_GLOBAL_TEXTURE_HEAP(NativeType, TextureType, tex_idx);                \
    return tex.Sample(                                                             \
      ACCESS_GLOBAL_SAMPLER_HEAP(sampler_idx), uv);                                \
  }

#define INNER_GENERATE_TEXTURE_CUBE_SAMPLE_WITHOUT_TEMPLATE(TextureType, CoordType)\
  float4 Sample(TextureType##SampleHandleNative handle, CoordType uv) {            \
    uint tex_handle =                                                              \
      MOER_LOAD_BINDLESS_INDEX(handle.internalIndex);         \
    uint        tex_idx     = MoerTextureIndex(tex_handle);                                     \
    uint        sampler_idx = MoerTextureSamplerIndex(tex_handle);                                   \
    TextureType tex =                                                              \
      ACCESS_GLOBAL_TEXTURE_HEAP_WITHOUT_TEMPLATE(TextureType, tex_idx);           \
    return tex.Sample(                                                             \
      ACCESS_GLOBAL_SAMPLER_HEAP(sampler_idx), uv);                                \
  }

// SampleLevel (No Offset)
#define INNER_GENERATE_TEXTURE_CUBE_SAMPLE_LEVEL(NativeType, TextureType, CoordType) \
  NativeType SampleLevel(TextureType##SampleHandle<NativeType> handle,               \
                         CoordType                             uv,                   \
                         float                                 level) {              \
    uint tex_handle =                                                                \
      MOER_LOAD_BINDLESS_INDEX(handle.internalIndex);           \
    uint                    tex_idx     = MoerTextureIndex(tex_handle);                           \
    uint                    sampler_idx = MoerTextureSamplerIndex(tex_handle);                         \
    TextureType<NativeType> tex =                                                    \
      ACCESS_GLOBAL_TEXTURE_HEAP(NativeType, TextureType, tex_idx);                  \
    return tex.SampleLevel(                                                          \
      ACCESS_GLOBAL_SAMPLER_HEAP(sampler_idx), uv, level);                           \
  }

#define INNER_GENERATE_TEXTURE_CUBE_SAMPLE_LEVEL_WITHOUT_TEMPLATE(TextureType, CoordType) \
  float4 SampleLevel(TextureType##SampleHandleNative handle, CoordType uv, float level) { \
    uint tex_handle =                                                                     \
      MOER_LOAD_BINDLESS_INDEX(handle.internalIndex);                \
    uint        tex_idx     = MoerTextureIndex(tex_handle);                                            \
    uint        sampler_idx = MoerTextureSamplerIndex(tex_handle);                                          \
    TextureType tex =                                                                     \
      ACCESS_GLOBAL_TEXTURE_HEAP_WITHOUT_TEMPLATE(TextureType, tex_idx);                  \
    return tex.SampleLevel(                                                               \
      ACCESS_GLOBAL_SAMPLER_HEAP(sampler_idx), uv, level);                                \
  }

// SampleGrad (No Offset)
#define INNER_GENERATE_TEXTURE_CUBE_SAMPLE_GRAD(NativeType, TextureType, CoordType) \
  NativeType SampleGrad(TextureType##SampleHandle<NativeType> handle,               \
                        CoordType                             uv,                   \
                        CoordType                             grad_x,               \
                        CoordType                             grad_y) {             \
    uint tex_handle =                                                               \
      MOER_LOAD_BINDLESS_INDEX(handle.internalIndex);          \
    uint                    tex_idx     = MoerTextureIndex(tex_handle);                          \
    uint                    sampler_idx = MoerTextureSamplerIndex(tex_handle);                        \
    TextureType<NativeType> tex =                                                   \
      ACCESS_GLOBAL_TEXTURE_HEAP(NativeType, TextureType, tex_idx);                 \
    return tex.SampleGrad(                                                          \
      ACCESS_GLOBAL_SAMPLER_HEAP(sampler_idx), uv, grad_x, grad_y);                 \
  }

#define INNER_GENERATE_TEXTURE_CUBE_SAMPLE_GRAD_WITHOUT_TEMPLATE(TextureType, CoordType)                \
  float4 SampleGrad(TextureType##SampleHandleNative handle, CoordType uv, CoordType grad_x, CoordType grad_y) { \
    uint tex_handle =                                                                                   \
      MOER_LOAD_BINDLESS_INDEX(handle.internalIndex);                              \
    uint        tex_idx     = MoerTextureIndex(tex_handle);                                                          \
    uint        sampler_idx = MoerTextureSamplerIndex(tex_handle);                                                        \
    TextureType tex =                                                                                   \
      ACCESS_GLOBAL_TEXTURE_HEAP_WITHOUT_TEMPLATE(TextureType, tex_idx);                                \
    return tex.SampleGrad(                                                                              \
      ACCESS_GLOBAL_SAMPLER_HEAP(sampler_idx), uv, grad_x, grad_y);                                     \
  }

// Define Fetch Macro for Cube (Combines the above)
#define DEFINE_FETCH_TEXTURE_CUBE_AND_FORMATS(TextureType, CoordType)                     \
  ITERATE_TEXTURE_TYPES(INNER_GENERATE_TEXTURE_TYPE_FETCH, TextureType)                   \
  ITERATE_SAMPLE_TEXTURE_TYPES(INNER_GENERATE_TEXTURE_CUBE_SAMPLE, TextureType, CoordType)       \
  ITERATE_SAMPLE_TEXTURE_TYPES(INNER_GENERATE_TEXTURE_CUBE_SAMPLE_LEVEL, TextureType, CoordType) \
  ITERATE_SAMPLE_TEXTURE_TYPES(INNER_GENERATE_TEXTURE_CUBE_SAMPLE_GRAD, TextureType, CoordType)  \
  INNER_GENERATE_TEXTURE_TYPE_FETCH_WITHOUT_TEMPLATE(TextureType)                         \
  INNER_GENERATE_TEXTURE_CUBE_SAMPLE_WITHOUT_TEMPLATE(TextureType, CoordType)             \
  INNER_GENERATE_TEXTURE_CUBE_SAMPLE_LEVEL_WITHOUT_TEMPLATE(TextureType, CoordType)       \
  INNER_GENERATE_TEXTURE_CUBE_SAMPLE_GRAD_WITHOUT_TEMPLATE(TextureType, CoordType)


#define INNER_GENERATE_BUFFER_FETCH()                                      \
  ByteAddressBuffer operator[](ByteBufferHandle handle) {                  \
    uint array_handle =                                                    \
      MOER_LOAD_BINDLESS_INDEX(handle.internalIndex); \
    return ACCESS_GLOBAL_BUFFER_HEAP(array_handle);                        \
  }

#define INNER_SAMPLER_FETCH()                                \
  SamplerState operator[](SamplerHeapHandle handle) {        \
    return ACCESS_GLOBAL_SAMPLER_HEAP(handle.internalIndex); \
  }

// common handle
// define resources
#define HANDLES(DESCRIPTOR_HEAP, DESCRIPTOR_HEAP_SAMPLE, DESCRIPTOR_HEAP_SAMPLE_LEVEL, DESCRIPTOR_HEAP_SAMPLE_GRAD, \
                DESCRIPTOR_HEAP_SAMPLE_CUBE, DESCRIPTOR_HEAP_SAMPLE_LEVEL_CUBE, DESCRIPTOR_HEAP_SAMPLE_GRAD_CUBE)   \
  struct ArrayBuffer {                                                                                              \
    uint              handle;                                                                                       \
    ByteAddressBuffer GetByteAddressBuffer() {                                                                      \
      return DESCRIPTOR_HEAP(ByteBufferHandle, handle);                                                             \
    }                                                                                                               \
    template<typename ReadStructure>                                                                                \
    ReadStructure Load(uint index) {                                                                                \
      return DESCRIPTOR_HEAP(ByteBufferHandle, handle)                                                              \
        .Load<ReadStructure>(sizeof(ReadStructure) * index);                                                        \
    }                                                                                                               \
    template<typename ReadStructure>                                                                                \
    ReadStructure Load(uint index, uint offset) {                                                                   \
      return DESCRIPTOR_HEAP(ByteBufferHandle, handle)                                                              \
        .Load<ReadStructure>(sizeof(ReadStructure) * index + offset);                                               \
    }                                                                                                               \
  };                                                                                                                \
  struct TextureHandle {                                                                                            \
    uint handle;                                                                                                    \
    template<typename TextureValue>                                                                                 \
    TextureValue Sample2D(float2 uv) {                                                                              \
      int2 offset = int2(0, 0);                                                                                     \
      return DESCRIPTOR_HEAP_SAMPLE(Texture2DSampleHandle<TextureValue>,                                            \
                                    handle,                                                                         \
                                    uv,                                                                             \
                                    offset);                                                                        \
    }                                                                                                               \
    template<typename TextureValue>                                                                                 \
    TextureValue SampleLevel(float2 uv, float level = 0.f) {                                                        \
      int2 offset = int2(0, 0);                                                                                     \
      return DESCRIPTOR_HEAP_SAMPLE_LEVEL(Texture2DSampleHandle<TextureValue>,                                      \
                                          handle,                                                                   \
                                          uv,                                                                       \
                                          offset,                                                                   \
                                          level);                                                                   \
    }                                                                                                               \
    float4 SampleLevel(float2 uv, float level) {                                                                    \
      int2 offset = int2(0, 0);                                                                                     \
      return DESCRIPTOR_HEAP_SAMPLE_LEVEL(Texture2DSampleHandleNative, handle, uv, offset, level);                  \
    }                                                                                                               \
    template<typename TextureValue>                                                                                 \
    TextureValue SampleGrad(float2 uv, float2 grad_x, float2 grad_y) {                                              \
      int2 offset = int2(0, 0);                                                                                     \
      return DESCRIPTOR_HEAP_SAMPLE_GRAD(Texture2DSampleHandle<TextureValue>,                                       \
                                         handle,                                                                    \
                                         uv,                                                                        \
                                         offset,                                                                    \
                                         grad_x,                                                                    \
                                         grad_y);                                                                   \
    }                                                                                                               \
    template<typename TextureValue>                                                                                 \
    TextureValue SampleCube(float3 uv) {                                                                            \
        return DESCRIPTOR_HEAP_SAMPLE_CUBE(TextureCubeSampleHandle<TextureValue>, handle, uv);                      \
    }                                                                                                               \
    template<typename TextureValue>                                                                                 \
    TextureValue SampleLevelCube(float3 uv, float level = 0.f) {                                                    \
      return DESCRIPTOR_HEAP_SAMPLE_LEVEL_CUBE(TextureCubeSampleHandle<TextureValue>, handle, uv, level);           \
    }                                                                                                               \
    template<typename TextureValue>                                                                                 \
    TextureValue SampleGradCube(float3 uv, float3 grad_x, float3 grad_y) {                                          \
      return DESCRIPTOR_HEAP_SAMPLE_GRAD_CUBE(TextureCubeSampleHandle<TextureValue>, handle, uv, grad_x, grad_y);   \
    }                                                                                                               \
    float4 SampleCube(float3 uv) {                                                                                  \
      return DESCRIPTOR_HEAP_SAMPLE_CUBE(TextureCubeSampleHandleNative, handle, uv);                                \
    }                                                                                                               \
    template<typename TextureValue>                                                                                 \
    Texture2D<TextureValue> GetTexture2D() {                                                                        \
      return DESCRIPTOR_HEAP(Texture2DHandle<TextureValue>, handle);                                                \
    }                                                                                                               \
    Texture2D GetTexture2D() {                                                                                      \
      return DESCRIPTOR_HEAP(Texture2DHandleNative, handle);                                                        \
    }                                                                                                               \
  };                                                                                                                \
  struct SamplerHandle {                                                                                            \
    uint         handle;                                                                                            \
    SamplerState GetSampler() {                                                                                     \
      return DESCRIPTOR_HEAP(SamplerHeapHandle, handle);                                                            \
    }                                                                                                               \
  };

#if MOER_SPIRV_BINDLESS

#define ACCESS_GLOBAL_TEXTURE_HEAP(NativeType, TextureType, idx)      TextureType<NativeType>(g##TextureType##NativeType##__114514_bdls[NonUniformResourceIndex(idx)])
#define ACCESS_GLOBAL_TEXTURE_HEAP_WITHOUT_TEMPLATE(TextureType, idx) TextureType(g##TextureType##__114514_bdls[NonUniformResourceIndex(idx)])
#define ACCESS_GLOBAL_SAMPLER_HEAP(idx)                               gsampler__114514_bdls[NonUniformResourceIndex(idx)]
#define ACCESS_GLOBAL_BUFFER_HEAP(idx)                                ByteAddressBuffer(gbuffer__114514_bdls[NonUniformResourceIndex(idx)])// always as ByteAddressBuffer

#define INNER_GENERATE_TEXTURE_TYPE_SLOT(NativeType, TextureType, Binding, Set) \
  [[vk::binding(Binding, Set)]] TextureType<NativeType>                         \
    g##TextureType##NativeType##__114514_bdls[];

#define DEFINE_TEXTURE_TYPE_AND_FORMATS_SLOTS(TextureType, Binding, Set)             \
  ITERATE_TEXTURE_TYPES(INNER_GENERATE_TEXTURE_TYPE_SLOT, TextureType, Binding, Set) \
  [[vk::binding(Binding, Set)]] TextureType g##TextureType##__114514_bdls[];

#define VK_DESCRIPTOR_HEAP(INNER_GENERATE_TEXTURE_TYPE_FETCH, INNER_GENERATE_BUFFER_FETCH) \
  struct VKResourceDescriptorHeap {                                                        \
    DEFINE_FETCH_TEXTURE_TYPE_AND_FORMATS(Texture1D, float, int)                           \
    DEFINE_FETCH_TEXTURE_TYPE_AND_FORMATS(Texture2D, float2, int2)                         \
    DEFINE_FETCH_TEXTURE_TYPE_AND_FORMATS(Texture3D, float3, int3)                         \
    DEFINE_FETCH_TEXTURE_CUBE_AND_FORMATS(TextureCube, float3)                             \
    INNER_GENERATE_BUFFER_FETCH()                                                          \
    INNER_SAMPLER_FETCH()                                                                  \
  };                                                                                       \
  static VKResourceDescriptorHeap vkResourceDescriptorHeap;

#define DESCRIPTOR_HEAP_UNIFORM(HandleType, handle) \
  vkResourceDescriptorHeap[(HandleType)handle]

#define DESCRIPTOR_HEAP(HandleType, handle) \
  vkResourceDescriptorHeap[(HandleType)handle]
#define DESCRIPTOR_HEAP_SAMPLE(HandleType, handle, uv, offset) \
  vkResourceDescriptorHeap.Sample(HandleType(handle), uv, offset)
#define DESCRIPTOR_HEAP_SAMPLE_LEVEL(HandleType, handle, uv, offset, level) \
  vkResourceDescriptorHeap.SampleLevel(HandleType(handle), uv, offset, level)
#define DESCRIPTOR_HEAP_SAMPLE_GRAD(HandleType, handle, uv, offset, grad_x, grad_y) \
  vkResourceDescriptorHeap.SampleGrad(HandleType(handle), uv, offset, grad_x, grad_y)

#define DESCRIPTOR_HEAP_SAMPLE_CUBE(HandleType, handle, uv) \
vkResourceDescriptorHeap.Sample(HandleType(handle), uv)
#define DESCRIPTOR_HEAP_SAMPLE_LEVEL_CUBE(HandleType, handle, uv, level) \
  vkResourceDescriptorHeap.SampleLevel(HandleType(handle), uv, level)
#define DESCRIPTOR_HEAP_SAMPLE_GRAD_CUBE(HandleType, handle, uv, grad_x, grad_y) \
  vkResourceDescriptorHeap.SampleGrad(HandleType(handle), uv, grad_x, grad_y)

#define BINDLESS_ACCEL(Space) \
  [[vk::binding(              \
    0, Space)]] RaytracingAccelerationStructure gaccelg__114514_bdls[];

#define BINDLESS_BINDINGS(BufferSpace, TextureSpace, SamplerSpace, AccelSpace)    \
  MOER_BINDLESS_BUFFER_BINDINGS(BufferSpace)                                    \
  [[vk::binding(0, SamplerSpace)]] SamplerState          gsampler__114514_bdls[]; \
  DEFINE_TEXTURE_TYPE_AND_FORMATS_SLOTS(Texture1D, 0, TextureSpace)               \
  DEFINE_TEXTURE_TYPE_AND_FORMATS_SLOTS(Texture2D, 0, TextureSpace)               \
  DEFINE_TEXTURE_TYPE_AND_FORMATS_SLOTS(Texture3D, 0, TextureSpace)               \
  DEFINE_TEXTURE_TYPE_AND_FORMATS_SLOTS(TextureCube, 0, TextureSpace)             \
  BINDLESS_ACCEL(AccelSpace)                                                      \
  VK_DESCRIPTOR_HEAP(INNER_GENERATE_TEXTURE_TYPE_FETCH,                           \
                     INNER_GENERATE_BUFFER_FETCH)                                 \
  HANDLES(DESCRIPTOR_HEAP, DESCRIPTOR_HEAP_SAMPLE, DESCRIPTOR_HEAP_SAMPLE_LEVEL, DESCRIPTOR_HEAP_SAMPLE_GRAD, \
          DESCRIPTOR_HEAP_SAMPLE_CUBE, DESCRIPTOR_HEAP_SAMPLE_LEVEL_CUBE, DESCRIPTOR_HEAP_SAMPLE_GRAD_CUBE)

#elif DXIL

#define ACCESS_GLOBAL_TEXTURE_HEAP(NativeType, TextureType, idx)      TextureType<NativeType>(ResourceDescriptorHeap[NonUniformResourceIndex(idx)])
#define ACCESS_GLOBAL_TEXTURE_HEAP_WITHOUT_TEMPLATE(TextureType, idx) TextureType(ResourceDescriptorHeap[NonUniformResourceIndex(idx)])
#define ACCESS_GLOBAL_SAMPLER_HEAP(idx)                               (SamplerState)SamplerDescriptorHeap[NonUniformResourceIndex(idx)]   // explicit type cast, see https://github.com/microsoft/DirectXShaderCompiler/issues/4520
#define ACCESS_GLOBAL_BUFFER_HEAP(idx)                                ByteAddressBuffer(ResourceDescriptorHeap[NonUniformResourceIndex(idx)])// always as ByteAddressBuffer

#define DX_DESCRIPTOR_HEAP(INNER_GENERATE_TEXTURE_TYPE_FETCH, INNER_GENERATE_BUFFER_FETCH) \
  struct DXResourceDescriptorHeapAccessor {                                                \
    DEFINE_FETCH_TEXTURE_TYPE_AND_FORMATS(Texture1D, float, int)                           \
    DEFINE_FETCH_TEXTURE_TYPE_AND_FORMATS(Texture2D, float2, int2)                         \
    DEFINE_FETCH_TEXTURE_TYPE_AND_FORMATS(Texture3D, float3, int3)                         \
    DEFINE_FETCH_TEXTURE_CUBE_AND_FORMATS(TextureCube, float3)                             \
    INNER_GENERATE_BUFFER_FETCH()                                                          \
    INNER_SAMPLER_FETCH()                                                                  \
  };                                                                                       \
  static DXResourceDescriptorHeapAccessor dxResourceDescriptorHeapAccessor;

#define DESCRIPTOR_HEAP_UNIFORM(HandleType, handle) \
  dxResourceDescriptorHeapAccessor[HandleType(handle)]
#define DESCRIPTOR_HEAP(HandleType, handle) \
  dxResourceDescriptorHeapAccessor[HandleType(handle)]
#define DESCRIPTOR_HEAP_SAMPLE(HandleType, handle, uv, offset) \
  dxResourceDescriptorHeapAccessor.Sample(HandleType(handle), uv, offset)
#define DESCRIPTOR_HEAP_SAMPLE_LEVEL(HandleType, handle, uv, offset, level) \
  dxResourceDescriptorHeapAccessor.SampleLevel(HandleType(handle), uv, offset, level)
#define DESCRIPTOR_HEAP_SAMPLE_GRAD(HandleType, handle, uv, offset, grad_x, grad_y) \
  dxResourceDescriptorHeapAccessor.SampleGrad(HandleType(handle), uv, offset, grad_x, grad_y)

#define DESCRIPTOR_HEAP_SAMPLE_CUBE(HandleType, handle, uv) \
dxResourceDescriptorHeapAccessor.Sample(HandleType(handle), uv)
#define DESCRIPTOR_HEAP_SAMPLE_LEVEL_CUBE(HandleType, handle, uv, level) \
  dxResourceDescriptorHeapAccessor.SampleLevel(HandleType(handle), uv, level)
#define DESCRIPTOR_HEAP_SAMPLE_GRAD_CUBE(HandleType, handle, uv, grad_x, grad_y) \
  dxResourceDescriptorHeapAccessor.SampleGrad(HandleType(handle), uv, grad_x, grad_y)

#define BINDLESS_BINDINGS(BufferSpace, TextureSpace, SamplerSpace, AccelSpace)       \
  DX_DESCRIPTOR_HEAP(INNER_GENERATE_TEXTURE_TYPE_FETCH, INNER_GENERATE_BUFFER_FETCH) \
  HANDLES(DESCRIPTOR_HEAP, DESCRIPTOR_HEAP_SAMPLE, DESCRIPTOR_HEAP_SAMPLE_LEVEL, DESCRIPTOR_HEAP_SAMPLE_GRAD, \
          DESCRIPTOR_HEAP_SAMPLE_CUBE, DESCRIPTOR_HEAP_SAMPLE_LEVEL_CUBE, DESCRIPTOR_HEAP_SAMPLE_GRAD_CUBE)

#endif // MOER_SPIRV_BINDLESS

// Sets 0..4 belong to ordinary stage resources. Keep the shared tables above them.
#define DECLARE_BINDLESS_RESOURCES() BINDLESS_BINDINGS(5, 6, 7, 8)

#endif// FRAMEWORK_BINDLESS_COMMON_HLSL
