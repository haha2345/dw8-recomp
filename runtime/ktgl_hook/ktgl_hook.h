#ifndef DW8_KTGL_HOOK_H
#define DW8_KTGL_HOOK_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum dw8_ktgl_pass_kind {
    DW8_KTGL_PASS_SHADOW_LSP    = 0, /* CCascadeLSPShadowMapChannel@ktgl */
    DW8_KTGL_PASS_GBUFFER_MODEL = 1, /* CGBufferAccessory@ktgl / CModelObjectChannel@ktgl */
    DW8_KTGL_PASS_EFFECT        = 2, /* CEffectChannel@ktgl */
    DW8_KTGL_PASS_POST_EFFECT   = 3, /* CPostEffectSystem@ktgl / HexDOF */
    DW8_KTGL_PASS_UI_2D         = 4, /* CPrimVSTrans2D / CUIWindow */
    DW8_KTGL_PASS_UNKNOWN       = 5
} dw8_ktgl_pass_kind_t;

typedef struct dw8_ktgl_const_state {
    float    vs_c[256][4];
    float    ps_c[224][4];
    int32_t  vs_i[16][4];
    int32_t  ps_i[16][4];
    uint32_t vs_bool_mask;
    uint32_t ps_bool_mask;
    uint64_t dirty_vs_f[4];
    uint64_t dirty_ps_f[4];
    uint16_t dirty_vs_min;
    uint16_t dirty_vs_max;
    uint16_t dirty_ps_min;
    uint16_t dirty_ps_max;
    uint32_t vs_generation;
    uint32_t ps_generation;
    uint8_t  vs_dirty_any;
    uint8_t  ps_dirty_any;
    uint8_t  vs_aux_dirty;
    uint8_t  ps_aux_dirty;
} dw8_ktgl_const_state_t;

typedef struct dw8_ktgl_frame_stats {
    uint64_t shadow_passes;
    uint64_t model_gbuffer_passes;
    uint64_t effect_passes;
    uint64_t post_effect_passes;
    uint64_t hex_dof_replaced;
    uint64_t ui_2d_draws;
    uint64_t const_coalesced_flushes;
    uint64_t const_raw_calls;
    uint64_t hor_plus_proj_fixes;
    uint32_t hooks_installed_mask;
    uint32_t hooks_disabled_mask;
    uint64_t vs_hor_plus_fixes;
    uint64_t ultra_quality_enforced;
    uint64_t lod_hooks_active;
} dw8_ktgl_frame_stats_t;

/* Channel hook VA descriptors (discovered via MSVC RTTI + dw8_pattern_scan) */
typedef struct dw8_ktgl_hook_desc {
    const char *name;
    const char *rtti_mangled;
    uint32_t    vtable_va;
    uint32_t    slot_index;
    uint32_t    target_va;
    int         installed;
    int         disabled;
} dw8_ktgl_hook_desc_t;

/* Initialize pattern + RTTI hook discovery for the 5 ktgl channel boundaries.
 * Returns number of installed hooks (>= 0), or < 0 on fatal error. */
int dw8_ktgl_hook_init(void);
void dw8_ktgl_hook_shutdown(void);

/* Frame lifecycle & channel classification */
void dw8_ktgl_begin_frame(uint32_t out_w, uint32_t out_h);
void dw8_ktgl_end_frame(void);

/*Explicitly notify pass boundary from either RTTI-hooked guest calls or D3D9 draw heuristics.*/
void dw8_ktgl_enter_pass(dw8_ktgl_pass_kind_t pass);
dw8_ktgl_pass_kind_t dw8_ktgl_get_current_pass(void);
int dw8_ktgl_is_3d_scene_ended(void);
int dw8_ktgl_is_ui_pass(void);
int dw8_ktgl_is_hex_dof_active(void);

/* Called by d3d9_shim on SetTransform(D3DTS_PROJECTION, mat).
 * Applies 16:10 (3040x1904) Hor+ projection correction vs DW8's hardcoded 16:9 FOV
 * during 3D scene passes; returns 1 if out_fixed_mat4x4 was written, 0 if passthrough. */
int dw8_ktgl_on_set_transform(uint32_t state_type, const float *mat4x4, float *out_fixed_mat4x4);

/* Adjust contiguous D3D9 vertex-shader float constants for 16:10 (3040x1904) Hor+
 * when a 4x4 perspective projection matrix (~16:9) is uploaded during GBUFFER_MODEL
 * or EFFECT passes (never UI_2D, POST_EFFECT, or SHADOW_LSP).
 * Safe for in-place use (in_vec4 == out_vec4). Returns 1 if adjusted, 0 if passthrough. */
int dw8_ktgl_adjust_vs_proj_constants(uint32_t start, const float *in_vec4,
                                      uint32_t count, float *out_vec4);

/* Called by d3d9_shim before/after draws to classify 2D UI vs 3D if guest hooks are bypassed. */
void dw8_ktgl_notify_draw(int has_rhw_decl, uint32_t primitive_count);

/* Dirty VS/PS constant coalescing -> UBO + Push Rings */
void dw8_ktgl_const_set_vs_f(uint32_t start, const float *data, uint32_t count);
void dw8_ktgl_const_set_ps_f(uint32_t start, const float *data, uint32_t count);
void dw8_ktgl_const_set_vs_i(uint32_t start, const int32_t *data, uint32_t count);
void dw8_ktgl_const_set_ps_i(uint32_t start, const int32_t *data, uint32_t count);
void dw8_ktgl_const_set_vs_b(uint32_t start, const int32_t *data, uint32_t count);
void dw8_ktgl_const_set_ps_b(uint32_t start, const int32_t *data, uint32_t count);
void dw8_ktgl_reset_constants(void);

const dw8_ktgl_const_state_t *dw8_ktgl_get_const_state(void);

/* Coalesce pending dirty ranges into tight contiguous intervals and clear dirty bits.
 * Returns bitmask: bit 0 = VS dirty, bit 1 = PS dirty, bit 2 = VS/PS bool/int dirty. */
int dw8_ktgl_coalesce_dirty_constants(uint32_t *out_vs_min, uint32_t *out_vs_count,
                                      uint32_t *out_ps_min, uint32_t *out_ps_count);

void dw8_ktgl_get_stats(dw8_ktgl_frame_stats_t *out_stats);
size_t dw8_ktgl_get_hook_descs(dw8_ktgl_hook_desc_t *out_descs, size_t max_descs);

#ifdef __cplusplus
}
#endif

#endif /* DW8_KTGL_HOOK_H */
