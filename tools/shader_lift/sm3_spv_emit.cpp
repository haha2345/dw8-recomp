/*
 * tools/shader_lift/sm3_spv_emit.cpp
 *
 * Direct3D 9 SM2.0 / SM3.0 -> Vulkan 1.4 SPIR-V 1.5 binary emitter and built-in
 * helper SPIR-V generator for Adreno 840 (driver 0x8034A01F).
 */
#include "sm3_spv_emit.h"
#include "sm3_ir.h"
#include "re-spirv.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace {

using namespace dw8::sm3;

static constexpr uint32_t SPV_MAGIC       = 0x07230203u;
static constexpr uint32_t SPV_VERSION_1_5 = 0x00010500u;

enum SpvOp : uint32_t {
    SpvOpExtInstImport              = 11,
    SpvOpExtInst                    = 12,
    SpvOpMemoryModel                = 14,
    SpvOpEntryPoint                 = 15,
    SpvOpExecutionMode              = 16,
    SpvOpCapability                 = 17,
    SpvOpTypeVoid                   = 19,
    SpvOpTypeBool                   = 20,
    SpvOpTypeInt                    = 21,
    SpvOpTypeFloat                  = 22,
    SpvOpTypeVector                 = 23,
    SpvOpTypeImage                  = 25,
    SpvOpTypeSampledImage           = 27,
    SpvOpTypeArray                  = 28,
    SpvOpTypeStruct                 = 30,
    SpvOpTypePointer                = 32,
    SpvOpTypeFunction               = 33,
    SpvOpConstantTrue               = 41,
    SpvOpConstantFalse              = 42,
    SpvOpConstant                   = 43,
    SpvOpConstantComposite          = 44,
    SpvOpSpecConstant               = 50,
    SpvOpFunction                   = 54,
    SpvOpFunctionEnd                = 56,
    SpvOpVariable                   = 59,
    SpvOpLoad                       = 61,
    SpvOpStore                      = 62,
    SpvOpAccessChain                = 65,
    SpvOpDecorate                   = 71,
    SpvOpMemberDecorate             = 72,
    SpvOpVectorShuffle              = 79,
    SpvOpCompositeConstruct         = 80,
    SpvOpCompositeExtract           = 81,
    SpvOpImageSampleImplicitLod     = 87,
    SpvOpImageSampleExplicitLod     = 88,
    SpvOpImageSampleDrefImplicitLod = 89,
    SpvOpImageSampleDrefExplicitLod = 90,
    SpvOpImageRead                  = 98,
    SpvOpImage                      = 100,
    SpvOpImageQuerySizeLod          = 103,
    SpvOpConvertFToS                = 110,
    SpvOpConvertSToF                = 111,
    SpvOpConvertUToF                = 112,
    SpvOpFNegate                    = 127,
    SpvOpIAdd                       = 128,
    SpvOpFAdd                       = 129,
    SpvOpFSub                       = 131,
    SpvOpFMul                       = 133,
    SpvOpFDiv                       = 136,
    SpvOpVectorTimesScalar          = 142,
    SpvOpDot                        = 148,
    SpvOpAny                        = 154,
    SpvOpLogicalOr                  = 166,
    SpvOpLogicalAnd                 = 167,
    SpvOpLogicalNot                 = 168,
    SpvOpSelect                     = 169,
    SpvOpIEqual                     = 170,
    SpvOpINotEqual                  = 171,
    SpvOpSLessThan                  = 177,
    SpvOpFOrdEqual                  = 180,
    SpvOpFOrdNotEqual               = 182,
    SpvOpFOrdLessThan               = 184,
    SpvOpFOrdGreaterThan            = 186,
    SpvOpFOrdLessThanEqual          = 188,
    SpvOpFOrdGreaterThanEqual       = 190,
    SpvOpShiftRightLogical          = 194,
    SpvOpShiftLeftLogical           = 196,
    SpvOpBitwiseAnd                 = 199,
    SpvOpDPdx                       = 207,
    SpvOpDPdy                       = 208,
    SpvOpPhi                        = 245,
    SpvOpLoopMerge                  = 246,
    SpvOpSelectionMerge             = 247,
    SpvOpLabel                      = 248,
    SpvOpBranch                     = 249,
    SpvOpBranchConditional          = 250,
    SpvOpKill                       = 252,
    SpvOpReturn                     = 253
};

enum SpvStorage : uint32_t {
    SC_UniformConstant = 0,
    SC_Input           = 1,
    SC_Uniform         = 2,
    SC_Output          = 3,
    SC_Function        = 7,
    SC_PushConstant    = 9
};

enum SpvDecoration : uint32_t {
    DecRelaxedPrecision     = 0,
    DecSpecId               = 1,
    DecBlock                = 2,
    DecArrayStride          = 6,
    DecBuiltIn              = 11,
    DecCentroid             = 16,
    DecInvariant            = 18,
    DecLocation             = 30,
    DecBinding              = 33,
    DecDescriptorSet        = 34,
    DecOffset               = 35,
    DecNoContraction        = 42,
    DecInputAttachmentIndex = 43
};

enum SpvBuiltIn : uint32_t {
    BuiltInPosition     = 0,
    BuiltInPointSize    = 1,
    BuiltInClipDistance = 3,
    BuiltInFragCoord    = 15,
    BuiltInPointCoord   = 16,
    BuiltInFrontFacing  = 17,
    BuiltInFragDepth    = 22,
    BuiltInVertexIndex  = 42
};

enum SpvExecModel : uint32_t {
    EM_Vertex   = 0,
    EM_Fragment = 4
};

enum SpvExecMode : uint32_t {
    ExecModeOriginUpperLeft = 7,
    ExecModeDepthReplacing  = 12
};

enum SpvDim : uint32_t {
    Dim2D          = 1,
    Dim3D          = 2,
    DimCube        = 3,
    DimSubpassData = 6
};

enum SpvImgOp : uint32_t {
    ImgOpBias = 0x1,
    ImgOpLod  = 0x2,
    ImgOpGrad = 0x4
};

enum Glsl450 : uint32_t {
    GLSL_RoundEven   = 2,
    GLSL_FAbs        = 4,
    GLSL_FSign       = 6,
    GLSL_Floor       = 8,
    GLSL_Fract       = 10,
    GLSL_Sin         = 13,
    GLSL_Cos         = 14,
    GLSL_Pow         = 26,
    GLSL_Exp2        = 29,
    GLSL_Log2        = 30,
    GLSL_Sqrt        = 31,
    GLSL_InverseSqrt = 32,
    GLSL_FMin        = 37,
    GLSL_FMax        = 40,
    GLSL_FClamp      = 43,
    GLSL_UClamp      = 44,
    GLSL_SClamp      = 45,
    GLSL_FMix        = 46,
    GLSL_Fma         = 50,
    GLSL_Cross       = 68,
    GLSL_NMin        = 79,
    GLSL_NMax        = 80,
    GLSL_NClamp      = 81
};

static inline void append_str(std::vector<uint32_t> &out, const char *s) {
    size_t len = std::strlen(s) + 1u;
    size_t words = (len + 3u) / 4u;
    size_t base = out.size();
    out.resize(base + words, 0u);
    std::memcpy(out.data() + base, s, len);
}

static inline void emit_inst(std::vector<uint32_t> &sec, uint32_t op, std::initializer_list<uint32_t> ops) {
    uint32_t wc = static_cast<uint32_t>(1u + ops.size());
    sec.push_back((wc << 16) | op);
    for (uint32_t w : ops) sec.push_back(w);
}

static inline void emit_inst_vec(std::vector<uint32_t> &sec, uint32_t op, const std::vector<uint32_t> &ops) {
    uint32_t wc = static_cast<uint32_t>(1u + ops.size());
    sec.push_back((wc << 16) | op);
    sec.insert(sec.end(), ops.begin(), ops.end());
}

static inline uint32_t f32_bits(float f) {
    uint32_t u = 0u;
    std::memcpy(&u, &f, 4u);
    return u;
}

class SpvModule {
public:
    uint32_t next_id_ = 1u;
    uint32_t id_glsl_ = 0u;
    uint32_t id_main_ = 0u;

    std::vector<uint32_t> sec_caps_;
    std::vector<uint32_t> sec_ext_;
    std::vector<uint32_t> sec_entry_;
    std::vector<uint32_t> sec_mode_;
    std::vector<uint32_t> sec_annot_;
    std::vector<uint32_t> sec_types_;
    std::vector<uint32_t> sec_vars_;
    std::vector<uint32_t> sec_body_;

    std::vector<uint32_t> interface_vars_;
    bool block_terminated_  = false;
    bool emit_relaxed_      = true;
    bool vs_no_contraction_ = false;

    uint32_t t_void_ = 0, t_bool_ = 0, t_i32_ = 0, t_u32_ = 0, t_f32_ = 0;
    uint32_t t_v2f32_ = 0, t_v3f32_ = 0, t_v4f32_ = 0;
    uint32_t t_v2b_ = 0, t_v3b_ = 0, t_v4b_ = 0;
    uint32_t t_v2i32_ = 0, t_v4i32_ = 0, t_fn_void_ = 0;
    uint32_t t_img_subpass_ = 0;
    bool     cap_input_att_ = false;
    bool     cap_img_query_ = false;
    std::unordered_map<uint64_t, uint32_t> ptr_types_;
    std::unordered_map<uint64_t, uint32_t> arr_types_;
    std::unordered_map<uint32_t, uint32_t> img_types_;
    std::unordered_map<uint32_t, uint32_t> depth_img_types_;
    std::unordered_map<uint32_t, uint32_t> samp_img_types_;
    std::unordered_map<uint32_t, uint32_t> samp_depth_img_types_;

    std::unordered_map<uint32_t, uint32_t> c_f32_;
    std::unordered_map<uint32_t, uint32_t> c_u32_;
    std::unordered_map<uint32_t, uint32_t> c_i32_;
    std::unordered_map<uint32_t, uint32_t> spec_u32_;
    uint32_t c_true_ = 0, c_false_ = 0;
    std::unordered_map<uint64_t, uint32_t> c_vec_const_;
    struct V4Key {
        uint32_t a, b, c, d;
        bool operator==(const V4Key &o) const { return a == o.a && b == o.b && c == o.c && d == o.d; }
    };
    struct V4Hash {
        size_t operator()(const V4Key &k) const {
            size_t h = k.a;
            h = h * 1315423911u ^ k.b;
            h = h * 1315423911u ^ k.c;
            h = h * 1315423911u ^ k.d;
            return h;
        }
    };
    std::unordered_map<V4Key, uint32_t, V4Hash> c_v4f32_;
    std::unordered_map<V4Key, uint32_t, V4Hash> c_v4i32_;

    uint32_t pc_var_    = 0u;
    uint32_t pc_struct_ = 0u;

    explicit SpvModule(bool emit_relaxed, bool vs_no_contraction = false)
        : emit_relaxed_(emit_relaxed),
          vs_no_contraction_(vs_no_contraction) {
        emit_inst(sec_caps_, SpvOpCapability, {1u}); /* Shader */
        id_glsl_ = alloc_id();
        std::vector<uint32_t> ext{id_glsl_};
        append_str(ext, "GLSL.std.450");
        emit_inst_vec(sec_ext_, SpvOpExtInstImport, ext);
        init_core_types();
        id_main_ = alloc_id();
    }

    uint32_t alloc_id() { return next_id_++; }

    void init_core_types() {
        t_void_    = alloc_id(); emit_inst(sec_types_, SpvOpTypeVoid, {t_void_});
        t_bool_    = alloc_id(); emit_inst(sec_types_, SpvOpTypeBool, {t_bool_});
        t_i32_     = alloc_id(); emit_inst(sec_types_, SpvOpTypeInt, {t_i32_, 32u, 1u});
        t_u32_     = alloc_id(); emit_inst(sec_types_, SpvOpTypeInt, {t_u32_, 32u, 0u});
        t_f32_     = alloc_id(); emit_inst(sec_types_, SpvOpTypeFloat, {t_f32_, 32u}); /* Strictly 32-bit! */
        t_v2f32_   = alloc_id(); emit_inst(sec_types_, SpvOpTypeVector, {t_v2f32_, t_f32_, 2u});
        t_v3f32_   = alloc_id(); emit_inst(sec_types_, SpvOpTypeVector, {t_v3f32_, t_f32_, 3u});
        t_v4f32_   = alloc_id(); emit_inst(sec_types_, SpvOpTypeVector, {t_v4f32_, t_f32_, 4u});
        t_v2b_     = alloc_id(); emit_inst(sec_types_, SpvOpTypeVector, {t_v2b_, t_bool_, 2u});
        t_v3b_     = alloc_id(); emit_inst(sec_types_, SpvOpTypeVector, {t_v3b_, t_bool_, 3u});
        t_v4b_     = alloc_id(); emit_inst(sec_types_, SpvOpTypeVector, {t_v4b_, t_bool_, 4u});
        t_v2i32_   = alloc_id(); emit_inst(sec_types_, SpvOpTypeVector, {t_v2i32_, t_i32_, 2u});
        t_v4i32_   = alloc_id(); emit_inst(sec_types_, SpvOpTypeVector, {t_v4i32_, t_i32_, 4u});
        t_fn_void_ = alloc_id(); emit_inst(sec_types_, SpvOpTypeFunction, {t_fn_void_, t_void_});
    }

    uint32_t ptr_type(uint32_t sc, uint32_t elem_type) {
        uint64_t key = (static_cast<uint64_t>(sc) << 32) | elem_type;
        auto it = ptr_types_.find(key);
        if (it != ptr_types_.end()) return it->second;
        uint32_t id = alloc_id();
        emit_inst(sec_types_, SpvOpTypePointer, {id, sc, elem_type});
        ptr_types_[key] = id;
        return id;
    }

    uint32_t arr_type(uint32_t elem_type, uint32_t len, uint32_t stride = 0u) {
        uint64_t key = (static_cast<uint64_t>(elem_type) << 32) | len;
        key ^= static_cast<uint64_t>(stride) * 0x9e3779b9u;
        auto it = arr_types_.find(key);
        if (it != arr_types_.end()) return it->second;
        uint32_t len_id = const_u32(len);
        uint32_t id = alloc_id();
        emit_inst(sec_types_, SpvOpTypeArray, {id, elem_type, len_id});
        if (stride > 0u) emit_inst(sec_annot_, SpvOpDecorate, {id, DecArrayStride, stride});
        arr_types_[key] = id;
        return id;
    }

    uint32_t sampled_img_type(uint32_t dim) {
        auto it = samp_img_types_.find(dim);
        if (it != samp_img_types_.end()) return it->second;
        uint32_t img = alloc_id();
        emit_inst(sec_types_, SpvOpTypeImage, {img, t_f32_, dim, 0u, 0u, 0u, 1u, 0u});
        img_types_[dim] = img;
        uint32_t si = alloc_id();
        emit_inst(sec_types_, SpvOpTypeSampledImage, {si, img});
        samp_img_types_[dim] = si;
        return si;
    }

    uint32_t sampled_depth_img_type(uint32_t dim) {
        auto it = samp_depth_img_types_.find(dim);
        if (it != samp_depth_img_types_.end()) return it->second;
        uint32_t img = alloc_id();
        emit_inst(sec_types_, SpvOpTypeImage, {img, t_f32_, dim, 1u, 0u, 0u, 1u, 0u});
        depth_img_types_[dim] = img;
        uint32_t si = alloc_id();
        emit_inst(sec_types_, SpvOpTypeSampledImage, {si, img});
        samp_depth_img_types_[dim] = si;
        return si;
    }

    uint32_t query_tex_inv_size_2d(uint32_t si, bool is_depth) {
        if (!cap_img_query_) {
            emit_inst(sec_caps_, SpvOpCapability, {50u}); /* ImageQuery */
            cap_img_query_ = true;
        }
        uint32_t img_ty = is_depth ? depth_img_types_[Dim2D] : img_types_[Dim2D];
        uint32_t raw_img = alloc_id();
        emit_inst(sec_body_, SpvOpImage, {img_ty, raw_img, si});
        uint32_t sz_i = alloc_id();
        emit_inst(sec_body_, SpvOpImageQuerySizeLod, {t_v2i32_, sz_i, raw_img, const_i32(0)});
        uint32_t sz_f = unop(SpvOpConvertSToF, t_v2f32_, sz_i);
        uint32_t safe_sz = ext(GLSL_NMax, t_v2f32_, {sz_f, const_v2f32(1.0f, 1.0f)});
        return binop(SpvOpFDiv, t_v2f32_, const_v2f32(1.0f, 1.0f), safe_sz);
    }

    uint32_t vec_f32_type(uint32_t n) const {
        if (n == 1u) return t_f32_;
        if (n == 2u) return t_v2f32_;
        if (n == 3u) return t_v3f32_;
        return t_v4f32_;
    }

    uint32_t const_bool(bool v) {
        if (v) {
            if (!c_true_) { c_true_ = alloc_id(); emit_inst(sec_types_, SpvOpConstantTrue, {t_bool_, c_true_}); }
            return c_true_;
        }
        if (!c_false_) { c_false_ = alloc_id(); emit_inst(sec_types_, SpvOpConstantFalse, {t_bool_, c_false_}); }
        return c_false_;
    }

    uint32_t const_u32(uint32_t v) {
        auto it = c_u32_.find(v);
        if (it != c_u32_.end()) return it->second;
        uint32_t id = alloc_id();
        emit_inst(sec_types_, SpvOpConstant, {t_u32_, id, v});
        c_u32_[v] = id;
        return id;
    }

    uint32_t const_i32(int32_t v) {
        uint32_t bits = static_cast<uint32_t>(v);
        auto it = c_i32_.find(bits);
        if (it != c_i32_.end()) return it->second;
        uint32_t id = alloc_id();
        emit_inst(sec_types_, SpvOpConstant, {t_i32_, id, bits});
        c_i32_[bits] = id;
        return id;
    }

    uint32_t const_f32_bits(uint32_t bits) {
        auto it = c_f32_.find(bits);
        if (it != c_f32_.end()) return it->second;
        uint32_t id = alloc_id();
        emit_inst(sec_types_, SpvOpConstant, {t_f32_, id, bits});
        c_f32_[bits] = id;
        return id;
    }

    uint32_t const_f32(float f) { return const_f32_bits(f32_bits(f)); }

    uint32_t const_v4f32_bits(uint32_t b0, uint32_t b1, uint32_t b2, uint32_t b3) {
        V4Key k{b0, b1, b2, b3};
        auto it = c_v4f32_.find(k);
        if (it != c_v4f32_.end()) return it->second;
        uint32_t i0 = const_f32_bits(b0);
        uint32_t i1 = const_f32_bits(b1);
        uint32_t i2 = const_f32_bits(b2);
        uint32_t i3 = const_f32_bits(b3);
        uint32_t id = alloc_id();
        emit_inst(sec_types_, SpvOpConstantComposite, {t_v4f32_, id, i0, i1, i2, i3});
        c_v4f32_[k] = id;
        return id;
    }

    uint32_t const_v4f32(float x, float y, float z, float w) {
        return const_v4f32_bits(f32_bits(x), f32_bits(y), f32_bits(z), f32_bits(w));
    }

    uint32_t const_v4f32_splat(float x) {
        uint32_t b = f32_bits(x);
        return const_v4f32_bits(b, b, b, b);
    }

    uint32_t const_v2f32(float x, float y) {
        uint32_t bx = f32_bits(x), by = f32_bits(y);
        uint64_t k = (static_cast<uint64_t>(bx) << 32) | by;
        auto it = c_vec_const_.find(k ^ 0x3C3CC3C3u);
        if (it != c_vec_const_.end()) return it->second;
        uint32_t i0 = const_f32_bits(bx), i1 = const_f32_bits(by);
        uint32_t id = alloc_id();
        emit_inst(sec_types_, SpvOpConstantComposite, {t_v2f32_, id, i0, i1});
        c_vec_const_[k ^ 0x3C3CC3C3u] = id;
        return id;
    }

    uint32_t const_v3f32_splat(float x) {
        uint32_t b = f32_bits(x);
        uint64_t k = (static_cast<uint64_t>(b) << 32) | (b ^ 0x5A5AA5A5u);
        auto it = c_vec_const_.find(k);
        if (it != c_vec_const_.end()) return it->second;
        uint32_t i0 = const_f32_bits(b);
        uint32_t id = alloc_id();
        emit_inst(sec_types_, SpvOpConstantComposite, {t_v3f32_, id, i0, i0, i0});
        c_vec_const_[k] = id;
        return id;
    }

    uint32_t make_v2_bool(uint32_t x, uint32_t y) {
        uint32_t id = alloc_id();
        emit_inst(sec_body_, SpvOpCompositeConstruct, {t_v2b_, id, x, y});
        return id;
    }

    uint32_t make_v3_bool(uint32_t x, uint32_t y, uint32_t z) {
        uint32_t id = alloc_id();
        emit_inst(sec_body_, SpvOpCompositeConstruct, {t_v3b_, id, x, y, z});
        return id;
    }

    uint32_t make_v4_bool(uint32_t x, uint32_t y, uint32_t z, uint32_t w) {
        uint32_t id = alloc_id();
        emit_inst(sec_body_, SpvOpCompositeConstruct, {t_v4b_, id, x, y, z, w});
        return id;
    }

    uint32_t const_v2i32(int32_t x, int32_t y) {
        uint64_t k = (static_cast<uint64_t>(static_cast<uint32_t>(x)) << 32) | static_cast<uint32_t>(y);
        auto it = c_vec_const_.find(k ^ 0xA5A55A5Au);
        if (it != c_vec_const_.end()) return it->second;
        uint32_t i0 = const_i32(x), i1 = const_i32(y);
        uint32_t id = alloc_id();
        emit_inst(sec_types_, SpvOpConstantComposite, {t_v2i32_, id, i0, i1});
        c_vec_const_[k ^ 0xA5A55A5Au] = id;
        return id;
    }

    uint32_t const_v4i32(int32_t x, int32_t y, int32_t z, int32_t w) {
        V4Key k{static_cast<uint32_t>(x), static_cast<uint32_t>(y),
                static_cast<uint32_t>(z), static_cast<uint32_t>(w)};
        auto it = c_v4i32_.find(k);
        if (it != c_v4i32_.end()) return it->second;
        uint32_t i0 = const_i32(x), i1 = const_i32(y), i2 = const_i32(z), i3 = const_i32(w);
        uint32_t id = alloc_id();
        emit_inst(sec_types_, SpvOpConstantComposite, {t_v4i32_, id, i0, i1, i2, i3});
        c_v4i32_[k] = id;
        return id;
    }

    void decorate(uint32_t id, uint32_t dec) {
        emit_inst(sec_annot_, SpvOpDecorate, {id, dec});
    }
    void decorate(uint32_t id, uint32_t dec, uint32_t arg) {
        emit_inst(sec_annot_, SpvOpDecorate, {id, dec, arg});
    }
    void member_decorate(uint32_t st, uint32_t mem, uint32_t dec, uint32_t arg) {
        emit_inst(sec_annot_, SpvOpMemberDecorate, {st, mem, dec, arg});
    }
    void relaxed(uint32_t id, bool want_fp16) {
        if (emit_relaxed_ && want_fp16) decorate(id, DecRelaxedPrecision);
    }

    uint32_t spec_const_u32(uint32_t spec_id, uint32_t default_val) {
        auto it = spec_u32_.find(spec_id);
        if (it != spec_u32_.end()) return it->second;
        uint32_t id = alloc_id();
        emit_inst(sec_types_, SpvOpSpecConstant, {t_u32_, id, default_val});
        decorate(id, DecSpecId, spec_id);
        spec_u32_[spec_id] = id;
        return id;
    }

    uint32_t add_global_var(uint32_t sc, uint32_t elem_type) {
        uint32_t id = alloc_id();
        emit_inst(sec_types_, SpvOpVariable, {ptr_type(sc, elem_type), id, sc});
        interface_vars_.push_back(id);
        return id;
    }

    uint32_t add_func_var(uint32_t elem_type, uint32_t init_const_id = 0u, bool want_fp16 = false) {
        uint32_t id = alloc_id();
        if (init_const_id != 0u) {
            emit_inst(sec_vars_, SpvOpVariable, {ptr_type(SC_Function, elem_type), id, SC_Function, init_const_id});
        } else {
            emit_inst(sec_vars_, SpvOpVariable, {ptr_type(SC_Function, elem_type), id, SC_Function});
        }
        relaxed(id, want_fp16);
        return id;
    }

    void ensure_push_constants() {
        if (pc_var_) return;
        pc_struct_ = alloc_id();
        emit_inst(sec_types_, SpvOpTypeStruct, {
            pc_struct_,
            t_v2f32_, /* 0: vs_inv_vp */
            t_u32_,   /* 1: vs_bool_mask */
            t_u32_,   /* 2: vs_dec3n_attr_mask */
            t_v2f32_, /* 3: vs_jitter_ndc */
            t_f32_,   /* 4: ps_alpha_ref */
            t_u32_,   /* 5: ps_bool_mask */
            t_u32_,   /* 6: ps_sampler_dref_mask */
            t_u32_,   /* 7: ps_sampler_proj_mask */
            t_v2f32_, /* 8: ps_vpos_scale */
            t_u32_,   /* 9: vs_clip_plane_mask */
            t_f32_,   /* 10: vs_point_size */
            t_f32_    /* 11: vs_point_max */
        });
        decorate(pc_struct_, DecBlock);
        static const uint32_t kOffs[12] = {0, 8, 12, 16, 24, 28, 32, 36, 40, 48, 52, 56};
        for (uint32_t m = 0; m < 12u; ++m) member_decorate(pc_struct_, m, DecOffset, kOffs[m]);
        pc_var_ = add_global_var(SC_PushConstant, pc_struct_);
    }

    uint32_t load_pc(uint32_t member_idx, uint32_t res_type) {
        ensure_push_constants();
        uint32_t p = alloc_id();
        emit_inst(sec_body_, SpvOpAccessChain, {ptr_type(SC_PushConstant, res_type), p, pc_var_, const_i32(static_cast<int32_t>(member_idx))});
        uint32_t v = alloc_id();
        emit_inst(sec_body_, SpvOpLoad, {res_type, v, p});
        return v;
    }

    uint32_t add_ubo(uint32_t set, uint32_t binding, uint32_t vec4_count) {
        (void)vec4_count;
        uint32_t arr_f  = arr_type(t_v4f32_, 256u, 16u);
        uint32_t arr_i  = arr_type(t_v4i32_, 16u, 16u);
        uint32_t arr_cp = arr_type(t_v4f32_, 6u, 16u);
        uint32_t st     = alloc_id();
        emit_inst(sec_types_, SpvOpTypeStruct, {st, arr_f, arr_i, arr_cp});
        decorate(st, DecBlock);
        member_decorate(st, 0u, DecOffset, 0u);
        member_decorate(st, 1u, DecOffset, 4096u);
        member_decorate(st, 2u, DecOffset, 4352u);
        uint32_t var = add_global_var(SC_Uniform, st);
        decorate(var, DecDescriptorSet, set);
        decorate(var, DecBinding, binding);
        return var;
    }

    uint32_t add_sampler(uint32_t set, uint32_t binding, uint32_t dim, bool is_depth_cmp = false) {
        uint32_t var = add_global_var(SC_UniformConstant,
                                      is_depth_cmp ? sampled_depth_img_type(dim) : sampled_img_type(dim));
        decorate(var, DecDescriptorSet, set);
        decorate(var, DecBinding, binding);
        return var;
    }

    uint32_t subpass_img_type() {
        if (!cap_input_att_) {
            emit_inst(sec_caps_, SpvOpCapability, {40u}); /* InputAttachment */
            cap_input_att_ = true;
        }
        if (!t_img_subpass_) {
            t_img_subpass_ = alloc_id();
            emit_inst(sec_types_, SpvOpTypeImage, {t_img_subpass_, t_f32_, DimSubpassData, 0u, 0u, 0u, 2u, 0u});
        }
        return t_img_subpass_;
    }

    uint32_t add_input_attachment(uint32_t set, uint32_t binding, bool has_ia_idx, uint32_t ia_idx) {
        uint32_t var = add_global_var(SC_UniformConstant, subpass_img_type());
        decorate(var, DecDescriptorSet, set);
        decorate(var, DecBinding, binding);
        if (has_ia_idx) {
            decorate(var, DecInputAttachmentIndex, ia_idx);
        }
        return var;
    }

    uint32_t load_var(uint32_t ty, uint32_t var, bool fp16 = false) {
        uint32_t id = alloc_id();
        emit_inst(sec_body_, SpvOpLoad, {ty, id, var});
        relaxed(id, fp16);
        return id;
    }

    void store_var(uint32_t var, uint32_t val) {
        emit_inst(sec_body_, SpvOpStore, {var, val});
    }

    uint32_t extract(uint32_t ty, uint32_t vec, uint32_t comp, bool fp16 = false) {
        uint32_t id = alloc_id();
        emit_inst(sec_body_, SpvOpCompositeExtract, {ty, id, vec, comp});
        relaxed(id, fp16);
        return id;
    }

    uint32_t splat_v4(uint32_t scalar, bool fp16 = false) {
        uint32_t id = alloc_id();
        emit_inst(sec_body_, SpvOpCompositeConstruct, {t_v4f32_, id, scalar, scalar, scalar, scalar});
        relaxed(id, fp16);
        return id;
    }

    uint32_t make_v4(uint32_t x, uint32_t y, uint32_t z, uint32_t w, bool fp16 = false) {
        uint32_t id = alloc_id();
        emit_inst(sec_body_, SpvOpCompositeConstruct, {t_v4f32_, id, x, y, z, w});
        relaxed(id, fp16);
        return id;
    }

    uint32_t make_v2(uint32_t x, uint32_t y, bool fp16 = false) {
        uint32_t id = alloc_id();
        emit_inst(sec_body_, SpvOpCompositeConstruct, {t_v2f32_, id, x, y});
        relaxed(id, fp16);
        return id;
    }

    uint32_t make_v3(uint32_t x, uint32_t y, uint32_t z, bool fp16 = false) {
        uint32_t id = alloc_id();
        emit_inst(sec_body_, SpvOpCompositeConstruct, {t_v3f32_, id, x, y, z});
        relaxed(id, fp16);
        return id;
    }

    uint32_t shuffle(uint32_t res_ty, uint32_t v0, uint32_t v1, std::initializer_list<uint32_t> comps, bool fp16 = false) {
        std::vector<uint32_t> ops{res_ty, alloc_id(), v0, v1};
        uint32_t id = ops[1];
        for (uint32_t c : comps) ops.push_back(c);
        emit_inst_vec(sec_body_, SpvOpVectorShuffle, ops);
        relaxed(id, fp16);
        return id;
    }

    static bool is_fp_arith_op(uint32_t op) {
        return op == SpvOpFNegate || op == SpvOpFAdd || op == SpvOpFSub ||
               op == SpvOpFMul || op == SpvOpFDiv || op == SpvOpVectorTimesScalar ||
               op == SpvOpDot;
    }

    uint32_t binop(uint32_t op, uint32_t ty, uint32_t a, uint32_t b, bool fp16 = false) {
        uint32_t id = alloc_id();
        emit_inst(sec_body_, op, {ty, id, a, b});
        if (vs_no_contraction_ && is_fp_arith_op(op)) decorate(id, DecNoContraction);
        relaxed(id, fp16);
        return id;
    }

    uint32_t unop(uint32_t op, uint32_t ty, uint32_t a, bool fp16 = false) {
        uint32_t id = alloc_id();
        emit_inst(sec_body_, op, {ty, id, a});
        if (vs_no_contraction_ && is_fp_arith_op(op)) decorate(id, DecNoContraction);
        relaxed(id, fp16);
        return id;
    }

    uint32_t dot_fp(uint32_t a, uint32_t b, uint32_t lanes, bool fp16 = false) {
        if (!vs_no_contraction_) {
            return binop(SpvOpDot, t_f32_, a, b, fp16);
        }
        uint32_t sum = binop(SpvOpFMul, t_f32_, extract(t_f32_, a, 0u), extract(t_f32_, b, 0u));
        for (uint32_t c = 1u; c < lanes; ++c) {
            uint32_t prod = binop(SpvOpFMul, t_f32_, extract(t_f32_, a, c), extract(t_f32_, b, c));
            sum = binop(SpvOpFAdd, t_f32_, sum, prod);
        }
        return sum;
    }

    uint32_t ext(uint32_t glsl_op, uint32_t ty, std::initializer_list<uint32_t> args, bool fp16 = false) {
        std::vector<uint32_t> ops{ty, alloc_id(), id_glsl_, glsl_op};
        uint32_t id = ops[1];
        for (uint32_t a : args) ops.push_back(a);
        emit_inst_vec(sec_body_, SpvOpExtInst, ops);
        relaxed(id, fp16);
        return id;
    }

    uint32_t select_val(uint32_t ty, uint32_t cond, uint32_t t_val, uint32_t f_val, bool fp16 = false) {
        uint32_t id = alloc_id();
        emit_inst(sec_body_, SpvOpSelect, {ty, id, cond, t_val, f_val});
        relaxed(id, fp16);
        return id;
    }

    void emit_label(uint32_t lbl) {
        emit_inst(sec_body_, SpvOpLabel, {lbl});
        block_terminated_ = false;
    }

    void emit_branch(uint32_t target) {
        if (!block_terminated_) {
            emit_inst(sec_body_, SpvOpBranch, {target});
            block_terminated_ = true;
        }
    }

    void emit_cond_branch(uint32_t cond, uint32_t t_lbl, uint32_t f_lbl) {
        if (!block_terminated_) {
            emit_inst(sec_body_, SpvOpBranchConditional, {cond, t_lbl, f_lbl});
            block_terminated_ = true;
        }
    }

    void emit_kill_if(uint32_t cond) {
        if (block_terminated_) return;
        uint32_t kill_lbl = alloc_id();
        uint32_t cont_lbl = alloc_id();
        emit_inst(sec_body_, SpvOpSelectionMerge, {cont_lbl, 0u});
        emit_cond_branch(cond, kill_lbl, cont_lbl);
        emit_label(kill_lbl);
        emit_inst(sec_body_, SpvOpKill, {});
        block_terminated_ = true;
        emit_label(cont_lbl);
    }

    void finalize(SpvExecModel model, std::vector<uint32_t> &out) {
        std::vector<uint32_t> ep{static_cast<uint32_t>(model), id_main_};
        append_str(ep, "main");
        for (uint32_t v : interface_vars_) ep.push_back(v);
        emit_inst_vec(sec_entry_, SpvOpEntryPoint, ep);

        if (model == EM_Fragment) {
            emit_inst(sec_mode_, SpvOpExecutionMode, {id_main_, ExecModeOriginUpperLeft});
        }

        uint32_t entry_lbl = alloc_id();
        out.clear();
        out.push_back(SPV_MAGIC);
        out.push_back(SPV_VERSION_1_5);
        out.push_back(0u);
        uint32_t bound_idx = static_cast<uint32_t>(out.size());
        out.push_back(0u);
        out.push_back(0u);

        out.insert(out.end(), sec_caps_.begin(), sec_caps_.end());
        out.insert(out.end(), sec_ext_.begin(), sec_ext_.end());
        emit_inst(out, SpvOpMemoryModel, {0u /* Logical */, 1u /* GLSL450 */});
        out.insert(out.end(), sec_entry_.begin(), sec_entry_.end());
        out.insert(out.end(), sec_mode_.begin(), sec_mode_.end());
        out.insert(out.end(), sec_annot_.begin(), sec_annot_.end());
        out.insert(out.end(), sec_types_.begin(), sec_types_.end());

        emit_inst(out, SpvOpFunction, {t_void_, id_main_, 0u, t_fn_void_});
        emit_inst(out, SpvOpLabel, {entry_lbl});
        out.insert(out.end(), sec_vars_.begin(), sec_vars_.end());
        out.insert(out.end(), sec_body_.begin(), sec_body_.end());
        if (!block_terminated_) {
            emit_inst(out, SpvOpReturn, {});
        }
        emit_inst(out, SpvOpFunctionEnd, {});

        out[bound_idx] = next_id_;
    }
};

/* Strict FP32 IEC 61966-2-1 linear->sRGB encoder gated on OpSpecConstant
 * DW8_VK_SPEC_ID_PS_SRGB_WRITE (SpecId=2), folded in microseconds via re-spirv. */
static uint32_t emit_linear_to_srgb_v3(SpvModule &m, uint32_t rgb3) {
    uint32_t z3     = m.const_v3f32_splat(0.0f);
    uint32_t o3     = m.const_v3f32_splat(1.0f);
    uint32_t c      = m.ext(GLSL_NClamp, m.t_v3f32_, {rgb3, z3, o3});
    uint32_t lo     = m.binop(SpvOpVectorTimesScalar, m.t_v3f32_, c, m.const_f32(12.92f));
    uint32_t safe_c = m.ext(GLSL_NMax, m.t_v3f32_, {c, m.const_v3f32_splat(1e-6f)});
    uint32_t pw     = m.ext(GLSL_Pow, m.t_v3f32_, {safe_c, m.const_v3f32_splat(1.0f / 2.4f)});
    uint32_t hi     = m.binop(SpvOpFSub, m.t_v3f32_,
                              m.binop(SpvOpVectorTimesScalar, m.t_v3f32_, pw, m.const_f32(1.055f)),
                              m.const_v3f32_splat(0.055f));
    uint32_t is_lo  = m.binop(SpvOpFOrdLessThanEqual, m.t_v3b_, c, m.const_v3f32_splat(0.0031308f));
    return m.select_val(m.t_v3f32_, is_lo, lo, hi);
}

static uint32_t emit_maybe_ps_srgb_encode(SpvModule &m, uint32_t rgba4) {
    uint32_t raw_srgb = m.spec_const_u32(DW8_VK_SPEC_ID_PS_SRGB_WRITE, 0u);
    uint32_t do_srgb  = m.binop(SpvOpINotEqual, m.t_bool_, raw_srgb, m.const_u32(0u));

    uint32_t merge_lbl = m.alloc_id();
    uint32_t enc_lbl   = m.alloc_id();
    uint32_t skip_lbl  = m.alloc_id();
    emit_inst(m.sec_body_, SpvOpSelectionMerge, {merge_lbl, 0u});
    m.emit_cond_branch(do_srgb, enc_lbl, skip_lbl);

    m.emit_label(enc_lbl);
    uint32_t rgb  = m.shuffle(m.t_v3f32_, rgba4, rgba4, {0u, 1u, 2u});
    uint32_t enc  = emit_linear_to_srgb_v3(m, rgb);
    uint32_t a    = m.extract(m.t_f32_, rgba4, 3u);
    uint32_t enc4 = m.make_v4(m.extract(m.t_f32_, enc, 0u),
                              m.extract(m.t_f32_, enc, 1u),
                              m.extract(m.t_f32_, enc, 2u), a);
    m.emit_branch(merge_lbl);

    m.emit_label(skip_lbl);
    m.emit_branch(merge_lbl);
    m.emit_label(merge_lbl);

    uint32_t res_id = m.alloc_id();
    emit_inst(m.sec_body_, SpvOpPhi, {m.t_v4f32_, res_id, enc4, enc_lbl, rgba4, skip_lbl});
    return res_id;
}

/* Pure-SSA OpSpecConstant alpha-test epilog (SpecId=0):
 * When SpecId 0 == DW8_VK_ALPHA_DISABLED (0) or DW8_VK_ALPHA_ALWAYS (8), `en` folds to false
 * and re-spirv physically deletes `%test_lbl` and `OpKill`, restoring Adreno 840 Early-Z/LRZ. */
static void emit_spec_alpha_test(SpvModule &m, uint32_t ssa_alpha, uint32_t vec4_alpha_var = 0u) {
    uint32_t raw_af  = m.spec_const_u32(DW8_VK_SPEC_ID_ALPHA_FUNC, DW8_VK_ALPHA_DISABLED);
    uint32_t af      = m.binop(SpvOpBitwiseAnd, m.t_u32_, raw_af, m.const_u32(DW8_VK_ALPHA_FUNC_MASK));
    uint32_t not_dis = m.binop(SpvOpINotEqual, m.t_bool_, af, m.const_u32(DW8_VK_ALPHA_DISABLED));
    uint32_t not_alw = m.binop(SpvOpINotEqual, m.t_bool_, af, m.const_u32(DW8_VK_ALPHA_ALWAYS));
    uint32_t en      = m.binop(SpvOpLogicalAnd, m.t_bool_, not_dis, not_alw);

    uint32_t merge_lbl = m.alloc_id();
    uint32_t test_lbl  = m.alloc_id();
    uint32_t skip_lbl  = m.alloc_id();
    emit_inst(m.sec_body_, SpvOpSelectionMerge, {merge_lbl, 0u});
    m.emit_cond_branch(en, test_lbl, skip_lbl);

    m.emit_label(test_lbl);
    uint32_t a = (vec4_alpha_var != 0u)
                     ? m.extract(m.t_f32_, m.load_var(m.t_v4f32_, vec4_alpha_var), 3u)
                     : ssa_alpha;
    uint32_t ref  = m.load_pc(4u, m.t_f32_);
    uint32_t pass = m.const_bool(true);
    auto sel_case = [&](uint32_t code, uint32_t cond) {
        uint32_t eq = m.binop(SpvOpIEqual, m.t_bool_, af, m.const_u32(code));
        pass = m.select_val(m.t_bool_, eq, cond, pass);
    };
    sel_case(DW8_VK_ALPHA_NEVER,        m.const_bool(false));
    sel_case(DW8_VK_ALPHA_LESS,         m.binop(SpvOpFOrdLessThan, m.t_bool_, a, ref));
    sel_case(DW8_VK_ALPHA_EQUAL,        m.binop(SpvOpFOrdEqual, m.t_bool_, a, ref));
    sel_case(DW8_VK_ALPHA_LESSEQUAL,    m.binop(SpvOpFOrdLessThanEqual, m.t_bool_, a, ref));
    sel_case(DW8_VK_ALPHA_GREATER,      m.binop(SpvOpFOrdGreaterThan, m.t_bool_, a, ref));
    sel_case(DW8_VK_ALPHA_NOTEQUAL,     m.binop(SpvOpFOrdNotEqual, m.t_bool_, a, ref));
    sel_case(DW8_VK_ALPHA_GREATEREQUAL, m.binop(SpvOpFOrdGreaterThanEqual, m.t_bool_, a, ref));
    uint32_t fail = m.unop(SpvOpLogicalNot, m.t_bool_, pass);
    m.emit_kill_if(fail);
    m.emit_branch(merge_lbl);

    m.emit_label(skip_lbl);
    m.emit_branch(merge_lbl);
    m.emit_label(merge_lbl);
}

class Sm3SpvCompiler {
public:
    Sm3SpvCompiler(const ParsedShader &ps, const dw8_vk_spv_options_t &opts)
        : ps_(ps),
          opts_(opts),
          mod_(opts.disable_fp16 == 0, !ps.is_ps) {}

    bool compile(std::vector<uint32_t> &out_words,
                 uint32_t &out_ubo_vec4s,
                 bool &out_emitted_depth,
                 uint32_t &out_total_insns,
                 uint32_t &out_fp16_insns,
                 uint32_t &out_exempt_insns,
                 uint32_t &out_cube_mask,
                 uint32_t &out_vol_mask,
                 uint32_t &out_vs_out_loc_mask,
                 uint32_t &out_ps_in_loc_mask,
                 std::string &err) {
        const bool disable_depth = (opts_.disable_depth_out != 0);
        const bool allow_fp16    = (opts_.disable_fp16 == 0);

        if (ps_.is_ps && allow_fp16) {
            Fp16Options fopts{};
            fopts.ps_allowed_loc_mask   = opts_.ps_allowed_loc_mask;
            fopts.ps_fp32_rt_mask       = opts_.ps_fp32_rt_mask;
            fopts.depth_sampler_mask    = opts_.depth_sampler_mask;
            fopts.r32f_shadow_samp_mask = opts_.r32f_shadow_samp_mask;
            fopts.hw_pcf_mask           = opts_.hw_pcf_mask;
            fopts.local_read_depth_mask = opts_.local_read_depth_mask;
            fopts.disable_fp16          = (opts_.disable_fp16 != 0);
            fopts.strict_fp16_taint     = (opts_.strict_fp16_taint != 0);
            fopts.water_refl_fp32       = (opts_.water_refl_fp32 != 0);
            analyze_fp16(ps_, fopts, fp16_);
        }

        SsaProgram ssa{};
        lower_to_ssa(ps_, fp16_, ssa);
        out_exempt_insns = ssa.exempt_ops;

        bool uses_dyn_int = false;
        for (const auto &insn : ps_.insns) {
            if (insn.op == OP_REP && !insn.ops.empty()) {
                if (ps_.def_ints.find(insn.ops[0].rnum) == ps_.def_ints.end()) {
                    uses_dyn_int = true;
                    break;
                }
            } else if (insn.op == OP_LOOP && insn.ops.size() >= 2u) {
                if (ps_.def_ints.find(insn.ops[1].rnum) == ps_.def_ints.end()) {
                    uses_dyn_int = true;
                    break;
                }
            }
        }

        const uint32_t max_allowed_regs = ps_.is_ps ? DW8_VK_MAX_PS_CONST_REGS : DW8_VK_MAX_VS_CONST_REGS;
        ubo_vec4s_ = (ps_.uses_rel_const || ps_.max_const_reg == 0u)
            ? max_allowed_regs
            : std::min(max_allowed_regs, ps_.max_const_reg);
        out_ubo_vec4s = ubo_vec4s_;
        out_emitted_depth = ps_.is_ps && ps_.writes_depth && !disable_depth;

        const bool need_clip_ubo = (!ps_.is_ps && opts_.enable_clip_distance != 0);
        if (ps_.max_const_reg > 0u || ps_.uses_rel_const || uses_dyn_int || need_clip_ubo) {
            ubo_var_ = mod_.add_ubo(0u, ps_.is_ps ? 1u : 0u, 256u);
        }

        if (!ps_.is_ps) {
            for (uint32_t r = 0; r < 16u; ++r) {
                if (ps_.out_decls[r].declared && ps_.out_decls[r].usage == USAGE_PSIZE && ps_.out_decls[r].uindex == 0u) {
                    vs_uses_psize_ = true;
                }
                if (ps_.in_decls[r].declared && ps_.in_decls[r].usage == USAGE_PSIZE && ps_.in_decls[r].uindex == 0u) {
                    vs_in_psize_idx_ = static_cast<int32_t>(r);
                    vs_uses_psize_ = true;
                }
            }
            for (const auto &insn : ps_.insns) {
                if (insn_has_dst(insn.op) && !insn.ops.empty() &&
                    insn.ops[0].rtype == REG_RASTOUT && insn.ops[0].rnum == 2u) {
                    vs_uses_psize_ = true;
                    vs_writes_sm2_pts_ = true;
                    break;
                }
            }
        }

        bool has_subroutine_cf = false;
        for (const auto &insn : ps_.insns) {
            if (insn.op == OP_CALL || insn.op == OP_CALLNZ || insn.op == OP_LABEL) {
                has_subroutine_cf = true;
                break;
            }
        }

        /* Backward oDepth-only DCE when oDepth is stripped */
        const size_t n_insns = ps_.insns.size();
        insn_live_.assign(n_insns, 1u);
        if (ps_.is_ps && disable_depth && ps_.writes_depth && !has_subroutine_cf) {
            insn_live_.assign(n_insns, 0u);
            std::vector<uint8_t> temp_live(static_cast<size_t>(ps_.max_temp) + 1u, 0u);
            for (size_t idx = n_insns; idx-- > 0;) {
                const auto &in = ps_.insns[idx];
                if (in.op == OP_IF || in.op == OP_IFC || in.op == OP_ELSE || in.op == OP_ENDIF ||
                    in.op == OP_LOOP || in.op == OP_ENDLOOP || in.op == OP_REP || in.op == OP_ENDREP ||
                    in.op == OP_BREAK || in.op == OP_BREAKC || in.op == OP_TEXKILL) {
                    insn_live_[idx] = 1u;
                } else if (insn_has_dst(in.op) && !in.ops.empty() && in.ops[0].rtype == REG_COLOROUT) {
                    insn_live_[idx] = 1u;
                } else if (insn_has_dst(in.op) && !in.ops.empty() && in.ops[0].rtype == REG_DEPTHOUT) {
                    insn_live_[idx] = 0u;
                }
            }
            bool changed = true;
            for (int iter = 0; iter < 64 && changed; ++iter) {
                changed = false;
                for (size_t idx = n_insns; idx-- > 0;) {
                    const auto &in = ps_.insns[idx];
                    if (!insn_live_[idx] && insn_has_dst(in.op) && !in.ops.empty() && in.ops[0].rtype == REG_TEMP) {
                        uint32_t r = in.ops[0].rnum;
                        if (r < temp_live.size() && temp_live[r]) {
                            insn_live_[idx] = 1u;
                            changed = true;
                        }
                    }
                    if (!insn_live_[idx]) continue;
                    size_t sk = insn_has_dst(in.op) ? 1u : 0u;
                    for (size_t k = sk; k < in.ops.size(); ++k) {
                        if (in.ops[k].rtype == REG_TEMP && in.ops[k].rnum < temp_live.size() && !temp_live[in.ops[k].rnum]) {
                            temp_live[in.ops[k].rnum] = 1u;
                            changed = true;
                        }
                    }
                }
            }
        }

        uint32_t eff_samp_mask = 0u;
        for (size_t idx = 0; idx < n_insns; ++idx) {
            if (!insn_live_[idx]) continue;
            const auto &in = ps_.insns[idx];
            if ((in.op == OP_TEXLD || in.op == OP_TEXLDL || in.op == OP_TEXLDD) && in.ops.size() >= 3u) {
                eff_samp_mask |= (1u << (in.ops[2].rnum & 0xFu));
            }
        }
        eff_sampler_mask_ = (ps_.is_ps && disable_depth && ps_.writes_depth) ? eff_samp_mask : ps_.sampler_mask;

        out_cube_mask = 0u;
        out_vol_mask  = 0u;
        const uint32_t lr_mask = ps_.is_ps ? (opts_.local_read_mask & eff_sampler_mask_) : 0u;
        for (uint32_t s = 0; s < 16u; ++s) {
            if (!(eff_sampler_mask_ & (1u << s))) continue;
            if (ps_.samplers[s].stype == SAMP_CUBE) out_cube_mask |= (1u << s);
            if (ps_.samplers[s].stype == SAMP_VOLUME) out_vol_mask |= (1u << s);
            if ((lr_mask >> s) & 1u) {
                subpass_vars_[s] = mod_.add_input_attachment(
                    2u, opts_.local_read_binding[s], true, opts_.local_read_ia_idx[s]);
            } else {
                uint32_t dim = Dim2D;
                if (ps_.samplers[s].stype == SAMP_CUBE) dim = DimCube;
                else if (ps_.samplers[s].stype == SAMP_VOLUME) dim = Dim3D;
                uint32_t bind = ps_.is_ps ? s : (DW8_VK_VS_SAMP_BIND_BASE + s);
                const bool is_hw_pcf = ps_.is_ps && (dim == Dim2D) && (((opts_.hw_pcf_mask >> s) & 1u) != 0u);
                samp_vars_[s] = mod_.add_sampler(1u, bind, dim, is_hw_pcf);
            }
        }

        if (!ps_.is_ps) {
            if (!setup_vs_io(out_vs_out_loc_mask)) { err = "vs io setup failed"; return false; }
            out_ps_in_loc_mask = 0u;
        } else {
            if (!setup_ps_io(out_emitted_depth, out_ps_in_loc_mask)) { err = "ps io setup failed"; return false; }
            out_vs_out_loc_mask = 0u;
        }

        if (!emit_body(err)) return false;

        if (!ps_.is_ps) emit_vs_epilog();
        else emit_ps_epilog(out_emitted_depth);

        out_total_insns = stat_total_;
        out_fp16_insns  = stat_fp16_;
        mod_.finalize(ps_.is_ps ? EM_Fragment : EM_Vertex, out_words);
        return true;
    }

    uint32_t effective_sampler_mask() const { return eff_sampler_mask_; }
    bool     uses_psize() const { return vs_uses_psize_; }

private:
    struct CfEntry {
        bool     is_loop   = false;
        uint32_t merge_lbl = 0;
        uint32_t cont_lbl  = 0;
        uint32_t else_lbl  = 0;
        bool     has_else  = false;
        uint32_t iter_var  = 0;
        uint32_t step_val  = 0;
        bool     is_rep    = false;
    };

    const ParsedShader          &ps_;
    const dw8_vk_spv_options_t &opts_;
    SpvModule                    mod_;
    Fp16Analysis                 fp16_;

    uint32_t ubo_vec4s_        = 1u;
    uint32_t ubo_var_          = 0u;
    uint32_t eff_sampler_mask_ = 0u;
    std::vector<uint8_t>     insn_live_;
    std::array<uint32_t, 16> samp_vars_{};
    std::array<uint32_t, 16> subpass_vars_{};

    std::array<uint32_t, 16> vs_in_vars_{};
    std::array<uint32_t, 16> vs_in_local_{};
    std::array<uint32_t, 16> vs_out_vars_{};
    std::array<uint32_t, 16> vs_out_local_{};
    uint32_t vs_out_pos_ = 0u, vs_out_psize_ = 0u, vs_out_clip_ = 0u;
    uint32_t vs_l_pos_ = 0u, vs_l_fog_ = 0u, vs_l_pts_ = 0u, vs_l_d0_ = 0u, vs_l_d1_ = 0u;
    int32_t  vs_in_psize_idx_   = -1;
    bool     vs_uses_psize_     = false;
    bool     vs_writes_sm2_pts_ = false;
    uint32_t a0_var_ = 0u, aL_var_ = 0u;

    std::array<uint32_t, 16> ps_in_vars_{};
    std::array<uint32_t, 8>  ps_t_vars_{};
    std::array<uint32_t, 4>  ps_out_vars_{};
    std::array<uint32_t, 4>  ps_l_c_{};
    uint32_t ps_fragcoord_var_   = 0u;
    uint32_t ps_frontfacing_var_ = 0u;
    uint32_t ps_pointcoord_var_  = 0u;
    uint32_t ps_out_depth_var_   = 0u;
    uint32_t ps_l_depth_         = 0u;

    std::vector<uint32_t> r_vars_;
    std::vector<uint32_t> hr_vars_;
    std::vector<CfEntry>  cf_stack_;
    uint32_t stat_total_ = 0u;
    uint32_t stat_fp16_  = 0u;

    bool is_ps_reg_allowed(uint32_t rtype, uint32_t rnum) const {
        if (!ps_.is_ps) return true;
        if (ps_.major >= 3u) {
            if (rtype == REG_INPUT && rnum < 16u && ps_.in_decls[rnum].declared) {
                uint32_t loc = 0u;
                if (semantic_to_user_loc(ps_.in_decls[rnum].usage, ps_.in_decls[rnum].uindex, &loc)) {
                    return ((opts_.ps_allowed_loc_mask >> loc) & 1u) != 0u;
                }
            }
            return false;
        }
        if (rtype == REG_INPUT && rnum < 2u) return ((opts_.ps_allowed_loc_mask >> rnum) & 1u) != 0u;
        if (rtype == REG_ADDR_TEX && rnum < 8u) return ((opts_.ps_allowed_loc_mask >> (kLocTexcoordBase + rnum)) & 1u) != 0u;
        return false;
    }

    bool is_ps_input_fp16(uint32_t rnum) const {
        if (opts_.disable_fp16 || fp16_.is_water_cube_ps || fp16_.has_conservative_cf_rel) return false;
        bool is_color_loc = false;
        if (ps_.major >= 3u) {
            if (rnum < 16u && ps_.in_decls[rnum].declared) {
                uint32_t loc = 0u;
                if (semantic_to_user_loc(ps_.in_decls[rnum].usage, ps_.in_decls[rnum].uindex, &loc)) {
                    is_color_loc = (loc <= 1u);
                }
            }
        } else {
            is_color_loc = (rnum < 2u);
        }
        if (!is_color_loc) return false;
        /* Keep COLOR0/1 input strictly FP32 if directly read by any FP32-tainted/high-prec instruction */
        if (fp16_.enabled) {
            for (size_t idx = 0; idx < ps_.insns.size(); ++idx) {
                const auto &in = ps_.insns[idx];
                const bool insn_fp32 = (idx < fp16_.insn_taint_flags.size() && fp16_.insn_taint_flags[idx] != 0u) ||
                                       (idx < fp16_.is_fp32_out.size() && fp16_.is_fp32_out[idx] != 0u &&
                                        !(insn_has_dst(in.op) && !in.ops.empty() && in.ops[0].rtype == REG_COLOROUT));
                if (!insn_fp32) continue;
                const size_t sk = insn_has_dst(in.op) ? 1u : 0u;
                for (size_t k = sk; k < in.ops.size(); ++k) {
                    if (in.ops[k].rtype == REG_INPUT && (in.ops[k].has_rel || in.ops[k].rnum == rnum)) {
                        return false;
                    }
                }
            }
        }
        return true;
    }

    bool setup_vs_io(uint32_t &out_loc_mask) {
        out_loc_mask = 0u;
        const uint32_t z4  = mod_.const_v4f32_splat(0.0f);
        const uint32_t o_f = mod_.const_f32(1.0f);

        for (uint32_t i = 0; i < 16u; ++i) {
            if (!(ps_.input_mask & (1u << i))) continue;
            uint32_t vin = mod_.add_global_var(SC_Input, mod_.t_v4f32_);
            mod_.decorate(vin, DecLocation, i);
            vs_in_vars_[i]  = vin;
            vs_in_local_[i] = mod_.add_func_var(mod_.t_v4f32_);

            uint32_t v = mod_.load_var(mod_.t_v4f32_, vin);
            uint32_t dmask = mod_.load_pc(2u, mod_.t_u32_);
            /* High 16 bits of vs_dec3n_attr_mask: D3DDECLTYPE_UBYTE4 bound as mandatory
             * VK_FORMAT_R8G8B8A8_UNORM (avoids optional *_USCALED D3D12/Dozen corruption) */
            {
                uint32_t ub_sh   = mod_.binop(SpvOpShiftRightLogical, mod_.t_u32_, dmask, mod_.const_u32(16u + i));
                uint32_t ub_bit  = mod_.binop(SpvOpBitwiseAnd, mod_.t_u32_, ub_sh, mod_.const_u32(1u));
                uint32_t ub_cond = mod_.binop(SpvOpINotEqual, mod_.t_bool_, ub_bit, mod_.const_u32(0u));
                uint32_t ub_c4   = mod_.make_v4_bool(ub_cond, ub_cond, ub_cond, ub_cond);
                uint32_t ub_sc   = mod_.binop(SpvOpVectorTimesScalar, mod_.t_v4f32_, v, mod_.const_f32(255.0f));
                uint32_t ub_rnd  = mod_.ext(GLSL_RoundEven, mod_.t_v4f32_, {ub_sc});
                v = mod_.select_val(mod_.t_v4f32_, ub_c4, ub_rnd, v);
            }
            if ((opts_.vs_decl_dec3n_mask >> i) & 1u) {
                v = mod_.make_v4(mod_.extract(mod_.t_f32_, v, 0),
                                 mod_.extract(mod_.t_f32_, v, 1),
                                 mod_.extract(mod_.t_f32_, v, 2),
                                 o_f);
            } else {
                uint32_t sh    = mod_.binop(SpvOpShiftRightLogical, mod_.t_u32_, dmask, mod_.const_u32(i));
                uint32_t bit   = mod_.binop(SpvOpBitwiseAnd, mod_.t_u32_, sh, mod_.const_u32(1u));
                uint32_t cond  = mod_.binop(SpvOpINotEqual, mod_.t_bool_, bit, mod_.const_u32(0u));
                uint32_t orig_w = mod_.extract(mod_.t_f32_, v, 3);
                uint32_t new_w  = mod_.select_val(mod_.t_f32_, cond, o_f, orig_w);
                v = mod_.make_v4(mod_.extract(mod_.t_f32_, v, 0),
                                 mod_.extract(mod_.t_f32_, v, 1),
                                 mod_.extract(mod_.t_f32_, v, 2),
                                 new_w);
            }
            mod_.store_var(vs_in_local_[i], v);
        }

        vs_out_pos_ = mod_.add_global_var(SC_Output, mod_.t_v4f32_);
        mod_.decorate(vs_out_pos_, DecBuiltIn, BuiltInPosition);
        mod_.decorate(vs_out_pos_, DecInvariant);

        if (opts_.enable_clip_distance != 0) {
            emit_inst(mod_.sec_caps_, SpvOpCapability, {32u}); /* ClipDistance */
            vs_out_clip_ = mod_.add_global_var(SC_Output, mod_.arr_type(mod_.t_f32_, 6u, 0u));
            mod_.decorate(vs_out_clip_, DecBuiltIn, BuiltInClipDistance);
        }
        if (vs_uses_psize_ || opts_.emit_point_size != 0) {
            vs_out_psize_ = mod_.add_global_var(SC_Output, mod_.t_f32_);
            mod_.decorate(vs_out_psize_, DecBuiltIn, BuiltInPointSize);
        }

        if (ps_.major >= 3u) {
            for (uint32_t i = 0; i < 16u; ++i) {
                if (ps_.out_decls[i].declared || (ps_.output_mask & (1u << i))) {
                    vs_out_local_[i] = mod_.add_func_var(mod_.t_v4f32_, z4);
                }
                if (!ps_.out_decls[i].declared) continue;
                const uint32_t u  = ps_.out_decls[i].usage;
                const uint32_t ui = ps_.out_decls[i].uindex;
                if (u == USAGE_POSITION && ui == 0u) continue;
                if (u == USAGE_PSIZE && ui == 0u) {
                    if (!vs_out_psize_) {
                        vs_out_psize_ = mod_.add_global_var(SC_Output, mod_.t_f32_);
                        mod_.decorate(vs_out_psize_, DecBuiltIn, BuiltInPointSize);
                    }
                    continue;
                }
                uint32_t loc = 0u;
                if (semantic_to_user_loc(u, ui, &loc)) {
                    uint32_t ov = mod_.add_global_var(SC_Output, mod_.t_v4f32_);
                    mod_.decorate(ov, DecLocation, loc);
                    if (loc <= 1u) mod_.relaxed(ov, true);
                    vs_out_vars_[i] = ov;
                    if (loc < 32u) out_loc_mask |= (1u << loc);
                }
            }
        } else {
            vs_l_pos_ = mod_.add_func_var(mod_.t_v4f32_, z4);
            vs_l_fog_ = mod_.add_func_var(mod_.t_v4f32_, z4);
            vs_l_pts_ = mod_.add_func_var(mod_.t_v4f32_, mod_.const_v4f32_splat(1.0f));
            vs_l_d0_  = mod_.add_func_var(mod_.t_v4f32_, z4);
            vs_l_d1_  = mod_.add_func_var(mod_.t_v4f32_, z4);
            uint32_t ov0 = mod_.add_global_var(SC_Output, mod_.t_v4f32_);
            mod_.decorate(ov0, DecLocation, 0u); mod_.relaxed(ov0, true);
            vs_out_vars_[14] = ov0;
            uint32_t ov1 = mod_.add_global_var(SC_Output, mod_.t_v4f32_);
            mod_.decorate(ov1, DecLocation, 1u); mod_.relaxed(ov1, true);
            vs_out_vars_[15] = ov1;
            out_loc_mask |= 0x3u;
            for (uint32_t i = 0; i < 8u; ++i) {
                if (ps_.output_mask & (1u << i)) {
                    vs_out_local_[i] = mod_.add_func_var(mod_.t_v4f32_, z4);
                    uint32_t ov = mod_.add_global_var(SC_Output, mod_.t_v4f32_);
                    uint32_t loc = kLocTexcoordBase + i;
                    mod_.decorate(ov, DecLocation, loc);
                    vs_out_vars_[i] = ov;
                    if (loc < 32u) out_loc_mask |= (1u << loc);
                }
            }
        }

        if (ps_.uses_temp) {
            r_vars_.resize(ps_.max_temp + 1u, 0u);
            for (uint32_t r = 0; r <= ps_.max_temp; ++r) r_vars_[r] = mod_.add_func_var(mod_.t_v4f32_, z4);
        }
        if (ps_.uses_a0) a0_var_ = mod_.add_func_var(mod_.t_v4i32_, mod_.const_v4i32(0, 0, 0, 0));
        if (ps_.uses_aL) aL_var_ = mod_.add_func_var(mod_.t_i32_, mod_.const_i32(0));
        return true;
    }

    bool setup_ps_io(bool emit_depth, uint32_t &out_loc_mask) {
        out_loc_mask = 0u;
        const uint32_t z4 = mod_.const_v4f32_splat(0.0f);

        if (ps_.uses_vpos) {
            ps_fragcoord_var_ = mod_.add_global_var(SC_Input, mod_.t_v4f32_);
            mod_.decorate(ps_fragcoord_var_, DecBuiltIn, BuiltInFragCoord);
        }
        if (ps_.uses_vface) {
            ps_frontfacing_var_ = mod_.add_global_var(SC_Input, mod_.t_bool_);
            mod_.decorate(ps_frontfacing_var_, DecBuiltIn, BuiltInFrontFacing);
        }
        if (opts_.point_sprite_enable != 0) {
            ps_pointcoord_var_ = mod_.add_global_var(SC_Input, mod_.t_v2f32_);
            mod_.decorate(ps_pointcoord_var_, DecBuiltIn, BuiltInPointCoord);
        }

        if (ps_.major >= 3u) {
            for (uint32_t i = 0; i < 16u; ++i) {
                if (!ps_.in_decls[i].declared) continue;
                if (ps_pointcoord_var_ && ps_.in_decls[i].usage == USAGE_TEXCOORD && ps_.in_decls[i].uindex == 0u) {
                    continue;
                }
                uint32_t loc = 0u;
                if (semantic_to_user_loc(ps_.in_decls[i].usage, ps_.in_decls[i].uindex, &loc)) {
                    if (((opts_.ps_allowed_loc_mask >> loc) & 1u) == 0u) continue;
                    uint32_t iv = mod_.add_global_var(SC_Input, mod_.t_v4f32_);
                    mod_.decorate(iv, DecLocation, loc);
                    if (is_ps_input_fp16(i)) mod_.relaxed(iv, true);
                    if (ps_.in_decls[i].centroid) mod_.decorate(iv, DecCentroid);
                    ps_in_vars_[i] = iv;
                    if (loc < 32u) out_loc_mask |= (1u << loc);
                }
            }
        } else {
            for (uint32_t i = 0; i < 2u; ++i) {
                if ((ps_.input_mask & (1u << i)) && ((opts_.ps_allowed_loc_mask >> i) & 1u) != 0u) {
                    uint32_t iv = mod_.add_global_var(SC_Input, mod_.t_v4f32_);
                    mod_.decorate(iv, DecLocation, i);
                    if (is_ps_input_fp16(i)) mod_.relaxed(iv, true);
                    ps_in_vars_[i] = iv;
                    out_loc_mask |= (1u << i);
                }
            }
            if (!ps_pointcoord_var_) {
                for (uint32_t i = 0; i < 8u; ++i) {
                    uint32_t loc = kLocTexcoordBase + i;
                    if (ps_.in_decls[i].declared && ((opts_.ps_allowed_loc_mask >> loc) & 1u) != 0u) {
                        uint32_t iv = mod_.add_global_var(SC_Input, mod_.t_v4f32_);
                        mod_.decorate(iv, DecLocation, loc);
                        ps_t_vars_[i] = iv;
                        if (loc < 32u) out_loc_mask |= (1u << loc);
                    }
                }
            }
        }

        for (uint32_t i = 0; i < 4u; ++i) {
            if (!(ps_.output_mask & (1u << i))) continue;
            bool rt_fp32 = (opts_.disable_fp16 != 0) ||
                           (((opts_.ps_fp32_rt_mask >> i) & 1u) != 0u) ||
                           fp16_.is_water_cube_ps || fp16_.has_conservative_cf_rel;
            uint32_t ov = mod_.add_global_var(SC_Output, mod_.t_v4f32_);
            mod_.decorate(ov, DecLocation, i);
            mod_.relaxed(ov, !rt_fp32);
            ps_out_vars_[i] = ov;
            ps_l_c_[i] = mod_.add_func_var(mod_.t_v4f32_, z4, !rt_fp32);
        }

        if (ps_.writes_depth) {
            ps_l_depth_ = mod_.add_func_var(mod_.t_v4f32_, z4);
            if (emit_depth) {
                emit_inst(mod_.sec_mode_, SpvOpExecutionMode, {mod_.id_main_, ExecModeDepthReplacing});
                ps_out_depth_var_ = mod_.add_global_var(SC_Output, mod_.t_f32_);
                mod_.decorate(ps_out_depth_var_, DecBuiltIn, BuiltInFragDepth);
            }
        }

        if (ps_.uses_temp) {
            uint32_t n = (fp16_.enabled && fp16_.num_temps > 0u) ? fp16_.num_temps : (ps_.max_temp + 1u);
            r_vars_.resize(n, 0u);
            hr_vars_.resize(n, 0u);
            for (uint32_t r = 0; r < n; ++r) {
                if (!fp16_.enabled || fp16_.any_r_temp) r_vars_[r] = mod_.add_func_var(mod_.t_v4f32_, z4, false);
                if (fp16_.enabled && fp16_.any_hr_temp) hr_vars_[r] = mod_.add_func_var(mod_.t_v4f32_, z4, true);
            }
        }
        if (ps_.uses_a0) a0_var_ = mod_.add_func_var(mod_.t_v4i32_, mod_.const_v4i32(0, 0, 0, 0));
        if (ps_.uses_aL) aL_var_ = mod_.add_func_var(mod_.t_i32_, mod_.const_i32(0));
        return true;
    }

    uint32_t eval_rel_index(uint32_t base, const Operand &opr) {
        const uint32_t rel_rt = decode_reg_type(opr.rel_token);
        const uint32_t rel_sw = decode_swizzle(opr.rel_token);
        uint32_t idx = 0u;
        if (rel_rt == REG_LOOP && aL_var_) {
            idx = mod_.load_var(mod_.t_i32_, aL_var_);
        } else if (a0_var_) {
            uint32_t a0v = mod_.load_var(mod_.t_v4i32_, a0_var_);
            idx = mod_.extract(mod_.t_i32_, a0v, rel_sw & 0x3u);
        } else {
            idx = mod_.const_i32(0);
        }
        return mod_.binop(SpvOpIAdd, mod_.t_i32_, mod_.const_i32(static_cast<int32_t>(base)), idx);
    }

    uint32_t emit_const_read(uint32_t base, const Operand *rel_from) {
        if (rel_from && rel_from->has_rel) {
            const uint32_t rel_rt = decode_reg_type(rel_from->rel_token);
            const uint32_t rel_sw = decode_swizzle(rel_from->rel_token);
            uint32_t idx = 0u;
            if (rel_rt == REG_LOOP && aL_var_) {
                idx = mod_.load_var(mod_.t_i32_, aL_var_);
            } else if (a0_var_) {
                uint32_t a0v = mod_.load_var(mod_.t_v4i32_, a0_var_);
                idx = mod_.extract(mod_.t_i32_, a0v, rel_sw & 0x3u);
            } else {
                idx = mod_.const_i32(0);
            }
            uint32_t full = mod_.binop(SpvOpIAdd, mod_.t_i32_, mod_.const_i32(static_cast<int32_t>(base)), idx);
            /* Direct3D 9 spec: out-of-bounds relative constant reads (full < 0 or >= ubo_vec4s_)
             * return (0, 0, 0, 0). KTGL 16-bone/morph facial VS offsets unused slots by (-0,-3,-6,-9). */
            uint32_t res = mod_.const_v4f32_splat(0.0f);
            if (ubo_var_) {
                uint32_t clamped = mod_.ext(GLSL_SClamp, mod_.t_i32_,
                                            {full, mod_.const_i32(0), mod_.const_i32(static_cast<int32_t>(ubo_vec4s_ - 1u))});
                uint32_t ptr = mod_.alloc_id();
                emit_inst(mod_.sec_body_, SpvOpAccessChain,
                          {mod_.ptr_type(SC_Uniform, mod_.t_v4f32_), ptr, ubo_var_, mod_.const_i32(0), clamped});
                uint32_t ubo_val = mod_.load_var(mod_.t_v4f32_, ptr);
                uint32_t is_neg  = mod_.binop(SpvOpSLessThan, mod_.t_bool_, full, mod_.const_i32(0));
                uint32_t ge_zero = mod_.unop(SpvOpLogicalNot, mod_.t_bool_, is_neg);
                uint32_t lt_max  = mod_.binop(SpvOpSLessThan, mod_.t_bool_, full,
                                              mod_.const_i32(static_cast<int32_t>(ubo_vec4s_)));
                uint32_t in_b    = mod_.binop(SpvOpLogicalAnd, mod_.t_bool_, ge_zero, lt_max);
                uint32_t in_b4   = mod_.make_v4_bool(in_b, in_b, in_b, in_b);
                res = mod_.select_val(mod_.t_v4f32_, in_b4, ubo_val, res);
            }
            if (!ps_.def_floats.empty()) {
                uint32_t vvar = mod_.add_func_var(mod_.t_v4f32_);
                mod_.store_var(vvar, res);
                for (const auto &kv : ps_.def_floats) {
                    uint32_t eq  = mod_.binop(SpvOpIEqual, mod_.t_bool_, full, mod_.const_i32(static_cast<int32_t>(kv.first)));
                    uint32_t eq4 = mod_.make_v4_bool(eq, eq, eq, eq);
                    uint32_t dc  = mod_.const_v4f32_bits(kv.second.bits[0], kv.second.bits[1], kv.second.bits[2], kv.second.bits[3]);
                    uint32_t cur = mod_.load_var(mod_.t_v4f32_, vvar);
                    mod_.store_var(vvar, mod_.select_val(mod_.t_v4f32_, eq4, dc, cur));
                }
                res = mod_.load_var(mod_.t_v4f32_, vvar);
            }
            return res;
        }
        auto it = ps_.def_floats.find(base);
        if (it != ps_.def_floats.end()) {
            const auto &df = it->second;
            return mod_.const_v4f32_bits(df.bits[0], df.bits[1], df.bits[2], df.bits[3]);
        }
        if (!ubo_var_ || base >= ubo_vec4s_) return mod_.const_v4f32_splat(0.0f);
        uint32_t ptr = mod_.alloc_id();
        emit_inst(mod_.sec_body_, SpvOpAccessChain, {mod_.ptr_type(SC_Uniform, mod_.t_v4f32_), ptr, ubo_var_, mod_.const_i32(0), mod_.const_i32(static_cast<int32_t>(base))});
        return mod_.load_var(mod_.t_v4f32_, ptr);
    }

    uint32_t read_temp_vec4(size_t insn_idx, uint32_t rnum, uint32_t swiz, uint32_t needed_lanes, bool want_fp16) {
        if (!fp16_.enabled || rnum >= r_vars_.size()) {
            uint32_t v = (rnum < r_vars_.size() && r_vars_[rnum]) ? mod_.load_var(mod_.t_v4f32_, r_vars_[rnum]) : mod_.const_v4f32_splat(0.0f);
            if (swiz != 0xE4u) v = mod_.shuffle(mod_.t_v4f32_, v, v, {swiz & 3u, (swiz >> 2) & 3u, (swiz >> 4) & 3u, (swiz >> 6) & 3u});
            return v;
        }
        int lstate[4] = {-1, -1, -1, -1};
        bool any32 = false, any16 = false, anyz = false;
        for (uint32_t l = 0; l < 4u; ++l) {
            if (!((needed_lanes >> l) & 1u)) continue;
            uint32_t sc = (swiz >> (l * 2u)) & 3u;
            const RegDefSet *rds = fp16_.find_rdef(insn_idx, rnum, sc);
            if (!rds || rds->defs.empty()) {
                lstate[l] = 0;
                anyz = true;
            } else {
                bool all_defs_16 = true;
                for (uint32_t d : rds->defs) {
                    if (d >= fp16_.def_bank.size() || fp16_.def_bank[d][sc] != BANK_FP16) {
                        all_defs_16 = false;
                        break;
                    }
                }
                if (all_defs_16) { lstate[l] = 2; any16 = true; }
                else { lstate[l] = 1; any32 = true; }
            }
        }
        if (!any32 && !any16) return mod_.const_v4f32_splat(0.0f);
        if (any16 && !any32 && !anyz) {
            uint32_t v = hr_vars_[rnum] ? mod_.load_var(mod_.t_v4f32_, hr_vars_[rnum], want_fp16) : mod_.const_v4f32_splat(0.0f);
            if (swiz != 0xE4u) v = mod_.shuffle(mod_.t_v4f32_, v, v, {swiz & 3u, (swiz >> 2) & 3u, (swiz >> 4) & 3u, (swiz >> 6) & 3u}, want_fp16);
            return v;
        }
        if (any32 && !any16 && !anyz) {
            uint32_t v = r_vars_[rnum] ? mod_.load_var(mod_.t_v4f32_, r_vars_[rnum], false) : mod_.const_v4f32_splat(0.0f);
            if (swiz != 0xE4u) v = mod_.shuffle(mod_.t_v4f32_, v, v, {swiz & 3u, (swiz >> 2) & 3u, (swiz >> 4) & 3u, (swiz >> 6) & 3u}, false);
            return v;
        }
        uint32_t vr  = (any32 && r_vars_[rnum]) ? mod_.load_var(mod_.t_v4f32_, r_vars_[rnum], false) : 0u;
        uint32_t vhr = (any16 && hr_vars_[rnum]) ? mod_.load_var(mod_.t_v4f32_, hr_vars_[rnum], want_fp16) : 0u;
        uint32_t e[4];
        uint32_t zf = mod_.const_f32(0.0f);
        for (uint32_t l = 0; l < 4u; ++l) {
            uint32_t sc = (swiz >> (l * 2u)) & 3u;
            if (lstate[l] == 2 && vhr) e[l] = mod_.extract(mod_.t_f32_, vhr, sc, want_fp16);
            else if (lstate[l] == 1 && vr) e[l] = mod_.extract(mod_.t_f32_, vr, sc, false);
            else e[l] = zf;
        }
        return mod_.make_v4(e[0], e[1], e[2], e[3], want_fp16);
    }

    uint32_t apply_smod(uint32_t v, uint32_t smod, bool fp16) {
        if (smod == SMOD_NONE) return v;
        const uint32_t c05 = mod_.const_v4f32_splat(0.5f);
        const uint32_t c10 = mod_.const_v4f32_splat(1.0f);
        const uint32_t c20 = mod_.const_v4f32_splat(2.0f);
        switch (smod) {
            case SMOD_NEG:     return mod_.unop(SpvOpFNegate, mod_.t_v4f32_, v, fp16);
            case SMOD_BIAS:    return mod_.binop(SpvOpFSub, mod_.t_v4f32_, v, c05, fp16);
            case SMOD_BIASNEG: return mod_.unop(SpvOpFNegate, mod_.t_v4f32_, mod_.binop(SpvOpFSub, mod_.t_v4f32_, v, c05, fp16), fp16);
            case SMOD_SIGN:    return mod_.binop(SpvOpFMul, mod_.t_v4f32_, mod_.binop(SpvOpFSub, mod_.t_v4f32_, v, c05, fp16), c20, fp16);
            case SMOD_SIGNNEG: return mod_.unop(SpvOpFNegate, mod_.t_v4f32_, mod_.binop(SpvOpFMul, mod_.t_v4f32_, mod_.binop(SpvOpFSub, mod_.t_v4f32_, v, c05, fp16), c20, fp16), fp16);
            case SMOD_COMP:
            case SMOD_NOT:     return mod_.binop(SpvOpFSub, mod_.t_v4f32_, c10, v, fp16);
            case SMOD_X2:      return mod_.binop(SpvOpFMul, mod_.t_v4f32_, v, c20, fp16);
            case SMOD_X2NEG:   return mod_.unop(SpvOpFNegate, mod_.t_v4f32_, mod_.binop(SpvOpFMul, mod_.t_v4f32_, v, c20, fp16), fp16);
            case SMOD_DZ:      return mod_.binop(SpvOpFDiv, mod_.t_v4f32_, v, mod_.splat_v4(mod_.extract(mod_.t_f32_, v, 2, fp16), fp16), fp16);
            case SMOD_DW:      return mod_.binop(SpvOpFDiv, mod_.t_v4f32_, v, mod_.splat_v4(mod_.extract(mod_.t_f32_, v, 3, fp16), fp16), fp16);
            case SMOD_ABS:     return mod_.ext(GLSL_FAbs, mod_.t_v4f32_, {v}, fp16);
            case SMOD_ABSNEG:  return mod_.unop(SpvOpFNegate, mod_.t_v4f32_, mod_.ext(GLSL_FAbs, mod_.t_v4f32_, {v}, fp16), fp16);
            default:           return v;
        }
    }

    uint32_t read_src(size_t insn_idx, const Operand &opr, uint32_t needed_lanes, bool want_fp16) {
        const uint32_t swiz = decode_swizzle(opr.token);
        const uint32_t smod = decode_src_mod(opr.token);
        uint32_t v = 0u;
        bool val_fp16 = false;

        if (opr.rtype == REG_TEMP) {
            if (opr.has_rel && !r_vars_.empty()) {
                uint32_t full = eval_rel_index(opr.rnum, opr);
                uint32_t acc = mod_.const_v4f32_splat(0.0f);
                for (uint32_t r = 0; r < r_vars_.size(); ++r) {
                    if (!r_vars_[r]) continue;
                    uint32_t eq = mod_.binop(SpvOpIEqual, mod_.t_bool_, full, mod_.const_i32(static_cast<int32_t>(r)));
                    uint32_t eq4 = mod_.make_v4_bool(eq, eq, eq, eq);
                    uint32_t rv = mod_.load_var(mod_.t_v4f32_, r_vars_[r], false);
                    acc = mod_.select_val(mod_.t_v4f32_, eq4, rv, acc, false);
                }
                if (swiz != 0xE4u) acc = mod_.shuffle(mod_.t_v4f32_, acc, acc, {swiz & 3u, (swiz >> 2) & 3u, (swiz >> 4) & 3u, (swiz >> 6) & 3u}, false);
                return apply_smod(acc, smod, false);
            }
            v = read_temp_vec4(insn_idx, opr.rnum, swiz, needed_lanes, want_fp16);
            return apply_smod(v, smod, want_fp16);
        }

        switch (opr.rtype) {
            case REG_INPUT:
                if (!ps_.is_ps) {
                    v = (opr.rnum < 16u && vs_in_local_[opr.rnum]) ? mod_.load_var(mod_.t_v4f32_, vs_in_local_[opr.rnum]) : mod_.const_v4f32(0, 0, 0, 1);
                } else if (ps_pointcoord_var_ && ps_.major >= 3u && opr.rnum < 16u &&
                           ps_.in_decls[opr.rnum].declared &&
                           ps_.in_decls[opr.rnum].usage == USAGE_TEXCOORD &&
                           ps_.in_decls[opr.rnum].uindex == 0u) {
                    uint32_t pc2 = mod_.load_var(mod_.t_v2f32_, ps_pointcoord_var_);
                    v = mod_.make_v4(mod_.extract(mod_.t_f32_, pc2, 0u), mod_.extract(mod_.t_f32_, pc2, 1u),
                                     mod_.const_f32(0.0f), mod_.const_f32(1.0f));
                } else if (!is_ps_reg_allowed(REG_INPUT, opr.rnum) || opr.rnum >= 16u || !ps_in_vars_[opr.rnum]) {
                    v = mod_.const_v4f32(0, 0, 0, 1);
                } else {
                    val_fp16 = is_ps_input_fp16(opr.rnum) && want_fp16;
                    v = mod_.load_var(mod_.t_v4f32_, ps_in_vars_[opr.rnum], val_fp16);
                }
                break;
            case REG_CONST:
                v = emit_const_read(opr.rnum, &opr);
                break;
            case REG_ADDR_TEX:
                if (!ps_.is_ps) {
                    v = a0_var_ ? mod_.unop(SpvOpConvertSToF, mod_.t_v4f32_, mod_.load_var(mod_.t_v4i32_, a0_var_)) : mod_.const_v4f32_splat(0.0f);
                } else if (ps_pointcoord_var_ && ps_.major < 3u && opr.rnum < 8u) {
                    uint32_t pc2 = mod_.load_var(mod_.t_v2f32_, ps_pointcoord_var_);
                    v = mod_.make_v4(mod_.extract(mod_.t_f32_, pc2, 0u), mod_.extract(mod_.t_f32_, pc2, 1u),
                                     mod_.const_f32(0.0f), mod_.const_f32(1.0f));
                } else if (!is_ps_reg_allowed(REG_ADDR_TEX, opr.rnum) || opr.rnum >= 8u || !ps_t_vars_[opr.rnum]) {
                    v = mod_.const_v4f32(0, 0, 0, 1);
                } else {
                    v = mod_.load_var(mod_.t_v4f32_, ps_t_vars_[opr.rnum]);
                }
                break;
            case REG_RASTOUT:
                if (opr.rnum == 0u && vs_l_pos_) v = mod_.load_var(mod_.t_v4f32_, vs_l_pos_);
                else if (opr.rnum == 1u && vs_l_fog_) v = mod_.load_var(mod_.t_v4f32_, vs_l_fog_);
                else if (vs_l_pts_) v = mod_.load_var(mod_.t_v4f32_, vs_l_pts_);
                else v = mod_.const_v4f32_splat(0.0f);
                break;
            case REG_ATTROUT:
                v = (opr.rnum == 0u && vs_l_d0_) ? mod_.load_var(mod_.t_v4f32_, vs_l_d0_)
                  : (opr.rnum == 1u && vs_l_d1_) ? mod_.load_var(mod_.t_v4f32_, vs_l_d1_)
                  : mod_.const_v4f32_splat(0.0f);
                break;
            case REG_OUTPUT:
                v = (opr.rnum < 16u && vs_out_local_[opr.rnum]) ? mod_.load_var(mod_.t_v4f32_, vs_out_local_[opr.rnum]) : mod_.const_v4f32_splat(0.0f);
                break;
            case REG_COLOROUT:
                if (opr.rnum < 4u && ps_l_c_[opr.rnum]) {
                    val_fp16 = !opts_.disable_fp16 && !fp16_.is_water_cube_ps && !fp16_.has_conservative_cf_rel &&
                               (((opts_.ps_fp32_rt_mask >> opr.rnum) & 1u) == 0u) && want_fp16;
                    v = mod_.load_var(mod_.t_v4f32_, ps_l_c_[opr.rnum], val_fp16);
                } else {
                    v = mod_.const_v4f32_splat(0.0f);
                }
                break;
            case REG_DEPTHOUT:
                v = ps_l_depth_ ? mod_.load_var(mod_.t_v4f32_, ps_l_depth_) : mod_.const_v4f32_splat(0.0f);
                break;
            case REG_MISCTYPE:
                if (opr.rnum == 0u && ps_fragcoord_var_) {
                    uint32_t fc = mod_.load_var(mod_.t_v4f32_, ps_fragcoord_var_);
                    uint32_t xy = mod_.shuffle(mod_.t_v2f32_, fc, fc, {0u, 1u});
                    uint32_t sc = mod_.load_pc(8u, mod_.t_v2f32_);
                    uint32_t pos = mod_.binop(SpvOpFSub, mod_.t_v2f32_,
                                              mod_.binop(SpvOpFMul, mod_.t_v2f32_, xy, sc),
                                              mod_.const_v2f32(0.5f, 0.5f));
                    v = mod_.make_v4(mod_.extract(mod_.t_f32_, pos, 0), mod_.extract(mod_.t_f32_, pos, 1),
                                     mod_.const_f32(0.0f), mod_.const_f32(1.0f));
                } else if (opr.rnum == 1u && ps_frontfacing_var_) {
                    uint32_t ff = mod_.load_var(mod_.t_bool_, ps_frontfacing_var_);
                    uint32_t sg = mod_.select_val(mod_.t_f32_, ff, mod_.const_f32(1.0f), mod_.const_f32(-1.0f));
                    v = mod_.splat_v4(sg);
                } else {
                    v = mod_.const_v4f32_splat(0.0f);
                }
                break;
            default:
                v = mod_.const_v4f32_splat(0.0f);
                break;
        }
        if (swiz != 0xE4u) {
            v = mod_.shuffle(mod_.t_v4f32_, v, v, {swiz & 3u, (swiz >> 2) & 3u, (swiz >> 4) & 3u, (swiz >> 6) & 3u}, val_fp16 && want_fp16);
        }
        return apply_smod(v, smod, want_fp16);
    }

    uint32_t resolve_dst_var(const Operand &dst, bool *out_fp16 = nullptr) const {
        if (out_fp16) *out_fp16 = false;
        switch (dst.rtype) {
            case REG_TEMP:     return (dst.rnum < r_vars_.size()) ? r_vars_[dst.rnum] : 0u;
            case REG_RASTOUT:  return (dst.rnum == 0u) ? vs_l_pos_ : (dst.rnum == 1u) ? vs_l_fog_ : vs_l_pts_;
            case REG_ATTROUT:  return (dst.rnum == 0u) ? vs_l_d0_ : (dst.rnum == 1u) ? vs_l_d1_ : 0u;
            case REG_OUTPUT:   return (dst.rnum < 16u) ? vs_out_local_[dst.rnum] : 0u;
            case REG_COLOROUT:
                if (dst.rnum < 4u && ps_l_c_[dst.rnum]) {
                    if (out_fp16) {
                        *out_fp16 = !opts_.disable_fp16 && !fp16_.is_water_cube_ps &&
                                    !fp16_.has_conservative_cf_rel &&
                                    (((opts_.ps_fp32_rt_mask >> dst.rnum) & 1u) == 0u);
                    }
                    return ps_l_c_[dst.rnum];
                }
                return 0u;
            case REG_DEPTHOUT: return ps_l_depth_;
            default:           return 0u;
        }
    }

    void store_masked(uint32_t var, uint32_t wmask, uint32_t rhs, bool fp16) {
        if (!var || wmask == 0u) return;
        if (wmask == 0xFu) {
            mod_.store_var(var, rhs);
            return;
        }
        uint32_t old = mod_.load_var(mod_.t_v4f32_, var, fp16);
        uint32_t m0 = (wmask & 1u) ? 4u : 0u;
        uint32_t m1 = (wmask & 2u) ? 5u : 1u;
        uint32_t m2 = (wmask & 4u) ? 6u : 2u;
        uint32_t m3 = (wmask & 8u) ? 7u : 3u;
        uint32_t merged = mod_.shuffle(mod_.t_v4f32_, old, rhs, {m0, m1, m2, m3}, fp16);
        mod_.store_var(var, merged);
    }

    void write_dst(size_t insn_idx, const Operand &dst, uint32_t rhs, bool rhs_fp16) {
        const uint32_t wmask = decode_wmask(dst.token);
        if (wmask == 0u) return;
        const uint32_t shift = decode_dst_shift(dst.token);
        float scale = 1.0f;
        if      (shift == 1u)  scale = 2.0f;
        else if (shift == 2u)  scale = 4.0f;
        else if (shift == 3u)  scale = 8.0f;
        else if (shift == 15u) scale = 0.5f;
        else if (shift == 14u) scale = 0.25f;
        else if (shift == 13u) scale = 0.125f;
        if (scale != 1.0f) rhs = mod_.binop(SpvOpVectorTimesScalar, mod_.t_v4f32_, rhs, mod_.const_f32(scale), rhs_fp16);
        if (decode_dst_mod(dst.token) & 0x1u) {
            rhs = mod_.ext(GLSL_NClamp, mod_.t_v4f32_, {rhs, mod_.const_v4f32_splat(0.0f), mod_.const_v4f32_splat(1.0f)}, rhs_fp16);
        }

        if (dst.rtype == REG_TEMP && dst.has_rel && !r_vars_.empty()) {
            uint32_t full = eval_rel_index(dst.rnum, dst);
            for (uint32_t r = 0; r < r_vars_.size(); ++r) {
                if (!r_vars_[r]) continue;
                uint32_t eq = mod_.binop(SpvOpIEqual, mod_.t_bool_, full, mod_.const_i32(static_cast<int32_t>(r)));
                uint32_t eq4 = mod_.make_v4_bool(eq, eq, eq, eq);
                uint32_t old_v = mod_.load_var(mod_.t_v4f32_, r_vars_[r], false);
                uint32_t cand_v = rhs;
                if (wmask != 0xFu) {
                    cand_v = mod_.shuffle(mod_.t_v4f32_, old_v, rhs, {
                        (wmask & 1u) ? 4u : 0u, (wmask & 2u) ? 5u : 1u,
                        (wmask & 4u) ? 6u : 2u, (wmask & 8u) ? 7u : 3u}, false);
                }
                mod_.store_var(r_vars_[r], mod_.select_val(mod_.t_v4f32_, eq4, cand_v, old_v, false));
            }
            return;
        }
        if (ps_.is_ps && fp16_.enabled && dst.rtype == REG_TEMP && !dst.has_rel && dst.rnum < r_vars_.size()) {
            uint32_t rm = 0u, hrm = 0u;
            for (uint32_t c = 0; c < 4u; ++c) {
                if (!((wmask >> c) & 1u)) continue;
                if (fp16_.def_bank[insn_idx][c] == BANK_FP16) hrm |= (1u << c);
                else rm |= (1u << c);
            }
            if (rm && r_vars_[dst.rnum])  store_masked(r_vars_[dst.rnum], rm, rhs, false);
            if (hrm && hr_vars_[dst.rnum]) store_masked(hr_vars_[dst.rnum], hrm, rhs, true);
            return;
        }
        bool dst_fp16 = false;
        uint32_t var = resolve_dst_var(dst, &dst_fp16);
        store_masked(var, wmask, rhs, dst_fp16);
    }

    uint32_t read_bool_const(uint32_t idx) {
        auto it = ps_.def_bools.find(idx);
        if (it != ps_.def_bools.end()) return mod_.const_bool(it->second.val);
        uint32_t bm = mod_.load_pc(ps_.is_ps ? 5u : 1u, mod_.t_u32_);
        uint32_t sh = mod_.binop(SpvOpShiftRightLogical, mod_.t_u32_, bm, mod_.const_u32(idx & 0x1Fu));
        uint32_t b  = mod_.binop(SpvOpBitwiseAnd, mod_.t_u32_, sh, mod_.const_u32(1u));
        return mod_.binop(SpvOpINotEqual, mod_.t_bool_, b, mod_.const_u32(0u));
    }

    uint32_t read_int_const_x(uint32_t idx, uint32_t *out_y = nullptr, uint32_t *out_z = nullptr) {
        auto it = ps_.def_ints.find(idx);
        if (it != ps_.def_ints.end()) {
            if (out_y) *out_y = mod_.const_i32(it->second.vals[1]);
            if (out_z) *out_z = mod_.const_i32(it->second.vals[2]);
            return mod_.const_i32(it->second.vals[0]);
        }
        if (ubo_var_ != 0u) {
            uint32_t ptr = mod_.alloc_id();
            emit_inst(mod_.sec_body_, SpvOpAccessChain, {
                mod_.ptr_type(SC_Uniform, mod_.t_v4i32_),
                ptr, ubo_var_, mod_.const_i32(1), mod_.const_i32(static_cast<int32_t>(idx & 0xFu))
            });
            uint32_t v = mod_.load_var(mod_.t_v4i32_, ptr);
            if (out_y) *out_y = mod_.extract(mod_.t_i32_, v, 1u);
            if (out_z) *out_z = mod_.extract(mod_.t_i32_, v, 2u);
            return mod_.extract(mod_.t_i32_, v, 0u);
        }
        if (out_y) *out_y = mod_.const_i32(0);
        if (out_z) *out_z = mod_.const_i32(1);
        return mod_.const_i32(0);
    }

    uint32_t emit_cmp_scalar(uint32_t spec, uint32_t a, uint32_t b) {
        switch (spec & 7u) {
            case 1u: return mod_.binop(SpvOpFOrdGreaterThan, mod_.t_bool_, a, b);
            case 2u: return mod_.binop(SpvOpFOrdEqual, mod_.t_bool_, a, b);
            case 3u: return mod_.binop(SpvOpFOrdGreaterThanEqual, mod_.t_bool_, a, b);
            case 4u: return mod_.binop(SpvOpFOrdLessThan, mod_.t_bool_, a, b);
            case 5u: return mod_.binop(SpvOpFOrdNotEqual, mod_.t_bool_, a, b);
            case 6u: return mod_.binop(SpvOpFOrdLessThanEqual, mod_.t_bool_, a, b);
            default: return mod_.binop(SpvOpFOrdEqual, mod_.t_bool_, a, b);
        }
    }

    void emit_tex_sample(size_t i, const Instruction &insn) {
        const Operand &dst   = insn.ops[0];
        const Operand &coord = insn.ops[1];
        const Operand &samp  = insn.ops[2];
        const uint32_t s_idx = samp.rnum & 0xFu;
        const uint32_t stype = ps_.samplers[s_idx].stype;

        if (ps_.is_ps && subpass_vars_[s_idx]) {
            const bool is_depth_ia  = ((opts_.local_read_depth_mask >> s_idx) & 1u) != 0u;
            const bool is_r16f_ia   = ((opts_.local_read_r16f_mask >> s_idx) & 1u) != 0u;
            const bool tex_res_fp16 = !is_depth_ia && fp16_.enabled && !opts_.disable_fp16 && !fp16_.is_fp32_out[i];
            uint32_t img = mod_.load_var(mod_.subpass_img_type(), subpass_vars_[s_idx]);
            uint32_t tex_res = mod_.alloc_id();
            emit_inst(mod_.sec_body_, SpvOpImageRead, {mod_.t_v4f32_, tex_res, img, mod_.const_v2i32(0, 0)});
            mod_.relaxed(tex_res, tex_res_fp16);
            if (is_r16f_ia) {
                uint32_t rx  = mod_.extract(mod_.t_f32_, tex_res, 0u, tex_res_fp16);
                uint32_t one = mod_.const_f32(1.0f);
                tex_res = mod_.make_v4(rx, one, one, one, tex_res_fp16);
            }
            uint32_t sswiz = decode_swizzle(samp.token);
            if (sswiz != 0xE4u) {
                tex_res = mod_.shuffle(mod_.t_v4f32_, tex_res, tex_res,
                                       {sswiz & 3u, (sswiz >> 2) & 3u, (sswiz >> 4) & 3u, (sswiz >> 6) & 3u},
                                       tex_res_fp16);
            }
            write_dst(i, dst, tex_res, tex_res_fp16);
            return;
        }

        const bool is_hw_pcf = ps_.is_ps && (stype != SAMP_CUBE && stype != SAMP_VOLUME) &&
                               (((opts_.hw_pcf_mask >> s_idx) & 1u) != 0u);
        uint32_t cv = read_src(i, coord, 0xFu, false);
        uint32_t si_ty = is_hw_pcf
            ? mod_.sampled_depth_img_type(Dim2D)
            : mod_.sampled_img_type(stype == SAMP_CUBE ? DimCube : stype == SAMP_VOLUME ? Dim3D : Dim2D);
        uint32_t si = samp_vars_[s_idx] ? mod_.load_var(si_ty, samp_vars_[s_idx]) : 0u;
        if (!si) {
            write_dst(i, dst, mod_.const_v4f32_splat(0.0f), false);
            return;
        }

        uint32_t tex_res = 0u;
        if (stype == SAMP_CUBE || stype == SAMP_VOLUME) {
            uint32_t crd = mod_.shuffle(mod_.t_v3f32_, cv, cv, {0u, 1u, 2u});
            if (insn.op == OP_TEXLDL) {
                uint32_t lod = mod_.extract(mod_.t_f32_, cv, 3);
                tex_res = mod_.alloc_id();
                emit_inst(mod_.sec_body_, SpvOpImageSampleExplicitLod, {mod_.t_v4f32_, tex_res, si, crd, ImgOpLod, lod});
            } else if (insn.op == OP_TEXLDD && insn.ops.size() >= 5u) {
                uint32_t dx4 = read_src(i, insn.ops[3], 0xFu, false);
                uint32_t dy4 = read_src(i, insn.ops[4], 0xFu, false);
                uint32_t dx  = mod_.shuffle(mod_.t_v3f32_, dx4, dx4, {0u, 1u, 2u});
                uint32_t dy  = mod_.shuffle(mod_.t_v3f32_, dy4, dy4, {0u, 1u, 2u});
                tex_res = mod_.alloc_id();
                emit_inst(mod_.sec_body_, SpvOpImageSampleExplicitLod, {mod_.t_v4f32_, tex_res, si, crd, ImgOpGrad, dx, dy});
            } else if (insn.op == OP_TEXLD && (insn.spec & 3u) == 2u) {
                uint32_t bias = mod_.extract(mod_.t_f32_, cv, 3);
                tex_res = mod_.alloc_id();
                emit_inst(mod_.sec_body_, SpvOpImageSampleImplicitLod, {mod_.t_v4f32_, tex_res, si, crd, ImgOpBias, bias});
            } else if (!ps_.is_ps) {
                tex_res = mod_.alloc_id();
                emit_inst(mod_.sec_body_, SpvOpImageSampleExplicitLod, {mod_.t_v4f32_, tex_res, si, crd, ImgOpLod, mod_.const_f32(0.0f)});
            } else {
                tex_res = mod_.alloc_id();
                emit_inst(mod_.sec_body_, SpvOpImageSampleImplicitLod, {mod_.t_v4f32_, tex_res, si, crd});
            }
        } else {
            uint32_t uv = mod_.shuffle(mod_.t_v2f32_, cv, cv, {0u, 1u});
            uint32_t ref_z = mod_.extract(mod_.t_f32_, cv, 2);
            if (ps_.is_ps) {
                if (insn.op == OP_TEXLD && (insn.spec & 3u) == 1u) {
                    uint32_t invw = mod_.binop(SpvOpFDiv, mod_.t_f32_, mod_.const_f32(1.0f), mod_.extract(mod_.t_f32_, cv, 3));
                    uv    = mod_.binop(SpvOpVectorTimesScalar, mod_.t_v2f32_, uv, invw);
                    ref_z = mod_.binop(SpvOpFMul, mod_.t_f32_, ref_z, invw);
                } else {
                    uint32_t pmask = mod_.load_pc(7u, mod_.t_u32_);
                    uint32_t pbit  = mod_.binop(SpvOpBitwiseAnd, mod_.t_u32_,
                        mod_.binop(SpvOpShiftRightLogical, mod_.t_u32_, pmask, mod_.const_u32(s_idx)), mod_.const_u32(1u));
                    uint32_t pcond = mod_.binop(SpvOpINotEqual, mod_.t_bool_, pbit, mod_.const_u32(0u));
                    uint32_t cw    = mod_.extract(mod_.t_f32_, cv, 3);
                    uint32_t invw  = mod_.select_val(mod_.t_f32_, pcond, mod_.binop(SpvOpFDiv, mod_.t_f32_, mod_.const_f32(1.0f), cw), mod_.const_f32(1.0f));
                    uv    = mod_.binop(SpvOpVectorTimesScalar, mod_.t_v2f32_, uv, invw);
                    ref_z = mod_.binop(SpvOpFMul, mod_.t_f32_, ref_z, invw);
                }
                if (!ps_.uses_vpos && ((opts_.rt_uv_scale_samp_mask >> s_idx) & 1u) != 0u) {
                    uv = mod_.binop(SpvOpFMul, mod_.t_v2f32_, uv, mod_.load_pc(8u, mod_.t_v2f32_));
                }
            }
            if (is_hw_pcf) {
                uint32_t inv_sz = mod_.query_tex_inv_size_2d(si, true);
                uint32_t inv_x = mod_.extract(mod_.t_f32_, inv_sz, 0u);
                uint32_t inv_y = mod_.extract(mod_.t_f32_, inv_sz, 1u);
                static const float kPcf4[4][2] = {
                    { 0.35f,  0.90f}, {-0.90f,  0.35f},
                    {-0.35f, -0.90f}, { 0.90f, -0.35f}
                };
                uint32_t lod_v = (insn.op == OP_TEXLDL) ? mod_.extract(mod_.t_f32_, cv, 3) : 0u;
                uint32_t dx_v = 0u, dy_v = 0u;
                if (insn.op == OP_TEXLDD && insn.ops.size() >= 5u) {
                    uint32_t dx4 = read_src(i, insn.ops[3], 0xFu, false);
                    uint32_t dy4 = read_src(i, insn.ops[4], 0xFu, false);
                    dx_v = mod_.shuffle(mod_.t_v2f32_, dx4, dx4, {0u, 1u});
                    dy_v = mod_.shuffle(mod_.t_v2f32_, dy4, dy4, {0u, 1u});
                }
                uint32_t bias_v = (insn.op == OP_TEXLD && (insn.spec & 3u) == 2u) ? mod_.extract(mod_.t_f32_, cv, 3) : 0u;
                uint32_t pcf_sum = 0u;
                for (int ti = 0; ti < 4; ++ti) {
                    uint32_t off = mod_.make_v2(
                        mod_.binop(SpvOpFMul, mod_.t_f32_, inv_x, mod_.const_f32(kPcf4[ti][0])),
                        mod_.binop(SpvOpFMul, mod_.t_f32_, inv_y, mod_.const_f32(kPcf4[ti][1])));
                    uint32_t tuv = mod_.binop(SpvOpFAdd, mod_.t_v2f32_, uv, off);
                    uint32_t dref_res = mod_.alloc_id();
                    if (insn.op == OP_TEXLDL) {
                        emit_inst(mod_.sec_body_, SpvOpImageSampleDrefExplicitLod, {mod_.t_f32_, dref_res, si, tuv, ref_z, ImgOpLod, lod_v});
                    } else if (insn.op == OP_TEXLDD && insn.ops.size() >= 5u) {
                        emit_inst(mod_.sec_body_, SpvOpImageSampleDrefExplicitLod, {mod_.t_f32_, dref_res, si, tuv, ref_z, ImgOpGrad, dx_v, dy_v});
                    } else if (insn.op == OP_TEXLD && (insn.spec & 3u) == 2u) {
                        emit_inst(mod_.sec_body_, SpvOpImageSampleDrefImplicitLod, {mod_.t_f32_, dref_res, si, tuv, ref_z, ImgOpBias, bias_v});
                    } else {
                        emit_inst(mod_.sec_body_, SpvOpImageSampleDrefImplicitLod, {mod_.t_f32_, dref_res, si, tuv, ref_z});
                    }
                    pcf_sum = (ti == 0) ? dref_res : mod_.binop(SpvOpFAdd, mod_.t_f32_, pcf_sum, dref_res);
                }
                tex_res = mod_.splat_v4(mod_.binop(SpvOpFMul, mod_.t_f32_, pcf_sum, mod_.const_f32(0.25f)));
            } else {
                if (insn.op == OP_TEXLDL) {
                    uint32_t lod = mod_.extract(mod_.t_f32_, cv, 3);
                    tex_res = mod_.alloc_id();
                    emit_inst(mod_.sec_body_, SpvOpImageSampleExplicitLod, {mod_.t_v4f32_, tex_res, si, uv, ImgOpLod, lod});
                } else if (insn.op == OP_TEXLDD && insn.ops.size() >= 5u) {
                    uint32_t dx4 = read_src(i, insn.ops[3], 0xFu, false);
                    uint32_t dy4 = read_src(i, insn.ops[4], 0xFu, false);
                    uint32_t dx  = mod_.shuffle(mod_.t_v2f32_, dx4, dx4, {0u, 1u});
                    uint32_t dy  = mod_.shuffle(mod_.t_v2f32_, dy4, dy4, {0u, 1u});
                    tex_res = mod_.alloc_id();
                    emit_inst(mod_.sec_body_, SpvOpImageSampleExplicitLod, {mod_.t_v4f32_, tex_res, si, uv, ImgOpGrad, dx, dy});
                } else if (insn.op == OP_TEXLD && (insn.spec & 3u) == 2u) {
                    uint32_t bias = mod_.extract(mod_.t_f32_, cv, 3);
                    tex_res = mod_.alloc_id();
                    emit_inst(mod_.sec_body_, SpvOpImageSampleImplicitLod, {mod_.t_v4f32_, tex_res, si, uv, ImgOpBias, bias});
                } else if (!ps_.is_ps) {
                    tex_res = mod_.alloc_id();
                    emit_inst(mod_.sec_body_, SpvOpImageSampleExplicitLod, {mod_.t_v4f32_, tex_res, si, uv, ImgOpLod, mod_.const_f32(0.0f)});
                } else {
                    tex_res = mod_.alloc_id();
                    emit_inst(mod_.sec_body_, SpvOpImageSampleImplicitLod, {mod_.t_v4f32_, tex_res, si, uv});
                }

                if (ps_.is_ps) {
                    uint32_t dmask = mod_.load_pc(6u, mod_.t_u32_);
                    uint32_t dbit  = mod_.binop(SpvOpBitwiseAnd, mod_.t_u32_,
                        mod_.binop(SpvOpShiftRightLogical, mod_.t_u32_, dmask, mod_.const_u32(s_idx)), mod_.const_u32(1u));
                    uint32_t dcond = mod_.binop(SpvOpINotEqual, mod_.t_bool_, dbit, mod_.const_u32(0u));
                    uint32_t sr    = mod_.extract(mod_.t_f32_, tex_res, 0);
                    uint32_t pass  = mod_.binop(SpvOpFOrdLessThanEqual, mod_.t_bool_, ref_z, sr);
                    uint32_t dval  = mod_.splat_v4(mod_.select_val(mod_.t_f32_, pass, mod_.const_f32(1.0f), mod_.const_f32(0.0f)));
                    tex_res = mod_.select_val(mod_.t_v4f32_, dcond, dval, tex_res);
                }
            }
        }

        const uint32_t shadow_mask = opts_.depth_sampler_mask | opts_.r32f_shadow_samp_mask |
                                     opts_.hw_pcf_mask | opts_.local_read_depth_mask;
        const bool is_shadow_samp = ps_.is_ps && (((shadow_mask >> s_idx) & 1u) != 0u);
        const bool is_proj_tex    = (insn.op == OP_TEXLD && (insn.spec & 3u) == 1u);
        const bool is_cube_samp   = ((stype == SAMP_CUBE) || (((fp16_.water_2d_samp_mask >> s_idx) & 1u) != 0u)) &&
                                    (opts_.water_refl_fp32 != 0);
        const bool is_tainted     = (i < fp16_.insn_taint_flags.size() && fp16_.insn_taint_flags[i] != 0u);
        const bool tex_res_fp16   = ps_.is_ps && !is_shadow_samp && !is_proj_tex && !is_cube_samp &&
                                    !is_tainted && fp16_.enabled && !opts_.disable_fp16 && !fp16_.is_fp32_out[i];
        uint32_t sswiz = decode_swizzle(samp.token);
        if (sswiz != 0xE4u) {
            tex_res = mod_.shuffle(mod_.t_v4f32_, tex_res, tex_res,
                                   {sswiz & 3u, (sswiz >> 2) & 3u, (sswiz >> 4) & 3u, (sswiz >> 6) & 3u},
                                   tex_res_fp16);
        }
        write_dst(i, dst, tex_res, tex_res_fp16);
    }

    void emit_matrix_mul(size_t i, const Instruction &insn, int rows, int cols) {
        const Operand &dst = insn.ops[0];
        const Operand &s0  = insn.ops[1];
        const Operand &s1  = insn.ops[2];
        uint32_t v0   = read_src(i, s0, 0xFu, false);
        uint32_t c_ty = mod_.vec_f32_type(static_cast<uint32_t>(cols));
        uint32_t v0_c = (cols == 4) ? v0 : (cols == 3)
            ? mod_.shuffle(c_ty, v0, v0, {0u, 1u, 2u})
            : mod_.shuffle(c_ty, v0, v0, {0u, 1u});
        uint32_t e[4] = {mod_.const_f32(0.0f), mod_.const_f32(0.0f), mod_.const_f32(0.0f), mod_.const_f32(1.0f)};
        for (int r = 0; r < rows; ++r) {
            uint32_t row_reg = 0u;
            if (s1.rtype == REG_CONST) {
                row_reg = emit_const_read(s1.rnum + static_cast<uint32_t>(r), &s1);
            } else if (s1.rtype == REG_TEMP) {
                row_reg = read_temp_vec4(i, s1.rnum + static_cast<uint32_t>(r), 0xE4u, 0xFu, false);
            } else {
                Operand tmp = s1; tmp.rnum += static_cast<uint32_t>(r);
                row_reg = read_src(i, tmp, 0xFu, false);
            }
            uint32_t rc = (cols == 4) ? row_reg : (cols == 3)
                ? mod_.shuffle(c_ty, row_reg, row_reg, {0u, 1u, 2u})
                : mod_.shuffle(c_ty, row_reg, row_reg, {0u, 1u});
            e[r] = mod_.dot_fp(v0_c, rc, static_cast<uint32_t>(cols));
        }
        write_dst(i, dst, mod_.make_v4(e[0], e[1], e[2], e[3]), false);
    }

    bool is_ps_operand_fp32_sensitive(const Operand &opr) const {
        if (!ps_.is_ps) return true;
        if (opr.rtype == REG_MISCTYPE || opr.rtype == REG_ADDR_TEX || opr.rtype == REG_DEPTHOUT) {
            return true;
        }
        if (opr.rtype == REG_INPUT) {
            if (ps_.major >= 3u && opr.rnum < 16u && ps_.in_decls[opr.rnum].declared) {
                const uint32_t u = ps_.in_decls[opr.rnum].usage;
                return u != USAGE_COLOR;
            }
            if (ps_.major < 3u && opr.rnum >= 2u) return true;
        }
        return false;
    }

    bool is_insn_fp16_exempt(size_t i, const Instruction &insn) const {
        if (!ps_.is_ps) return true;
        if (i < fp16_.insn_taint_flags.size() && fp16_.insn_taint_flags[i] != 0u) return true;
        if (insn.op == OP_TEXKILL || insn.op == OP_IFC || insn.op == OP_BREAKC) return true;
        if (insn_has_dst(insn.op) && !insn.ops.empty() && insn.ops[0].rtype == REG_DEPTHOUT) return true;
        if (insn.op == OP_TEXLD || insn.op == OP_TEXLDL || insn.op == OP_TEXLDD) {
            if ((insn.spec & 3u) == 1u || (insn.spec & 3u) == 2u) return true; /* projective / bias */
            if (insn.ops.size() >= 3u) {
                const uint32_t s_idx = insn.ops[2].rnum & 0xFu;
                const uint32_t shadow_mask = opts_.depth_sampler_mask | opts_.r32f_shadow_samp_mask |
                                             opts_.hw_pcf_mask | opts_.local_read_depth_mask;
                if ((shadow_mask >> s_idx) & 1u) return true;
                if (opts_.water_refl_fp32 &&
                    (ps_.samplers[s_idx].stype == SAMP_CUBE || ((fp16_.water_2d_samp_mask >> s_idx) & 1u) != 0u)) {
                    return true;
                }
            }
        }
        const size_t sk = insn_has_dst(insn.op) ? 1u : 0u;
        for (size_t k = sk; k < insn.ops.size(); ++k) {
            if (is_ps_operand_fp32_sensitive(insn.ops[k])) return true;
        }
        return false;
    }

    bool emit_body(std::string &err) {
        std::unordered_map<uint32_t, std::pair<size_t, size_t>> label_ranges;
        size_t first_label_idx = ps_.insns.size();
        for (size_t idx = 0; idx < ps_.insns.size(); ++idx) {
            if (ps_.insns[idx].op == OP_LABEL) {
                if (first_label_idx == ps_.insns.size()) first_label_idx = idx;
                uint32_t lnum = ps_.insns[idx].ops.empty() ? 0u : ps_.insns[idx].ops[0].rnum;
                size_t lend = idx + 1u;
                while (lend < ps_.insns.size() && ps_.insns[lend].op != OP_LABEL) {
                    ++lend;
                }
                label_ranges[lnum] = {idx + 1u, lend};
            }
        }
        return emit_insn_range(0u, first_label_idx, label_ranges, 0u, err);
    }

    bool emit_insn_range(size_t begin_idx,
                         size_t end_idx,
                         const std::unordered_map<uint32_t, std::pair<size_t, size_t>> &label_ranges,
                         uint32_t call_depth,
                         std::string &err) {
        if (call_depth > 16u) {
            err = "SM3 CALL nesting depth exceeded (recursive CALL forbidden)";
            return false;
        }
        const uint32_t z4 = mod_.const_v4f32_splat(0.0f);
        const uint32_t o4 = mod_.const_v4f32_splat(1.0f);
        (void)z4;
        (void)o4;
        const size_t base_cf_depth = cf_stack_.size();

        for (size_t i = begin_idx; i < end_idx; ++i) {
            if (i < insn_live_.size() && !insn_live_[i]) continue;
            const auto &insn = ps_.insns[i];
            if (insn.op == OP_LABEL) {
                break;
            }
            if (insn.op == OP_RET) {
                if (cf_stack_.size() == base_cf_depth) {
                    break;
                }
                continue;
            }
            if (insn.op != OP_ELSE && insn.op != OP_ENDIF && insn.op != OP_ENDREP && insn.op != OP_ENDLOOP) {
                stat_total_++;
            }
            const bool adreno_fp16 = (opts_.disable_fp16 == 0 && opts_.strict_fp16_taint == 0);
            const bool exempt_fp32 = is_insn_fp16_exempt(i, insn);
            const bool exec16 = ps_.is_ps && !opts_.disable_fp16 && !exempt_fp32 &&
                                fp16_.can_exec_fp16(ps_, opts_.ps_allowed_loc_mask, i, adreno_fp16);
            if (exec16 && insn_has_dst(insn.op)) stat_fp16_++;

            auto src = [&](size_t k, bool f16) -> uint32_t {
                return read_src(i, insn.ops[k], operand_needed_lanes(insn, k), f16);
            };

            switch (insn.op) {
                case OP_NOP:
                case OP_RET:
                case OP_LABEL:
                    break;

                case OP_CALL: {
                    if (insn.ops.empty()) { err = "CALL missing label operand"; return false; }
                    auto lit = label_ranges.find(insn.ops[0].rnum);
                    if (lit == label_ranges.end()) { err = "CALL to undefined LABEL"; return false; }
                    if (!emit_insn_range(lit->second.first, lit->second.second, label_ranges, call_depth + 1u, err)) {
                        return false;
                    }
                    break;
                }

                case OP_CALLNZ: {
                    if (insn.ops.size() < 2u) { err = "CALLNZ missing operands"; return false; }
                    auto lit = label_ranges.find(insn.ops[0].rnum);
                    if (lit == label_ranges.end()) { err = "CALLNZ to undefined LABEL"; return false; }
                    uint32_t cond = 0u;
                    if (insn.ops[1].rtype == REG_CONSTBOOL) {
                        cond = read_bool_const(insn.ops[1].rnum);
                        if (decode_src_mod(insn.ops[1].token) == SMOD_NOT) {
                            cond = mod_.unop(SpvOpLogicalNot, mod_.t_bool_, cond);
                        }
                    } else {
                        uint32_t sv = mod_.extract(mod_.t_f32_, read_src(i, insn.ops[1], 0x1u, false), 0u);
                        cond = mod_.binop(SpvOpFOrdNotEqual, mod_.t_bool_, sv, mod_.const_f32(0.0f));
                    }
                    uint32_t call_lbl  = mod_.alloc_id();
                    uint32_t skip_lbl  = mod_.alloc_id();
                    uint32_t merge_lbl = mod_.alloc_id();
                    emit_inst(mod_.sec_body_, SpvOpSelectionMerge, {merge_lbl, 0u});
                    mod_.emit_cond_branch(cond, call_lbl, skip_lbl);
                    mod_.emit_label(call_lbl);
                    if (!emit_insn_range(lit->second.first, lit->second.second, label_ranges, call_depth + 1u, err)) {
                        return false;
                    }
                    mod_.emit_branch(merge_lbl);
                    mod_.emit_label(skip_lbl);
                    mod_.emit_branch(merge_lbl);
                    mod_.emit_label(merge_lbl);
                    break;
                }

                case OP_MOV:
                    if (insn.ops.size() < 2) { err = "MOV operands"; return false; }
                    if (insn.ops[0].rtype == REG_ADDR_TEX && !ps_.is_ps && a0_var_) {
                        uint32_t s  = src(1, false);
                        uint32_t rv = mod_.ext(GLSL_RoundEven, mod_.t_v4f32_, {s});
                        uint32_t iv = mod_.unop(SpvOpConvertFToS, mod_.t_v4i32_, rv);
                        uint32_t wm = decode_wmask(insn.ops[0].token);
                        if (wm == 0xFu) mod_.store_var(a0_var_, iv);
                        else if (wm != 0u) {
                            uint32_t old = mod_.load_var(mod_.t_v4i32_, a0_var_);
                            mod_.store_var(a0_var_, mod_.shuffle(mod_.t_v4i32_, old, iv, {
                                (wm & 1u) ? 4u : 0u, (wm & 2u) ? 5u : 1u,
                                (wm & 4u) ? 6u : 2u, (wm & 8u) ? 7u : 3u}));
                        }
                    } else {
                        write_dst(i, insn.ops[0], src(1, exec16), exec16);
                    }
                    break;

                case OP_MOVA:
                    if (insn.ops.size() < 2) { err = "MOVA operands"; return false; }
                    if (a0_var_) {
                        uint32_t s  = src(1, false);
                        uint32_t rv = mod_.ext(GLSL_RoundEven, mod_.t_v4f32_, {s});
                        uint32_t iv = mod_.unop(SpvOpConvertFToS, mod_.t_v4i32_, rv);
                        uint32_t wm = decode_wmask(insn.ops[0].token);
                        if (wm == 0xFu) mod_.store_var(a0_var_, iv);
                        else if (wm != 0u) {
                            uint32_t old = mod_.load_var(mod_.t_v4i32_, a0_var_);
                            mod_.store_var(a0_var_, mod_.shuffle(mod_.t_v4i32_, old, iv, {
                                (wm & 1u) ? 4u : 0u, (wm & 2u) ? 5u : 1u,
                                (wm & 4u) ? 6u : 2u, (wm & 8u) ? 7u : 3u}));
                        }
                    }
                    break;

                case OP_ADD: write_dst(i, insn.ops[0], mod_.binop(SpvOpFAdd, mod_.t_v4f32_, src(1, exec16), src(2, exec16), exec16), exec16); break;
                case OP_SUB: write_dst(i, insn.ops[0], mod_.binop(SpvOpFSub, mod_.t_v4f32_, src(1, exec16), src(2, exec16), exec16), exec16); break;
                case OP_MUL: write_dst(i, insn.ops[0], mod_.binop(SpvOpFMul, mod_.t_v4f32_, src(1, exec16), src(2, exec16), exec16), exec16); break;
                case OP_MAD: {
                    uint32_t s1 = src(1, exec16), s2 = src(2, exec16), s3 = src(3, exec16);
                    uint32_t mv = ps_.is_ps
                        ? mod_.ext(GLSL_Fma, mod_.t_v4f32_, {s1, s2, s3}, exec16)
                        : mod_.binop(SpvOpFAdd, mod_.t_v4f32_, mod_.binop(SpvOpFMul, mod_.t_v4f32_, s1, s2), s3);
                    write_dst(i, insn.ops[0], mv, exec16);
                    break;
                }
                case OP_MIN: write_dst(i, insn.ops[0], mod_.ext(GLSL_FMin, mod_.t_v4f32_, {src(1, exec16), src(2, exec16)}, exec16), exec16); break;
                case OP_MAX: write_dst(i, insn.ops[0], mod_.ext(GLSL_FMax, mod_.t_v4f32_, {src(1, exec16), src(2, exec16)}, exec16), exec16); break;
                case OP_FRC: write_dst(i, insn.ops[0], mod_.ext(GLSL_Fract, mod_.t_v4f32_, {src(1, exec16)}, exec16), exec16); break;
                case OP_ABS: write_dst(i, insn.ops[0], mod_.ext(GLSL_FAbs, mod_.t_v4f32_, {src(1, exec16)}, exec16), exec16); break;
                case OP_SGN: write_dst(i, insn.ops[0], mod_.ext(GLSL_FSign, mod_.t_v4f32_, {src(1, exec16)}, exec16), exec16); break;
                case OP_LRP: write_dst(i, insn.ops[0], mod_.ext(GLSL_FMix, mod_.t_v4f32_, {src(3, exec16), src(2, exec16), src(1, exec16)}, exec16), exec16); break;

                case OP_RCP: {
                    uint32_t sx = mod_.extract(mod_.t_f32_, src(1, false), 0);
                    uint32_t q  = mod_.binop(SpvOpFDiv, mod_.t_f32_, mod_.const_f32(1.0f), sx);
                    uint32_t cl = mod_.ext(GLSL_NClamp, mod_.t_f32_, {q, mod_.const_f32(-1e20f), mod_.const_f32(1e20f)});
                    write_dst(i, insn.ops[0], mod_.splat_v4(cl), false);
                    break;
                }
                case OP_RSQ: {
                    uint32_t ax = mod_.ext(GLSL_FAbs, mod_.t_f32_, {mod_.extract(mod_.t_f32_, src(1, false), 0)});
                    uint32_t sa = mod_.ext(GLSL_NMax, mod_.t_f32_, {ax, mod_.const_f32(1.17549435e-38f)});
                    write_dst(i, insn.ops[0], mod_.splat_v4(mod_.ext(GLSL_InverseSqrt, mod_.t_f32_, {sa})), false);
                    break;
                }
                case OP_EXP:
                case OP_EXPP: {
                    uint32_t sx = mod_.extract(mod_.t_f32_, src(1, false), 0);
                    write_dst(i, insn.ops[0], mod_.splat_v4(mod_.ext(GLSL_Exp2, mod_.t_f32_, {sx})), false);
                    break;
                }
                case OP_LOG:
                case OP_LOGP: {
                    uint32_t ax = mod_.ext(GLSL_FAbs, mod_.t_f32_, {mod_.extract(mod_.t_f32_, src(1, false), 0)});
                    uint32_t sa = mod_.ext(GLSL_NMax, mod_.t_f32_, {ax, mod_.const_f32(1.17549435e-38f)});
                    write_dst(i, insn.ops[0], mod_.splat_v4(mod_.ext(GLSL_Log2, mod_.t_f32_, {sa})), false);
                    break;
                }
                case OP_POW: {
                    uint32_t x   = mod_.ext(GLSL_FAbs, mod_.t_f32_, {mod_.extract(mod_.t_f32_, src(1, false), 0)});
                    uint32_t y   = mod_.extract(mod_.t_f32_, src(2, false), 0);
                    uint32_t x0  = mod_.binop(SpvOpFOrdEqual, mod_.t_bool_, x, mod_.const_f32(0.0f));
                    uint32_t y0  = mod_.binop(SpvOpFOrdEqual, mod_.t_bool_, y, mod_.const_f32(0.0f));
                    uint32_t xy0 = mod_.binop(SpvOpLogicalAnd, mod_.t_bool_, x0, y0);
                    uint32_t safe_x = mod_.select_val(mod_.t_f32_, x0, mod_.const_f32(1.0f), x);
                    uint32_t pw  = mod_.ext(GLSL_Pow, mod_.t_f32_, {safe_x, y});
                    uint32_t rz  = mod_.select_val(mod_.t_f32_, x0, mod_.const_f32(0.0f), pw);
                    uint32_t fin = mod_.select_val(mod_.t_f32_, xy0, mod_.const_f32(1.0f), rz);
                    write_dst(i, insn.ops[0], mod_.splat_v4(fin), false);
                    break;
                }
                case OP_DP3: {
                    uint32_t a = src(1, exec16), b = src(2, exec16);
                    uint32_t a3 = mod_.shuffle(mod_.t_v3f32_, a, a, {0u, 1u, 2u}, exec16);
                    uint32_t b3 = mod_.shuffle(mod_.t_v3f32_, b, b, {0u, 1u, 2u}, exec16);
                    uint32_t dv = mod_.dot_fp(a3, b3, 3u, exec16);
                    write_dst(i, insn.ops[0], mod_.splat_v4(dv, exec16), exec16);
                    break;
                }
                case OP_DP4: {
                    uint32_t a = src(1, exec16), b = src(2, exec16);
                    write_dst(i, insn.ops[0], mod_.splat_v4(mod_.dot_fp(a, b, 4u, exec16), exec16), exec16);
                    break;
                }
                case OP_DP2ADD: {
                    uint32_t a = src(1, exec16), b = src(2, exec16), c = src(3, exec16);
                    uint32_t a2 = mod_.shuffle(mod_.t_v2f32_, a, a, {0u, 1u}, exec16);
                    uint32_t b2 = mod_.shuffle(mod_.t_v2f32_, b, b, {0u, 1u}, exec16);
                    uint32_t d  = mod_.dot_fp(a2, b2, 2u, exec16);
                    uint32_t s  = mod_.binop(SpvOpFAdd, mod_.t_f32_, d, mod_.extract(mod_.t_f32_, c, 0, exec16), exec16);
                    write_dst(i, insn.ops[0], mod_.splat_v4(s, exec16), exec16);
                    break;
                }
                case OP_SLT:
                case OP_SGE: {
                    const bool is_slt = (insn.op == OP_SLT);
                    const bool res16  = ps_.is_ps && !exempt_fp32 && fp16_.enabled && !fp16_.is_fp32_out[i];
                    uint32_t cnd = mod_.binop(is_slt ? SpvOpFOrdLessThan : SpvOpFOrdGreaterThanEqual,
                                              mod_.t_v4b_, src(1, exec16), src(2, exec16));
                    write_dst(i, insn.ops[0], mod_.select_val(mod_.t_v4f32_, cnd, o4, z4, res16), res16);
                    break;
                }
                case OP_CMP: {
                    bool cmp16 = ps_.is_ps && !exempt_fp32 && fp16_.enabled && !fp16_.is_fp32_sink_read[i][1] && !fp16_.is_fp32_out[i];
                    bool val16 = ps_.is_ps && !exempt_fp32 && fp16_.enabled && !fp16_.is_fp32_sink_def[i] && !fp16_.is_fp32_out[i];
                    uint32_t cnd = mod_.binop(SpvOpFOrdGreaterThanEqual, mod_.t_v4b_, src(1, cmp16), z4);
                    write_dst(i, insn.ops[0], mod_.select_val(mod_.t_v4f32_, cnd, src(2, val16), src(3, val16), val16), val16);
                    break;
                }
                case OP_CND: {
                    uint32_t cnd = mod_.binop(SpvOpFOrdGreaterThan, mod_.t_v4b_, src(1, exec16), mod_.const_v4f32_splat(0.5f));
                    write_dst(i, insn.ops[0], mod_.select_val(mod_.t_v4f32_, cnd, src(2, exec16), src(3, exec16), exec16), exec16);
                    break;
                }
                case OP_NRM: {
                    uint32_t v   = src(1, false);
                    uint32_t v3  = mod_.shuffle(mod_.t_v3f32_, v, v, {0u, 1u, 2u});
                    uint32_t l2  = mod_.dot_fp(v3, v3, 3u);
                    uint32_t gt  = mod_.binop(SpvOpFOrdGreaterThan, mod_.t_bool_, l2, mod_.const_f32(0.0f));
                    uint32_t sl2 = mod_.select_val(mod_.t_f32_, gt, l2, mod_.const_f32(1.0f));
                    uint32_t inv = mod_.select_val(mod_.t_f32_, gt, mod_.ext(GLSL_InverseSqrt, mod_.t_f32_, {sl2}), mod_.const_f32(0.0f));
                    uint32_t n3  = mod_.binop(SpvOpVectorTimesScalar, mod_.t_v3f32_, v3, inv);
                    write_dst(i, insn.ops[0], mod_.make_v4(
                        mod_.extract(mod_.t_f32_, n3, 0), mod_.extract(mod_.t_f32_, n3, 1),
                        mod_.extract(mod_.t_f32_, n3, 2), mod_.const_f32(1.0f)), false);
                    break;
                }
                case OP_LIT: {
                    uint32_t v   = src(1, false);
                    uint32_t vx  = mod_.extract(mod_.t_f32_, v, 0);
                    uint32_t vy  = mod_.extract(mod_.t_f32_, v, 1);
                    uint32_t vw  = mod_.extract(mod_.t_f32_, v, 3);
                    uint32_t ndl = mod_.ext(GLSL_FMax, mod_.t_f32_, {vx, mod_.const_f32(0.0f)});
                    uint32_t pos = mod_.binop(SpvOpFOrdGreaterThan, mod_.t_bool_, vx, mod_.const_f32(0.0f));
                    uint32_t base_s = mod_.ext(GLSL_FMax, mod_.t_f32_, {vy, mod_.const_f32(0.0f)});
                    uint32_t exp_s  = mod_.ext(GLSL_FClamp, mod_.t_f32_, {vw, mod_.const_f32(-128.0f), mod_.const_f32(128.0f)});
                    uint32_t bs0    = mod_.binop(SpvOpFOrdEqual, mod_.t_bool_, base_s, mod_.const_f32(0.0f));
                    uint32_t sb     = mod_.select_val(mod_.t_f32_, bs0, mod_.const_f32(1.0f), base_s);
                    uint32_t pw     = mod_.select_val(mod_.t_f32_, bs0, mod_.const_f32(0.0f), mod_.ext(GLSL_Pow, mod_.t_f32_, {sb, exp_s}));
                    uint32_t spec   = mod_.select_val(mod_.t_f32_, pos, pw, mod_.const_f32(0.0f));
                    write_dst(i, insn.ops[0], mod_.make_v4(mod_.const_f32(1.0f), ndl, spec, mod_.const_f32(1.0f)), false);
                    break;
                }
                case OP_DST: {
                    uint32_t a = src(1, exec16), b = src(2, exec16);
                    write_dst(i, insn.ops[0], mod_.make_v4(
                        mod_.const_f32(1.0f),
                        mod_.binop(SpvOpFMul, mod_.t_f32_, mod_.extract(mod_.t_f32_, a, 1, exec16), mod_.extract(mod_.t_f32_, b, 1, exec16), exec16),
                        mod_.extract(mod_.t_f32_, a, 2, exec16),
                        mod_.extract(mod_.t_f32_, b, 3, exec16), exec16), exec16);
                    break;
                }
                case OP_CRS: {
                    uint32_t a  = src(1, exec16), b = src(2, exec16);
                    uint32_t a3 = mod_.shuffle(mod_.t_v3f32_, a, a, {0u, 1u, 2u}, exec16);
                    uint32_t b3 = mod_.shuffle(mod_.t_v3f32_, b, b, {0u, 1u, 2u}, exec16);
                    uint32_t c3 = mod_.ext(GLSL_Cross, mod_.t_v3f32_, {a3, b3}, exec16);
                    write_dst(i, insn.ops[0], mod_.make_v4(
                        mod_.extract(mod_.t_f32_, c3, 0, exec16), mod_.extract(mod_.t_f32_, c3, 1, exec16),
                        mod_.extract(mod_.t_f32_, c3, 2, exec16), mod_.const_f32(0.0f), exec16), exec16);
                    break;
                }
                case OP_SINCOS: {
                    uint32_t ang = mod_.extract(mod_.t_f32_, src(1, false), 0);
                    uint32_t cs  = mod_.ext(GLSL_Cos, mod_.t_f32_, {ang});
                    uint32_t sn  = mod_.ext(GLSL_Sin, mod_.t_f32_, {ang});
                    write_dst(i, insn.ops[0], mod_.make_v4(cs, sn, mod_.const_f32(0.0f), mod_.const_f32(1.0f)), false);
                    break;
                }
                case OP_M4x4: emit_matrix_mul(i, insn, 4, 4); break;
                case OP_M4x3: emit_matrix_mul(i, insn, 3, 4); break;
                case OP_M3x4: emit_matrix_mul(i, insn, 4, 3); break;
                case OP_M3x3: emit_matrix_mul(i, insn, 3, 3); break;
                case OP_M3x2: emit_matrix_mul(i, insn, 2, 3); break;
                case OP_DSX:  write_dst(i, insn.ops[0], mod_.unop(SpvOpDPdx, mod_.t_v4f32_, src(1, false)), false); break;
                case OP_DSY:  write_dst(i, insn.ops[0], mod_.unop(SpvOpDPdy, mod_.t_v4f32_, src(1, false)), false); break;

                case OP_TEXLD:
                case OP_TEXLDL:
                case OP_TEXLDD:
                    if (insn.ops.size() < 3) { err = "TEX operands"; return false; }
                    emit_tex_sample(i, insn);
                    break;

                case OP_TEXKILL: {
                    const Operand &opr = insn.ops[0];
                    const uint32_t wm = decode_wmask(opr.token);
                    uint32_t v = read_src(i, opr, (wm == 0xFu || wm == 0x7u) ? 7u : (wm ? wm : 7u), false);
                    uint32_t kill_cond = 0u;
                    if (wm == 0xFu || wm == 0x7u || wm == 0u) {
                        uint32_t v3 = mod_.shuffle(mod_.t_v3f32_, v, v, {0u, 1u, 2u});
                        uint32_t lt = mod_.binop(SpvOpFOrdLessThan, mod_.t_v3b_, v3, mod_.const_v3f32_splat(0.0f));
                        kill_cond = mod_.unop(SpvOpAny, mod_.t_bool_, lt);
                    } else {
                        std::vector<uint32_t> cs;
                        for (uint32_t b = 0; b < 4u; ++b) {
                            if (wm & (1u << b)) {
                                cs.push_back(mod_.binop(SpvOpFOrdLessThan, mod_.t_bool_,
                                                        mod_.extract(mod_.t_f32_, v, b), mod_.const_f32(0.0f)));
                            }
                        }
                        kill_cond = cs[0];
                        for (size_t k = 1; k < cs.size(); ++k) {
                            kill_cond = mod_.binop(SpvOpLogicalOr, mod_.t_bool_, kill_cond, cs[k]);
                        }
                    }
                    mod_.emit_kill_if(kill_cond);
                    break;
                }

                case OP_IF:
                case OP_IFC: {
                    uint32_t cond = (insn.op == OP_IF)
                        ? read_bool_const(insn.ops[0].rnum)
                        : emit_cmp_scalar(insn.spec, mod_.extract(mod_.t_f32_, src(0, false), 0), mod_.extract(mod_.t_f32_, src(1, false), 0));
                    CfEntry cf{};
                    cf.is_loop   = false;
                    cf.merge_lbl = mod_.alloc_id();
                    uint32_t then_lbl = mod_.alloc_id();
                    cf.else_lbl  = mod_.alloc_id();
                    emit_inst(mod_.sec_body_, SpvOpSelectionMerge, {cf.merge_lbl, 0u});
                    mod_.emit_cond_branch(cond, then_lbl, cf.else_lbl);
                    mod_.emit_label(then_lbl);
                    cf_stack_.push_back(cf);
                    break;
                }

                case OP_ELSE: {
                    if (!cf_stack_.empty() && !cf_stack_.back().is_loop) {
                        auto &cf = cf_stack_.back();
                        mod_.emit_branch(cf.merge_lbl);
                        cf.has_else = true;
                        mod_.emit_label(cf.else_lbl);
                    }
                    break;
                }

                case OP_ENDIF: {
                    if (!cf_stack_.empty() && !cf_stack_.back().is_loop) {
                        auto cf = cf_stack_.back();
                        cf_stack_.pop_back();
                        mod_.emit_branch(cf.merge_lbl);
                        if (!cf.has_else) {
                            mod_.emit_label(cf.else_lbl);
                            mod_.emit_branch(cf.merge_lbl);
                        }
                        mod_.emit_label(cf.merge_lbl);
                    }
                    break;
                }

                case OP_REP:
                case OP_LOOP: {
                    CfEntry cf{};
                    cf.is_loop   = true;
                    cf.is_rep    = (insn.op == OP_REP);
                    uint32_t hdr_lbl  = mod_.alloc_id();
                    uint32_t cond_lbl = mod_.alloc_id();
                    uint32_t body_lbl = mod_.alloc_id();
                    cf.cont_lbl  = mod_.alloc_id();
                    cf.merge_lbl = mod_.alloc_id();

                    uint32_t count_val = 0u;
                    if (cf.is_rep) {
                        count_val = read_int_const_x(insn.ops[0].rnum);
                    } else {
                        uint32_t start_v = 0u, step_v = 0u;
                        count_val = read_int_const_x(insn.ops[1].rnum, &start_v, &step_v);
                        cf.step_val = step_v;
                        if (aL_var_) mod_.store_var(aL_var_, start_v);
                    }
                    cf.iter_var = mod_.add_func_var(mod_.t_i32_, mod_.const_i32(0));
                    mod_.store_var(cf.iter_var, mod_.const_i32(0));

                    mod_.emit_branch(hdr_lbl);
                    mod_.emit_label(hdr_lbl);
                    emit_inst(mod_.sec_body_, SpvOpLoopMerge, {cf.merge_lbl, cf.cont_lbl, 0u});
                    mod_.emit_branch(cond_lbl);

                    mod_.emit_label(cond_lbl);
                    uint32_t iv = mod_.load_var(mod_.t_i32_, cf.iter_var);
                    uint32_t lt = mod_.binop(SpvOpSLessThan, mod_.t_bool_, iv, count_val);
                    mod_.emit_cond_branch(lt, body_lbl, cf.merge_lbl);

                    mod_.emit_label(body_lbl);
                    cf.else_lbl = hdr_lbl;
                    cf_stack_.push_back(cf);
                    break;
                }

                case OP_ENDREP:
                case OP_ENDLOOP: {
                    if (!cf_stack_.empty() && cf_stack_.back().is_loop) {
                        auto cf = cf_stack_.back();
                        cf_stack_.pop_back();
                        mod_.emit_branch(cf.cont_lbl);
                        mod_.emit_label(cf.cont_lbl);
                        uint32_t iv = mod_.load_var(mod_.t_i32_, cf.iter_var);
                        mod_.store_var(cf.iter_var, mod_.binop(SpvOpIAdd, mod_.t_i32_, iv, mod_.const_i32(1)));
                        if (!cf.is_rep && aL_var_) {
                            uint32_t al = mod_.load_var(mod_.t_i32_, aL_var_);
                            mod_.store_var(aL_var_, mod_.binop(SpvOpIAdd, mod_.t_i32_, al, cf.step_val));
                        }
                        mod_.emit_branch(cf.else_lbl);
                        mod_.emit_label(cf.merge_lbl);
                    }
                    break;
                }

                case OP_BREAK: {
                    for (auto it = cf_stack_.rbegin(); it != cf_stack_.rend(); ++it) {
                        if (it->is_loop) {
                            mod_.emit_branch(it->merge_lbl);
                            mod_.emit_label(mod_.alloc_id());
                            break;
                        }
                    }
                    break;
                }

                case OP_BREAKC: {
                    uint32_t merge_lbl = 0u;
                    for (auto it = cf_stack_.rbegin(); it != cf_stack_.rend(); ++it) {
                        if (it->is_loop) { merge_lbl = it->merge_lbl; break; }
                    }
                    if (merge_lbl) {
                        uint32_t cnd = emit_cmp_scalar(insn.spec,
                            mod_.extract(mod_.t_f32_, src(0, false), 0),
                            mod_.extract(mod_.t_f32_, src(1, false), 0));
                        uint32_t brk_lbl  = mod_.alloc_id();
                        uint32_t cont_lbl = mod_.alloc_id();
                        emit_inst(mod_.sec_body_, SpvOpSelectionMerge, {cont_lbl, 0u});
                        mod_.emit_cond_branch(cnd, brk_lbl, cont_lbl);
                        mod_.emit_label(brk_lbl);
                        mod_.emit_branch(merge_lbl);
                        mod_.emit_label(cont_lbl);
                    }
                    break;
                }

                default: {
                    char buf[64];
                    std::snprintf(buf, sizeof(buf), "unsupported SM3 opcode 0x%02X", insn.op);
                    err = buf;
                    return false;
                }
            }
        }
        return true;
    }

    void emit_vs_epilog() {
        uint32_t pos = mod_.const_v4f32(0, 0, 0, 1);
        uint32_t psize_val = 0u;
        if (ps_.major >= 3u) {
            bool pos_written = false;
            for (uint32_t i = 0; i < 16u; ++i) {
                if (!ps_.out_decls[i].declared) continue;
                const uint32_t u  = ps_.out_decls[i].usage;
                const uint32_t ui = ps_.out_decls[i].uindex;
                if (u == USAGE_POSITION && ui == 0u && vs_out_local_[i]) {
                    pos = mod_.load_var(mod_.t_v4f32_, vs_out_local_[i]);
                    pos_written = true;
                } else if (u == USAGE_PSIZE && ui == 0u && vs_out_local_[i]) {
                    psize_val = mod_.extract(mod_.t_f32_, mod_.load_var(mod_.t_v4f32_, vs_out_local_[i]), 0);
                } else if (vs_out_vars_[i] && vs_out_local_[i]) {
                    uint32_t loc = 0u;
                    bool is_col = semantic_to_user_loc(u, ui, &loc) && loc <= 1u;
                    mod_.store_var(vs_out_vars_[i], mod_.load_var(mod_.t_v4f32_, vs_out_local_[i], is_col));
                }
            }
            if (!pos_written && (ps_.output_mask & 1u) && vs_out_local_[0]) {
                pos = mod_.load_var(mod_.t_v4f32_, vs_out_local_[0]);
            }
        } else {
            if (vs_l_pos_) pos = mod_.load_var(mod_.t_v4f32_, vs_l_pos_);
            if (vs_writes_sm2_pts_ && vs_l_pts_) {
                psize_val = mod_.extract(mod_.t_f32_, mod_.load_var(mod_.t_v4f32_, vs_l_pts_), 0);
            }
            if (vs_out_vars_[14] && vs_l_d0_) mod_.store_var(vs_out_vars_[14], mod_.load_var(mod_.t_v4f32_, vs_l_d0_, true));
            if (vs_out_vars_[15] && vs_l_d1_) mod_.store_var(vs_out_vars_[15], mod_.load_var(mod_.t_v4f32_, vs_l_d1_, true));
            for (uint32_t i = 0; i < 8u; ++i) {
                if (vs_out_vars_[i] && vs_out_local_[i]) mod_.store_var(vs_out_vars_[i], mod_.load_var(mod_.t_v4f32_, vs_out_local_[i]));
            }
        }

        if (vs_out_psize_) {
            if (!psize_val && vs_in_psize_idx_ >= 0 && vs_in_local_[vs_in_psize_idx_]) {
                psize_val = mod_.extract(mod_.t_f32_, mod_.load_var(mod_.t_v4f32_, vs_in_local_[vs_in_psize_idx_]), 0);
            }
            if (!psize_val) psize_val = mod_.load_pc(10u, mod_.t_f32_);
            uint32_t pmax = mod_.load_pc(11u, mod_.t_f32_);
            uint32_t cl_ps = mod_.ext(GLSL_NClamp, mod_.t_f32_, {psize_val, mod_.const_f32(1.0f), pmax});
            mod_.store_var(vs_out_psize_, cl_ps);
        }

        if (vs_out_clip_ && ubo_var_) {
            uint32_t cmask = mod_.load_pc(9u, mod_.t_u32_);
            for (uint32_t k = 0; k < 6u; ++k) {
                uint32_t sh  = mod_.binop(SpvOpShiftRightLogical, mod_.t_u32_, cmask, mod_.const_u32(k));
                uint32_t bit = mod_.binop(SpvOpBitwiseAnd, mod_.t_u32_, sh, mod_.const_u32(1u));
                uint32_t en  = mod_.binop(SpvOpINotEqual, mod_.t_bool_, bit, mod_.const_u32(0u));
                uint32_t p_ptr = mod_.alloc_id();
                emit_inst(mod_.sec_body_, SpvOpAccessChain, {
                    mod_.ptr_type(SC_Uniform, mod_.t_v4f32_), p_ptr, ubo_var_,
                    mod_.const_i32(2), mod_.const_i32(static_cast<int32_t>(k))
                });
                uint32_t plane = mod_.load_var(mod_.t_v4f32_, p_ptr);
                uint32_t dist  = mod_.binop(SpvOpDot, mod_.t_f32_, pos, plane);
                uint32_t out_d = mod_.select_val(mod_.t_f32_, en, dist, mod_.const_f32(1.0f));
                uint32_t c_ptr = mod_.alloc_id();
                emit_inst(mod_.sec_body_, SpvOpAccessChain, {
                    mod_.ptr_type(SC_Output, mod_.t_f32_), c_ptr, vs_out_clip_,
                    mod_.const_i32(static_cast<int32_t>(k))
                });
                mod_.store_var(c_ptr, out_d);
            }
        }

        /* Half-pixel D3D9 offset + optional sub-pixel jitter (negative VP keeps +Y up) */
        uint32_t inv_vp = mod_.load_pc(0u, mod_.t_v2f32_);
        uint32_t jit    = mod_.load_pc(3u, mod_.t_v2f32_);
        uint32_t ox = mod_.binop(SpvOpFAdd, mod_.t_f32_, mod_.extract(mod_.t_f32_, inv_vp, 0), mod_.extract(mod_.t_f32_, jit, 0));
        uint32_t ny = mod_.unop(SpvOpFNegate, mod_.t_f32_, mod_.extract(mod_.t_f32_, inv_vp, 1));
        uint32_t oy = mod_.binop(SpvOpFAdd, mod_.t_f32_, ny, mod_.extract(mod_.t_f32_, jit, 1));
        uint32_t pw = mod_.extract(mod_.t_f32_, pos, 3);
        uint32_t px = mod_.binop(SpvOpFAdd, mod_.t_f32_, mod_.extract(mod_.t_f32_, pos, 0), mod_.binop(SpvOpFMul, mod_.t_f32_, ox, pw));
        uint32_t py = mod_.binop(SpvOpFAdd, mod_.t_f32_, mod_.extract(mod_.t_f32_, pos, 1), mod_.binop(SpvOpFMul, mod_.t_f32_, oy, pw));
        pos = mod_.make_v4(px, py, mod_.extract(mod_.t_f32_, pos, 2), pw);
        mod_.store_var(vs_out_pos_, pos);
    }

    void emit_ps_epilog(bool emit_depth) {
        if ((ps_.output_mask & 1u) && ps_l_c_[0]) {
            emit_spec_alpha_test(mod_, 0u, ps_l_c_[0]);
        }

        for (uint32_t i = 0; i < 4u; ++i) {
            if (ps_out_vars_[i] && ps_l_c_[i]) {
                bool fp16 = !opts_.disable_fp16 && !fp16_.is_water_cube_ps &&
                            !fp16_.has_conservative_cf_rel &&
                            (((opts_.ps_fp32_rt_mask >> i) & 1u) == 0u);
                uint32_t val = mod_.load_var(mod_.t_v4f32_, ps_l_c_[i], fp16);
                if ((opts_.ps_fp16_rt_clamp_mask >> i) & 1u) {
                    val = mod_.ext(GLSL_NClamp, mod_.t_v4f32_,
                                   {val, mod_.const_v4f32_splat(-65504.0f), mod_.const_v4f32_splat(65504.0f)});
                } else if ((opts_.ps_fp32_rt_mask >> i) & 1u) {
                    val = mod_.ext(GLSL_NClamp, mod_.t_v4f32_,
                                   {val, mod_.const_v4f32_splat(-1e30f), mod_.const_v4f32_splat(1e30f)});
                }
                if (i == 0u) {
                    val = emit_maybe_ps_srgb_encode(mod_, val);
                }
                mod_.store_var(ps_out_vars_[i], val);
            }
        }
        if (emit_depth && ps_out_depth_var_ && ps_l_depth_) {
            mod_.store_var(ps_out_depth_var_, mod_.extract(mod_.t_f32_, mod_.load_var(mod_.t_v4f32_, ps_l_depth_), 0));
        }
    }
};

/* ============================================================================
 * Built-in Helper SPIR-V Shaders
 * ============================================================================ */
static uint32_t load_ubo_c(SpvModule &m, uint32_t ubo, int32_t reg) {
    uint32_t ptr = m.alloc_id();
    emit_inst(m.sec_body_, SpvOpAccessChain, {m.ptr_type(SC_Uniform, m.t_v4f32_), ptr, ubo, m.const_i32(0), m.const_i32(reg)});
    return m.load_var(m.t_v4f32_, ptr);
}

static uint32_t sample_2d_lod0(SpvModule &m, uint32_t si, uint32_t uv, bool fp16) {
    uint32_t id = m.alloc_id();
    emit_inst(m.sec_body_, SpvOpImageSampleExplicitLod, {m.t_v4f32_, id, si, uv, ImgOpLod, m.const_f32(0.0f)});
    m.relaxed(id, fp16);
    return id;
}

static uint32_t rgb_luma(SpvModule &m, uint32_t c, bool fp16) {
    uint32_t r = m.extract(m.t_f32_, c, 0, fp16);
    uint32_t g = m.extract(m.t_f32_, c, 1, fp16);
    uint32_t b = m.extract(m.t_f32_, c, 2, fp16);
    uint32_t rb = m.binop(SpvOpFMul, m.t_f32_, m.binop(SpvOpFAdd, m.t_f32_, r, b, fp16), m.const_f32(0.5f), fp16);
    return m.binop(SpvOpFAdd, m.t_f32_, g, rb, fp16);
}

static uint32_t rgb_to_ycocg(SpvModule &m, uint32_t c, bool fp16) {
    uint32_t r = m.extract(m.t_f32_, c, 0, fp16);
    uint32_t g = m.extract(m.t_f32_, c, 1, fp16);
    uint32_t b = m.extract(m.t_f32_, c, 2, fp16);
    uint32_t q = m.const_f32(0.25f), h = m.const_f32(0.5f);
    uint32_t rb = m.binop(SpvOpFAdd, m.t_f32_, r, b, fp16);
    uint32_t y  = m.binop(SpvOpFAdd, m.t_f32_, m.binop(SpvOpFMul, m.t_f32_, rb, q, fp16), m.binop(SpvOpFMul, m.t_f32_, g, h, fp16), fp16);
    uint32_t co = m.binop(SpvOpFMul, m.t_f32_, m.binop(SpvOpFSub, m.t_f32_, r, b, fp16), h, fp16);
    uint32_t cg = m.binop(SpvOpFSub, m.t_f32_, m.binop(SpvOpFMul, m.t_f32_, g, h, fp16), m.binop(SpvOpFMul, m.t_f32_, rb, q, fp16), fp16);
    return m.make_v3(y, co, cg, fp16);
}

static uint32_t ycocg_to_rgb(SpvModule &m, uint32_t ycc, bool fp16) {
    uint32_t y  = m.extract(m.t_f32_, ycc, 0, fp16);
    uint32_t co = m.extract(m.t_f32_, ycc, 1, fp16);
    uint32_t cg = m.extract(m.t_f32_, ycc, 2, fp16);
    uint32_t t  = m.binop(SpvOpFSub, m.t_f32_, y, cg, fp16);
    uint32_t r  = m.binop(SpvOpFAdd, m.t_f32_, t, co, fp16);
    uint32_t g  = m.binop(SpvOpFAdd, m.t_f32_, y, cg, fp16);
    uint32_t b  = m.binop(SpvOpFSub, m.t_f32_, t, co, fp16);
    return m.ext(GLSL_NClamp, m.t_v3f32_, {m.make_v3(r, g, b, fp16), m.const_v3f32_splat(0.0f), m.const_v3f32_splat(1.0f)}, fp16);
}

static void build_vs_passthru_rhw(std::vector<uint32_t> &out, bool fp16) {
    SpvModule m(fp16);
    uint32_t in_pos = m.add_global_var(SC_Input, m.t_v4f32_); m.decorate(in_pos, DecLocation, 0u);
    uint32_t in_c0  = m.add_global_var(SC_Input, m.t_v4f32_); m.decorate(in_c0, DecLocation, 1u);
    uint32_t in_c1  = m.add_global_var(SC_Input, m.t_v4f32_); m.decorate(in_c1, DecLocation, 2u);
    uint32_t in_t[4];
    for (uint32_t k = 0; k < 4u; ++k) { in_t[k] = m.add_global_var(SC_Input, m.t_v4f32_); m.decorate(in_t[k], DecLocation, 3u + k); }

    uint32_t o_pos = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_pos, DecBuiltIn, BuiltInPosition);
    uint32_t o_psz = m.add_global_var(SC_Output, m.t_f32_);   m.decorate(o_psz, DecBuiltIn, BuiltInPointSize);
    uint32_t o_c0  = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_c0, DecLocation, 0u); m.relaxed(o_c0, fp16);
    uint32_t o_c1  = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_c1, DecLocation, 1u); m.relaxed(o_c1, fp16);
    uint32_t o_t[4];
    for (uint32_t k = 0; k < 4u; ++k) { o_t[k] = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_t[k], DecLocation, 2u + k); }

    uint32_t p = m.load_var(m.t_v4f32_, in_pos);
    uint32_t inv_vp = m.load_pc(0u, m.t_v2f32_);
    uint32_t f05 = m.const_f32(0.5f), f1 = m.const_f32(1.0f), f2 = m.const_f32(2.0f);
    uint32_t nx = m.binop(SpvOpFSub, m.t_f32_, m.binop(SpvOpFMul, m.t_f32_, m.binop(SpvOpFMul, m.t_f32_, m.binop(SpvOpFAdd, m.t_f32_, m.extract(m.t_f32_, p, 0), f05), f2), m.extract(m.t_f32_, inv_vp, 0)), f1);
    uint32_t ny = m.binop(SpvOpFSub, m.t_f32_, f1, m.binop(SpvOpFMul, m.t_f32_, m.binop(SpvOpFMul, m.t_f32_, m.binop(SpvOpFAdd, m.t_f32_, m.extract(m.t_f32_, p, 1), f05), f2), m.extract(m.t_f32_, inv_vp, 1)));
    uint32_t rhw = m.extract(m.t_f32_, p, 3);
    uint32_t gt  = m.binop(SpvOpFOrdGreaterThan, m.t_bool_, m.ext(GLSL_FAbs, m.t_f32_, {rhw}), m.const_f32(1e-6f));
    uint32_t safe_r = m.select_val(m.t_f32_, gt, rhw, f1);
    uint32_t w   = m.select_val(m.t_f32_, gt, m.binop(SpvOpFDiv, m.t_f32_, f1, safe_r), f1);
    m.store_var(o_pos, m.make_v4(m.binop(SpvOpFMul, m.t_f32_, nx, w), m.binop(SpvOpFMul, m.t_f32_, ny, w), m.binop(SpvOpFMul, m.t_f32_, m.extract(m.t_f32_, p, 2), w), w));
    m.store_var(o_psz, m.ext(GLSL_NClamp, m.t_f32_, {m.load_pc(10u, m.t_f32_), f1, m.load_pc(11u, m.t_f32_)}));
    uint32_t vs_flags = m.load_pc(1u, m.t_u32_);
    uint32_t no_diff  = m.binop(SpvOpINotEqual, m.t_bool_,
        m.binop(SpvOpBitwiseAnd, m.t_u32_, vs_flags, m.const_u32(1u)), m.const_u32(0u));
    uint32_t v_c0     = m.load_var(m.t_v4f32_, in_c0, fp16);
    uint32_t white4   = m.const_v4f32_splat(1.0f);
    uint32_t b_white4 = m.make_v4_bool(no_diff, no_diff, no_diff, no_diff);
    m.store_var(o_c0, m.select_val(m.t_v4f32_, b_white4, white4, v_c0, fp16));
    m.store_var(o_c1, m.load_var(m.t_v4f32_, in_c1, fp16));
    for (uint32_t k = 0; k < 4u; ++k) m.store_var(o_t[k], m.load_var(m.t_v4f32_, in_t[k]));
    m.finalize(EM_Vertex, out);
}

static void build_vs_fullscreen_or_stretch(std::vector<uint32_t> &out, bool stretch, bool fp16) {
    SpvModule m(fp16);
    uint32_t vid   = m.add_global_var(SC_Input, m.t_u32_);     m.decorate(vid, DecBuiltIn, BuiltInVertexIndex);
    uint32_t o_pos = m.add_global_var(SC_Output, m.t_v4f32_);  m.decorate(o_pos, DecBuiltIn, BuiltInPosition);
    uint32_t o_uv  = m.add_global_var(SC_Output, m.t_v4f32_);  m.decorate(o_uv, DecLocation, 2u);
    uint32_t ubo   = stretch ? m.add_ubo(0u, 0u, 1u) : 0u;

    uint32_t id   = m.load_var(m.t_u32_, vid);
    uint32_t ux_u = m.binop(SpvOpBitwiseAnd, m.t_u32_, m.binop(SpvOpShiftLeftLogical, m.t_u32_, id, m.const_u32(1u)), m.const_u32(2u));
    uint32_t uy_u = m.binop(SpvOpBitwiseAnd, m.t_u32_, id, m.const_u32(2u));
    uint32_t qx   = m.unop(SpvOpConvertSToF, m.t_f32_, ux_u);
    uint32_t qy   = m.unop(SpvOpConvertSToF, m.t_f32_, uy_u);
    uint32_t f1   = m.const_f32(1.0f), f2 = m.const_f32(2.0f);
    uint32_t ndcx = m.binop(SpvOpFSub, m.t_f32_, m.binop(SpvOpFMul, m.t_f32_, qx, f2), f1);
    uint32_t ndcy = m.binop(SpvOpFSub, m.t_f32_, f1, m.binop(SpvOpFMul, m.t_f32_, qy, f2));
    m.store_var(o_pos, m.make_v4(ndcx, ndcy, m.const_f32(0.0f), f1));

    if (stretch) {
        uint32_t r = load_ubo_c(m, ubo, 0);
        uint32_t uvx = m.binop(SpvOpFAdd, m.t_f32_, m.extract(m.t_f32_, r, 0), m.binop(SpvOpFMul, m.t_f32_, qx, m.extract(m.t_f32_, r, 2)));
        uint32_t uvy = m.binop(SpvOpFAdd, m.t_f32_, m.extract(m.t_f32_, r, 1), m.binop(SpvOpFMul, m.t_f32_, qy, m.extract(m.t_f32_, r, 3)));
        m.store_var(o_uv, m.make_v4(uvx, uvy, m.const_f32(0.0f), f1));
    } else {
        m.store_var(o_uv, m.make_v4(qx, qy, m.const_f32(0.0f), f1));
    }
    m.finalize(EM_Vertex, out);
}

static void build_fs_blit_copy(std::vector<uint32_t> &out, bool fp16) {
    SpvModule m(fp16);
    uint32_t in_uv = m.add_global_var(SC_Input, m.t_v4f32_); m.decorate(in_uv, DecLocation, 2u);
    uint32_t o_col = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_col, DecLocation, 0u); m.relaxed(o_col, fp16);
    uint32_t samp  = m.add_sampler(1u, 0u, Dim2D);
    uint32_t uv4   = m.load_var(m.t_v4f32_, in_uv);
    uint32_t uv2   = m.shuffle(m.t_v2f32_, uv4, uv4, {0u, 1u});
    uint32_t si    = m.load_var(m.sampled_img_type(Dim2D), samp);
    uint32_t col   = m.alloc_id();
    emit_inst(m.sec_body_, SpvOpImageSampleImplicitLod, {m.t_v4f32_, col, si, uv2});
    m.relaxed(col, fp16);
    uint32_t out4  = m.make_v4(m.extract(m.t_f32_, col, 0, fp16), m.extract(m.t_f32_, col, 1, fp16),
                               m.extract(m.t_f32_, col, 2, fp16), m.extract(m.t_f32_, col, 3, fp16), fp16);
    m.store_var(o_col, emit_maybe_ps_srgb_encode(m, out4));
    m.finalize(EM_Fragment, out);
}

static void build_fs_sgsr_v1_5tap(std::vector<uint32_t> &out, bool fp16) {
    SpvModule m(fp16);
    uint32_t in_uv = m.add_global_var(SC_Input, m.t_v4f32_); m.decorate(in_uv, DecLocation, 2u);
    uint32_t o_col = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_col, DecLocation, 0u); m.relaxed(o_col, fp16);
    uint32_t ubo   = m.add_ubo(0u, 1u, 1u);
    uint32_t samp  = m.add_sampler(1u, 0u, Dim2D);

    uint32_t params = load_ubo_c(m, ubo, 0);
    uint32_t inv_w  = m.extract(m.t_f32_, params, 0);
    uint32_t inv_h  = m.extract(m.t_f32_, params, 1);
    uint32_t sharp  = m.extract(m.t_f32_, params, 2, fp16);
    uint32_t eth    = m.extract(m.t_f32_, params, 3, fp16);

    uint32_t uv4 = m.load_var(m.t_v4f32_, in_uv);
    uint32_t uv  = m.shuffle(m.t_v2f32_, uv4, uv4, {0u, 1u});
    uint32_t si  = m.load_var(m.sampled_img_type(Dim2D), samp);
    auto tap = [&](float ox, float oy) -> uint32_t {
        uint32_t o  = m.make_v2(m.binop(SpvOpFMul, m.t_f32_, inv_w, m.const_f32(ox)),
                                m.binop(SpvOpFMul, m.t_f32_, inv_h, m.const_f32(oy)));
        uint32_t c  = m.binop(SpvOpFAdd, m.t_v2f32_, uv, o);
        uint32_t id = m.alloc_id();
        emit_inst(m.sec_body_, SpvOpImageSampleImplicitLod, {m.t_v4f32_, id, si, c});
        m.relaxed(id, fp16);
        return id;
    };
    uint32_t c  = tap(0.0f, 0.0f);
    uint32_t tN = tap(0.0f, -0.5f), tS = tap(0.0f, 0.5f), tW = tap(-0.5f, 0.0f), tE = tap(0.5f, 0.0f);

    uint32_t lC = rgb_luma(m, c, fp16), lN = rgb_luma(m, tN, fp16), lS = rgb_luma(m, tS, fp16), lW = rgb_luma(m, tW, fp16), lE = rgb_luma(m, tE, fp16);
    uint32_t lmin = m.ext(GLSL_FMin, m.t_f32_, {lC, m.ext(GLSL_FMin, m.t_f32_, {m.ext(GLSL_FMin, m.t_f32_, {lN, lS}, fp16), m.ext(GLSL_FMin, m.t_f32_, {lW, lE}, fp16)}, fp16)}, fp16);
    uint32_t lmax = m.ext(GLSL_FMax, m.t_f32_, {lC, m.ext(GLSL_FMax, m.t_f32_, {m.ext(GLSL_FMax, m.t_f32_, {lN, lS}, fp16), m.ext(GLSL_FMax, m.t_f32_, {lW, lE}, fp16)}, fp16)}, fp16);
    uint32_t edge = m.binop(SpvOpFSub, m.t_f32_, lmax, lmin, fp16);
    uint32_t avg  = m.binop(SpvOpVectorTimesScalar, m.t_v4f32_,
        m.binop(SpvOpFAdd, m.t_v4f32_, m.binop(SpvOpFAdd, m.t_v4f32_, tN, tS, fp16), m.binop(SpvOpFAdd, m.t_v4f32_, tW, tE, fp16), fp16),
        m.const_f32(0.25f), fp16);
    uint32_t hp   = m.binop(SpvOpFSub, m.t_v4f32_, c, avg, fp16);
    uint32_t wgt  = m.ext(GLSL_FClamp, m.t_f32_, {m.binop(SpvOpFMul, m.t_f32_, sharp, m.binop(SpvOpFSub, m.t_f32_, m.const_f32(1.0f), m.binop(SpvOpFDiv, m.t_f32_, edge, m.ext(GLSL_FMax, m.t_f32_, {eth, m.const_f32(0.01f)}, fp16), fp16), fp16), fp16), m.const_f32(0.0f), m.const_f32(1.5f)}, fp16);
    uint32_t outc = m.binop(SpvOpFAdd, m.t_v4f32_, c, m.binop(SpvOpVectorTimesScalar, m.t_v4f32_, hp, wgt, fp16), fp16);
    uint32_t nmin = m.ext(GLSL_FMin, m.t_v4f32_, {c, m.ext(GLSL_FMin, m.t_v4f32_, {m.ext(GLSL_FMin, m.t_v4f32_, {tN, tS}, fp16), m.ext(GLSL_FMin, m.t_v4f32_, {tW, tE}, fp16)}, fp16)}, fp16);
    uint32_t nmax = m.ext(GLSL_FMax, m.t_v4f32_, {c, m.ext(GLSL_FMax, m.t_v4f32_, {m.ext(GLSL_FMax, m.t_v4f32_, {tN, tS}, fp16), m.ext(GLSL_FMax, m.t_v4f32_, {tW, tE}, fp16)}, fp16)}, fp16);
    uint32_t clmp = m.ext(GLSL_FClamp, m.t_v4f32_, {outc, nmin, nmax}, fp16);
    m.store_var(o_col, m.make_v4(m.extract(m.t_f32_, clmp, 0, fp16), m.extract(m.t_f32_, clmp, 1, fp16),
                                 m.extract(m.t_f32_, clmp, 2, fp16), m.const_f32(1.0f), fp16));
    m.finalize(EM_Fragment, out);
}

static void build_fs_null(std::vector<uint32_t> &out, bool fp16) {
    SpvModule m(fp16);
    m.finalize(EM_Fragment, out);
}

static void build_fs_vcol(std::vector<uint32_t> &out, bool fp16) {
    SpvModule m(fp16);
    uint32_t in_c0 = m.add_global_var(SC_Input, m.t_v4f32_);  m.decorate(in_c0, DecLocation, 0u); m.relaxed(in_c0, fp16);
    uint32_t o_col = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_col, DecLocation, 0u); m.relaxed(o_col, fp16);
    m.store_var(o_col, emit_maybe_ps_srgb_encode(m, m.load_var(m.t_v4f32_, in_c0, fp16)));
    m.finalize(EM_Fragment, out);
}

static void build_fs_white(std::vector<uint32_t> &out, bool fp16) {
    SpvModule m(fp16);
    uint32_t o_col = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_col, DecLocation, 0u); m.relaxed(o_col, fp16);
    m.store_var(o_col, emit_maybe_ps_srgb_encode(m, m.const_v4f32_splat(1.0f)));
    m.finalize(EM_Fragment, out);
}

static void build_fs_local_copy(std::vector<uint32_t> &out, bool fp16) {
    SpvModule m(fp16);
    uint32_t o_col = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_col, DecLocation, 0u); m.relaxed(o_col, fp16);
    uint32_t ia    = m.add_input_attachment(2u, 1u, fp16, 0u);
    uint32_t img   = m.load_var(m.subpass_img_type(), ia);
    uint32_t col   = m.alloc_id();
    emit_inst(m.sec_body_, SpvOpImageRead, {m.t_v4f32_, col, img, m.const_v2i32(0, 0)});
    m.relaxed(col, fp16);
    m.store_var(o_col, col);
    m.finalize(EM_Fragment, out);
}

/* Single-pass depth-aware mobile DoF replacement for CPostEffectFunctorRenderHexDOFBase@ktgl */
static void build_fs_hex_dof_fast(std::vector<uint32_t> &out, bool fp16) {
    SpvModule m(fp16);
    uint32_t in_uv  = m.add_global_var(SC_Input, m.t_v4f32_);  m.decorate(in_uv, DecLocation, 2u);
    uint32_t o_col  = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_col, DecLocation, 0u); m.relaxed(o_col, fp16);
    uint32_t ubo    = m.add_ubo(0u, 1u, 1u); /* c0={inv_w, inv_h, focus_z, blur_radius} */
    uint32_t s_col  = m.add_sampler(1u, 0u, Dim2D);
    uint32_t s_dep  = m.add_sampler(1u, 1u, Dim2D);

    uint32_t p0    = load_ubo_c(m, ubo, 0);
    uint32_t iw    = m.extract(m.t_f32_, p0, 0);
    uint32_t ih    = m.extract(m.t_f32_, p0, 1);
    uint32_t focus = m.extract(m.t_f32_, p0, 2);
    uint32_t scale = m.extract(m.t_f32_, p0, 3);

    uint32_t uv4   = m.load_var(m.t_v4f32_, in_uv);
    uint32_t uv    = m.shuffle(m.t_v2f32_, uv4, uv4, {0u, 1u});
    uint32_t sc    = m.load_var(m.sampled_img_type(Dim2D), s_col);
    uint32_t sd    = m.load_var(m.sampled_img_type(Dim2D), s_dep);

    /* Strict FP32 depth read for CoC computation */
    uint32_t dval  = m.extract(m.t_f32_, sample_2d_lod0(m, sd, uv, false), 0);
    uint32_t coc   = m.ext(GLSL_NClamp, m.t_f32_, {
        m.binop(SpvOpFMul, m.t_f32_, m.ext(GLSL_FAbs, m.t_f32_, {m.binop(SpvOpFSub, m.t_f32_, dval, focus)}), scale),
        m.const_f32(0.0f), m.const_f32(1.0f)});

    uint32_t c0 = sample_2d_lod0(m, sc, uv, fp16);
    static const float kHex[4][2] = {{1.0f, 0.0f}, {-1.0f, 0.0f}, {0.5f, 0.866f}, {-0.5f, -0.866f}};
    uint32_t acc = c0;
    for (int i = 0; i < 4; ++i) {
        uint32_t r_off = m.make_v2(
            m.binop(SpvOpFMul, m.t_f32_, iw, m.binop(SpvOpFMul, m.t_f32_, coc, m.const_f32(kHex[i][0] * 2.0f))),
            m.binop(SpvOpFMul, m.t_f32_, ih, m.binop(SpvOpFMul, m.t_f32_, coc, m.const_f32(kHex[i][1] * 2.0f))));
        uint32_t tuv = m.ext(GLSL_NClamp, m.t_v2f32_, {m.binop(SpvOpFAdd, m.t_v2f32_, uv, r_off),
                                                       m.const_v2f32(0.0f, 0.0f), m.const_v2f32(1.0f, 1.0f)});
        acc = m.binop(SpvOpFAdd, m.t_v4f32_, acc, sample_2d_lod0(m, sc, tuv, fp16), fp16);
    }
    uint32_t blurred = m.binop(SpvOpVectorTimesScalar, m.t_v4f32_, acc, m.const_f32(0.2f), fp16);
    uint32_t out_c   = m.ext(GLSL_FMix, m.t_v4f32_, {c0, blurred, m.splat_v4(coc, fp16)}, fp16);
    m.store_var(o_col, out_c);
    m.finalize(EM_Fragment, out);
}

static void build_fs_sgsr2_convert(std::vector<uint32_t> &out) {
    SpvModule m(false);
    uint32_t in_uv = m.add_global_var(SC_Input, m.t_v4f32_);  m.decorate(in_uv, DecLocation, 2u);
    uint32_t o_md  = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_md, DecLocation, 0u);
    uint32_t ubo   = m.add_ubo(0u, 1u, 6u);
    uint32_t d_sam = m.add_sampler(1u, 0u, Dim2D);

    uint32_t c0 = load_ubo_c(m, ubo, 0);
    uint32_t m0 = load_ubo_c(m, ubo, 1);
    uint32_t m1 = load_ubo_c(m, ubo, 2);
    uint32_t m2 = load_ubo_c(m, ubo, 3);
    uint32_t m3 = load_ubo_c(m, ubo, 4);
    uint32_t c5 = load_ubo_c(m, ubo, 5);
    uint32_t cur_jit = m.shuffle(m.t_v2f32_, c5, c5, {0u, 1u});
    uint32_t uvs_raw = m.shuffle(m.t_v2f32_, c5, c5, {2u, 3u});
    uint32_t uvs_ok  = m.binop(SpvOpFOrdGreaterThan, m.t_v2b_, uvs_raw, m.const_v2f32(0.0f, 0.0f));
    uint32_t uv_s    = m.select_val(m.t_v2f32_, uvs_ok, uvs_raw, m.const_v2f32(1.0f, 1.0f));
    uint32_t iw = m.extract(m.t_f32_, c0, 0);
    uint32_t ih = m.extract(m.t_f32_, c0, 1);
    uint32_t cut = m.extract(m.t_f32_, c0, 2);
    uint32_t uv_max = m.binop(SpvOpFSub, m.t_v2f32_, uv_s,
        m.binop(SpvOpFMul, m.t_v2f32_, m.binop(SpvOpFMul, m.t_v2f32_, m.make_v2(iw, ih), uv_s), m.const_v2f32(0.5f, 0.5f)));

    uint32_t uv4 = m.load_var(m.t_v4f32_, in_uv);
    uint32_t uv  = m.shuffle(m.t_v2f32_, uv4, uv4, {0u, 1u});
    uint32_t si  = m.load_var(m.sampled_img_type(Dim2D), d_sam);

    auto samp_scaled_d = [&](uint32_t vp_uv) -> uint32_t {
        uint32_t suv = m.ext(GLSL_NClamp, m.t_v2f32_, {m.binop(SpvOpFMul, m.t_v2f32_, vp_uv, uv_s), m.const_v2f32(0.0f, 0.0f), uv_max});
        return m.extract(m.t_f32_, sample_2d_lod0(m, si, suv, false), 0);
    };
    uint32_t min_d   = samp_scaled_d(uv);
    uint32_t best_uv = uv;
    static const int kCross4[4][2] = {{0, -1}, {0, 1}, {-1, 0}, {1, 0}};
    for (int i = 0; i < 4; ++i) {
        uint32_t n_uv = m.binop(SpvOpFAdd, m.t_v2f32_, uv, m.make_v2(
            m.binop(SpvOpFMul, m.t_f32_, iw, m.const_f32(static_cast<float>(kCross4[i][0]))),
            m.binop(SpvOpFMul, m.t_f32_, ih, m.const_f32(static_cast<float>(kCross4[i][1])))));
        uint32_t nd = samp_scaled_d(n_uv);
        uint32_t closer = m.binop(SpvOpFOrdLessThan, m.t_bool_, nd, min_d);
        min_d   = m.select_val(m.t_f32_, closer, nd, min_d);
        best_uv = m.select_val(m.t_v2f32_, m.make_v2_bool(closer, closer), n_uv, best_uv);
    }

    uint32_t unjit_best = m.binop(SpvOpFSub, m.t_v2f32_, best_uv, cur_jit);
    uint32_t ndc_x = m.binop(SpvOpFSub, m.t_f32_, m.binop(SpvOpFMul, m.t_f32_, m.extract(m.t_f32_, unjit_best, 0), m.const_f32(2.0f)), m.const_f32(1.0f));
    uint32_t ndc_y = m.binop(SpvOpFSub, m.t_f32_, m.const_f32(1.0f), m.binop(SpvOpFMul, m.t_f32_, m.extract(m.t_f32_, unjit_best, 1), m.const_f32(2.0f)));
    uint32_t prev_c = m.binop(SpvOpFAdd, m.t_v4f32_,
        m.binop(SpvOpFAdd, m.t_v4f32_, m.binop(SpvOpVectorTimesScalar, m.t_v4f32_, m0, ndc_x),
                                       m.binop(SpvOpVectorTimesScalar, m.t_v4f32_, m1, ndc_y)),
        m.binop(SpvOpFAdd, m.t_v4f32_, m.binop(SpvOpVectorTimesScalar, m.t_v4f32_, m2, min_d), m3));
    uint32_t pw     = m.extract(m.t_f32_, prev_c, 3);
    uint32_t inv_w  = m.binop(SpvOpFDiv, m.t_f32_, m.const_f32(1.0f), m.ext(GLSL_NMax, m.t_f32_, {m.ext(GLSL_FAbs, m.t_f32_, {pw}), m.const_f32(1e-6f)}));
    uint32_t p_nx   = m.binop(SpvOpFMul, m.t_f32_, m.extract(m.t_f32_, prev_c, 0), inv_w);
    uint32_t p_ny   = m.binop(SpvOpFMul, m.t_f32_, m.extract(m.t_f32_, prev_c, 1), inv_w);
    uint32_t p_uvx  = m.binop(SpvOpFAdd, m.t_f32_, m.binop(SpvOpFMul, m.t_f32_, p_nx, m.const_f32(0.5f)), m.const_f32(0.5f));
    uint32_t p_uvy  = m.binop(SpvOpFSub, m.t_f32_, m.const_f32(0.5f), m.binop(SpvOpFMul, m.t_f32_, p_ny, m.const_f32(0.5f)));
    uint32_t mv_x   = m.binop(SpvOpFSub, m.t_f32_, p_uvx, m.extract(m.t_f32_, unjit_best, 0));
    uint32_t mv_y   = m.binop(SpvOpFSub, m.t_f32_, p_uvy, m.extract(m.t_f32_, unjit_best, 1));

    uint32_t ok_w   = m.binop(SpvOpFOrdGreaterThan, m.t_bool_, pw, m.const_f32(1e-5f));
    uint32_t ok_x0  = m.binop(SpvOpFOrdGreaterThanEqual, m.t_bool_, p_uvx, m.const_f32(0.0f));
    uint32_t ok_x1  = m.binop(SpvOpFOrdLessThanEqual, m.t_bool_, p_uvx, m.const_f32(1.0f));
    uint32_t ok_y0  = m.binop(SpvOpFOrdGreaterThanEqual, m.t_bool_, p_uvy, m.const_f32(0.0f));
    uint32_t ok_y1  = m.binop(SpvOpFOrdLessThanEqual, m.t_bool_, p_uvy, m.const_f32(1.0f));
    uint32_t ok_xy  = m.binop(SpvOpLogicalAnd, m.t_bool_, m.binop(SpvOpLogicalAnd, m.t_bool_, ok_x0, ok_x1),
                                                        m.binop(SpvOpLogicalAnd, m.t_bool_, ok_y0, ok_y1));
    uint32_t ok_all = m.binop(SpvOpLogicalAnd, m.t_bool_, ok_w, ok_xy);
    uint32_t is_cut = m.binop(SpvOpFOrdGreaterThan, m.t_bool_, cut, m.const_f32(0.5f));
    uint32_t conf   = m.select_val(m.t_f32_, m.binop(SpvOpLogicalAnd, m.t_bool_, ok_all, m.unop(SpvOpLogicalNot, m.t_bool_, is_cut)),
                                   m.const_f32(1.0f), m.const_f32(0.0f));
    mv_x = m.select_val(m.t_f32_, is_cut, m.const_f32(0.0f), mv_x);
    mv_y = m.select_val(m.t_f32_, is_cut, m.const_f32(0.0f), mv_y);
    m.store_var(o_md, m.make_v4(mv_x, mv_y, min_d, conf));
    m.finalize(EM_Fragment, out);
}

static void build_fs_sgsr2_upscale(std::vector<uint32_t> &out, bool fp16) {
    SpvModule m(fp16);
    uint32_t in_uv = m.add_global_var(SC_Input, m.t_v4f32_);  m.decorate(in_uv, DecLocation, 2u);
    uint32_t o_shp = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_shp, DecLocation, 0u); m.relaxed(o_shp, fp16);
    uint32_t o_hst = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_hst, DecLocation, 1u); m.relaxed(o_hst, fp16);
    uint32_t ubo   = m.add_ubo(0u, 1u, 4u);
    uint32_t s_col = m.add_sampler(1u, 0u, Dim2D);
    uint32_t s_mvd = m.add_sampler(1u, 1u, Dim2D);
    uint32_t s_hst = m.add_sampler(1u, 2u, Dim2D);

    uint32_t c0 = load_ubo_c(m, ubo, 0);
    uint32_t c1 = load_ubo_c(m, ubo, 1);
    uint32_t c2 = load_ubo_c(m, ubo, 2);
    uint32_t c3 = load_ubo_c(m, ubo, 3);
    uint32_t isw = m.extract(m.t_f32_, c0, 0), ish = m.extract(m.t_f32_, c0, 1);
    uint32_t jit = m.shuffle(m.t_v2f32_, c1, c1, {0u, 1u});
    uint32_t cut = m.extract(m.t_f32_, c1, 2);
    uint32_t sharp = m.extract(m.t_f32_, c1, 3, fp16);
    uint32_t alpha_base = m.extract(m.t_f32_, c2, 2, fp16);
    uint32_t gamma      = m.extract(m.t_f32_, c2, 3, fp16);
    uint32_t uvs_raw = m.shuffle(m.t_v2f32_, c3, c3, {0u, 1u});
    uint32_t uvs_ok  = m.binop(SpvOpFOrdGreaterThan, m.t_v2b_, uvs_raw, m.const_v2f32(0.0f, 0.0f));
    uint32_t uv_s    = m.select_val(m.t_v2f32_, uvs_ok, uvs_raw, m.const_v2f32(1.0f, 1.0f));
    uint32_t uv_max  = m.binop(SpvOpFSub, m.t_v2f32_, uv_s,
        m.binop(SpvOpFMul, m.t_v2f32_, m.binop(SpvOpFMul, m.t_v2f32_, m.make_v2(isw, ish), uv_s), m.const_v2f32(0.5f, 0.5f)));

    uint32_t uv4 = m.load_var(m.t_v4f32_, in_uv);
    uint32_t uv  = m.shuffle(m.t_v2f32_, uv4, uv4, {0u, 1u});
    uint32_t uv_unjit = m.binop(SpvOpFAdd, m.t_v2f32_, uv, jit);
    uint32_t ic  = m.load_var(m.sampled_img_type(Dim2D), s_col);
    uint32_t imv = m.load_var(m.sampled_img_type(Dim2D), s_mvd);
    uint32_t ihs = m.load_var(m.sampled_img_type(Dim2D), s_hst);

    auto ctap = [&](float ox, float oy) -> uint32_t {
        uint32_t tuv = m.binop(SpvOpFAdd, m.t_v2f32_, uv_unjit, m.make_v2(
            m.binop(SpvOpFMul, m.t_f32_, isw, m.const_f32(ox)),
            m.binop(SpvOpFMul, m.t_f32_, ish, m.const_f32(oy))));
        uint32_t stuv = m.ext(GLSL_NClamp, m.t_v2f32_, {m.binop(SpvOpFMul, m.t_v2f32_, tuv, uv_s), m.const_v2f32(0.0f, 0.0f), uv_max});
        uint32_t v = sample_2d_lod0(m, ic, stuv, fp16);
        return m.shuffle(m.t_v3f32_, v, v, {0u, 1u, 2u}, fp16);
    };
    uint32_t cur_c = ctap(0.0f, 0.0f);
    uint32_t cN = ctap(0.0f, -1.0f), cS = ctap(0.0f, 1.0f), cW = ctap(-1.0f, 0.0f), cE = ctap(1.0f, 0.0f);

    uint32_t m1 = m.const_v3f32_splat(0.0f), m2 = m.const_v3f32_splat(0.0f);
    uint32_t taps5[5] = {cur_c, cN, cS, cW, cE};
    for (int i = 0; i < 5; ++i) {
        uint32_t ycc = rgb_to_ycocg(m, taps5[i], fp16);
        m1 = m.binop(SpvOpFAdd, m.t_v3f32_, m1, ycc, fp16);
        m2 = m.binop(SpvOpFAdd, m.t_v3f32_, m2, m.binop(SpvOpFMul, m.t_v3f32_, ycc, ycc, fp16), fp16);
    }
    uint32_t inv5 = m.const_f32(0.2f);
    uint32_t mu   = m.binop(SpvOpVectorTimesScalar, m.t_v3f32_, m1, inv5, fp16);
    uint32_t var  = m.ext(GLSL_NMax, m.t_v3f32_, {m.binop(SpvOpFSub, m.t_v3f32_, m.binop(SpvOpVectorTimesScalar, m.t_v3f32_, m2, inv5, fp16),
                                                          m.binop(SpvOpFMul, m.t_v3f32_, mu, mu, fp16), fp16),
                                                  m.const_v3f32_splat(0.0f)}, fp16);
    uint32_t sd   = m.ext(GLSL_Sqrt, m.t_v3f32_, {var}, fp16);
    uint32_t bmin = m.binop(SpvOpFSub, m.t_v3f32_, mu, m.binop(SpvOpVectorTimesScalar, m.t_v3f32_, sd, gamma, fp16), fp16);
    uint32_t bmax = m.binop(SpvOpFAdd, m.t_v3f32_, mu, m.binop(SpvOpVectorTimesScalar, m.t_v3f32_, sd, gamma, fp16), fp16);

    uint32_t mv_uv = m.ext(GLSL_NClamp, m.t_v2f32_, {m.binop(SpvOpFMul, m.t_v2f32_, uv_unjit, uv_s), m.const_v2f32(0.0f, 0.0f), uv_max});
    uint32_t mvd   = sample_2d_lod0(m, imv, mv_uv, false);
    uint32_t mv    = m.shuffle(m.t_v2f32_, mvd, mvd, {0u, 1u});
    uint32_t conf  = m.extract(m.t_f32_, mvd, 3);
    uint32_t prev_uv = m.binop(SpvOpFAdd, m.t_v2f32_, uv, mv);
    uint32_t hs4     = sample_2d_lod0(m, ihs, m.ext(GLSL_NClamp, m.t_v2f32_, {prev_uv, m.const_v2f32(0.0f, 0.0f), m.const_v2f32(1.0f, 1.0f)}), fp16);
    uint32_t hs3     = m.shuffle(m.t_v3f32_, hs4, hs4, {0u, 1u, 2u}, fp16);
    uint32_t hs_ycc  = rgb_to_ycocg(m, hs3, fp16);
    uint32_t clipped_rgb = ycocg_to_rgb(m, m.ext(GLSL_NClamp, m.t_v3f32_, {hs_ycc, bmin, bmax}, fp16), fp16);

    uint32_t mv_len  = m.binop(SpvOpFAdd, m.t_f32_, m.ext(GLSL_FAbs, m.t_f32_, {m.extract(m.t_f32_, mv, 0)}),
                               m.ext(GLSL_FAbs, m.t_f32_, {m.extract(m.t_f32_, mv, 1)}));
    uint32_t mot_damp = m.ext(GLSL_NClamp, m.t_f32_, {m.binop(SpvOpFSub, m.t_f32_, m.const_f32(1.0f), m.binop(SpvOpFMul, m.t_f32_, mv_len, m.const_f32(10.0f))),
                                                      m.const_f32(0.35f), m.const_f32(1.0f)}, fp16);
    uint32_t valid   = m.binop(SpvOpFMul, m.t_f32_, conf, m.binop(SpvOpFSub, m.t_f32_, m.const_f32(1.0f), m.ext(GLSL_NClamp, m.t_f32_, {cut, m.const_f32(0.0f), m.const_f32(1.0f)})), fp16);
    uint32_t blend_a = m.ext(GLSL_NClamp, m.t_f32_, {m.binop(SpvOpFMul, m.t_f32_, alpha_base, m.binop(SpvOpFMul, m.t_f32_, mot_damp, valid, fp16), fp16),
                                                     m.const_f32(0.0f), m.const_f32(0.90f)}, fp16);
    uint32_t unsharp = m.ext(GLSL_NClamp, m.t_v3f32_, {
        m.ext(GLSL_FMix, m.t_v3f32_, {cur_c, clipped_rgb, m.make_v3(blend_a, blend_a, blend_a, fp16)}, fp16),
        m.const_v3f32_splat(0.0f), m.const_v3f32_splat(1.0f)}, fp16);

    m.store_var(o_hst, m.make_v4(m.extract(m.t_f32_, unsharp, 0, fp16), m.extract(m.t_f32_, unsharp, 1, fp16),
                                 m.extract(m.t_f32_, unsharp, 2, fp16), m.const_f32(1.0f), fp16));

    uint32_t avg4 = m.binop(SpvOpVectorTimesScalar, m.t_v3f32_,
        m.binop(SpvOpFAdd, m.t_v3f32_, m.binop(SpvOpFAdd, m.t_v3f32_, cN, cS, fp16), m.binop(SpvOpFAdd, m.t_v3f32_, cW, cE, fp16), fp16),
        m.const_f32(0.25f), fp16);
    uint32_t hp   = m.binop(SpvOpFSub, m.t_v3f32_, cur_c, avg4, fp16);
    uint32_t nmin = m.ext(GLSL_NMin, m.t_v3f32_, {cur_c, m.ext(GLSL_NMin, m.t_v3f32_, {m.ext(GLSL_NMin, m.t_v3f32_, {cN, cS}, fp16), m.ext(GLSL_NMin, m.t_v3f32_, {cW, cE}, fp16)}, fp16)}, fp16);
    uint32_t nmax = m.ext(GLSL_NMax, m.t_v3f32_, {cur_c, m.ext(GLSL_NMax, m.t_v3f32_, {m.ext(GLSL_NMax, m.t_v3f32_, {cN, cS}, fp16), m.ext(GLSL_NMax, m.t_v3f32_, {cW, cE}, fp16)}, fp16)}, fp16);
    uint32_t shp  = m.ext(GLSL_NClamp, m.t_v3f32_, {m.binop(SpvOpFAdd, m.t_v3f32_, unsharp, m.binop(SpvOpVectorTimesScalar, m.t_v3f32_, hp, sharp, fp16), fp16),
                                                    nmin, nmax}, fp16);
    shp = m.ext(GLSL_NClamp, m.t_v3f32_, {shp, m.const_v3f32_splat(0.0f), m.const_v3f32_splat(1.0f)}, fp16);
    m.store_var(o_shp, m.make_v4(m.extract(m.t_f32_, shp, 0, fp16), m.extract(m.t_f32_, shp, 1, fp16),
                                 m.extract(m.t_f32_, shp, 2, fp16), m.const_f32(1.0f), fp16));
    m.finalize(EM_Fragment, out);
}

static void build_fs_ffp_modulate(std::vector<uint32_t> &out, bool fp16) {
    SpvModule m(fp16);
    uint32_t in_c0 = m.add_global_var(SC_Input, m.t_v4f32_);  m.decorate(in_c0, DecLocation, 0u); m.relaxed(in_c0, fp16);
    uint32_t in_uv = m.add_global_var(SC_Input, m.t_v4f32_);  m.decorate(in_uv, DecLocation, 2u);
    uint32_t o_col = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_col, DecLocation, 0u); m.relaxed(o_col, fp16);
    uint32_t samp  = m.add_sampler(1u, 0u, Dim2D);

    uint32_t c0    = m.load_var(m.t_v4f32_, in_c0, fp16);
    uint32_t uv4   = m.load_var(m.t_v4f32_, in_uv);
    uint32_t uv2   = m.shuffle(m.t_v2f32_, uv4, uv4, {0u, 1u});
    uint32_t si    = m.load_var(m.sampled_img_type(Dim2D), samp);
    uint32_t tex   = m.alloc_id();
    emit_inst(m.sec_body_, SpvOpImageSampleImplicitLod, {m.t_v4f32_, tex, si, uv2});
    m.relaxed(tex, fp16);

    /* ps_bool_mask flags for D3D9 TSS stage 0:
     *   bit 0 (0x01): RGB = arg only (no texture RGB)
     *   bit 1 (0x02): RGB = texture only (no diffuse/tfactor RGB)
     *   bit 2 (0x04): A   = arg alpha only
     *   bit 3 (0x08): A   = texture alpha only
     *   bit 4 (0x10): RGB uses D3DRS_TEXTUREFACTOR (packed ARGB in ps_sampler_dref_mask, pc member 6)
     *   bit 5 (0x20): A   uses D3DRS_TEXTUREFACTOR (packed ARGB in ps_sampler_dref_mask, pc member 6)
     *   default (0):  RGBA = tex * c0 */
    uint32_t flags = m.load_pc(5u, m.t_u32_);
    auto bit_set = [&](uint32_t mask) -> uint32_t {
        return m.binop(SpvOpINotEqual, m.t_bool_,
            m.binop(SpvOpBitwiseAnd, m.t_u32_, flags, m.const_u32(mask)), m.const_u32(0u));
    };
    uint32_t tf_u32 = m.load_pc(6u, m.t_u32_);
    auto tf_ch = [&](uint32_t shift) -> uint32_t {
        uint32_t b = m.binop(SpvOpBitwiseAnd, m.t_u32_,
            m.binop(SpvOpShiftRightLogical, m.t_u32_, tf_u32, m.const_u32(shift)),
            m.const_u32(0xFFu));
        return m.binop(SpvOpFMul, m.t_f32_, m.unop(SpvOpConvertUToF, m.t_f32_, b), m.const_f32(1.0f / 255.0f), fp16);
    };
    /* D3DCOLOR / D3DRS_TEXTUREFACTOR layout is 0xAARRGGBB */
    uint32_t tf_r = tf_ch(16u);
    uint32_t tf_g = tf_ch(8u);
    uint32_t tf_b = tf_ch(0u);
    uint32_t tf_a = tf_ch(24u);
    uint32_t tf_rgb = m.make_v3(tf_r, tf_g, tf_b, fp16);

    uint32_t rgb_diff = bit_set(1u);
    uint32_t rgb_tex  = bit_set(2u);
    uint32_t a_diff   = bit_set(4u);
    uint32_t a_tex    = bit_set(8u);
    uint32_t rgb_tf   = bit_set(16u);
    uint32_t a_tf     = bit_set(32u);

    uint32_t tex3  = m.shuffle(m.t_v3f32_, tex, tex, {0u, 1u, 2u}, fp16);
    uint32_t c03   = m.shuffle(m.t_v3f32_, c0, c0, {0u, 1u, 2u}, fp16);
    uint32_t arg3  = m.select_val(m.t_v3f32_, m.make_v3_bool(rgb_tf, rgb_tf, rgb_tf), tf_rgb, c03, fp16);
    uint32_t mod3  = m.binop(SpvOpFMul, m.t_v3f32_, tex3, arg3, fp16);
    uint32_t out3  = m.select_val(m.t_v3f32_, m.make_v3_bool(rgb_tex, rgb_tex, rgb_tex), tex3, mod3, fp16);
    out3           = m.select_val(m.t_v3f32_, m.make_v3_bool(rgb_diff, rgb_diff, rgb_diff), arg3, out3, fp16);

    uint32_t tex_a = m.extract(m.t_f32_, tex, 3, fp16);
    uint32_t c0_a  = m.extract(m.t_f32_, c0, 3, fp16);
    uint32_t arg_a = m.select_val(m.t_f32_, a_tf, tf_a, c0_a, fp16);
    uint32_t mod_a = m.binop(SpvOpFMul, m.t_f32_, tex_a, arg_a, fp16);
    uint32_t out_a = m.select_val(m.t_f32_, a_tex, tex_a, mod_a, fp16);
    out_a          = m.select_val(m.t_f32_, a_diff, arg_a, out_a, fp16);

    /* Alpha test via OpSpecConstant SpecId 0 + push-constant ps_alpha_ref at index 4 */
    emit_spec_alpha_test(m, out_a, 0u);

    uint32_t out4 = m.make_v4(m.extract(m.t_f32_, out3, 0, fp16), m.extract(m.t_f32_, out3, 1, fp16),
                              m.extract(m.t_f32_, out3, 2, fp16), out_a, fp16);
    m.store_var(o_col, emit_maybe_ps_srgb_encode(m, out4));
    m.finalize(EM_Fragment, out);
}

/* 5-tap AMD FidelityFX-style Contrast Adaptive Sharpening (CAS) composite pass.
 * Strictly FP32 (zero OpTypeFloat 16).
 * UBO Set 0 Binding 1 c0 = {inv_w, inv_h, sharpness (0..1), 0.0f}.
 * Sampler Set 1 Binding 0 = scene_rt. */
static void build_fs_cas(std::vector<uint32_t> &out) {
    SpvModule m(false);
    uint32_t in_uv = m.add_global_var(SC_Input, m.t_v4f32_);  m.decorate(in_uv, DecLocation, 2u);
    uint32_t o_col = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_col, DecLocation, 0u);
    uint32_t ubo   = m.add_ubo(0u, 1u, 1u);
    uint32_t samp  = m.add_sampler(1u, 0u, Dim2D);

    uint32_t p0    = load_ubo_c(m, ubo, 0);
    uint32_t inv_w = m.extract(m.t_f32_, p0, 0);
    uint32_t inv_h = m.extract(m.t_f32_, p0, 1);
    uint32_t sharp = m.ext(GLSL_FClamp, m.t_f32_, {m.extract(m.t_f32_, p0, 2), m.const_f32(0.0f), m.const_f32(1.0f)});

    uint32_t uv4   = m.load_var(m.t_v4f32_, in_uv);
    uint32_t uv    = m.shuffle(m.t_v2f32_, uv4, uv4, {0u, 1u});
    uint32_t si    = m.load_var(m.sampled_img_type(Dim2D), samp);
    uint32_t z2    = m.const_v2f32(0.0f, 0.0f);
    uint32_t o2    = m.const_v2f32(1.0f, 1.0f);

    auto tap4 = [&](uint32_t dx, uint32_t dy) -> uint32_t {
        uint32_t tuv = m.ext(GLSL_FClamp, m.t_v2f32_, {m.binop(SpvOpFAdd, m.t_v2f32_, uv, m.make_v2(dx, dy)), z2, o2});
        return sample_2d_lod0(m, si, tuv, false);
    };
    uint32_t f0 = m.const_f32(0.0f);
    uint32_t neg_iw = m.unop(SpvOpFNegate, m.t_f32_, inv_w);
    uint32_t neg_ih = m.unop(SpvOpFNegate, m.t_f32_, inv_h);

    uint32_t c4 = sample_2d_lod0(m, si, m.ext(GLSL_FClamp, m.t_v2f32_, {uv, z2, o2}), false);
    uint32_t c  = m.shuffle(m.t_v3f32_, c4, c4, {0u, 1u, 2u});
    uint32_t ca = m.extract(m.t_f32_, c4, 3);
    uint32_t n4 = tap4(f0, neg_ih);
    uint32_t s4 = tap4(f0, inv_h);
    uint32_t w4 = tap4(neg_iw, f0);
    uint32_t e4 = tap4(inv_w, f0);
    uint32_t tN = m.shuffle(m.t_v3f32_, n4, n4, {0u, 1u, 2u});
    uint32_t tS = m.shuffle(m.t_v3f32_, s4, s4, {0u, 1u, 2u});
    uint32_t tW = m.shuffle(m.t_v3f32_, w4, w4, {0u, 1u, 2u});
    uint32_t tE = m.shuffle(m.t_v3f32_, e4, e4, {0u, 1u, 2u});

    uint32_t mn = m.ext(GLSL_FMin, m.t_v3f32_, {
        m.ext(GLSL_FMin, m.t_v3f32_, {m.ext(GLSL_FMin, m.t_v3f32_, {tW, c}), m.ext(GLSL_FMin, m.t_v3f32_, {tE, tN})}),
        tS});
    uint32_t mx = m.ext(GLSL_FMax, m.t_v3f32_, {
        m.ext(GLSL_FMax, m.t_v3f32_, {m.ext(GLSL_FMax, m.t_v3f32_, {tW, c}), m.ext(GLSL_FMax, m.t_v3f32_, {tE, tN})}),
        tS});

    uint32_t v3_zero = m.const_v3f32_splat(0.0f);
    uint32_t v3_one  = m.const_v3f32_splat(1.0f);
    uint32_t v3_eps  = m.const_v3f32_splat(1e-4f);
    uint32_t rcp_mx  = m.binop(SpvOpFDiv, m.t_v3f32_, v3_one, m.ext(GLSL_FMax, m.t_v3f32_, {mx, v3_eps}));
    uint32_t one_m_mx = m.binop(SpvOpFSub, m.t_v3f32_, v3_one, mx);
    uint32_t amp_arg  = m.ext(GLSL_FClamp, m.t_v3f32_, {
        m.binop(SpvOpFMul, m.t_v3f32_, m.ext(GLSL_FMin, m.t_v3f32_, {mn, one_m_mx}), rcp_mx),
        v3_zero, v3_one});
    uint32_t amp  = m.ext(GLSL_Sqrt, m.t_v3f32_, {amp_arg});
    uint32_t denom_p = m.binop(SpvOpFSub, m.t_f32_, m.const_f32(8.0f), m.binop(SpvOpFMul, m.t_f32_, m.const_f32(3.0f), sharp));
    uint32_t peak = m.binop(SpvOpFDiv, m.t_f32_, m.const_f32(-1.0f), denom_p);
    uint32_t w_rgb = m.binop(SpvOpVectorTimesScalar, m.t_v3f32_, amp, peak);

    uint32_t sum4 = m.binop(SpvOpFAdd, m.t_v3f32_,
        m.binop(SpvOpFAdd, m.t_v3f32_, tN, tS),
        m.binop(SpvOpFAdd, m.t_v3f32_, tW, tE));
    uint32_t num   = m.binop(SpvOpFAdd, m.t_v3f32_, m.binop(SpvOpFMul, m.t_v3f32_, sum4, w_rgb), c);
    uint32_t denom = m.binop(SpvOpFAdd, m.t_v3f32_, v3_one, m.binop(SpvOpVectorTimesScalar, m.t_v3f32_, w_rgb, m.const_f32(4.0f)));
    uint32_t out3  = m.ext(GLSL_FClamp, m.t_v3f32_, {m.binop(SpvOpFDiv, m.t_v3f32_, num, denom), v3_zero, v3_one});

    m.store_var(o_col, m.make_v4(m.extract(m.t_f32_, out3, 0),
                                 m.extract(m.t_f32_, out3, 1),
                                 m.extract(m.t_f32_, out3, 2),
                                 ca));
    m.finalize(EM_Fragment, out);
}

/* Pure FP32 5-tap bilinear-folded Catmull-Rom + [min,max] anti-ringing + mild CAS.
 * Strictly FP32 (ZERO OpTypeFloat 16, ZERO RelaxedPrecision).
 * UBO Set 0 Binding 1 (3 x vec4 = 48 B):
 *   c0 = {inv_src_w, inv_src_h, src_w, src_h}
 *   c1 = {sharpness (default 0.15), anti_ring_bias (default 0.0), dst_w, dst_h}
 *   c2 = {upscale_enable, 0.0f, 0.0f, 1.0f}   (uc[10] MUST be 0.0f)
 * Sampler Set 1 Binding 0 = scene_rt (LINEAR + CLAMP_TO_EDGE + aniso OFF). */
static void build_fs_spatial_cr_cas(std::vector<uint32_t> &out) {
    SpvModule m(false);
    uint32_t in_uv = m.add_global_var(SC_Input, m.t_v4f32_);  m.decorate(in_uv, DecLocation, 2u);
    uint32_t o_col = m.add_global_var(SC_Output, m.t_v4f32_); m.decorate(o_col, DecLocation, 0u);
    uint32_t ubo   = m.add_ubo(0u, 1u, 3u);
    uint32_t samp  = m.add_sampler(1u, 0u, Dim2D);

    uint32_t c0 = load_ubo_c(m, ubo, 0);
    uint32_t c1 = load_ubo_c(m, ubo, 1);
    uint32_t c2 = load_ubo_c(m, ubo, 2);

    uint32_t inv_sz = m.shuffle(m.t_v2f32_, c0, c0, {0u, 1u});
    uint32_t src_sz = m.shuffle(m.t_v2f32_, c0, c0, {2u, 3u});
    uint32_t sharp  = m.ext(GLSL_FClamp, m.t_f32_, {m.extract(m.t_f32_, c1, 0), m.const_f32(0.0f), m.const_f32(1.0f)});
    uint32_t ar_b   = m.ext(GLSL_FMax, m.t_f32_, {m.extract(m.t_f32_, c1, 1), m.const_f32(0.0f)});
    uint32_t up_val = m.extract(m.t_f32_, c2, 0);

    uint32_t uv4 = m.load_var(m.t_v4f32_, in_uv);
    uint32_t uv_raw = m.shuffle(m.t_v2f32_, uv4, uv4, {0u, 1u});
    uint32_t v2_zero = m.const_v2f32(0.0f, 0.0f);
    uint32_t v2_one  = m.const_v2f32(1.0f, 1.0f);
    uint32_t v2_half = m.const_v2f32(0.5f, 0.5f);
    uint32_t uv = m.ext(GLSL_FClamp, m.t_v2f32_, {uv_raw, v2_zero, v2_one});

    uint32_t si = m.load_var(m.sampled_img_type(Dim2D), samp);
    uint32_t s_direct = sample_2d_lod0(m, si, uv, false);

    uint32_t uv_min = m.binop(SpvOpFMul, m.t_v2f32_, inv_sz, v2_half);
    uint32_t uv_max = m.binop(SpvOpFSub, m.t_v2f32_, v2_one, uv_min);

    /* Bilinear-folded 5-tap Catmull-Rom coordinates and weights */
    uint32_t sample_pos = m.binop(SpvOpFMul, m.t_v2f32_, uv, src_sz);
    uint32_t tex_pos1   = m.binop(SpvOpFAdd, m.t_v2f32_,
                                  m.ext(GLSL_Floor, m.t_v2f32_, {m.binop(SpvOpFSub, m.t_v2f32_, sample_pos, v2_half)}),
                                  v2_half);
    uint32_t f  = m.binop(SpvOpFSub, m.t_v2f32_, sample_pos, tex_pos1);
    uint32_t f2 = m.binop(SpvOpFMul, m.t_v2f32_, f, f);

    uint32_t w0 = m.binop(SpvOpFMul, m.t_v2f32_, f,
        m.binop(SpvOpFAdd, m.t_v2f32_, m.const_v2f32(-0.5f, -0.5f),
            m.binop(SpvOpFMul, m.t_v2f32_, f,
                m.binop(SpvOpFAdd, m.t_v2f32_, v2_one, m.binop(SpvOpFMul, m.t_v2f32_, f, m.const_v2f32(-0.5f, -0.5f))))));
    uint32_t w1 = m.binop(SpvOpFAdd, m.t_v2f32_, v2_one,
        m.binop(SpvOpFMul, m.t_v2f32_, f2,
            m.binop(SpvOpFAdd, m.t_v2f32_, m.const_v2f32(-2.5f, -2.5f),
                m.binop(SpvOpFMul, m.t_v2f32_, f, m.const_v2f32(1.5f, 1.5f)))));
    uint32_t w2 = m.binop(SpvOpFMul, m.t_v2f32_, f,
        m.binop(SpvOpFAdd, m.t_v2f32_, v2_half,
            m.binop(SpvOpFMul, m.t_v2f32_, f,
                m.binop(SpvOpFAdd, m.t_v2f32_, m.const_v2f32(2.0f, 2.0f),
                    m.binop(SpvOpFMul, m.t_v2f32_, f, m.const_v2f32(-1.5f, -1.5f))))));
    uint32_t w3 = m.binop(SpvOpFMul, m.t_v2f32_, f2,
        m.binop(SpvOpFAdd, m.t_v2f32_, m.const_v2f32(-0.5f, -0.5f),
            m.binop(SpvOpFMul, m.t_v2f32_, f, v2_half)));

    uint32_t w12 = m.binop(SpvOpFAdd, m.t_v2f32_, w1, w2);
    uint32_t w12_safe = m.ext(GLSL_FMax, m.t_v2f32_, {w12, m.const_v2f32(1e-6f, 1e-6f)});
    uint32_t off12 = m.binop(SpvOpFDiv, m.t_v2f32_, w2, w12_safe);

    uint32_t tp0  = m.binop(SpvOpFMul, m.t_v2f32_, m.binop(SpvOpFSub, m.t_v2f32_, tex_pos1, v2_one), inv_sz);
    uint32_t tp3  = m.binop(SpvOpFMul, m.t_v2f32_, m.binop(SpvOpFAdd, m.t_v2f32_, tex_pos1, m.const_v2f32(2.0f, 2.0f)), inv_sz);
    uint32_t tp12 = m.binop(SpvOpFMul, m.t_v2f32_, m.binop(SpvOpFAdd, m.t_v2f32_, tex_pos1, off12), inv_sz);

    uint32_t tp0_x  = m.extract(m.t_f32_, tp0, 0);
    uint32_t tp0_y  = m.extract(m.t_f32_, tp0, 1);
    uint32_t tp3_x  = m.extract(m.t_f32_, tp3, 0);
    uint32_t tp3_y  = m.extract(m.t_f32_, tp3, 1);
    uint32_t tp12_x = m.extract(m.t_f32_, tp12, 0);
    uint32_t tp12_y = m.extract(m.t_f32_, tp12, 1);

    auto tap_cr = [&](uint32_t tx, uint32_t ty) -> uint32_t {
        uint32_t tuv = m.ext(GLSL_FClamp, m.t_v2f32_, {m.make_v2(tx, ty), uv_min, uv_max});
        return sample_2d_lod0(m, si, tuv, false);
    };
    uint32_t sC = tap_cr(tp12_x, tp12_y);
    uint32_t sN = tap_cr(tp12_x, tp0_y);
    uint32_t sW = tap_cr(tp0_x,  tp12_y);
    uint32_t sE = tap_cr(tp3_x,  tp12_y);
    uint32_t sS = tap_cr(tp12_x, tp3_y);

    uint32_t cC = m.shuffle(m.t_v3f32_, sC, sC, {0u, 1u, 2u});
    uint32_t cN = m.shuffle(m.t_v3f32_, sN, sN, {0u, 1u, 2u});
    uint32_t cW = m.shuffle(m.t_v3f32_, sW, sW, {0u, 1u, 2u});
    uint32_t cE = m.shuffle(m.t_v3f32_, sE, sE, {0u, 1u, 2u});
    uint32_t cS = m.shuffle(m.t_v3f32_, sS, sS, {0u, 1u, 2u});

    uint32_t w0_x  = m.extract(m.t_f32_, w0, 0);
    uint32_t w0_y  = m.extract(m.t_f32_, w0, 1);
    uint32_t w12_x = m.extract(m.t_f32_, w12, 0);
    uint32_t w12_y = m.extract(m.t_f32_, w12, 1);
    uint32_t w3_x  = m.extract(m.t_f32_, w3, 0);
    uint32_t w3_y  = m.extract(m.t_f32_, w3, 1);

    uint32_t wtC = m.binop(SpvOpFMul, m.t_f32_, w12_x, w12_y);
    uint32_t wtN = m.binop(SpvOpFMul, m.t_f32_, w12_x, w0_y);
    uint32_t wtW = m.binop(SpvOpFMul, m.t_f32_, w0_x,  w12_y);
    uint32_t wtE = m.binop(SpvOpFMul, m.t_f32_, w3_x,  w12_y);
    uint32_t wtS = m.binop(SpvOpFMul, m.t_f32_, w12_x, w3_y);

    uint32_t cr_num = m.binop(SpvOpFAdd, m.t_v3f32_,
        m.binop(SpvOpVectorTimesScalar, m.t_v3f32_, cC, wtC),
        m.binop(SpvOpFAdd, m.t_v3f32_,
            m.binop(SpvOpFAdd, m.t_v3f32_,
                m.binop(SpvOpVectorTimesScalar, m.t_v3f32_, cN, wtN),
                m.binop(SpvOpVectorTimesScalar, m.t_v3f32_, cS, wtS)),
            m.binop(SpvOpFAdd, m.t_v3f32_,
                m.binop(SpvOpVectorTimesScalar, m.t_v3f32_, cW, wtW),
                m.binop(SpvOpVectorTimesScalar, m.t_v3f32_, cE, wtE))));
    uint32_t wsum = m.ext(GLSL_FMax, m.t_f32_, {
        m.binop(SpvOpFAdd, m.t_f32_, wtC,
            m.binop(SpvOpFAdd, m.t_f32_,
                m.binop(SpvOpFAdd, m.t_f32_, wtN, wtS),
                m.binop(SpvOpFAdd, m.t_f32_, wtW, wtE))),
        m.const_f32(1e-6f)});
    uint32_t inv_wsum = m.binop(SpvOpFDiv, m.t_f32_, m.const_f32(1.0f), wsum);
    uint32_t cr_raw = m.binop(SpvOpVectorTimesScalar, m.t_v3f32_, cr_num, inv_wsum);

    /* [min, max] anti-ringing neighborhood clamp */
    uint32_t mn = m.ext(GLSL_FMin, m.t_v3f32_, {
        m.ext(GLSL_FMin, m.t_v3f32_, {m.ext(GLSL_FMin, m.t_v3f32_, {cW, cC}), m.ext(GLSL_FMin, m.t_v3f32_, {cE, cN})}),
        cS});
    uint32_t mx = m.ext(GLSL_FMax, m.t_v3f32_, {
        m.ext(GLSL_FMax, m.t_v3f32_, {m.ext(GLSL_FMax, m.t_v3f32_, {cW, cC}), m.ext(GLSL_FMax, m.t_v3f32_, {cE, cN})}),
        cS});
    uint32_t bias3 = m.make_v3(ar_b, ar_b, ar_b);
    uint32_t v3_zero = m.const_v3f32_splat(0.0f);
    uint32_t v3_one  = m.const_v3f32_splat(1.0f);
    uint32_t cr_rgb = m.ext(GLSL_FClamp, m.t_v3f32_, {
        cr_raw,
        m.ext(GLSL_FMax, m.t_v3f32_, {m.binop(SpvOpFSub, m.t_v3f32_, mn, bias3), v3_zero}),
        m.ext(GLSL_FMin, m.t_v3f32_, {m.binop(SpvOpFAdd, m.t_v3f32_, mx, bias3), v3_one})});

    /* Mild CAS: peak = -1.0 / (8.0 - 3.0 * uc[4]) */
    uint32_t rcp_mx = m.binop(SpvOpFDiv, m.t_v3f32_, v3_one, m.ext(GLSL_FMax, m.t_v3f32_, {mx, m.const_v3f32_splat(1e-4f)}));
    uint32_t one_m_mx = m.binop(SpvOpFSub, m.t_v3f32_, v3_one, mx);
    uint32_t amp_arg = m.ext(GLSL_FClamp, m.t_v3f32_, {
        m.binop(SpvOpFMul, m.t_v3f32_, m.ext(GLSL_FMin, m.t_v3f32_, {mn, one_m_mx}), rcp_mx),
        v3_zero, v3_one});
    uint32_t amp = m.ext(GLSL_Sqrt, m.t_v3f32_, {amp_arg});
    uint32_t denom_p = m.binop(SpvOpFSub, m.t_f32_, m.const_f32(8.0f), m.binop(SpvOpFMul, m.t_f32_, m.const_f32(3.0f), sharp));
    uint32_t peak = m.binop(SpvOpFDiv, m.t_f32_, m.const_f32(-1.0f), denom_p);
    uint32_t w_rgb = m.binop(SpvOpVectorTimesScalar, m.t_v3f32_, amp, peak);
    uint32_t sum4 = m.binop(SpvOpFAdd, m.t_v3f32_,
        m.binop(SpvOpFAdd, m.t_v3f32_, cN, cS),
        m.binop(SpvOpFAdd, m.t_v3f32_, cW, cE));
    uint32_t cas_num = m.binop(SpvOpFAdd, m.t_v3f32_, m.binop(SpvOpFMul, m.t_v3f32_, sum4, w_rgb), cr_rgb);
    uint32_t cas_den = m.ext(GLSL_FMax, m.t_v3f32_, {
        m.binop(SpvOpFAdd, m.t_v3f32_, v3_one, m.binop(SpvOpVectorTimesScalar, m.t_v3f32_, w_rgb, m.const_f32(4.0f))),
        m.const_v3f32_splat(1e-4f)});
    uint32_t cas_rgb = m.ext(GLSL_FClamp, m.t_v3f32_, {m.binop(SpvOpFDiv, m.t_v3f32_, cas_num, cas_den), mn, mx});

    uint32_t apply_cas = m.binop(SpvOpFOrdGreaterThan, m.t_bool_, sharp, m.const_f32(1e-4f));
    uint32_t apply_cas3 = m.make_v3_bool(apply_cas, apply_cas, apply_cas);
    uint32_t up_en = m.binop(SpvOpFOrdGreaterThan, m.t_bool_, up_val, m.const_f32(0.5f));
    uint32_t up_en3 = m.make_v3_bool(up_en, up_en, up_en);

    uint32_t d_rgb = m.shuffle(m.t_v3f32_, s_direct, s_direct, {0u, 1u, 2u});
    uint32_t up_rgb = m.select_val(m.t_v3f32_, apply_cas3, cas_rgb, cr_rgb);
    uint32_t pass_rgb = m.select_val(m.t_v3f32_, apply_cas3, cas_rgb, d_rgb);
    uint32_t out_rgb = m.ext(GLSL_FClamp, m.t_v3f32_, {m.select_val(m.t_v3f32_, up_en3, up_rgb, pass_rgb), v3_zero, v3_one});
    uint32_t out_a = m.select_val(m.t_f32_, up_en, m.extract(m.t_f32_, sC, 3), m.extract(m.t_f32_, s_direct, 3));

    m.store_var(o_col, m.make_v4(m.extract(m.t_f32_, out_rgb, 0),
                                 m.extract(m.t_f32_, out_rgb, 1),
                                 m.extract(m.t_f32_, out_rgb, 2),
                                 out_a));
    m.finalize(EM_Fragment, out);
}

} /* namespace */

extern "C" uint32_t dw8_vk_spv_count_float16_types(const uint32_t *words, uint32_t word_count) {
    if (!words || word_count < 5u || words[0] != SPV_MAGIC) return 0u;
    uint32_t count = 0u;
    uint32_t p = 5u;
    while (p < word_count) {
        const uint32_t hdr = words[p];
        const uint32_t wc  = hdr >> 16;
        const uint32_t op  = hdr & 0xFFFFu;
        if (wc == 0u || p + wc > word_count) break;
        if (op == SpvOpTypeFloat && wc >= 3u && words[p + 2u] == 16u) {
            ++count;
        }
        p += wc;
    }
    return count;
}

extern "C" uint32_t dw8_vk_spv_count_op_kill(const uint32_t *words, uint32_t word_count) {
    if (!words || word_count < 5u || words[0] != SPV_MAGIC) return 0u;
    uint32_t count = 0u;
    uint32_t p = 5u;
    while (p < word_count) {
        const uint32_t hdr = words[p];
        const uint32_t wc  = hdr >> 16;
        const uint32_t op  = hdr & 0xFFFFu;
        if (wc == 0u || p + wc > word_count) break;
        if (op == SpvOpKill) {
            ++count;
        }
        p += wc;
    }
    return count;
}

extern "C" uint32_t dw8_vk_spv_count_spec_constants(const uint32_t *words, uint32_t word_count) {
    if (!words || word_count < 5u || words[0] != SPV_MAGIC) return 0u;
    uint32_t count = 0u;
    uint32_t p = 5u;
    while (p < word_count) {
        const uint32_t hdr = words[p];
        const uint32_t wc  = hdr >> 16;
        const uint32_t op  = hdr & 0xFFFFu;
        if (wc == 0u || p + wc > word_count) break;
        if (op == 48u || op == 49u || op == SpvOpSpecConstant) {
            ++count;
        }
        p += wc;
    }
    return count;
}

extern "C" int dw8_vk_specialize_ps_spv(const uint32_t *base_words,
                                        uint32_t base_word_count,
                                        uint32_t alpha_func,
                                        uint32_t ps_srgb_write,
                                        uint32_t **out_words,
                                        uint32_t *out_word_count) {
    if (!base_words || base_word_count < 5u || !out_words || !out_word_count) return -1;
    *out_words = nullptr;
    *out_word_count = 0u;

    respv::Shader shader;
    if (!shader.parse(base_words, static_cast<size_t>(base_word_count) * sizeof(uint32_t), false)) {
        return -2;
    }

    const respv::SpecConstant specs[2] = {
        respv::SpecConstant(DW8_VK_SPEC_ID_ALPHA_FUNC, {alpha_func & DW8_VK_ALPHA_FUNC_MASK}),
        respv::SpecConstant(DW8_VK_SPEC_ID_PS_SRGB_WRITE, {(ps_srgb_write != 0u) ? 1u : 0u}),
    };

    std::vector<uint8_t> opt_bytes;
    respv::Options opts{};
    opts.removeDeadCode = true;
    if (!respv::Optimizer::run(shader, specs, 2u, opt_bytes, opts) ||
        opt_bytes.size() < 20u || (opt_bytes.size() % sizeof(uint32_t)) != 0u) {
        return -3;
    }

    uint32_t *heap = static_cast<uint32_t *>(std::malloc(opt_bytes.size()));
    if (!heap) return -4;
    std::memcpy(heap, opt_bytes.data(), opt_bytes.size());
    *out_words = heap;
    *out_word_count = static_cast<uint32_t>(opt_bytes.size() / sizeof(uint32_t));
    return 0;
}

extern "C" uint32_t dw8_vk_spv_count_relaxed_precision(const uint32_t *words, uint32_t word_count) {
    if (!words || word_count < 5u || words[0] != SPV_MAGIC) return 0u;
    uint32_t count = 0u;
    uint32_t p = 5u;
    while (p < word_count) {
        const uint32_t hdr = words[p];
        const uint32_t wc  = hdr >> 16;
        const uint32_t op  = hdr & 0xFFFFu;
        if (wc == 0u || p + wc > word_count) break;
        if (op == SpvOpDecorate && wc >= 3u && words[p + 2u] == DecRelaxedPrecision) {
            ++count;
        } else if (op == SpvOpMemberDecorate && wc >= 4u && words[p + 3u] == DecRelaxedPrecision) {
            ++count;
        }
        p += wc;
    }
    return count;
}

extern "C" dw8_vk_spv_options_t dw8_vk_default_prewarm_opts(void) {
    dw8_vk_spv_options_t opts;
    std::memset(&opts, 0, sizeof(opts));
    opts.ps_allowed_loc_mask = 0xFFFFFFFFu;
    opts.ps_fp32_rt_mask     = 0xFu;
    opts.disable_fp16        = 1;
    opts.strict_fp16_taint   = 1;
    opts.water_refl_fp32     = 1;
    return opts;
}

extern "C" uint32_t dw8_vk_compute_spv_options_hash32(const dw8_vk_spv_options_t *opts) {
    const dw8_vk_spv_options_t eff = opts ? *opts : dw8_vk_default_prewarm_opts();
    uint32_t h = 0x811C9DC5u; /* FNV-1a 32-bit offset basis */
    auto mix_u8 = [&](uint8_t b) {
        h ^= static_cast<uint32_t>(b);
        h *= 0x01000193u;
    };
    auto mix_u32 = [&](uint32_t v) {
        mix_u8(static_cast<uint8_t>(v & 0xFFu));
        mix_u8(static_cast<uint8_t>((v >> 8) & 0xFFu));
        mix_u8(static_cast<uint8_t>((v >> 16) & 0xFFu));
        mix_u8(static_cast<uint8_t>((v >> 24) & 0xFFu));
    };
    auto mix_f32 = [&](float f) {
        float nf = (f == 0.0f) ? 0.0f : f;
        uint32_t bits = 0u;
        std::memcpy(&bits, &nf, sizeof(bits));
        mix_u32(bits);
    };

    const uint32_t bool_flags =
        ((eff.disable_depth_out != 0)      ? (1u << 0) : 0u) |
        ((eff.disable_fp16 != 0)           ? (1u << 1) : 0u) |
        ((eff.strict_fp16_taint != 0)      ? (1u << 2) : 0u) |
        ((eff.water_refl_fp32 != 0)        ? (1u << 3) : 0u) |
        ((eff.enable_clip_distance != 0)   ? (1u << 4) : 0u) |
        ((eff.emit_point_size != 0)        ? (1u << 5) : 0u) |
        ((eff.point_sprite_enable != 0)    ? (1u << 6) : 0u) |
        ((eff.override_depth_out != 0)     ? (1u << 7) : 0u) |
        ((eff.enable_schlick_fresnel != 0) ? (1u << 8) : 0u);

    mix_u32(eff.vs_decl_dec3n_mask);
    mix_u32(eff.ps_allowed_loc_mask);
    mix_u32(eff.ps_fp32_rt_mask);
    mix_u32(bool_flags);
    mix_u32(eff.local_read_mask);
    mix_u32(eff.local_read_depth_mask);
    mix_u32(eff.local_read_r16f_mask);
    for (uint32_t i = 0; i < 16u; ++i) {
        const bool active = ((eff.local_read_mask >> i) & 1u) != 0u;
        mix_u8(active ? eff.local_read_binding[i] : 0u);
        mix_u8(active ? eff.local_read_ia_idx[i] : 0u);
    }
    mix_u8(eff.ps_fp16_rt_clamp_mask);
    mix_u8(eff.r32f_vogel_taps);
    mix_u32(eff.hw_pcf_mask);
    mix_u32(eff.depth_sampler_mask);
    mix_u32(eff.r32f_shadow_samp_mask);
    mix_u32(eff.schlick_refl_samp_mask);
    mix_u32(eff.rt_uv_scale_samp_mask);
    mix_f32(eff.r32f_vogel_radius);
    mix_f32(eff.r32f_shadow_bias);
    mix_u32(DW8_SM3_EMITTER_SCHEMA_VER);

    return (h == 0u) ? 0x80000001u : h;
}

extern "C" int dw8_vk_translate_sm3_to_spv(const uint32_t *bytecode,
                                           uint32_t max_dwords,
                                           int is_ps,
                                           const dw8_vk_spv_options_t *opts,
                                           dw8_vk_shader_info_t *out_info,
                                           char *err_buf,
                                           size_t err_cap) {
    if (!out_info) return -1;
    std::memset(out_info, 0, sizeof(*out_info));

    const dw8_vk_spv_options_t eff = opts ? *opts : dw8_vk_default_prewarm_opts();

    ParsedShader ps;
    std::string err;
    if (!parse_bytecode(bytecode, max_dwords, is_ps, ps, err)) {
        if (err_buf && err_cap > 0) std::snprintf(err_buf, err_cap, "%s", err.c_str());
        return -2;
    }

    Sm3SpvCompiler comp(ps, eff);
    std::vector<uint32_t> words;
    uint32_t ubo_vec4s = 0u, stat_total = 0u, stat_fp16 = 0u, stat_exempt = 0u;
    uint32_t cube_mask = 0u, vol_mask = 0u, vs_out_loc = 0u, ps_in_loc = 0u;
    bool emitted_depth = false;
    if (!comp.compile(words, ubo_vec4s, emitted_depth, stat_total, stat_fp16, stat_exempt,
                      cube_mask, vol_mask, vs_out_loc, ps_in_loc, err)) {
        if (err_buf && err_cap > 0) std::snprintf(err_buf, err_cap, "%s", err.c_str());
        return -3;
    }

    const uint32_t f16_types = dw8_vk_spv_count_float16_types(words.data(), static_cast<uint32_t>(words.size()));
    if (f16_types != 0u) {
        if (err_buf && err_cap > 0) std::snprintf(err_buf, err_cap, "Adreno compliance violation: OpTypeFloat 16 emitted");
        return -5;
    }

    bool src_has_texkill = false;
    for (const auto &in : ps.insns) {
        if (in.op == OP_TEXKILL) {
            src_has_texkill = true;
            break;
        }
    }

    uint32_t *heap = static_cast<uint32_t *>(std::malloc(words.size() * sizeof(uint32_t)));
    if (!heap) return -4;
    std::memcpy(heap, words.data(), words.size() * sizeof(uint32_t));

    out_info->bytecode_hash64    = ps.bytecode_hash;
    out_info->input_mask         = ps.input_mask;
    out_info->output_mask        = ps.output_mask;
    out_info->sampler_mask       = comp.effective_sampler_mask();
    out_info->cube_sampler_mask  = cube_mask;
    out_info->vol_sampler_mask   = vol_mask;
    out_info->max_const_reg      = ps.max_const_reg;
    out_info->ubo_vec4_count     = ubo_vec4s;
    out_info->vs_out_loc_mask    = vs_out_loc;
    out_info->ps_in_loc_mask     = ps_in_loc;
    out_info->is_ps              = ps.is_ps ? 1 : 0;
    out_info->writes_depth       = ps.writes_depth ? 1 : 0;
    out_info->emitted_depth_out  = emitted_depth ? 1 : 0;
    out_info->uses_vpos          = ps.uses_vpos ? 1 : 0;
    out_info->uses_psize         = comp.uses_psize() ? 1 : 0;
    out_info->has_texkill        = src_has_texkill ? 1 : 0;
    out_info->stat_total_insns   = stat_total;
    out_info->stat_fp16_insns    = stat_fp16;
    out_info->stat_exempt_insns  = stat_exempt;
    out_info->stat_f16_type_insns = f16_types;
    out_info->spv_words          = heap;
    out_info->spv_word_count     = static_cast<uint32_t>(words.size());
    return 0;
}

extern "C" int dw8_vk_build_builtin_spv_ex(dw8_vk_builtin_spv_kind_t kind,
                                           int allow_fp16,
                                           uint32_t **out_words,
                                           uint32_t *out_word_count) {
    if (!out_words || !out_word_count) return -1;
    const bool fp16 = (allow_fp16 != 0);
    std::vector<uint32_t> words;
    switch (kind) {
        case DW8_VK_BUILTIN_VS_PASSTHRU_RHW:    build_vs_passthru_rhw(words, fp16); break;
        case DW8_VK_BUILTIN_VS_FULLSCREEN_QUAD: build_vs_fullscreen_or_stretch(words, false, fp16); break;
        case DW8_VK_BUILTIN_VS_STRETCH_RECT:    build_vs_fullscreen_or_stretch(words, true, fp16); break;
        case DW8_VK_BUILTIN_FS_BLIT_COPY:       build_fs_blit_copy(words, fp16); break;
        case DW8_VK_BUILTIN_FS_SGSR_V1_5TAP:    build_fs_sgsr_v1_5tap(words, fp16); break;
        case DW8_VK_BUILTIN_FS_NULL:            build_fs_null(words, fp16); break;
        case DW8_VK_BUILTIN_FS_VCOL:            build_fs_vcol(words, fp16); break;
        case DW8_VK_BUILTIN_FS_WHITE:           build_fs_white(words, fp16); break;
        case DW8_VK_BUILTIN_FS_LOCAL_COPY:      build_fs_local_copy(words, fp16); break;
        case DW8_VK_BUILTIN_FS_HEX_DOF_FAST:    build_fs_hex_dof_fast(words, fp16); break;
        case DW8_VK_BUILTIN_FS_SGSR2_CONVERT:   build_fs_sgsr2_convert(words); break;
        case DW8_VK_BUILTIN_FS_SGSR2_UPSCALE:   build_fs_sgsr2_upscale(words, fp16); break;
        case DW8_VK_BUILTIN_FS_FFP_MODULATE:    build_fs_ffp_modulate(words, fp16); break;
        case DW8_VK_BUILTIN_FS_CAS:             build_fs_cas(words); break;
        case DW8_VK_BUILTIN_FS_SPATIAL_CR_CAS:  build_fs_spatial_cr_cas(words); break;
        default: return -2;
    }
    uint32_t *heap = static_cast<uint32_t *>(std::malloc(words.size() * sizeof(uint32_t)));
    if (!heap) return -3;
    std::memcpy(heap, words.data(), words.size() * sizeof(uint32_t));
    *out_words = heap;
    *out_word_count = static_cast<uint32_t>(words.size());
    return 0;
}

extern "C" int dw8_vk_build_builtin_spv(dw8_vk_builtin_spv_kind_t kind,
                                        uint32_t **out_words,
                                        uint32_t *out_word_count) {
    return dw8_vk_build_builtin_spv_ex(kind, 0, out_words, out_word_count);
}

extern "C" void dw8_vk_free_shader_info(dw8_vk_shader_info_t *info) {
    if (!info) return;
    std::free(info->spv_words);
    info->spv_words = nullptr;
    info->spv_word_count = 0u;
}

extern "C" void dw8_vk_free_spv_words(uint32_t *words) {
    std::free(words);
}