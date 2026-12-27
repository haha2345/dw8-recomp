/*
 * tools/shader_lift/sm3_ir.h
 *
 * Direct3D 9 SM2.0 / SM3.0 bytecode parser, Typed SSA IR lowering, and
 * Adreno 840 FP16 (RelaxedPrecision) taint analyzer.
 *
 * Hardware invariants (Adreno 840 Vulkan 1.4, driver 0x8034A01F):
 *   - NEVER emit OpTypeFloat 16 (shaderDenormPreserveFloat16=1 requires OpTypeFloat 32
 *     storage/IO/UBO/push + OpDecorate RelaxedPrecision on eligible PS color paths).
 *   - Strictly exempt depth/oDepth, coordinates, shadow PCF/compare, and
 *     water/reflection paths from RelaxedPrecision taint.
 */
#ifndef DW8_SHADER_LIFT_SM3_IR_H
#define DW8_SHADER_LIFT_SM3_IR_H

#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace dw8::sm3 {

/* User varying location contract (shared with sm3_spv_emit & vk_adreno) */
static constexpr uint32_t kLocColor0        = 0u;
static constexpr uint32_t kLocColor1        = 1u;
static constexpr uint32_t kLocTexcoordBase  = 2u;   /* TEXCOORD0..15 -> loc 2..17 */
static constexpr uint32_t kLocFog0          = 18u;

/* Exact D3D9 D3DSIO opcodes (bottom 16 bits of instruction token) */
enum Opcode : uint32_t {
    OP_NOP          = 0u,
    OP_MOV          = 1u,
    OP_ADD          = 2u,
    OP_SUB          = 3u,
    OP_MAD          = 4u,
    OP_MUL          = 5u,
    OP_RCP          = 6u,
    OP_RSQ          = 7u,
    OP_DP3          = 8u,
    OP_DP4          = 9u,
    OP_MIN          = 10u,
    OP_MAX          = 11u,
    OP_SLT          = 12u,
    OP_SGE          = 13u,
    OP_EXP          = 14u,
    OP_LOG          = 15u,
    OP_LIT          = 16u,
    OP_DST          = 17u,
    OP_LRP          = 18u,
    OP_FRC          = 19u,
    OP_M4x4         = 20u,
    OP_M4x3         = 21u,
    OP_M3x4         = 22u,
    OP_M3x3         = 23u,
    OP_M3x2         = 24u,
    OP_CALL         = 25u,
    OP_CALLNZ       = 26u,
    OP_LOOP         = 27u,
    OP_RET          = 28u,
    OP_ENDLOOP      = 29u,
    OP_LABEL        = 30u,
    OP_DCL          = 31u,
    OP_POW          = 32u,
    OP_CRS          = 33u,
    OP_SGN          = 34u,
    OP_ABS          = 35u,
    OP_NRM          = 36u,
    OP_SINCOS       = 37u,
    OP_REP          = 38u,
    OP_ENDREP       = 39u,
    OP_IF           = 40u,
    OP_IFC          = 41u,
    OP_ELSE         = 42u,
    OP_ENDIF        = 43u,
    OP_BREAK        = 44u,
    OP_BREAKC       = 45u,
    OP_MOVA         = 46u,
    OP_DEFB         = 47u,
    OP_DEFI         = 48u,

    OP_TEXCOORD     = 64u,
    OP_TEXKILL      = 65u,
    OP_TEXLD        = 66u,
    OP_TEXBEM       = 67u,
    OP_TEXBEML      = 68u,
    OP_TEXREG2AR    = 69u,
    OP_TEXREG2GB    = 70u,
    OP_TEXM3x2PAD   = 71u,
    OP_TEXM3x2TEX   = 72u,
    OP_TEXM3x3PAD   = 73u,
    OP_TEXM3x3TEX   = 74u,
    OP_TEXM3x3DIFF  = 75u,
    OP_TEXM3x3SPEC  = 76u,
    OP_TEXM3x3VSPEC = 77u,
    OP_EXPP         = 78u,
    OP_LOGP         = 79u,
    OP_CND          = 80u,
    OP_DEF          = 81u,
    OP_TEXREG2RGB   = 82u,
    OP_TEXDP3TEX    = 83u,
    OP_TEXM3x2DEPTH = 84u,
    OP_TEXDP3       = 85u,
    OP_TEXM3x3      = 86u,
    OP_TEXDEPTH     = 87u,
    OP_CMP          = 88u,
    OP_BEM          = 89u,
    OP_DP2ADD       = 90u,
    OP_DSX          = 91u,
    OP_DSY          = 92u,
    OP_TEXLDD       = 93u,
    OP_SETP         = 94u,
    OP_TEXLDL       = 95u,
    OP_BREAKP       = 96u,

    OP_PHASE        = 0xFFFDu,
    OP_COMMENT      = 0xFFFEu,
    OP_END          = 0xFFFFu
};

/* Register types (D3DSHADER_PARAM_REGISTER_TYPE) */
enum RegType : uint32_t {
    REG_TEMP        = 0u,   /* r# */
    REG_INPUT       = 1u,   /* v# */
    REG_CONST       = 2u,   /* c# */
    REG_ADDR_TEX    = 3u,   /* a0 (VS) / t# (PS < 3.0) */
    REG_RASTOUT     = 4u,   /* oPos(0), oFog(1), oPts(2) */
    REG_ATTROUT     = 5u,   /* oD0, oD1 */
    REG_TEXCRDOUT   = 6u,   /* oT0..oT7 (SM < 3.0) / REG_OUTPUT (SM 3.0) */
    REG_OUTPUT      = 6u,   /* o# (SM 3.0) */
    REG_CONSTINT    = 7u,   /* i# */
    REG_COLOROUT    = 8u,   /* oC0..oC3 */
    REG_DEPTHOUT    = 9u,   /* oDepth */
    REG_SAMPLER     = 10u,  /* s# */
    REG_CONST2      = 11u,  /* c2048..c4095 */
    REG_CONST3      = 12u,
    REG_CONST4      = 13u,
    REG_CONSTBOOL   = 14u,  /* b# */
    REG_LOOP        = 15u,  /* aL */
    REG_TEMPFLOAT16 = 16u,
    REG_MISCTYPE    = 17u,  /* vPos(0), vFace(1) */
    REG_LABEL       = 18u,
    REG_PREDICATE   = 19u   /* p0 */
};

/* Source modifiers */
enum SrcMod : uint32_t {
    SMOD_NONE    = 0u,
    SMOD_NEG     = 1u,
    SMOD_BIAS    = 2u,
    SMOD_BIASNEG = 3u,
    SMOD_SIGN    = 4u,
    SMOD_SIGNNEG = 5u,
    SMOD_COMP    = 6u,
    SMOD_X2      = 7u,
    SMOD_X2NEG   = 8u,
    SMOD_DZ      = 9u,
    SMOD_DW      = 10u,
    SMOD_ABS     = 11u,
    SMOD_ABSNEG  = 12u,
    SMOD_NOT     = 13u
};

/* D3DDECLUSAGE */
enum DeclUsage : uint32_t {
    USAGE_POSITION     = 0u,
    USAGE_BLENDWEIGHT  = 1u,
    USAGE_BLENDINDICES = 2u,
    USAGE_NORMAL       = 3u,
    USAGE_PSIZE        = 4u,
    USAGE_TEXCOORD     = 5u,
    USAGE_TANGENT      = 6u,
    USAGE_BINORMAL     = 7u,
    USAGE_TESSFACTOR   = 8u,
    USAGE_POSITIONT    = 9u,
    USAGE_COLOR        = 10u,
    USAGE_FOG          = 11u,
    USAGE_DEPTH        = 12u,
    USAGE_SAMPLE       = 13u
};

/* Sampler texture types */
enum SamplerType : uint32_t {
    SAMP_UNKNOWN = 0u,
    SAMP_2D      = 2u,
    SAMP_CUBE    = 3u,
    SAMP_VOLUME  = 4u
};

/* Precision / Taint banks (Adreno 840: RelaxedPrecision only on OpTypeFloat 32) */
enum PrecBank : uint8_t {
    BANK_NONE = 0u,
    BANK_FP32 = 1u,
    BANK_FP16 = 2u   /* Emits OpDecorate RelaxedPrecision on FP32 SSA values */
};

enum class SsaType : uint8_t {
    Void = 0,
    Bool,
    I32,
    F32,
    Vec2F32,
    Vec3F32,
    Vec4F32,
    Vec4Bool,
    Vec4I32
};

struct Operand {
    uint32_t token     = 0u;
    uint32_t rtype     = 0u;
    uint32_t rnum      = 0u;
    bool     has_rel   = false;
    uint32_t rel_token = 0u;
};

struct Instruction {
    uint32_t             raw_op     = 0u;
    uint32_t             op         = 0u;  /* canonical D3DSIO_* */
    uint32_t             spec       = 0u;  /* (tok >> 16) & 0xFF */
    bool                 predicated = false;
    bool                 coissue    = false;
    Operand              pred_op{};
    std::vector<Operand> ops;
};

struct DeclInfo {
    bool     declared = false;
    bool     centroid = false;
    bool     pp       = false;
    uint32_t usage    = 0u;
    uint32_t uindex   = 0u;
};

struct SamplerInfo {
    bool     declared = false;
    uint32_t stype    = SAMP_2D;
};

struct DefFloat {
    uint32_t bits[4]{};
};

struct DefInt {
    int32_t vals[4]{};
};

struct DefBool {
    bool val = false;
};

struct ParsedShader {
    uint32_t major         = 3u;
    uint32_t minor         = 0u;
    bool     is_ps         = false;
    uint64_t bytecode_hash = 0ull;
    uint32_t dword_count   = 0u;

    uint32_t input_mask      = 0u;
    uint32_t output_mask     = 0u;
    uint32_t sampler_mask    = 0u;
    uint32_t max_const_reg   = 0u;
    uint32_t max_temp        = 0u;
    bool     uses_temp       = false;
    bool     uses_a0         = false;
    bool     uses_aL         = false;
    bool     uses_rel_const  = false;
    bool     writes_depth    = false;
    bool     uses_vpos       = false;
    bool     uses_vface      = false;

    DeclInfo    in_decls[16]{};
    DeclInfo    out_decls[16]{};
    SamplerInfo samplers[16]{};

    std::map<uint32_t, DefFloat> def_floats;
    std::map<uint32_t, DefInt>   def_ints;
    std::map<uint32_t, DefBool>  def_bools;
    std::vector<Instruction>     insns;
};

/* Typed SSA IR nodes */
struct SsaValue {
    uint32_t id        = 0u;
    SsaType  type      = SsaType::Vec4F32;
    PrecBank precision = BANK_FP32;
    uint32_t source_insn = 0u;
    uint8_t  taint_flags = 0u; /* bit0=depth, bit1=coord, bit2=shadow, bit3=water_refl, bit4=precise, bit5=conservative */
};

enum TaintFlag : uint8_t {
    TAINT_NONE         = 0u,
    TAINT_DEPTH        = 1u << 0,
    TAINT_COORD        = 1u << 1,
    TAINT_SHADOW       = 1u << 2,
    TAINT_WATER_REFL   = 1u << 3,
    TAINT_PRECISE      = 1u << 4,
    TAINT_CONSERVATIVE = 1u << 5
};

struct SsaInst {
    uint32_t              parsed_idx = 0u;
    uint32_t              op         = 0u;
    uint32_t              dst_val_id = 0u;
    std::vector<uint32_t> src_val_ids;
    PrecBank              exec_prec  = BANK_FP32;
    uint8_t               taint_flags = TAINT_NONE;
};

struct SsaProgram {
    bool                  is_ps = false;
    std::vector<SsaValue> values;
    std::vector<SsaInst>  insts;
    uint32_t              total_ops   = 0u;
    uint32_t              fp16_ops    = 0u;
    uint32_t              exempt_ops  = 0u;
};

/* Per-lane reaching definitions & FP16 precision analysis */
struct RegDefSet {
    std::vector<uint32_t> defs; /* indices into ps.insns */
};

struct Fp16Options {
    uint32_t ps_allowed_loc_mask  = 0xFFFFFFFFu;
    uint32_t ps_fp32_rt_mask      = 0u;
    uint32_t depth_sampler_mask   = 0u;
    uint32_t r32f_shadow_samp_mask = 0u;
    uint32_t hw_pcf_mask          = 0u;
    uint32_t local_read_depth_mask = 0u;
    bool     disable_fp16         = false;
    bool     strict_fp16_taint    = true;  /* Default ON for DW8 Adreno safety */
    bool     water_refl_fp32      = true;  /* Strictly exempt water/reflection */
};

struct Fp16Analysis {
    bool     enabled                 = false;
    uint32_t num_temps               = 0u;
    bool     any_r_temp              = false;
    bool     any_hr_temp             = false;
    uint32_t water_2d_samp_mask      = 0u;
    uint32_t cube_samp_mask          = 0u;
    uint32_t rdef_fixed_point_iters  = 0u;
    uint32_t taint_fixed_point_iters = 0u;
    bool     has_conservative_cf_rel = false;
    bool     is_water_cube_ps        = false;

    /* Indexed by [insn_idx][0..3] */
    std::vector<std::array<uint8_t, 4>> def_bank;
    /* Indexed by [insn_idx] */
    std::vector<uint8_t>                is_fp32_out;
    std::vector<uint8_t>                is_fp32_sink_def;
    std::vector<std::array<uint8_t, 4>> is_fp32_sink_read;
    std::vector<uint8_t>                insn_taint_flags;

    /* Reaching definitions at each instruction for temp registers [insn_idx][reg*4 + lane] */
    std::vector<std::vector<RegDefSet>> reaching_defs;

    const RegDefSet *find_rdef(size_t insn_idx, uint32_t rnum, uint32_t lane) const;
    bool can_exec_fp16(const ParsedShader &ps, uint32_t ps_allowed_loc_mask,
                       size_t insn_idx, bool adreno_relaxed) const;
};

/* Token decoding helpers */
inline uint32_t decode_reg_type(uint32_t tok) {
    return ((tok >> 28) & 0x7u) | (((tok >> 11) & 0x3u) << 3);
}
inline uint32_t decode_reg_num(uint32_t tok) {
    return tok & 0x7FFu;
}
inline uint32_t decode_swizzle(uint32_t tok) {
    return (tok >> 16) & 0xFFu;
}
inline uint32_t decode_wmask(uint32_t tok) {
    return (tok >> 16) & 0xFu;
}
inline uint32_t decode_dst_mod(uint32_t tok) {
    return (tok >> 20) & 0xFu;
}
inline uint32_t decode_dst_shift(uint32_t tok) {
    return (tok >> 24) & 0xFu;
}
inline uint32_t decode_src_mod(uint32_t tok) {
    return (tok >> 24) & 0xFu;
}

bool insn_has_dst(uint32_t op);
uint32_t operand_needed_lanes(const Instruction &insn, size_t op_idx);
bool semantic_to_user_loc(uint32_t usage, uint32_t uindex, uint32_t *out_loc);
uint64_t hash_sm3_bytecode(const uint32_t *bytecode, uint32_t max_dwords);

bool parse_bytecode(const uint32_t *bytecode, uint32_t max_dwords, int is_ps_hint,
                    ParsedShader &out, std::string &err);

void lower_to_ssa(const ParsedShader &ps, const Fp16Analysis &fp16, SsaProgram &out_ssa);

void analyze_fp16(const ParsedShader &ps, const Fp16Options &opts, Fp16Analysis &out);

} /* namespace dw8::sm3 */

#endif /* DW8_SHADER_LIFT_SM3_IR_H */