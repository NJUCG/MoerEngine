#ifndef MOER_SHADER_ATTRIBUTES_HLSLI
#define MOER_SHADER_ATTRIBUTES_HLSLI

// DXIL uses the reflected cbuffer layout and the format of the bound UAV view.
// SPIR-V also encodes push constant offsets and typed storage image formats.
#ifdef __spirv__
#define MOER_PUSH_CONSTANT [[vk::push_constant]]
#define MOER_BYTE_OFFSET(bytes) [[vk::offset(bytes)]]
#define MOER_IMAGE_FORMAT(format) [[vk::image_format(format)]]
#else
#define MOER_PUSH_CONSTANT
#define MOER_BYTE_OFFSET(bytes)
#define MOER_IMAGE_FORMAT(format)
#endif

// DXIL duplicates the full adaptive search when unrolling nested probe loops.
// These searches index GPU buffers, not static sampling tables.
#if DXIL
#define MOER_PROBE_SEARCH_LOOP [loop]
#else
#define MOER_PROBE_SEARCH_LOOP [unroll]
#endif

#endif
