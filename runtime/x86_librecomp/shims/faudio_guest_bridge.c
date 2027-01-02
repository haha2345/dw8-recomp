/*
 * runtime/x86_librecomp/shims/faudio_guest_bridge.c
 *
 * Layer-2 (x86_librecomp, compiled WITH PRIVATE -ffixed-x28) guest-memory ABI
 * marshaling frontend for runtime/audio/faudio_backend.c (Layer-1 w32_modern).
 *
 * Unpacks 32-bit guest XAudio2 2.7 structures into pure host buffers before
 * calling dw8_faudio_host_* in w32_modern, and bridges w32_modern audio worker
 * callbacks safely across the non-x28 -> -ffixed-x28 boundary via x28_boundary.h.
 */
#include "../../audio/faudio_backend.h"
#include "../../w32_modern/audio/faudio_host_api.h"

#ifdef DW8_ENABLE_FAUDIO

#include "../../core/cpu.h"
#include "../../core/dispatch.h"
#include "../../core/mem.h"
#include "../../debug/x28_boundary.h"
#include "../../win32/win32_common.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define DW8_FAUDIO_BRIDGE_MAX_SENDS   32u
#define DW8_FAUDIO_BRIDGE_MAX_EFFECTS 8u
#define DW8_FAUDIO_BRIDGE_CB_STACK_SZ (256u * 1024u)

#if defined(__GNUC__) || defined(__clang__)
__attribute__((weak)) extern void  dw8_crash_set_active_cpu(void *cpu_ptr);
__attribute__((weak)) extern void *dw8_crash_get_active_cpu(void);
#endif

static pthread_mutex_t g_bridge_cb_mtx = PTHREAD_MUTEX_INITIALIZER;
static uint32_t        g_bridge_cb_stack_top = 0u;
static uint32_t        g_bridge_cb_tib_va    = 0u;
static int             g_bridge_cb_registered = 0;

typedef struct faudio_cb_invoke_args {
    uint32_t guest_cb_va;
    uint32_t vtbl_slot;
    uint32_t nargs;
    uint32_t arg1;
    uint32_t arg2;
    int      is_det_sync;
} faudio_cb_invoke_args_t;

static int faudio_guest_cb_run_x28(const void *opaque) {
    const faudio_cb_invoke_args_t *ev = (const faudio_cb_invoke_args_t *)opaque;
    if (!ev || !ev->guest_cb_va || !g_dw8_mem_base) return 0;

    pthread_mutex_lock(&g_bridge_cb_mtx);
    if (!g_bridge_cb_stack_top) {
        uint32_t stack_bottom = 0u;
        g_bridge_cb_stack_top = dw8_stack_alloc(DW8_FAUDIO_BRIDGE_CB_STACK_SZ, &stack_bottom);
        if (g_bridge_cb_stack_top) {
            g_bridge_cb_tib_va = dw8_tib_alloc(0xFA01u, g_bridge_cb_stack_top, stack_bottom);
        }
    }
    uint32_t stack_top = g_bridge_cb_stack_top;
    uint32_t tib_va    = g_bridge_cb_tib_va;
    pthread_mutex_unlock(&g_bridge_cb_mtx);

    if (!stack_top || !tib_va) return 0;

    uint32_t vtbl = rd32(ev->guest_cb_va);
    if (!vtbl) return 0;
    uint32_t fn_va = rd32(vtbl + ev->vtbl_slot * 4u);
    if (!fn_va) return 0;

    CPU cb_cpu;
    memset(&cb_cpu, 0, sizeof(cb_cpu));
    cb_cpu.esp     = stack_top;
    cb_cpu.fs_base = tib_va;
    cb_cpu.ecx     = ev->guest_cb_va;
    cb_cpu.eip     = fn_va;

    if (ev->nargs >= 2u) push32(&cb_cpu, ev->arg2);
    if (ev->nargs >= 1u) push32(&cb_cpu, ev->arg1);
    push32(&cb_cpu, ev->guest_cb_va);
    push32(&cb_cpu, 0x0EFFFFFEu);

    void *saved_active_cpu = NULL;
#if defined(__GNUC__) || defined(__clang__)
    if (ev->is_det_sync && (uintptr_t)dw8_crash_get_active_cpu != 0u) {
        saved_active_cpu = dw8_crash_get_active_cpu();
    }
    if (ev->is_det_sync && (uintptr_t)dw8_crash_set_active_cpu != 0u) {
        dw8_crash_set_active_cpu(&cb_cpu);
    }
#endif

    dispatch(&cb_cpu, fn_va);

#if defined(__GNUC__) || defined(__clang__)
    if (ev->is_det_sync && (uintptr_t)dw8_crash_set_active_cpu != 0u) {
        dw8_crash_set_active_cpu(saved_active_cpu);
    }
#endif
    return 1;
}

static int faudio_guest_cb_entry_from_w32(uint32_t cb_token, uint32_t vtbl_slot,
                                          uint32_t nargs, uint32_t arg1,
                                          uint32_t arg2, int is_det_sync) {
    if (!cb_token || !g_dw8_mem_base) return 0;
    faudio_cb_invoke_args_t args;
    args.guest_cb_va = cb_token;
    args.vtbl_slot   = vtbl_slot;
    args.nargs       = nargs;
    args.arg1        = arg1;
    args.arg2        = arg2;
    args.is_det_sync = is_det_sync;
    return (int)dw8_x28_host_call1((void *)faudio_guest_cb_run_x28, &args, (void *)g_dw8_mem_base);
}

static void faudio_guest_cb_on_shutdown(void) {
    pthread_mutex_lock(&g_bridge_cb_mtx);
    g_bridge_cb_stack_top = 0u;
    g_bridge_cb_tib_va    = 0u;
    pthread_mutex_unlock(&g_bridge_cb_mtx);
}

static inline void ensure_faudio_cb_bridge_registered(void) {
    if (DW8_UNLIKELY(!__atomic_load_n(&g_bridge_cb_registered, __ATOMIC_ACQUIRE))) {
        dw8_faudio_register_guest_cb_dispatcher(faudio_guest_cb_entry_from_w32,
                                                faudio_guest_cb_on_shutdown);
        __atomic_store_n(&g_bridge_cb_registered, 1, __ATOMIC_RELEASE);
    }
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((constructor))
static void faudio_guest_bridge_ctor(void) {
    ensure_faudio_cb_bridge_registered();
}
#endif

static uint32_t unpack_guest_sends(uint32_t sends_va,
                                   dw8_faudio_host_send_desc_t out_sends[DW8_FAUDIO_BRIDGE_MAX_SENDS],
                                   int *out_has_sends) {
    if (!sends_va) {
        *out_has_sends = 0;
        return 0u;
    }
    *out_has_sends = 1;
    uint32_t count   = rd32(sends_va + 0u);
    uint32_t list_va = rd32(sends_va + 4u);
    if (count == 0u || !list_va) return 0u;
    if (count > DW8_FAUDIO_BRIDGE_MAX_SENDS) count = DW8_FAUDIO_BRIDGE_MAX_SENDS;
    for (uint32_t i = 0u; i < count; ++i) {
        out_sends[i].flags        = rd32(list_va + i * 8u + 0u);
        out_sends[i].dst_voice_id = rd32(list_va + i * 8u + 4u);
    }
    return count;
}

static uint32_t unpack_guest_effects(uint32_t chain_va,
                                     dw8_faudio_host_effect_desc_t out_eff[DW8_FAUDIO_BRIDGE_MAX_EFFECTS],
                                     int *out_has_chain) {
    if (!chain_va) {
        *out_has_chain = 0;
        return 0u;
    }
    *out_has_chain = 1;
    uint32_t count   = rd32(chain_va + 0u);
    uint32_t desc_va = rd32(chain_va + 4u);
    if (count == 0u || !desc_va) return 0u;
    if (count > DW8_FAUDIO_BRIDGE_MAX_EFFECTS) count = DW8_FAUDIO_BRIDGE_MAX_EFFECTS;
    for (uint32_t i = 0u; i < count; ++i) {
        uint32_t xapo_va    = rd32(desc_va + i * 12u + 0u);
        uint32_t init_state = rd32(desc_va + i * 12u + 4u) ? 1u : 0u;
        uint32_t tag        = DW8_FAUDIO_HOST_XAPO_NONE;
        if (xapo_va >= DW8_COM_ARENA_BASE && xapo_va + 12u <= DW8_HEAP_END) {
            tag = rd32(xapo_va + 8u);
        }
        out_eff[i].xapo_kind     = tag;
        out_eff[i].initial_state = init_state;
    }
    return count;
}

uint32_t dw8_faudio_engine_get_device_details(uint32_t guest_obj, uint32_t index, uint32_t guest_details_va) {
    if (!guest_details_va) return DW8_E_INVALIDARG;
    uint8_t packed[1068];
    memset(packed, 0, sizeof(packed));
    uint32_t hr = dw8_faudio_host_get_device_details(guest_obj, index, packed);
    if (hr != DW8_S_OK) return hr;
    memcpy(DW8_PTR(guest_details_va), packed, sizeof(packed));
    return DW8_S_OK;
}

uint32_t dw8_faudio_engine_create_mastering_voice(uint32_t guest_engine, uint32_t guest_voice_obj,
                                                  uint32_t channels, uint32_t sample_rate,
                                                  uint32_t flags, uint32_t device_index,
                                                  uint32_t effect_chain_va) {
    ensure_faudio_cb_bridge_registered();
    dw8_faudio_host_effect_desc_t eff[DW8_FAUDIO_BRIDGE_MAX_EFFECTS];
    int has_chain = 0;
    uint32_t eff_cnt = unpack_guest_effects(effect_chain_va, eff, &has_chain);
    return dw8_faudio_host_create_mastering_voice(
        guest_engine, guest_voice_obj, channels, sample_rate, flags, device_index,
        eff, eff_cnt, has_chain);
}

uint32_t dw8_faudio_engine_create_submix_voice(uint32_t guest_engine, uint32_t guest_voice_obj,
                                               uint32_t channels, uint32_t sample_rate,
                                               uint32_t flags, uint32_t processing_stage,
                                               uint32_t sends_va, uint32_t effect_chain_va) {
    ensure_faudio_cb_bridge_registered();
    dw8_faudio_host_send_desc_t sends[DW8_FAUDIO_BRIDGE_MAX_SENDS];
    int has_sends = 0;
    uint32_t send_cnt = unpack_guest_sends(sends_va, sends, &has_sends);

    dw8_faudio_host_effect_desc_t eff[DW8_FAUDIO_BRIDGE_MAX_EFFECTS];
    int has_chain = 0;
    uint32_t eff_cnt = unpack_guest_effects(effect_chain_va, eff, &has_chain);

    return dw8_faudio_host_create_submix_voice(
        guest_engine, guest_voice_obj, channels, sample_rate, flags, processing_stage,
        sends, send_cnt, has_sends, eff, eff_cnt, has_chain);
}

uint32_t dw8_faudio_engine_create_source_voice(uint32_t guest_engine, uint32_t guest_voice_obj,
                                               uint32_t fmt_va, uint32_t flags,
                                               float max_freq_ratio, uint32_t cb_va,
                                               uint32_t sends_va, uint32_t effect_chain_va) {
    ensure_faudio_cb_bridge_registered();
    if (!fmt_va) return DW8_E_INVALIDARG;

    /* Copy 18-byte guest WAVEFORMATEX header + bounded cbSize extension */
    uint8_t fmt_buf[18u + 512u];
    memset(fmt_buf, 0, sizeof(fmt_buf));
    memcpy(fmt_buf, DW8_PTR(fmt_va), 18u);
    uint16_t extra = rd16(fmt_va + 16u);
    if (extra > 512u) {
        extra = 512u;
        memcpy(fmt_buf + 16u, &extra, 2u);
    }
    if (extra > 0u) {
        memcpy(fmt_buf + 18u, DW8_PTR(fmt_va + 18u), extra);
    }

    dw8_faudio_host_send_desc_t sends[DW8_FAUDIO_BRIDGE_MAX_SENDS];
    int has_sends = 0;
    uint32_t send_cnt = unpack_guest_sends(sends_va, sends, &has_sends);

    dw8_faudio_host_effect_desc_t eff[DW8_FAUDIO_BRIDGE_MAX_EFFECTS];
    int has_chain = 0;
    uint32_t eff_cnt = unpack_guest_effects(effect_chain_va, eff, &has_chain);

    return dw8_faudio_host_create_source_voice(
        guest_engine, guest_voice_obj, fmt_buf, (size_t)18u + (size_t)extra,
        flags, max_freq_ratio, cb_va,
        sends, send_cnt, has_sends, eff, eff_cnt, has_chain);
}

void dw8_faudio_engine_get_perf_data(uint32_t guest_obj, uint32_t guest_perf_va) {
    if (!guest_perf_va) return;
    uint8_t perf_64b[64];
    dw8_faudio_host_get_perf_data(guest_obj, perf_64b);
    memcpy(DW8_PTR(guest_perf_va), perf_64b, sizeof(perf_64b));
}

void dw8_faudio_voice_get_details(uint32_t guest_voice, uint32_t det_va) {
    if (!det_va) return;
    uint32_t det[3] = {0u, 2u, 48000u};
    dw8_faudio_host_voice_get_details(guest_voice, det);
    wr32(det_va + 0u, det[0]);
    wr32(det_va + 4u, det[1]);
    wr32(det_va + 8u, det[2]);
}

uint32_t dw8_faudio_voice_set_output_voices(uint32_t guest_voice, uint32_t sends_va) {
    dw8_faudio_host_send_desc_t sends[DW8_FAUDIO_BRIDGE_MAX_SENDS];
    int has_sends = 0;
    uint32_t send_cnt = unpack_guest_sends(sends_va, sends, &has_sends);
    return dw8_faudio_host_voice_set_output_voices(guest_voice, sends, send_cnt, has_sends);
}

uint32_t dw8_faudio_voice_set_effect_chain(uint32_t guest_voice, uint32_t chain_va) {
    dw8_faudio_host_effect_desc_t eff[DW8_FAUDIO_BRIDGE_MAX_EFFECTS];
    int has_chain = 0;
    uint32_t eff_cnt = unpack_guest_effects(chain_va, eff, &has_chain);
    return dw8_faudio_host_voice_set_effect_chain(guest_voice, eff, eff_cnt, has_chain);
}

void dw8_faudio_voice_get_effect_state(uint32_t guest_voice, uint32_t index, uint32_t enabled_va) {
    if (!enabled_va) return;
    uint32_t en = 0u;
    dw8_faudio_host_voice_get_effect_state(guest_voice, index, &en);
    wr32(enabled_va, en);
}

uint32_t dw8_faudio_voice_set_effect_params(uint32_t guest_voice, uint32_t index,
                                            uint32_t params_va, uint32_t cb, uint32_t op_set) {
    if (!params_va || cb == 0u || cb > 4096u) return DW8_S_OK;
    return dw8_faudio_host_voice_set_effect_params(guest_voice, index, DW8_PTR(params_va), cb, op_set);
}

uint32_t dw8_faudio_voice_get_effect_params(uint32_t guest_voice, uint32_t index,
                                            uint32_t params_va, uint32_t cb) {
    if (!params_va || cb == 0u) return DW8_S_OK;
    uint32_t real_ch = 0u;
    uint32_t kind = dw8_faudio_host_voice_query_effect_kind(guest_voice, index, &real_ch);

    if (kind == DW8_FAUDIO_HOST_XAPO_VOLUMEMETER && cb == 12u) {
        uint32_t p_peak = rd32(params_va + 0u);
        uint32_t p_rms  = rd32(params_va + 4u);
        uint32_t ch     = rd32(params_va + 8u);
        if (real_ch > 0u && ch > 0u && ch <= 16u) {
            float peaks[16];
            float rms[16];
            if (dw8_faudio_host_voice_get_volumemeter_levels(guest_voice, index, peaks, rms, ch) == DW8_S_OK) {
                if (p_peak >= 0x10000u) memcpy(DW8_PTR(p_peak), peaks, (size_t)ch * sizeof(float));
                if (p_rms  >= 0x10000u) memcpy(DW8_PTR(p_rms),  rms,   (size_t)ch * sizeof(float));
                return DW8_S_OK;
            }
        }
    } else if (kind == DW8_FAUDIO_HOST_XAPO_REVERB && cb <= 256u) {
        uint8_t rev_buf[256];
        memset(rev_buf, 0, sizeof(rev_buf));
        if (dw8_faudio_host_voice_get_reverb_params(guest_voice, index, rev_buf, cb) == DW8_S_OK) {
            memcpy(DW8_PTR(params_va), rev_buf, cb);
            return DW8_S_OK;
        }
    }

    if (params_va >= 0x10000u && cb == 12u) {
        uint32_t p_peak = rd32(params_va + 0u);
        uint32_t p_rms  = rd32(params_va + 4u);
        uint32_t ch     = rd32(params_va + 8u);
        if (ch > 0u && ch <= 16u) {
            if (p_peak >= 0x10000u) memset(DW8_PTR(p_peak), 0, (size_t)ch * 4u);
            if (p_rms  >= 0x10000u) memset(DW8_PTR(p_rms),  0, (size_t)ch * 4u);
        }
    } else if (params_va >= 0x10000u && cb <= 4096u) {
        memset(DW8_PTR(params_va), 0, cb);
    }
    return DW8_S_OK;
}

uint32_t dw8_faudio_voice_set_filter_params(uint32_t guest_voice, uint32_t params_va, uint32_t op_set) {
    if (!params_va) return DW8_S_OK;
    return dw8_faudio_host_voice_set_filter_params(
        guest_voice, rd32(params_va + 0u), (float)rdf32(params_va + 4u), (float)rdf32(params_va + 8u), op_set);
}

void dw8_faudio_voice_get_filter_params(uint32_t guest_voice, uint32_t params_va) {
    if (!params_va) return;
    uint32_t tp = 0u;
    float freq = 1.0f, q = 1.0f;
    dw8_faudio_host_voice_get_filter_params(guest_voice, &tp, &freq, &q);
    wr32(params_va + 0u, tp);
    wrf32(params_va + 4u, freq);
    wrf32(params_va + 8u, q);
}

uint32_t dw8_faudio_voice_set_output_filter_params(uint32_t guest_voice, uint32_t dst_voice,
                                                   uint32_t params_va, uint32_t op_set) {
    if (!params_va) return DW8_S_OK;
    return dw8_faudio_host_voice_set_output_filter_params(
        guest_voice, dst_voice, rd32(params_va + 0u), (float)rdf32(params_va + 4u), (float)rdf32(params_va + 8u), op_set);
}

void dw8_faudio_voice_get_output_filter_params(uint32_t guest_voice, uint32_t dst_voice,
                                               uint32_t params_va) {
    if (!params_va) return;
    uint32_t tp = 0u;
    float freq = 1.0f, q = 1.0f;
    if (dw8_faudio_host_voice_get_output_filter_params(guest_voice, dst_voice, &tp, &freq, &q)) {
        wr32(params_va + 0u, tp);
        wrf32(params_va + 4u, freq);
        wrf32(params_va + 8u, q);
    }
}

uint32_t dw8_faudio_voice_set_channel_volumes(uint32_t guest_voice, uint32_t channels,
                                              uint32_t vols_va, uint32_t op_set) {
    if (!vols_va || channels == 0u || channels > 64u) return DW8_S_OK;
    float vols[64];
    memcpy(vols, DW8_PTR(vols_va), (size_t)channels * sizeof(float));
    return dw8_faudio_host_voice_set_channel_volumes(guest_voice, channels, vols, op_set);
}

void dw8_faudio_voice_get_channel_volumes(uint32_t guest_voice, uint32_t channels, uint32_t vols_va) {
    if (!vols_va || channels == 0u || channels > 64u) return;
    float vols[64];
    dw8_faudio_host_voice_get_channel_volumes(guest_voice, channels, vols);
    memcpy(DW8_PTR(vols_va), vols, (size_t)channels * sizeof(float));
}

uint32_t dw8_faudio_voice_set_output_matrix(uint32_t guest_voice, uint32_t dst_voice,
                                            uint32_t src_ch, uint32_t dst_ch,
                                            uint32_t matrix_va, uint32_t op_set) {
    if (!matrix_va || src_ch == 0u || dst_ch == 0u) return DW8_S_OK;
    if (src_ch > 64u || dst_ch > 64u) return DW8_E_INVALIDARG;
    size_t count = (size_t)src_ch * (size_t)dst_ch;
    float stack_mat[64];
    float *mat = (count <= 64u) ? stack_mat : (float *)malloc(count * sizeof(float));
    if (!mat) return DW8_E_FAIL;
    memcpy(mat, DW8_PTR(matrix_va), count * sizeof(float));
    uint32_t hr = dw8_faudio_host_voice_set_output_matrix(guest_voice, dst_voice, src_ch, dst_ch, mat, op_set);
    if (mat != stack_mat) free(mat);
    return hr;
}

void dw8_faudio_voice_get_output_matrix(uint32_t guest_voice, uint32_t dst_voice,
                                        uint32_t src_ch, uint32_t dst_ch,
                                        uint32_t matrix_va) {
    if (!matrix_va || src_ch == 0u || dst_ch == 0u || src_ch > 64u || dst_ch > 64u) return;
    size_t count = (size_t)src_ch * (size_t)dst_ch;
    float stack_mat[64];
    float *mat = (count <= 64u) ? stack_mat : (float *)malloc(count * sizeof(float));
    if (!mat) return;
    dw8_faudio_host_voice_get_output_matrix(guest_voice, dst_voice, src_ch, dst_ch, mat);
    memcpy(DW8_PTR(matrix_va), mat, count * sizeof(float));
    if (mat != stack_mat) free(mat);
}

uint32_t dw8_faudio_source_submit_buffer(uint32_t guest_voice, uint32_t buf_va, uint32_t buf_wma_va) {
    if (!buf_va) return DW8_E_INVALIDARG;
    dw8_faudio_host_buffer_t hb;
    memset(&hb, 0, sizeof(hb));
    hb.flags           = rd32(buf_va + 0u);
    hb.audio_bytes     = rd32(buf_va + 4u);
    uint32_t data_va   = rd32(buf_va + 8u);
    hb.audio_data_host = data_va ? (const uint8_t *)DW8_PTR(data_va) : NULL;
    hb.play_begin      = rd32(buf_va + 12u);
    hb.play_length     = rd32(buf_va + 16u);
    hb.loop_begin      = rd32(buf_va + 20u);
    hb.loop_length     = rd32(buf_va + 24u);
    hb.loop_count      = rd32(buf_va + 28u);
    hb.context_token   = rd32(buf_va + 32u);

    dw8_faudio_host_wma_t hw;
    const dw8_faudio_host_wma_t *phw = NULL;
    if (buf_wma_va) {
        uint32_t pkt_va = rd32(buf_wma_va + 0u);
        hw.decoded_packet_cum_bytes_host = pkt_va ? (const uint32_t *)DW8_PTR(pkt_va) : NULL;
        hw.packet_count                  = rd32(buf_wma_va + 4u);
        phw = &hw;
    }
    return dw8_faudio_host_source_submit_buffer(guest_voice, &hb, phw);
}

void dw8_faudio_source_get_state(uint32_t guest_voice, uint32_t state_va) {
    if (!state_va) return;
    uint32_t ctx = 0u, queued = 0u;
    uint64_t played = 0ULL;
    dw8_faudio_host_source_get_state(guest_voice, &ctx, &queued, &played);
    wr32(state_va + 0u, ctx);
    wr32(state_va + 4u, queued);
    wr64(state_va + 8u, played);
}

#else /* !DW8_ENABLE_FAUDIO */
typedef int dw8_faudio_guest_bridge_empty_tu_t;
#endif /* DW8_ENABLE_FAUDIO */
