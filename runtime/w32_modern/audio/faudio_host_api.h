/*
 * runtime/w32_modern/audio/faudio_host_api.h
 *
 * Pure Layer-1 (w32_modern) host-buffer FAudio API decoupled from guest memory.
 * Zero cpu.h, dispatch.h, dw8_abi.h, mem.h, or guest virtual address pointers.
 *
 * Guest XAudio2 2.7 structs and callback VAs are marshaled exclusively inside
 * Layer-2 runtime/x86_librecomp/shims/faudio_guest_bridge.c.
 */
#ifndef DW8_W32_MODERN_FAUDIO_HOST_API_H
#define DW8_W32_MODERN_FAUDIO_HOST_API_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef DW8_S_OK
#define DW8_S_OK          0x00000000u
#endif
#ifndef DW8_E_FAIL
#define DW8_E_FAIL        0x80004005u
#endif
#ifndef DW8_E_INVALIDARG
#define DW8_E_INVALIDARG  0x80070057u
#endif

#define DW8_FAUDIO_HOST_XAPO_NONE        0u
#define DW8_FAUDIO_HOST_XAPO_REVERB      1u
#define DW8_FAUDIO_HOST_XAPO_VOLUMEMETER 2u

typedef struct dw8_faudio_host_send_desc {
    uint32_t flags;
    uint32_t dst_voice_id;
} dw8_faudio_host_send_desc_t;

typedef struct dw8_faudio_host_effect_desc {
    uint32_t xapo_kind;
    uint32_t initial_state;
} dw8_faudio_host_effect_desc_t;

typedef struct dw8_faudio_host_buffer {
    uint32_t       flags;
    uint32_t       audio_bytes;
    const uint8_t *audio_data_host;
    uint32_t       play_begin;
    uint32_t       play_length;
    uint32_t       loop_begin;
    uint32_t       loop_length;
    uint32_t       loop_count;
    uint32_t       context_token;
} dw8_faudio_host_buffer_t;

typedef struct dw8_faudio_host_wma {
    const uint32_t *decoded_packet_cum_bytes_host;
    uint32_t        packet_count;
} dw8_faudio_host_wma_t;

/* Callback registered by Layer 2 (x86_librecomp) to dispatch guest COM vtable callbacks.
 * Returns 1 if a valid guest callback function was invoked, 0 otherwise. */
typedef int (*dw8_faudio_guest_cb_dispatch_fn)(uint32_t cb_token,
                                               uint32_t vtbl_slot,
                                               uint32_t nargs,
                                               uint32_t arg1,
                                               uint32_t arg2,
                                               int      is_det_sync);

typedef void (*dw8_faudio_guest_cb_shutdown_fn)(void);

void dw8_faudio_register_guest_cb_dispatcher(dw8_faudio_guest_cb_dispatch_fn cb_fn,
                                             dw8_faudio_guest_cb_shutdown_fn shutdown_fn);

/* Pure host-buffer operations implemented in runtime/audio/faudio_backend.c */
uint32_t dw8_faudio_host_get_device_details(uint32_t eng_id, uint32_t index,
                                            uint8_t out_packed_1068[1068]);

uint32_t dw8_faudio_host_create_mastering_voice(uint32_t eng_id, uint32_t voice_id,
                                                uint32_t channels, uint32_t sample_rate,
                                                uint32_t flags, uint32_t device_index,
                                                const dw8_faudio_host_effect_desc_t *effects,
                                                uint32_t effect_count, int has_effect_chain);

uint32_t dw8_faudio_host_create_submix_voice(uint32_t eng_id, uint32_t voice_id,
                                             uint32_t channels, uint32_t sample_rate,
                                             uint32_t flags, uint32_t processing_stage,
                                             const dw8_faudio_host_send_desc_t *sends,
                                             uint32_t send_count, int has_sends,
                                             const dw8_faudio_host_effect_desc_t *effects,
                                             uint32_t effect_count, int has_effect_chain);

uint32_t dw8_faudio_host_create_source_voice(uint32_t eng_id, uint32_t voice_id,
                                             const void *wfx_host_bytes, size_t wfx_byte_len,
                                             uint32_t flags, float max_freq_ratio,
                                             uint32_t cb_token,
                                             const dw8_faudio_host_send_desc_t *sends,
                                             uint32_t send_count, int has_sends,
                                             const dw8_faudio_host_effect_desc_t *effects,
                                             uint32_t effect_count, int has_effect_chain);

void     dw8_faudio_host_get_perf_data(uint32_t eng_id, void *out_perf_64b);
void     dw8_faudio_host_voice_get_details(uint32_t voice_id, uint32_t out_details_3u32[3]);

uint32_t dw8_faudio_host_voice_set_output_voices(uint32_t voice_id,
                                                 const dw8_faudio_host_send_desc_t *sends,
                                                 uint32_t send_count, int has_sends);

uint32_t dw8_faudio_host_voice_set_effect_chain(uint32_t voice_id,
                                                const dw8_faudio_host_effect_desc_t *effects,
                                                uint32_t effect_count, int has_chain);

void     dw8_faudio_host_voice_get_effect_state(uint32_t voice_id, uint32_t index,
                                                uint32_t *out_enabled);

uint32_t dw8_faudio_host_voice_set_effect_params(uint32_t voice_id, uint32_t index,
                                                 const void *params_host, uint32_t cb,
                                                 uint32_t op_set);

uint32_t dw8_faudio_host_voice_query_effect_kind(uint32_t voice_id, uint32_t index,
                                                 uint32_t *out_real_channels);

uint32_t dw8_faudio_host_voice_get_volumemeter_levels(uint32_t voice_id, uint32_t index,
                                                      float *out_peaks, float *out_rms,
                                                      uint32_t buf_channels);

uint32_t dw8_faudio_host_voice_get_reverb_params(uint32_t voice_id, uint32_t index,
                                                 void *out_reverb_host, uint32_t cb);

uint32_t dw8_faudio_host_voice_set_filter_params(uint32_t voice_id, uint32_t type,
                                                 float frequency, float one_over_q,
                                                 uint32_t op_set);

void     dw8_faudio_host_voice_get_filter_params(uint32_t voice_id, uint32_t *out_type,
                                                 float *out_frequency, float *out_one_over_q);

uint32_t dw8_faudio_host_voice_set_output_filter_params(uint32_t voice_id, uint32_t dst_voice_id,
                                                        uint32_t type, float frequency,
                                                        float one_over_q, uint32_t op_set);

int      dw8_faudio_host_voice_get_output_filter_params(uint32_t voice_id, uint32_t dst_voice_id,
                                                        uint32_t *out_type, float *out_frequency,
                                                        float *out_one_over_q);

uint32_t dw8_faudio_host_voice_set_channel_volumes(uint32_t voice_id, uint32_t channels,
                                                   const float *vols_host, uint32_t op_set);

void     dw8_faudio_host_voice_get_channel_volumes(uint32_t voice_id, uint32_t channels,
                                                   float *out_vols_host);

uint32_t dw8_faudio_host_voice_set_output_matrix(uint32_t voice_id, uint32_t dst_voice_id,
                                                 uint32_t src_ch, uint32_t dst_ch,
                                                 const float *matrix_host, uint32_t op_set);

void     dw8_faudio_host_voice_get_output_matrix(uint32_t voice_id, uint32_t dst_voice_id,
                                                 uint32_t src_ch, uint32_t dst_ch,
                                                 float *out_matrix_host);

uint32_t dw8_faudio_host_source_submit_buffer(uint32_t voice_id,
                                              const dw8_faudio_host_buffer_t *buf_host,
                                              const dw8_faudio_host_wma_t *wma_host);

void     dw8_faudio_host_source_get_state(uint32_t voice_id, uint32_t *out_ctx,
                                          uint32_t *out_queued, uint64_t *out_samples_played);

#ifdef __cplusplus
}
#endif

#endif /* DW8_W32_MODERN_FAUDIO_HOST_API_H */
