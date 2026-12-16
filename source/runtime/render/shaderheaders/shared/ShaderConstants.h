#pragma once

// A shared list X(type, name) declares logical arguments in C++ and one GPU block in HLSL.
#ifdef __cplusplus
#define MOER_DECLARE_CONSTANT_ARGUMENT(type, name) DEFINE_SHADER_CONSTANT(type, name);
#define DEFINE_SHADER_CONSTANTS(arguments) arguments(MOER_DECLARE_CONSTANT_ARGUMENT)
#else
#include "core/common/ShaderAttributes.hlsli"

#define DEFINE_SHADER_CONSTANT(type, name) \
    struct MoerPipelineConstants { \
        MOER_BYTE_OFFSET(0) type name; \
    }; \
    MOER_PUSH_CONSTANT ConstantBuffer<MoerPipelineConstants> moer_constants;

#define MOER_CONSTANT_OFFSET_IMPL(name) MOER_PC_OFFSET_##name
#define MOER_CONSTANT_OFFSET(name) MOER_CONSTANT_OFFSET_IMPL(name)
#define MOER_DECLARE_CONSTANT_MEMBER(type, name) \
    MOER_BYTE_OFFSET(MOER_CONSTANT_OFFSET(name)) type name;
#define DEFINE_SHADER_CONSTANTS(arguments)                        \
    namespace Moer {                                             \
        struct MoerPipelineConstants {                           \
            arguments(MOER_DECLARE_CONSTANT_MEMBER)              \
        };                                                       \
    }                                                            \
    MOER_PUSH_CONSTANT ConstantBuffer<Moer::MoerPipelineConstants> moer_constants;
#endif
