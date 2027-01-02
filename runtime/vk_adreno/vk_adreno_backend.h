#ifndef DW8_VK_ADRENO_BACKEND_H
#define DW8_VK_ADRENO_BACKEND_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Target Lenovo Legion Y700 Gen 5 (TB323FU / SM8850P / Adreno 840) defaults */
#define DW8_VK_NATIVE_WIDTH        3040u
#define DW8_VK_NATIVE_HEIGHT       1904u
#define DW8_VK_DRS_WIDTH           1520u
#define DW8_VK_DRS_HEIGHT          952u
#define DW8_VK_DRIVER_VERSION      0x8034A01Fu
#define DW8_VK_TILE_HEAP_BYTES     (14929920u) /* 14.24 MiB Heap[2] */
#define DW8_VK_DMA_RING_BYTES      (64u * 1024u * 1024u)
#define DW8_VK_ENC_RING_BYTES      (16u * 1024u * 1024u)
#define DW8_VK_FDM_TILE_SIZE       32u
#define DW8_VK_MAX_FRAMES_IN_FLIGHT 2u

typedef struct dw8_vk_telemetry {
    uint32_t out_width;
    uint32_t out_height;
    uint32_t scene_width;
    uint32_t scene_height;
    uint32_t driver_version;
    int      thermal_level;
    int      drs_active;
    int      sgsr2_active;
    int      fdm_active;
    int      tile_heap_qcom_active;
    int      async_dma_active;
    int      local_read_active;
    uint32_t tile_heap_type_selected; /* e.g. 10 -> 9 -> 0 */
    uint64_t pso_hits;
    uint64_t pso_misses;
    uint64_t prewarm_spv_loaded;
    uint64_t prewarm_pso_loaded;
    uint64_t vuid_errors;
    uint64_t sim_violations;
    uint64_t frames_presented;
    uint64_t device_lost_recoveries;
    uint64_t hot_swapchain_recoveries;
    double   last_hot_recovery_ms;
    double   last_frame_ms;
    uint64_t transient_depth_dont_care_passes;
    uint64_t dram_bw_saved_bytes;
    uint32_t depth_vk_format;
    uint32_t swapchain_image_count;
} dw8_vk_telemetry_t;

/* Lifecycle & Direct3D9 bridge entrypoints */
int  dw8_vk_direct3d_create9(uint32_t sdk_ver, uint32_t d3d9_obj_id);
int  dw8_vk_is_active(void);
void dw8_vk_shutdown(void);

int  dw8_vk_d3d9_create_device(uint32_t adapter, uint32_t dev_type, uint32_t focus_hwnd,
                               uint32_t behavior_flags, uint32_t width, uint32_t height,
                               uint32_t backbuf_fmt, uint32_t ds_fmt, int windowed,
                               uint32_t *out_dev_handle);
int  dw8_vk_d3d9_reset(uint32_t width, uint32_t height, uint32_t backbuf_fmt,
                       uint32_t ds_fmt, int windowed);

/* Surface, <20ms hot-recovery, thermal, and DEVICE_LOST hooks (shared with M4/jni_bridge) */
void dw8_vk_wait_idle_for_surface_loss(void);
void dw8_vk_notify_surface_changed(void *native_window, uint32_t width, uint32_t height,
                                   uint64_t generation);
void dw8_vk_adreno_wait_idle_for_surface_loss(void);
void dw8_vk_adreno_notify_surface_changed(uint32_t surface_gen);
void dw8_vk_adreno_set_thermal_mode(int prefer_power_eff, int enable_fdm_32x32, int enable_drs_sgsr);
int  dw8_vk_hot_recover_swapchain(void *native_window, uint32_t width, uint32_t height,
                                  uint64_t generation);
int  dw8_vk_handle_device_lost(void);

void dw8_vk_set_thermal_level(int level);
int  dw8_vk_get_thermal_level(void);
int  dw8_vk_get_fdm_requested(void);
int  dw8_vk_set_drs_level(int level, int bypass_cooldown);
int  dw8_vk_get_drs_level(void);
int  dw8_vk_spatial_cr_cas_upscale_rgba8(const uint8_t *src_rgba, uint32_t src_w, uint32_t src_h,
                                         uint8_t *dst_rgba, uint32_t dst_w, uint32_t dst_h,
                                         float sharpness, int upscale_enable);

/* Telemetry & prewarm */
uint64_t dw8_vk_get_pso_misses(void);
uint64_t dw8_vk_get_vuid_count(void);
int      dw8_vk_is_validation_layer_active(void);
int      dw8_vk_get_frame_telemetry(dw8_vk_telemetry_t *out);
int      dw8_vk_load_prewarm_caches(const char *prewarm_dir);
int      dw8_vk_save_prewarm_caches(const char *prewarm_dir);

/* Stage 2a: 5-second on-device hardware micro-probe (device_facts.json) */
int      dw8_vk_run_device_facts_probe(void *native_window,
                                       uint32_t win_w,
                                       uint32_t win_h,
                                       const char *build_id,
                                       int caller_x28_trampoline_ok,
                                       const char *out_json_path);

/* Render pass, clear, present, and deterministic frame capture */
void dw8_vk_set_dump_frame(uint32_t frame_num, const char *ppm_path);
void dw8_vk_add_dump_frame(uint32_t frame_num, const char *ppm_path);
int dw8_vk_begin_scene(void);
int dw8_vk_end_scene(void);
int dw8_vk_clear(uint32_t count, const void *rects, uint32_t flags,
                 uint32_t color_argb, float z, uint32_t stencil);
int dw8_vk_present(uint32_t dirty_src_rect, uint32_t dirty_dst_rect);
int dw8_vk_present_frame(uint32_t dirty_src_rect, uint32_t dirty_dst_rect, uint32_t frame_num);

/* Targets, viewport, scissor, fixed-function & pipeline states */
int dw8_vk_set_render_target(uint32_t rt_index, uint32_t surf_id);
int dw8_vk_set_depth_stencil(uint32_t ds_surf_id);
int dw8_vk_stretch_rect(uint32_t src_surf_id, const int32_t *src_rect,
                        uint32_t dst_surf_id, const int32_t *dst_rect,
                        uint32_t filter);
int dw8_vk_get_render_target_data(uint32_t rt_surf_id, void *dst_pixels,
                                  uint32_t dst_pitch, uint32_t dst_w,
                                  uint32_t dst_h, uint32_t dst_d3d_fmt);
int dw8_vk_color_fill(uint32_t dst_surf_id, const int32_t *rect, uint32_t color_argb);
int dw8_vk_set_viewport(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                        float min_z, float max_z);
int dw8_vk_set_scissor(int enable, int32_t left, int32_t top,
                       int32_t right, int32_t bottom);
int dw8_vk_set_scissor_enable(int enable);
int dw8_vk_set_clip_plane(uint32_t idx, const float *plane);
int dw8_vk_set_render_state(uint32_t state, uint32_t value);
int dw8_vk_set_texture_stage_state(uint32_t stage, uint32_t type, uint32_t value);
int dw8_vk_set_sampler_state(uint32_t stage, uint32_t type, uint32_t value);
int dw8_vk_set_transform(uint32_t state_type, const float *mat4x4);
int dw8_vk_set_gamma_ramp(uint32_t flags, const uint16_t *ramp_3x256);
float dw8_vk_depth_bias_scale_for_format(uint32_t vk_depth_format);

/* Textures & surfaces */
int dw8_vk_create_texture(uint32_t tex_id, uint32_t w, uint32_t h, uint32_t levels,
                          uint32_t usage, uint32_t d3d_fmt, uint32_t pool);
int dw8_vk_upload_texture_level(uint32_t tex_id, uint32_t level, const void *pixels,
                                uint32_t src_pitch, uint32_t w, uint32_t h,
                                uint32_t d3d_fmt);
int dw8_vk_create_cube_texture(uint32_t tex_id, uint32_t edge, uint32_t levels,
                               uint32_t usage, uint32_t d3d_fmt, uint32_t pool);
int dw8_vk_upload_cube_face(uint32_t tex_id, uint32_t face, uint32_t level,
                            const void *pixels, uint32_t src_pitch,
                            uint32_t w, uint32_t h, uint32_t d3d_fmt);
int dw8_vk_create_volume_texture(uint32_t tex_id, uint32_t w, uint32_t h, uint32_t depth,
                                 uint32_t levels, uint32_t usage, uint32_t d3d_fmt, uint32_t pool);
int dw8_vk_upload_volume_box(uint32_t tex_id, uint32_t level, const void *pixels,
                             uint32_t row_pitch, uint32_t slice_pitch,
                             uint32_t w, uint32_t h, uint32_t depth, uint32_t d3d_fmt);
int dw8_vk_set_texture(uint32_t stage, uint32_t tex_id);
int dw8_vk_create_render_target_surface(uint32_t surf_id, uint32_t w, uint32_t h,
                                        uint32_t d3d_fmt, int is_depth);
int dw8_vk_release_resource(uint32_t res_id);

/* Geometry & vertex declaration */
int dw8_vk_create_buffer(uint32_t buf_id, uint32_t size_bytes, uint32_t usage, int is_index);
int dw8_vk_upload_buffer(uint32_t buf_id, uint32_t offset, uint32_t size_bytes,
                         const void *data, uint32_t lock_flags);
int dw8_vk_create_vertex_decl(uint32_t decl_id, const void *d3d_elems, uint32_t num_elems);
int dw8_vk_set_vertex_decl(uint32_t decl_id);
int dw8_vk_set_fvf(uint32_t fvf);
int dw8_vk_set_stream_source(uint32_t stream, uint32_t vb_id,
                             uint32_t offset_bytes, uint32_t stride);
int dw8_vk_set_indices(uint32_t ib_id);

/* Shaders & constants (SM3.0 -> SPIR-V 1.5 + Dirty UBO/Push Ring) */
int dw8_vk_create_shader(uint32_t shader_id, const uint32_t *bytecode,
                         uint32_t max_dwords, int is_ps);
int dw8_vk_set_shader(uint32_t shader_id, int is_ps);
int dw8_vk_set_shader_const_f(int is_ps, uint32_t start, const float *data, uint32_t count);
int dw8_vk_set_shader_const_i(int is_ps, uint32_t start, const int32_t *data, uint32_t count);
int dw8_vk_set_shader_const_b(int is_ps, uint32_t start, const int32_t *data, uint32_t count);

/* Draw commands */
int dw8_vk_draw_primitive(uint32_t prim_type, uint32_t start_vertex, uint32_t prim_count);
int dw8_vk_draw_indexed_primitive(uint32_t prim_type, int32_t base_vertex_idx,
                                  uint32_t min_vertex_idx, uint32_t num_vertices,
                                  uint32_t start_idx, uint32_t prim_count);
int dw8_vk_draw_primitive_up(uint32_t prim_type, uint32_t prim_count,
                             const void *vertex_data, uint32_t stride);
int dw8_vk_draw_indexed_primitive_up(uint32_t prim_type, uint32_t min_vertex_idx,
                                     uint32_t num_vertices, uint32_t prim_count,
                                     const void *index_data, uint32_t idx_fmt,
                                     const void *vertex_data, uint32_t stride);

/* Extension allowlist audit helper (exposed for tests/diagnostics) */
int dw8_vk_is_extension_allowed(const char *ext_name);

/* Generic w32_modern RHI engine observer & shader-constant callback table
 * (plume / N64ModernRuntime ultramodern::set_callbacks pattern; zero game-patch headers). */
typedef enum dw8_rhi_pass_kind {
    DW8_RHI_PASS_SHADOW      = 0,
    DW8_RHI_PASS_GBUFFER_3D  = 1,
    DW8_RHI_PASS_EFFECT      = 2,
    DW8_RHI_PASS_POST_EFFECT = 3,
    DW8_RHI_PASS_UI_2D       = 4,
    DW8_RHI_PASS_UNKNOWN     = 5
} dw8_rhi_pass_kind_t;

typedef struct dw8_rhi_shader_const_view {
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
} dw8_rhi_shader_const_view_t;

typedef struct dw8_rhi_engine_callbacks {
    int  (*on_backend_init)(void);
    void (*on_backend_shutdown)(void);
    void (*on_begin_frame)(uint32_t out_w, uint32_t out_h);
    void (*on_end_frame)(void);
    dw8_rhi_pass_kind_t (*get_current_pass)(void);
    int  (*is_ui_pass)(void);
    int  (*consume_dof_pass_flag)(void);
    void (*notify_draw)(int has_rhw_decl, uint32_t primitive_count);
    int  (*on_set_transform)(uint32_t state_type, const float *mat4x4, float *out_fixed_mat4x4);
    void (*const_set_vs_f)(uint32_t start, const float *data, uint32_t count);
    void (*const_set_ps_f)(uint32_t start, const float *data, uint32_t count);
    void (*const_set_vs_i)(uint32_t start, const int32_t *data, uint32_t count);
    void (*const_set_ps_i)(uint32_t start, const int32_t *data, uint32_t count);
    void (*const_set_vs_b)(uint32_t start, const int32_t *data, uint32_t count);
    void (*const_set_ps_b)(uint32_t start, const int32_t *data, uint32_t count);
    const dw8_rhi_shader_const_view_t *(*get_const_state)(void);
    int  (*coalesce_dirty_constants)(uint32_t *out_vs_min, uint32_t *out_vs_count,
                                     uint32_t *out_ps_min, uint32_t *out_ps_count);
    int  (*read_frame_step_state)(uint32_t *out_step_val, uint32_t *out_cutscene_val);
    void (*write_frame_step_state)(uint32_t next_step_val);
} dw8_rhi_engine_callbacks_t;

void dw8_vk_register_engine_callbacks(const dw8_rhi_engine_callbacks_t *cbs);
const dw8_rhi_engine_callbacks_t *dw8_vk_get_engine_callbacks(void);

#ifdef __cplusplus
}
#endif

#endif /* DW8_VK_ADRENO_BACKEND_H */
