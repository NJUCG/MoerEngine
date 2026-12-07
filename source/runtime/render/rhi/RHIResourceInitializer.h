#ifndef RHI_RESOURCE_INITIALIZER_H
#define RHI_RESOURCE_INITIALIZER_H

#include "API_Macro.h"
#include "PixelFormat.h"
#include "math/Math.h"
#include "misc/Hash.h"
#include "misc/STL.h"
#include "misc/Types.h"
#include "rhi/RHICommon.h"

#include <cassert>
#include <type_traits>
#include <variant>

namespace Moer::Render {

enum class MultiSample {
    NONE,
    MSAA_2X,
    MSAA_4X,
    MSAA_8X,
    MSAA_16X
};

enum class Blend {
    NONE,
    ALPHA_BLEND,
    ADDITIVE_BLEND,
    PRE_MULTIPLIED_ALPHA_BLEND
};

enum class Rast {
    NONE,
    CULL_BACK,
    CULL_FRONT,
    CULL_NONE
};

enum class FrontFace {
    CCW,
    CW
};

enum class DepthStencil {
    NONE,
    DEPTH_WRITE,
    DEPTH_WRITE_LESS,
    DEPTH_WRITE_LESS_EQUAL,
    DEPTH_WRITE_GREATER,
    DEPTH_WRITE_GREATER_EQUAL
};

enum class ClearMode {
    COLOR,
    DEPTH_STENCIL
};

} // namespace Moer::Render

struct RHIDepthStencilStateInfo {
    bool                       b_enable_depth_write;
    EnumInByte<ECompareOption> depth_test_op;

    bool                       b_enable_front_face_stencil;
    EnumInByte<ECompareOption> front_face_stencil_test;
    EnumInByte<EStencilOp>     front_face_stencil_fail_stencil_op;
    EnumInByte<EStencilOp>     front_face_depth_fail_stencil_op;
    EnumInByte<EStencilOp>     front_face_pass_stencil_op;

    bool                       b_enable_back_face_stencil;
    EnumInByte<ECompareOption> back_face_stencil_test;
    EnumInByte<EStencilOp>     back_face_stencil_fail_stencil_op;
    EnumInByte<EStencilOp>     back_face_depth_fail_stencil_op;
    EnumInByte<EStencilOp>     back_face_pass_stencil_op;

    Moer::uint8 stencil_readmask;
    Moer::uint8 stencil_writemask;

    explicit RHIDepthStencilStateInfo(
        bool           _b_enable_depth_write               = false,
        ECompareOption _depth_test_op                      = CO_LESS_OR_EQUAL,
        bool           _b_enable_front_face_stencil        = false,
        ECompareOption _front_face_stencil_test            = CO_ALWAYS,
        EStencilOp     _front_face_stencil_fail_stencil_op = SO_KEEP,
        EStencilOp     _front_face_depth_fail_stencil_op   = SO_KEEP,
        EStencilOp     _front_face_pass_stencil_op         = SO_KEEP,
        bool           _b_enable_back_face_stencil         = false,
        ECompareOption _back_face_stencil_test             = CO_ALWAYS,
        EStencilOp     _back_face_stencil_fail_stencil_op  = SO_KEEP,
        EStencilOp     _back_face_depth_fail_stencil_op    = SO_KEEP,
        EStencilOp     _back_face_pass_stencil_op          = SO_KEEP,
        Moer::uint8    _stencil_readmask                   = 0xFF,
        Moer::uint8    _stencil_writemask                  = 0xFF
    ) :
        b_enable_depth_write(_b_enable_depth_write),
        depth_test_op(_depth_test_op),
        b_enable_front_face_stencil(_b_enable_front_face_stencil),
        front_face_stencil_test(_front_face_stencil_test),
        front_face_stencil_fail_stencil_op(_front_face_stencil_fail_stencil_op),
        front_face_depth_fail_stencil_op(_front_face_depth_fail_stencil_op),
        front_face_pass_stencil_op(_front_face_pass_stencil_op),
        b_enable_back_face_stencil(_b_enable_back_face_stencil),
        back_face_stencil_test(_back_face_stencil_test),
        back_face_stencil_fail_stencil_op(_back_face_stencil_fail_stencil_op),
        back_face_depth_fail_stencil_op(_back_face_depth_fail_stencil_op),
        back_face_pass_stencil_op(_back_face_pass_stencil_op),
        stencil_readmask(_stencil_readmask),
        stencil_writemask(_stencil_writemask) {}

    template<Moer::Render::DepthStencil preset = Moer::Render::DepthStencil::NONE>
    static RHIDepthStencilStateInfo Preset() {
        if constexpr (preset == Moer::Render::DepthStencil::NONE) {
            return RHIDepthStencilStateInfo();
        } else if constexpr (preset == Moer::Render::DepthStencil::DEPTH_WRITE) {
            return RHIDepthStencilStateInfo(true, CO_LESS_OR_EQUAL);
        } else if constexpr (preset == Moer::Render::DepthStencil::DEPTH_WRITE_LESS) {
            return RHIDepthStencilStateInfo(true, CO_LESS);
        } else if constexpr (preset == Moer::Render::DepthStencil::DEPTH_WRITE_LESS_EQUAL) {
            return RHIDepthStencilStateInfo(true, CO_LESS_OR_EQUAL);
        } else if constexpr (preset == Moer::Render::DepthStencil::DEPTH_WRITE_GREATER) {
            return RHIDepthStencilStateInfo(true, CO_GREATER);
        } else if constexpr (preset == Moer::Render::DepthStencil::DEPTH_WRITE_GREATER_EQUAL) {
            return RHIDepthStencilStateInfo(true, CO_GREATER_OR_EQUAL);
        } else {
            static_assert(preset == Moer::Render::DepthStencil::NONE, "Invalid preset");
        }
    }

    bool operator==(const RHIDepthStencilStateInfo&) const = default;
};

struct RHIRasterizeInfo {
    EnumInByte<ERasterizerFillMode> fill_mode                 = FM_FILL;
    EnumInByte<ERasterizerCullMode> cull_mode                 = RCM_NONE;
    bool                            b_front_counter_clockwise = true;
    bool                            b_depth_bias              = false;
    bool                            b_depth_clamp_enable      = false;
    bool                            b_enable_msaa             = false;
    float                           depth_bias                = 0;
    float                           depth_bias_clamp          = 0;
    float                           depth_bias_slop_factor    = 0;

    template<
        Moer::Render::Rast      preset = Moer::Render::Rast::NONE,
        Moer::Render::FrontFace front  = Moer::Render::FrontFace::CCW>
    static RHIRasterizeInfo Preset() {
        RHIRasterizeInfo info{};
        if constexpr (preset == Moer::Render::Rast::NONE || preset == Moer::Render::Rast::CULL_NONE) {
            info.cull_mode = RCM_NONE;
        } else if constexpr (preset == Moer::Render::Rast::CULL_BACK) {
            info.cull_mode = RCM_BACK;
        } else if constexpr (preset == Moer::Render::Rast::CULL_FRONT) {
            info.cull_mode = RCM_FRONT;
        } else {
            static_assert(preset == Moer::Render::Rast::NONE, "Invalid preset");
        }

        if constexpr (front == Moer::Render::FrontFace::CCW) {
            info.b_front_counter_clockwise = true;
        } else if constexpr (front == Moer::Render::FrontFace::CW) {
            info.b_front_counter_clockwise = false;
        } else {
            static_assert(front == Moer::Render::FrontFace::CCW, "Invalid preset");
        }
        return info;
    }

    RHIRasterizeInfo& SetFillMode(ERasterizerFillMode mode) {
        fill_mode = mode;
        return *this;
    }

    RHIRasterizeInfo& SetCullMode(ERasterizerCullMode mode) {
        cull_mode = mode;
        return *this;
    }

    RHIRasterizeInfo& SetDepthBias(float bias, float clamp, float slope) {
        b_depth_bias           = true;
        depth_bias             = bias;
        depth_bias_clamp       = clamp;
        depth_bias_slop_factor = slope;
        return *this;
    }

    RHIRasterizeInfo& SetDepthClampEnable(bool enable) {
        b_depth_clamp_enable = enable;
        return *this;
    }

    RHIRasterizeInfo& SetEnableMSAA(bool enable) {
        b_enable_msaa = enable;
        return *this;
    }

    bool operator==(const RHIRasterizeInfo&) const = default;
};

struct RHIMultisampleStateInfo {
    Moer::uint32 sample_count        = 1;
    bool         b_sample_shading    = false;
    bool         b_alpha_to_converge = false;
    bool         b_alpha_to_one      = false;
    float        min_sample_shading  = 0.2f;

    template<Moer::Render::MultiSample preset = Moer::Render::MultiSample::NONE>
    static RHIMultisampleStateInfo Preset() {
        if constexpr (preset == Moer::Render::MultiSample::NONE) {
            return RHIMultisampleStateInfo();
        } else if constexpr (preset == Moer::Render::MultiSample::MSAA_2X) {
            return RHIMultisampleStateInfo{2};
        } else if constexpr (preset == Moer::Render::MultiSample::MSAA_4X) {
            return RHIMultisampleStateInfo{4};
        } else if constexpr (preset == Moer::Render::MultiSample::MSAA_8X) {
            return RHIMultisampleStateInfo{8};
        } else if constexpr (preset == Moer::Render::MultiSample::MSAA_16X) {
            return RHIMultisampleStateInfo{16};
        } else {
            static_assert(preset == Moer::Render::MultiSample::NONE, "Invalid preset");
        }
    }

    RHIMultisampleStateInfo& SetSampleCount(Moer::uint32 count) {
        sample_count = count;
        return *this;
    }

    RHIMultisampleStateInfo& SetSampleShading(bool enable) {
        b_sample_shading = enable;
        return *this;
    }

    RHIMultisampleStateInfo& SetAlphaToConverge(bool enable) {
        b_alpha_to_converge = enable;
        return *this;
    }

    RHIMultisampleStateInfo& SetAlphaToOne(bool enable) {
        b_alpha_to_one = enable;
        return *this;
    }

    RHIMultisampleStateInfo& SetMinSampleShading(float min) {
        min_sample_shading = min;
        return *this;
    }

    bool operator==(const RHIMultisampleStateInfo&) const = default;
};

struct RHIBlendAttachmentInfo {
    EnumInByte<EBlendOperation> color_blend_op;
    EnumInByte<EBlendFactor>    color_src_blend_factor;
    EnumInByte<EBlendFactor>    color_dst_blend_factor;
    EnumInByte<EBlendOperation> alpha_blend_op;
    EnumInByte<EBlendFactor>    alpha_src_blend_factor;
    EnumInByte<EBlendFactor>    alpha_dst_blend_factor;
    EnumInByte<EColorWriteMask> color_write_mask;

    RHIBlendAttachmentInfo(
        EBlendOperation _color_blend_op         = BO_ADD,
        EBlendFactor    _color_src_blend_factor = BF_ONE,
        EBlendFactor    _color_dst_blend_factor = BF_ZERO,
        EBlendOperation _alpha_blend_op         = BO_ADD,
        EBlendFactor    _alpha_src_blend_factor = BF_ONE,
        EBlendFactor    _alpha_dst_blend_factor = BF_ZERO,
        EColorWriteMask _color_write_mask       = CW_RGBA
    ) :
        color_blend_op(_color_blend_op),
        color_src_blend_factor(_color_src_blend_factor),
        color_dst_blend_factor(_color_dst_blend_factor),
        alpha_blend_op(_alpha_blend_op),
        alpha_src_blend_factor(_alpha_src_blend_factor),
        alpha_dst_blend_factor(_alpha_dst_blend_factor),
        color_write_mask(_color_write_mask) {}

    template<Moer::Render::Blend preset = Moer::Render::Blend::NONE>
    static RHIBlendAttachmentInfo Preset() {
        if constexpr (preset == Moer::Render::Blend::NONE) {
            return RHIBlendAttachmentInfo();
        } else if constexpr (preset == Moer::Render::Blend::ALPHA_BLEND) {
            return RHIBlendAttachmentInfo(
                BO_ADD, BF_SRC_ALPHA, BF_ONE_MINUS_SRC_ALPHA, BO_ADD, BF_ONE, BF_ONE_MINUS_SRC_ALPHA, CW_RGBA
            );
        } else if constexpr (preset == Moer::Render::Blend::ADDITIVE_BLEND) {
            return RHIBlendAttachmentInfo(BO_ADD, BF_ONE, BF_ONE, BO_ADD, BF_ONE, BF_ONE, CW_RGBA);
        } else if constexpr (preset == Moer::Render::Blend::PRE_MULTIPLIED_ALPHA_BLEND) {
            return RHIBlendAttachmentInfo(
                BO_ADD, BF_ONE, BF_ONE_MINUS_SRC_ALPHA, BO_ADD, BF_ONE, BF_ONE_MINUS_SRC_ALPHA, CW_RGBA
            );
        } else {
            static_assert(preset == Moer::Render::Blend::NONE, "Invalid preset");
        }
    }

    RHIBlendAttachmentInfo& SetColorBlendOp(EBlendOperation op) {
        color_blend_op = op;
        return *this;
    }

    RHIBlendAttachmentInfo& SetColorSrcBlendFactor(EBlendFactor factor) {
        color_src_blend_factor = factor;
        return *this;
    }

    RHIBlendAttachmentInfo& SetColorDstBlendFactor(EBlendFactor factor) {
        color_dst_blend_factor = factor;
        return *this;
    }

    RHIBlendAttachmentInfo& SetAlphaBlendOp(EBlendOperation op) {
        alpha_blend_op = op;
        return *this;
    }

    RHIBlendAttachmentInfo& SetAlphaSrcBlendFactor(EBlendFactor factor) {
        alpha_src_blend_factor = factor;
        return *this;
    }

    RHIBlendAttachmentInfo& SetAlphaDstBlendFactor(EBlendFactor factor) {
        alpha_dst_blend_factor = factor;
        return *this;
    }

    RHIBlendAttachmentInfo& SetColorWriteMask(EColorWriteMask mask) {
        color_write_mask = mask;
        return *this;
    }

    bool operator==(const RHIBlendAttachmentInfo&) const = default;
};

enum class EClearAttachment {
    NONE,
    COLOR,
    DEPTH_STENCIL
};

struct RHIClearAttachment {
    template<Moer::Render::ClearMode preset = Moer::Render::ClearMode::COLOR>
    static RHIClearAttachment Preset() {
        if constexpr (preset == Moer::Render::ClearMode::COLOR) {
            return RHIClearAttachment(EClearAttachment::COLOR);
        } else if constexpr (preset == Moer::Render::ClearMode::DEPTH_STENCIL) {
            return RHIClearAttachment(EClearAttachment::DEPTH_STENCIL);
        } else {
            static_assert(preset == Moer::Render::ClearMode::COLOR, "Invalid preset");
        }
    }

    struct ClearDepthStencilValue {
        float        depth;
        Moer::uint32 stencil;
        bool         operator==(const ClearDepthStencilValue&) const = default;
    };

    struct ClearColorValue {
        union {
            float        float32[4];
            Moer::int32  int32[4];
            Moer::uint32 uint32[4];
        };

        bool operator==(const ClearColorValue& other) const {
            return uint32[0] == other.uint32[0] && uint32[1] == other.uint32[1] &&
                   uint32[2] == other.uint32[2] && uint32[3] == other.uint32[3];
        }
    };

    std::variant<ClearColorValue, ClearDepthStencilValue> value;
    EClearAttachment                                      attachment;

    RHIClearAttachment() : RHIClearAttachment(EClearAttachment::COLOR) {}

    explicit RHIClearAttachment(EClearAttachment kind) : attachment(kind) {
        switch (kind) {
            case EClearAttachment::NONE:
            case EClearAttachment::COLOR:
                value = ClearColorValue{0.f, 0.f, 0.f, 0.f};
                break;
            case EClearAttachment::DEPTH_STENCIL:
                value = ClearDepthStencilValue{0.f, 0};
                break;
        }
    }

    explicit RHIClearAttachment(float _depth, Moer::uint32 _stencil = 0) :
        attachment(EClearAttachment::DEPTH_STENCIL) {
        value = ClearDepthStencilValue{_depth, _stencil};
    }

    bool operator==(const RHIClearAttachment&) const = default;

    friend Moer::uint32 GetHash(const RHIClearAttachment& _value) {
        Moer::uint32 hash = GetHash(_value.attachment);
        std::visit(
            [&hash](auto&& _arg) -> void {
                if constexpr (std::is_same_v<std::decay_t<decltype(_arg)>, ClearColorValue>) {
                    HashCombine(hash, GetHash(_arg.uint32[0]));
                    HashCombine(hash, GetHash(_arg.uint32[1]));
                    HashCombine(hash, GetHash(_arg.uint32[2]));
                    HashCombine(hash, GetHash(_arg.uint32[3]));
                } else {
                    HashCombine(hash, GetHash(_arg.depth));
                    HashCombine(hash, GetHash(_arg.stencil));
                }
            },
            _value.value
        );
        return hash;
    }
};

#endif // !RHI_RESOURCE_INITIALIZER_H
