/*
 * tools/shader_lift/sm3_spv_emit.h
 *
 * Direct3D 9 SM2.0 / SM3.0 -> Vulkan 1.4 SPIR-V emitter and built-in helper
 * shader generator for Lenovo Legion Y700 Gen 5 (Adreno 840, driver 0x8034A01F).
 *
 * Binding Contract (must match runtime/vk_adreno/ 100%):
 *   - Push Constants (60 B <= 64 B RHI budget, stages = VS | FS): dw8_vk_push_constants_t
 *   - Specialization Constants (re-spirv microsecond dead-OpKill pruning):
 *       SpecId 0 = DW8_VK_SPEC_ID_ALPHA_FUNC (0..8; 0/8 pruned to 0 OpKill for Adreno 840 LRZ)
 *       SpecId 2 = DW8_VK_SPEC_ID_PS_SRGB_WRITE (0/1 IEC 61966-2-1 linear->sRGB on Location 0)
 *   - Set 0, Binding 0: VS float/int/clip UBO
 *   - Set 0, Binding 1: PS float/int UBO
 *   - Set 1, Binding 0..15:  PS combined image samplers (s0..s15)
 *   - Set 1, Binding 16..19: VS VTF combined image samplers (s0..s3)
 *   - Set 2, Binding 0..5:   SubpassData input attachments (VK_KHR_dynamic_rendering_local_read)
 *
 * Linkage Contract (VK_KHR_maintenance5 + negative viewport height -> +Y up NDC):
 *   - COLOR0..1     -> Location 0..1 (FP32 storage + RelaxedPrecision in VS/PS)
 *   - TEXCOORD0..15 -> Location 2..17 (strict FP32)
 *   - FOG0          -> Location 18 (strict FP32)
 *
 * Adreno 840 hardware compliance:
 *   - ZERO OpTypeFloat 16 instructions emitted anywhere.
 *   - RelaxedPrecision taint analysis exempts oDepth, coordinates, shadow PCF/compare,
 *     and water/reflection paths.
 */
#ifndef DW8_SHADER_LIFT_SM3_SPV_EMIT_H
#define DW8_SHADER_LIFT_SM3_SPV_EMIT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DW8_VK_MAX_PS_CONST_REGS   224u
#define DW8_VK_MAX_VS_CONST_REGS   256u
#define DW8_VK_MAX_PS_SAMPLERS     16u
#define DW8_VK_MAX_VS_SAMPLERS     4u
#define DW8_VK_VS_SAMP_BIND_BASE   16u

/* D3DCMPFUNC values for OpSpecConstant DW8_VK_SPEC_ID_ALPHA_FUNC (0..8; 0 = disabled) */
#define DW8_VK_ALPHA_DISABLED      0u
#define DW8_VK_ALPHA_NEVER         1u
#define DW8_VK_ALPHA_LESS          2u
#define DW8_VK_ALPHA_EQUAL         3u
#define DW8_VK_ALPHA_LESSEQUAL     4u
#define DW8_VK_ALPHA_GREATER       5u
#define DW8_VK_ALPHA_NOTEQUAL      6u
#define DW8_VK_ALPHA_GREATEREQUAL  7u
#define DW8_VK_ALPHA_ALWAYS        8u
#define DW8_VK_ALPHA_FUNC_MASK     0x0Fu

/* SPIR-V OpSpecConstant SpecId assignments folded via embedded re-spirv */
#define DW8_VK_SPEC_ID_ALPHA_FUNC    0u
#define DW8_VK_SPEC_ID_PS_SRGB_WRITE 2u

/* 60-byte Push Constant block (fits inside aot::rhi::kPushConstantBytes == 64 B) */
typedef struct {
    float    vs_inv_vp[2];         /* offset 0  */
    uint32_t vs_bool_mask;         /* offset 8  */
    uint32_t vs_dec3n_attr_mask;   /* offset 12 */
    float    vs_jitter_ndc[2];     /* offset 16 */
    float    ps_alpha_ref;         /* offset 24 */
    uint32_t ps_bool_mask;         /* offset 28 */
    uint32_t ps_sampler_dref_mask; /* offset 32 */
    uint32_t ps_sampler_proj_mask; /* offset 36 */
    float    ps_vpos_scale[2];     /* offset 40 */
    uint32_t vs_clip_plane_mask;   /* offset 48 */
    float    vs_point_size;        /* offset 52 */
    float    vs_point_max;         /* offset 56 */
} dw8_vk_push_constants_t;

#ifdef __cplusplus
static_assert(sizeof(dw8_vk_push_constants_t) == 60, "dw8_vk_push_constants_t must be 60 bytes");
#endif

typedef struct {
    uint32_t vs_decl_dec3n_mask;
    uint32_t ps_allowed_loc_mask;
    uint32_t ps_fp32_rt_mask;
    int      disable_depth_out;
    int      disable_fp16;
    int      strict_fp16_taint;
    int      water_refl_fp32;
    uint32_t local_read_mask;
    uint32_t local_read_depth_mask;
    uint32_t local_read_r16f_mask;
    uint8_t  local_read_binding[16];
    uint8_t  local_read_ia_idx[16];
    uint8_t  enable_clip_distance;
    uint8_t  emit_point_size;
    uint8_t  point_sprite_enable;
    uint8_t  override_depth_out;
    uint8_t  ps_fp16_rt_clamp_mask;
    uint32_t hw_pcf_mask;
    uint32_t depth_sampler_mask;
    uint32_t r32f_shadow_samp_mask;
    uint8_t  r32f_vogel_taps;
    uint8_t  enable_schlick_fresnel;
    uint8_t  _pad_r32f[2];
    uint32_t schlick_refl_samp_mask;
    uint32_t rt_uv_scale_samp_mask;
    float    r32f_vogel_radius;
    float    r32f_shadow_bias;
} dw8_vk_spv_options_t;

typedef struct {
    uint64_t  bytecode_hash64;
    uint32_t  input_mask;
    uint32_t  output_mask;
    uint32_t  sampler_mask;
    uint32_t  cube_sampler_mask;
    uint32_t  vol_sampler_mask;
    uint32_t  max_const_reg;
    uint32_t  ubo_vec4_count;
    uint32_t  vs_out_loc_mask;
    uint32_t  ps_in_loc_mask;
    int       is_ps;
    int       writes_depth;
    int       emitted_depth_out;
    int       uses_vpos;
    int       uses_psize;
    int       has_texkill; /* 1 when source SM2/SM3 bytecode contains OP_TEXKILL */
    uint32_t  stat_total_insns;
    uint32_t  stat_fp16_insns;
    uint32_t  stat_exempt_insns;
    uint32_t  stat_f16_type_insns; /* MUST always be 0 on Adreno 840 */
    uint32_t *spv_words;
    uint32_t  spv_word_count;
} dw8_vk_shader_info_t;

typedef enum {
    DW8_VK_BUILTIN_VS_PASSTHRU_RHW    = 0,
    DW8_VK_BUILTIN_VS_FULLSCREEN_QUAD = 1,
    DW8_VK_BUILTIN_VS_STRETCH_RECT    = 2,
    DW8_VK_BUILTIN_FS_BLIT_COPY       = 3,
    DW8_VK_BUILTIN_FS_SGSR_V1_5TAP    = 4,
    DW8_VK_BUILTIN_FS_NULL            = 5,
    DW8_VK_BUILTIN_FS_VCOL            = 6,
    DW8_VK_BUILTIN_FS_WHITE           = 7,
    DW8_VK_BUILTIN_FS_LOCAL_COPY      = 8,
    DW8_VK_BUILTIN_FS_HEX_DOF_FAST    = 9,
    DW8_VK_BUILTIN_FS_SGSR2_CONVERT   = 10,
    DW8_VK_BUILTIN_FS_SGSR2_UPSCALE   = 11,
    DW8_VK_BUILTIN_FS_FFP_MODULATE    = 12,
    DW8_VK_BUILTIN_FS_CAS             = 13,
    DW8_VK_BUILTIN_FS_SPATIAL_CR_CAS  = 14
} dw8_vk_builtin_spv_kind_t;

/* Translate D3D9 SM2.0/SM3.0 bytecode to Vulkan 1.4 SPIR-V.
 * Returns 0 on success, non-zero on error. */
int dw8_vk_translate_sm3_to_spv(const uint32_t *bytecode,
                                uint32_t max_dwords,
                                int is_ps,
                                const dw8_vk_spv_options_t *opts,
                                dw8_vk_shader_info_t *out_info,
                                char *err_buf,
                                size_t err_cap);

/* Build a built-in helper shader SPIR-V module.
 * Default dw8_vk_build_builtin_spv() emits strictly FP32 (0 RelaxedPrecision).
 * Caller must release *out_words via dw8_vk_free_spv_words(). */
int dw8_vk_build_builtin_spv(dw8_vk_builtin_spv_kind_t kind,
                             uint32_t **out_words,
                             uint32_t *out_word_count);

int dw8_vk_build_builtin_spv_ex(dw8_vk_builtin_spv_kind_t kind,
                                int allow_fp16,
                                uint32_t **out_words,
                                uint32_t *out_word_count);

void dw8_vk_free_shader_info(dw8_vk_shader_info_t *info);
void dw8_vk_free_spv_words(uint32_t *words);

/* Returns count of OpTypeFloat 16 declarations in a SPIR-V binary (must be 0). */
uint32_t dw8_vk_spv_count_float16_types(const uint32_t *words, uint32_t word_count);

/* Returns count of OpKill (opcode 252) instructions in a SPIR-V binary. */
uint32_t dw8_vk_spv_count_op_kill(const uint32_t *words, uint32_t word_count);

/* Returns count of OpSpecConstant* instructions in a SPIR-V binary. */
uint32_t dw8_vk_spv_count_spec_constants(const uint32_t *words, uint32_t word_count);

/* Fold OpSpecConstant (SpecId 0 = alpha_func, SpecId 2 = ps_srgb_write) and prune dead
 * branches (eliminating OpKill for ALPHA_DISABLED=0 and ALPHA_ALWAYS=8) via re-spirv.
 * Caller must release *out_words via dw8_vk_free_spv_words(). Returns 0 on success. */
int dw8_vk_specialize_ps_spv(const uint32_t *base_words,
                             uint32_t base_word_count,
                             uint32_t alpha_func,
                             uint32_t ps_srgb_write,
                             uint32_t **out_words,
                             uint32_t *out_word_count);

/* Returns count of OpDecorate/OpMemberDecorate RelaxedPrecision annotations in a SPIR-V binary. */
uint32_t dw8_vk_spv_count_relaxed_precision(const uint32_t *words, uint32_t word_count);

/* SM3->SPIR-V emitter & FP16 taint-analysis schema version mixed into options_hash32.
 * Bump whenever SPIR-V emission semantics or taint rules change so stale .dw8spv v2
 * entries are deterministically rejected under dual-key (bytecode_hash64, options_hash32). */
#define DW8_SM3_EMITTER_SCHEMA_VER    0x00020400u

/* Canonical default SM3->SPIR-V prewarm/JIT options shared 1:1 by dw8_shader_lift_cli
 * and runtime/vk_adreno (pure FP32: disable_fp16=1, ps_fp32_rt_mask=0xF,
 * strict_fp16_taint=1, water_refl_fp32=1). */
dw8_vk_spv_options_t dw8_vk_default_prewarm_opts(void);

/* Compute deterministic non-zero FNV-1a 32-bit hash over canonicalized
 * dw8_vk_spv_options_t || DW8_SM3_EMITTER_SCHEMA_VER (returns 0x80000001u if raw hash == 0). */
uint32_t dw8_vk_compute_spv_options_hash32(const dw8_vk_spv_options_t *opts);

/* Frozen v2 prewarm SPIR-V cache format (.dw8spv), keyed to Adreno 840 driverVersion
 * and dual-keyed per entry by (bytecode_hash64, options_hash32).
 * STRICTLY FROZEN at 16 B header + 64 B entry (DO NOT bump version or add uuid). */
#define DW8_SPV_CACHE_MAGIC           0x56505338u /* "8SPV" */
#define DW8_SPV_CACHE_VERSION         2u
#define DW8_ADRENO840_DRIVER_VERSION  0x8034A01Fu

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t driver_version;
    uint32_t entry_count;
} dw8_spv_cache_header_t;

typedef struct {
    uint64_t bytecode_hash64;
    uint32_t options_hash32;
    uint32_t is_ps;
    uint32_t input_mask;
    uint32_t output_mask;
    uint32_t sampler_mask;
    uint32_t cube_sampler_mask;
    uint32_t vol_sampler_mask;
    uint32_t ubo_vec4_count;
    uint32_t vs_out_loc_mask;
    uint32_t ps_in_loc_mask;
    uint32_t flags; /* bit0=writes_depth, bit1=emitted_depth_out, bit2=uses_vpos, bit3=uses_psize */
    uint32_t spv_byte_offset;
    uint32_t spv_word_count;
} dw8_spv_cache_entry_t;

#ifdef __cplusplus
static_assert(sizeof(dw8_spv_cache_header_t) == 16, "dw8_spv_cache_header_t frozen at 16 bytes");
static_assert(sizeof(dw8_spv_cache_entry_t) == 64, "dw8_spv_cache_entry_t frozen at 64 bytes");
#endif

#ifdef __cplusplus
}
#endif

#endif /* DW8_SHADER_LIFT_SM3_SPV_EMIT_H */
