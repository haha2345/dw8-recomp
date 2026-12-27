/*
 * runtime/audio/faudio_backend.h
 *
 * Real FAudio backend interface for XAudio2 2.7 COM shims.
 * Active when compiled with -DDW8_ENABLE_FAUDIO.
 */
#ifndef DW8_FAUDIO_BACKEND_H
#define DW8_FAUDIO_BACKEND_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Orthogonal atomic pause reason bits (g_pause_reasons) */
#define DW8_PAUSE_APP     (1u << 0) /* Activity/app lifecycle onPause/onResume */
#define DW8_PAUSE_SURFACE (1u << 1) /* Surface lost/destroyed */
#define DW8_PAUSE_FOCUS   (1u << 2) /* AudioFocus loss / transient loss */
#define DW8_PAUSE_NOISY   (1u << 3) /* ACTION_AUDIO_BECOMING_NOISY (manual clear only) */

/* Audio focus & routing events mapped from Android AudioFocusController */
#define DW8_AUDIO_FOCUS_GAIN                     1
#define DW8_AUDIO_FOCUS_LOSS                    (-1)
#define DW8_AUDIO_FOCUS_LOSS_TRANSIENT          (-2)
#define DW8_AUDIO_FOCUS_LOSS_TRANSIENT_CAN_DUCK (-3)
#define DW8_AUDIO_FOCUS_BECOMING_NOISY          (-10)
#define DW8_AUDIO_FOCUS_CLEAR_NOISY              10

/* 15 ms -12.0 dB cosine ducking envelope parameters */
#define DW8_DUCK_MS       15u
#define DW8_DUCK_MIN_GAIN 0.25118864f /* 10^(-12/20) = -12.0 dB */

/* Host-testable ducking DSP state (plain uint32_t for C++ header compatibility) */
typedef struct dw8_faudio_duck_state {
    uint32_t sample_rate;
    uint32_t duck_len;
    uint32_t duck_pos;
    uint32_t duck_target;
} dw8_faudio_duck_state_t;

#if defined(DW8_ENABLE_FAUDIO) || defined(DW8_AUDIO_HOST_TEST)
void     dw8_faudio_set_pause_reason(uint32_t bit, int paused);
uint32_t dw8_faudio_get_pause_reasons(void);
void     dw8_faudio_set_surface_paused(int paused);
void     dw8_faudio_set_app_paused(int paused);
void     dw8_faudio_on_audio_focus_event(int focus_event);
int      dw8_faudio_is_duck_requested(void);
void     dw8_faudio_set_paused(int paused); /* backward compat: maps to DW8_PAUSE_APP only */

/* Dynamic audio device ID table (replaces hardcoded 16-device bitmask, M2.9 / P1-22). */
typedef struct dw8_audio_dev_table {
    uint32_t *ids;
    size_t    count;
    size_t    cap;
} dw8_audio_dev_table_t;

int  dw8_audio_dev_table_add(dw8_audio_dev_table_t *tbl, uint32_t dev_id);
int  dw8_audio_dev_table_contains(const dw8_audio_dev_table_t *tbl, uint32_t dev_id);
void dw8_audio_dev_table_clear(dw8_audio_dev_table_t *tbl);
void dw8_audio_dev_table_free(dw8_audio_dev_table_t *tbl);

void     dw8_faudio_duck_state_init(dw8_faudio_duck_state_t *st, uint32_t sample_rate);
void     dw8_faudio_duck_state_set_ducked(dw8_faudio_duck_state_t *st, int ducked);
void     dw8_faudio_dsp_apply_duck_test_block(dw8_faudio_duck_state_t *st, float *samples,
                                              uint32_t frames, uint32_t channels);
#endif

#ifdef DW8_ENABLE_FAUDIO

/* Engine (IXAudio2) */
int      dw8_faudio_engine_create(uint32_t guest_obj);
uint32_t dw8_faudio_engine_addref(uint32_t guest_obj);
uint32_t dw8_faudio_engine_release(uint32_t guest_obj);
uint32_t dw8_faudio_engine_initialize(uint32_t guest_obj, uint32_t flags, uint32_t processor);
uint32_t dw8_faudio_engine_register_cb(uint32_t guest_obj, uint32_t cb_va);
void     dw8_faudio_engine_unregister_cb(uint32_t guest_obj, uint32_t cb_va);
uint32_t dw8_faudio_engine_get_device_count(uint32_t guest_obj, uint32_t *out_count);
uint32_t dw8_faudio_engine_get_device_details(uint32_t guest_obj, uint32_t index, uint32_t guest_details_va);
uint32_t dw8_faudio_engine_create_mastering_voice(uint32_t guest_engine, uint32_t guest_voice_obj,
                                                  uint32_t channels, uint32_t sample_rate,
                                                  uint32_t flags, uint32_t device_index,
                                                  uint32_t effect_chain_va);
uint32_t dw8_faudio_engine_create_submix_voice(uint32_t guest_engine, uint32_t guest_voice_obj,
                                               uint32_t channels, uint32_t sample_rate,
                                               uint32_t flags, uint32_t processing_stage,
                                               uint32_t sends_va, uint32_t effect_chain_va);
uint32_t dw8_faudio_engine_create_source_voice(uint32_t guest_engine, uint32_t guest_voice_obj,
                                               uint32_t fmt_va, uint32_t flags,
                                               float max_freq_ratio, uint32_t cb_va,
                                               uint32_t sends_va, uint32_t effect_chain_va);
uint32_t dw8_faudio_engine_start(uint32_t guest_obj);
void     dw8_faudio_engine_stop(uint32_t guest_obj);
uint32_t dw8_faudio_engine_commit_changes(uint32_t guest_obj, uint32_t op_set);
void     dw8_faudio_engine_get_perf_data(uint32_t guest_obj, uint32_t guest_perf_va);

/* Voice (IXAudio2Voice) */
void     dw8_faudio_voice_get_details(uint32_t guest_voice, uint32_t det_va);
uint32_t dw8_faudio_voice_set_output_voices(uint32_t guest_voice, uint32_t sends_va);
uint32_t dw8_faudio_voice_set_effect_chain(uint32_t guest_voice, uint32_t chain_va);
uint32_t dw8_faudio_voice_enable_effect(uint32_t guest_voice, uint32_t index, uint32_t op_set);
uint32_t dw8_faudio_voice_disable_effect(uint32_t guest_voice, uint32_t index, uint32_t op_set);
void     dw8_faudio_voice_get_effect_state(uint32_t guest_voice, uint32_t index, uint32_t enabled_va);
uint32_t dw8_faudio_voice_set_effect_params(uint32_t guest_voice, uint32_t index,
                                            uint32_t params_va, uint32_t cb, uint32_t op_set);
uint32_t dw8_faudio_voice_get_effect_params(uint32_t guest_voice, uint32_t index,
                                            uint32_t params_va, uint32_t cb);
uint32_t dw8_faudio_voice_set_filter_params(uint32_t guest_voice, uint32_t params_va, uint32_t op_set);
void     dw8_faudio_voice_get_filter_params(uint32_t guest_voice, uint32_t params_va);
uint32_t dw8_faudio_voice_set_output_filter_params(uint32_t guest_voice, uint32_t dst_voice,
                                                   uint32_t params_va, uint32_t op_set);
void     dw8_faudio_voice_get_output_filter_params(uint32_t guest_voice, uint32_t dst_voice,
                                                   uint32_t params_va);
uint32_t dw8_faudio_voice_set_volume(uint32_t guest_voice, float volume, uint32_t op_set);
void     dw8_faudio_voice_get_volume(uint32_t guest_voice, float *out_volume);
uint32_t dw8_faudio_voice_set_channel_volumes(uint32_t guest_voice, uint32_t channels,
                                              uint32_t vols_va, uint32_t op_set);
void     dw8_faudio_voice_get_channel_volumes(uint32_t guest_voice, uint32_t channels, uint32_t vols_va);
uint32_t dw8_faudio_voice_set_output_matrix(uint32_t guest_voice, uint32_t dst_voice,
                                            uint32_t src_ch, uint32_t dst_ch,
                                            uint32_t matrix_va, uint32_t op_set);
void     dw8_faudio_voice_get_output_matrix(uint32_t guest_voice, uint32_t dst_voice,
                                            uint32_t src_ch, uint32_t dst_ch,
                                            uint32_t matrix_va);
void     dw8_faudio_voice_destroy(uint32_t guest_voice);

/* SourceVoice (IXAudio2SourceVoice) */
uint32_t dw8_faudio_source_start(uint32_t guest_voice, uint32_t flags, uint32_t op_set);
uint32_t dw8_faudio_source_stop(uint32_t guest_voice, uint32_t flags, uint32_t op_set);
uint32_t dw8_faudio_source_submit_buffer(uint32_t guest_voice, uint32_t buf_va, uint32_t buf_wma_va);
uint32_t dw8_faudio_source_flush_buffers(uint32_t guest_voice);
uint32_t dw8_faudio_source_discontinuity(uint32_t guest_voice);
uint32_t dw8_faudio_source_exit_loop(uint32_t guest_voice, uint32_t op_set);
void     dw8_faudio_source_get_state(uint32_t guest_voice, uint32_t state_va);
uint32_t dw8_faudio_source_set_freq_ratio(uint32_t guest_voice, float ratio, uint32_t op_set);
void     dw8_faudio_source_get_freq_ratio(uint32_t guest_voice, float *out_ratio);
uint32_t dw8_faudio_source_set_sample_rate(uint32_t guest_voice, uint32_t new_rate);

/* Global teardown (stops callback dispatcher thread cleanly), pause/resume & stats */
typedef struct dw8_faudio_master_stats {
    float    peak_pre_limiter;
    float    peak_post_limiter;
    uint64_t limiter_active_blocks;
    uint64_t clipped_samples;
    uint64_t blocks_processed;
    int      mastering_enabled;
} dw8_faudio_master_stats_t;

void     dw8_faudio_register_pause_cb(void (*cb)(int paused));
void     dw8_faudio_set_paused(int paused);
void     dw8_faudio_get_master_stats(dw8_faudio_master_stats_t *out_stats);
void     dw8_faudio_shutdown(void);
void     dw8_faudio_print_stats(void);

/* Cutscene PCM streamer (used by DirectShow FFmpeg movie decoder) */
typedef struct dw8_faudio_stream dw8_faudio_stream_t;
dw8_faudio_stream_t *dw8_faudio_stream_open(uint32_t channels, uint32_t sample_rate);
int      dw8_faudio_stream_id(dw8_faudio_stream_t *st);
int64_t  dw8_faudio_stream_get_played_100ns(int stream_id);
int      dw8_faudio_stream_write_s16(dw8_faudio_stream_t *st, const int16_t *pcm, uint32_t frames);
uint32_t dw8_faudio_stream_queued_frames(dw8_faudio_stream_t *st);
void     dw8_faudio_stream_set_volume_mb(dw8_faudio_stream_t *st, int32_t millibels);
void     dw8_faudio_stream_set_balance_mb(dw8_faudio_stream_t *st, int32_t balance_mb);
void     dw8_faudio_stream_set_paused(dw8_faudio_stream_t *st, int paused);
void     dw8_faudio_stream_flush(dw8_faudio_stream_t *st);
void     dw8_faudio_stream_close(dw8_faudio_stream_t *st);

#endif /* DW8_ENABLE_FAUDIO */

#ifdef __cplusplus
}
#endif

#endif /* DW8_FAUDIO_BACKEND_H */
