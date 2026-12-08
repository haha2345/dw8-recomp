/*
 * runtime/audio/faudio_backend.h
 *
 * Real FAudio backend interface for XAudio2 2.7 COM shims.
 * Active when compiled with -DDW8_ENABLE_FAUDIO.
 */
#ifndef DW8_FAUDIO_BACKEND_H
#define DW8_FAUDIO_BACKEND_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef DW8_ENABLE_FAUDIO

/* Engine (IXAudio2) */
int      dw8_faudio_engine_create(uint32_t guest_obj);
uint32_t dw8_faudio_engine_addref(uint32_t guest_obj);
uint32_t dw8_faudio_engine_release(uint32_t guest_obj);
uint32_t dw8_faudio_engine_initialize(uint32_t guest_obj, uint32_t flags, uint32_t processor);
uint32_t dw8_faudio_engine_get_device_count(uint32_t guest_obj, uint32_t *out_count);
uint32_t dw8_faudio_engine_get_device_details(uint32_t guest_obj, uint32_t index, uint32_t guest_details_va);
uint32_t dw8_faudio_engine_create_mastering_voice(uint32_t guest_engine, uint32_t guest_voice_obj,
                                                  uint32_t channels, uint32_t sample_rate,
                                                  uint32_t flags, uint32_t device_index);
uint32_t dw8_faudio_engine_create_submix_voice(uint32_t guest_engine, uint32_t guest_voice_obj,
                                               uint32_t channels, uint32_t sample_rate,
                                               uint32_t flags, uint32_t processing_stage,
                                               uint32_t sends_va);
uint32_t dw8_faudio_engine_create_source_voice(uint32_t guest_engine, uint32_t guest_voice_obj,
                                               uint32_t fmt_va, uint32_t flags,
                                               float max_freq_ratio, uint32_t cb_va,
                                               uint32_t sends_va);
uint32_t dw8_faudio_engine_start(uint32_t guest_obj);
void     dw8_faudio_engine_stop(uint32_t guest_obj);
uint32_t dw8_faudio_engine_commit_changes(uint32_t guest_obj, uint32_t op_set);
void     dw8_faudio_engine_get_perf_data(uint32_t guest_obj, uint32_t guest_perf_va);

/* Voice (IXAudio2Voice) */
void     dw8_faudio_voice_get_details(uint32_t guest_voice, uint32_t det_va);
uint32_t dw8_faudio_voice_set_output_voices(uint32_t guest_voice, uint32_t sends_va);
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

/* Global teardown (stops callback dispatcher thread cleanly) & stats */
void     dw8_faudio_shutdown(void);
void     dw8_faudio_print_stats(void);

#endif /* DW8_ENABLE_FAUDIO */

#ifdef __cplusplus
}
#endif

#endif /* DW8_FAUDIO_BACKEND_H */
