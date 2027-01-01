/*
 * runtime/audio/faudio_backend.c
 *
 * Real FAudio backend for dw8-recomp's XAudio2 2.7 COM shims.
 * Guarded by #ifdef DW8_ENABLE_FAUDIO; compiles cleanly as an empty unit when disabled.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "faudio_backend.h"

#if defined(DW8_ENABLE_FAUDIO) || defined(DW8_AUDIO_HOST_TEST)
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>

#define DW8_MASTER_PI            3.14159265358979323846f

static inline float faudio_duck_gain_for_pos(uint32_t duck_pos, uint32_t duck_len) {
    if (duck_len == 0u || duck_pos >= duck_len) return 1.0f;
    if (duck_pos == 0u) return DW8_DUCK_MIN_GAIN;
    return DW8_DUCK_MIN_GAIN +
           (1.0f - DW8_DUCK_MIN_GAIN) * 0.5f *
               (1.0f - cosf(DW8_MASTER_PI * (float)duck_pos / (float)duck_len));
}

static inline float faudio_duck_step_sample(uint32_t *duck_pos, uint32_t duck_target,
                                            uint32_t duck_len) {
    uint32_t pos = *duck_pos;
    if (pos == duck_len && duck_target == duck_len) {
        return 1.0f;
    }
    if (pos < duck_target) {
        pos++;
    } else if (pos > duck_target) {
        pos--;
    }
    *duck_pos = pos;
    return faudio_duck_gain_for_pos(pos, duck_len);
}

static inline int faudio_env_flag_enabled(const char *name) {
    const char *v = getenv(name);
    return (v && v[0] == '1' && v[1] == '\0') ? 1 : 0;
}

static _Atomic uint32_t g_pause_reasons  = 0u;
static _Atomic int      g_duck_requested = 0;

static void faudio_set_engine_duck_targets(int ducked);
static void faudio_apply_pause_state(void);

uint32_t dw8_faudio_get_pause_reasons(void) {
    return atomic_load_explicit(&g_pause_reasons, memory_order_acquire);
}

int dw8_faudio_is_duck_requested(void) {
    return atomic_load_explicit(&g_duck_requested, memory_order_acquire);
}

void dw8_faudio_set_pause_reason(uint32_t bit, int paused) {
    if (bit == 0u) return;
    uint32_t prev;
    uint32_t next;
    if (paused) {
        prev = atomic_fetch_or_explicit(&g_pause_reasons, bit, memory_order_acq_rel);
        next = prev | bit;
    } else {
        prev = atomic_fetch_and_explicit(&g_pause_reasons, ~bit, memory_order_acq_rel);
        next = prev & ~bit;
    }
    if ((prev != 0u) != (next != 0u)) {
        faudio_apply_pause_state();
    }
}

void dw8_faudio_set_surface_paused(int paused) {
    dw8_faudio_set_pause_reason(DW8_PAUSE_SURFACE, paused);
}

void dw8_faudio_set_app_paused(int paused) {
    dw8_faudio_set_pause_reason(DW8_PAUSE_APP, paused);
}

void dw8_faudio_set_paused(int paused) {
    /* Backward-compatible wrapper: only updates DW8_PAUSE_APP, never clears FOCUS/NOISY/SURFACE */
    dw8_faudio_set_pause_reason(DW8_PAUSE_APP, paused);
}

void dw8_faudio_on_audio_focus_event(int focus_event) {
    const int focus_disabled = faudio_env_flag_enabled("DW8_AUDIO_FOCUS_DISABLE");
    const int duck_disabled  = faudio_env_flag_enabled("DW8_AUDIO_DUCK_DISABLE");

    switch (focus_event) {
    case DW8_AUDIO_FOCUS_BECOMING_NOISY:
        dw8_faudio_set_pause_reason(DW8_PAUSE_NOISY, 1);
        break;
    case DW8_AUDIO_FOCUS_CLEAR_NOISY:
        dw8_faudio_set_pause_reason(DW8_PAUSE_NOISY, 0);
        break;
    case DW8_AUDIO_FOCUS_LOSS:
    case DW8_AUDIO_FOCUS_LOSS_TRANSIENT:
        if (!focus_disabled) {
            /* Loss pauses via DW8_PAUSE_FOCUS without ducking; LOSS never auto-resumes. */
            dw8_faudio_set_pause_reason(DW8_PAUSE_FOCUS, 1);
        }
        break;
    case DW8_AUDIO_FOCUS_LOSS_TRANSIENT_CAN_DUCK:
        if (!focus_disabled && !duck_disabled) {
            /* CAN_DUCK never sets any pause bit; ramps down to -12.0 dB over 15 ms. */
            atomic_store_explicit(&g_duck_requested, 1, memory_order_release);
            faudio_set_engine_duck_targets(1);
        }
        break;
    case DW8_AUDIO_FOCUS_GAIN:
        if (!focus_disabled) {
            /* GAIN never clears DW8_PAUSE_NOISY / DW8_PAUSE_APP / DW8_PAUSE_SURFACE. */
            atomic_store_explicit(&g_duck_requested, 0, memory_order_release);
            faudio_set_engine_duck_targets(0);
            dw8_faudio_set_pause_reason(DW8_PAUSE_FOCUS, 0);
        }
        break;
    default:
        break;
    }
}

void dw8_faudio_duck_state_init(dw8_faudio_duck_state_t *st, uint32_t sample_rate) {
    if (!st) return;
    if (sample_rate == 0u) sample_rate = 48000u;
    uint32_t duck_len = (sample_rate * DW8_DUCK_MS) / 1000u;
    if (duck_len == 0u) duck_len = 1u;
    st->sample_rate = sample_rate;
    st->duck_len    = duck_len;
    __atomic_store_n(&st->duck_pos,    duck_len, __ATOMIC_RELEASE);
    __atomic_store_n(&st->duck_target, duck_len, __ATOMIC_RELEASE);
}

void dw8_faudio_duck_state_set_ducked(dw8_faudio_duck_state_t *st, int ducked) {
    if (!st) return;
    if (ducked && faudio_env_flag_enabled("DW8_AUDIO_DUCK_DISABLE")) {
        return;
    }
    uint32_t target = ducked ? 0u : (st->duck_len ? st->duck_len : 1u);
    __atomic_store_n(&st->duck_target, target, __ATOMIC_RELEASE);
}

void dw8_faudio_dsp_apply_duck_test_block(dw8_faudio_duck_state_t *st, float *samples,
                                          uint32_t frames, uint32_t channels) {
    if (!st || !samples || frames == 0u || channels == 0u) return;
    uint32_t duck_len    = st->duck_len ? st->duck_len : 1u;
    uint32_t duck_target = __atomic_load_n(&st->duck_target, __ATOMIC_ACQUIRE);
    uint32_t duck_pos    = __atomic_load_n(&st->duck_pos, __ATOMIC_RELAXED);
    for (uint32_t f = 0u; f < frames; ++f) {
        float dg = faudio_duck_step_sample(&duck_pos, duck_target, duck_len);
        float *fp = samples + (size_t)f * (size_t)channels;
        for (uint32_t c = 0u; c < channels; ++c) {
            fp[c] *= dg;
        }
    }
    __atomic_store_n(&st->duck_pos, duck_pos, __ATOMIC_RELEASE);
}

int dw8_audio_dev_table_contains(const dw8_audio_dev_table_t *tbl, uint32_t dev_id) {
    if (!tbl || !tbl->ids) return 0;
    for (size_t i = 0; i < tbl->count; ++i) {
        if (tbl->ids[i] == dev_id) return 1;
    }
    return 0;
}

int dw8_audio_dev_table_add(dw8_audio_dev_table_t *tbl, uint32_t dev_id) {
    if (!tbl || dev_id == 0u) return -1;
    if (dw8_audio_dev_table_contains(tbl, dev_id)) return 0;
    if (tbl->count == tbl->cap) {
        size_t new_cap = (tbl->cap == 0u) ? 16u : (tbl->cap * 2u);
        if (new_cap <= tbl->cap || new_cap > (size_t)0x10000u) return -1;
        uint32_t *next = (uint32_t *)realloc(tbl->ids, new_cap * sizeof(uint32_t));
        if (!next) return -1;
        tbl->ids = next;
        tbl->cap = new_cap;
    }
    tbl->ids[tbl->count++] = dev_id;
    return 0;
}

void dw8_audio_dev_table_clear(dw8_audio_dev_table_t *tbl) {
    if (!tbl) return;
    tbl->count = 0u;
}

void dw8_audio_dev_table_free(dw8_audio_dev_table_t *tbl) {
    if (!tbl) return;
    free(tbl->ids);
    tbl->ids = NULL;
    tbl->count = 0u;
    tbl->cap = 0u;
}

#ifndef DW8_ENABLE_FAUDIO
static void faudio_set_engine_duck_targets(int ducked) { (void)ducked; }
static void faudio_apply_pause_state(void) {}
#endif

#include <string.h>

/* 12-tap 4x oversampled polyphase FIR sub-phases (tau = 0.25, 0.50, 0.75; Kaiser beta=7.0, unity DC) */
static const float k_master_tp_fir_3x12[3][12] = {
    { -0.00170944f,  0.00811923f, -0.02485237f,  0.06244740f, -0.15623118f,  0.89531153f,
       0.28525633f, -0.09709858f,  0.03996562f, -0.01471901f,  0.00403962f, -0.00052914f },
    { -0.00142435f,  0.00822614f, -0.02724661f,  0.07080788f, -0.17279580f,  0.62243273f,
       0.62243273f, -0.17279580f,  0.07080788f, -0.02724661f,  0.00822614f, -0.00142435f },
    { -0.00052914f,  0.00403962f, -0.01471901f,  0.03996562f, -0.09709858f,  0.28525633f,
       0.89531153f, -0.15623118f,  0.06244740f, -0.02485237f,  0.00811923f, -0.00170944f }
};

#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION

static uint32_t g_combat_audio_tp_bits = 0u;
static uint64_t g_combat_audio_clipped = 0ULL;
static uint64_t g_combat_audio_blocks  = 0ULL;

static inline void combat_atomic_max_f32_nonneg(uint32_t *dst_bits, float val) {
    if (!(val > 0.0f) || !isfinite(val)) return;
    uint32_t vbits = 0u;
    memcpy(&vbits, &val, sizeof(vbits));
    uint32_t cur = __atomic_load_n(dst_bits, __ATOMIC_RELAXED);
    while (vbits > cur) {
        if (__atomic_compare_exchange_n(dst_bits, &cur, vbits, 1,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            break;
        }
    }
}

float dw8_combat_audio_eval_true_peak_block(float hist[][12],
                                            uint32_t hist_ch_cap,
                                            const float *interleaved,
                                            uint32_t frames,
                                            uint32_t channels) {
    if (!interleaved || frames == 0u || channels == 0u) return 0.0f;
    float local_hist[8][12];
    if (!hist || hist_ch_cap == 0u) {
        memset(local_hist, 0, sizeof(local_hist));
        hist = local_hist;
        hist_ch_cap = 8u;
    }
    uint32_t eval_ch = (channels <= hist_ch_cap) ? channels : hist_ch_cap;
    float max_tp = 0.0f;

    for (uint32_t f = 0u; f < frames; ++f) {
        const float *fp = interleaved + (size_t)f * (size_t)channels;
        for (uint32_t c = 0u; c < eval_ch; ++c) {
            float s = fp[c];
            if (!isfinite(s)) s = 0.0f;
            float *hc = hist[c];
            memmove(&hc[0], &hc[1], 11u * sizeof(float));
            hc[11] = s;
            float a0 = fabsf(s);
            if (a0 > max_tp) max_tp = a0;
            for (int p = 0; p < 3; ++p) {
                const float *taps = k_master_tp_fir_3x12[p];
                float acc = taps[0]  * hc[0]  + taps[1]  * hc[1]  + taps[2]  * hc[2]  +
                            taps[3]  * hc[3]  + taps[4]  * hc[4]  + taps[5]  * hc[5]  +
                            taps[6]  * hc[6]  + taps[7]  * hc[7]  + taps[8]  * hc[8]  +
                            taps[9]  * hc[9]  + taps[10] * hc[10] + taps[11] * hc[11];
                float ap = fabsf(acc);
                if (ap > max_tp) max_tp = ap;
            }
        }
        for (uint32_t c = eval_ch; c < channels; ++c) {
            float s = fp[c];
            if (isfinite(s)) {
                float a = fabsf(s);
                if (a > max_tp) max_tp = a;
            }
        }
    }
    return max_tp;
}

void dw8_combat_audio_record_block(float block_tp_linear, uint64_t block_clipped) {
    combat_atomic_max_f32_nonneg(&g_combat_audio_tp_bits, block_tp_linear);
    if (block_clipped > 0ULL) {
        __atomic_fetch_add(&g_combat_audio_clipped, block_clipped, __ATOMIC_RELAXED);
    }
    __atomic_fetch_add(&g_combat_audio_blocks, 1ULL, __ATOMIC_RELAXED);
}

void dw8_combat_audio_reset_battle_stats(void) {
    __atomic_store_n(&g_combat_audio_tp_bits, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_combat_audio_clipped, 0ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_combat_audio_blocks, 0ULL, __ATOMIC_RELAXED);
}

void dw8_combat_audio_get_battle_stats(float *out_true_peak_dbtp,
                                       uint64_t *out_clipped_samples,
                                       uint64_t *out_blocks_processed) {
    uint32_t tp_bits = __atomic_load_n(&g_combat_audio_tp_bits, __ATOMIC_RELAXED);
    uint64_t clipped = __atomic_load_n(&g_combat_audio_clipped, __ATOMIC_RELAXED);
    uint64_t blocks  = __atomic_load_n(&g_combat_audio_blocks, __ATOMIC_RELAXED);
    float tp_lin = 0.0f;
    memcpy(&tp_lin, &tp_bits, sizeof(tp_lin));
    float tp_dbtp = (isfinite(tp_lin) && tp_lin > 1e-6f) ? (20.0f * log10f(tp_lin)) : -120.0f;
    if (out_true_peak_dbtp)   *out_true_peak_dbtp   = tp_dbtp;
    if (out_clipped_samples)  *out_clipped_samples  = clipped;
    if (out_blocks_processed) *out_blocks_processed = blocks;
}
#endif /* DW8_TEST_AUTOMATION */
#endif /* DW8_ENABLE_FAUDIO || DW8_AUDIO_HOST_TEST */

#ifdef DW8_ENABLE_FAUDIO

#include "../core/cpu.h"
#include "../core/dispatch.h"
#include "../core/dw8_abi.h"
#include "../core/mem.h"
#include "../win32/win32_common.h"
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
#include "../../host_pc/dw8_det_runtime.h"
#endif

#include <FAudio.h>
#include <FAPO.h>
#include <FAudioFX.h>

#ifdef DW8_ENABLE_SDL2
#include <SDL.h>
#include <SDL_audio.h>
#endif

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#define DW8_MAX_FAUDIO_ENGINES 16
#define DW8_MAX_FAUDIO_VOICES  1024
#define DW8_MAX_MOVIE_STREAMS  8
#define DW8_STREAM_RING_CHUNKS 64u
#define DW8_STREAM_CHUNK_MAX_FRAMES 2048u
#define DW8_VOICE_TAG_MAGIC    0xFA020000u
#define DW8_VOICE_TAG_MASK     0xFFFF0000u
#define DW8_MAX_SEND_DESCS     32
#define DW8_MAX_ENG_CBS        16
#define DW8_CB_QUEUE_CAP       8192
#define DW8_CB_RESERVED_SLOTS  256u
#define DW8_CB_STACK_SIZE      (256u * 1024u)
#define DW8_CB_SLOT_ENGINE     0xFFFFFFFEu
#define DW8_MAX_VOICE_EFFECTS  8u

#define DW8_MASTER_MAX_CH        8u
#define DW8_MASTER_DC_R          0.997f
#define DW8_MASTER_LIM_THRESHOLD 0.66f  /* -3.61 dBFS soft-knee onset */
#define DW8_MASTER_LIM_CEILING   0.815f /* -1.78 dBFS ceiling (<= -1.20 dBTP 4x inter-sample true-peak) */
#define DW8_MASTER_LIM_HEADROOM  (DW8_MASTER_LIM_CEILING - DW8_MASTER_LIM_THRESHOLD)
#define DW8_MASTER_ATTACK_SEC    0.0005f
#define DW8_MASTER_RELEASE_SEC   0.060f
#define DW8_MASTER_FADE_MS       5u

enum {
    DW8_XAPO_NONE        = 0,
    DW8_XAPO_REVERB      = 1,
    DW8_XAPO_VOLUMEMETER = 2
};

/* IXAudio2VoiceCallback vtable slot indices (XAudio2 2.7, no IUnknown) */
enum {
    XA2_VTCB_ON_PROCESSING_PASS_START = 0,
    XA2_VTCB_ON_PROCESSING_PASS_END   = 1,
    XA2_VTCB_ON_STREAM_END            = 2,
    XA2_VTCB_ON_BUFFER_START          = 3,
    XA2_VTCB_ON_BUFFER_END            = 4,
    XA2_VTCB_ON_LOOP_END              = 5,
    XA2_VTCB_ON_VOICE_ERROR           = 6
};

typedef enum {
    DW8_VOICE_NONE   = 0,
    DW8_VOICE_MASTER = 1,
    DW8_VOICE_SUBMIX = 2,
    DW8_VOICE_SOURCE = 3
} dw8_voice_kind_t;

typedef struct faudio_cb_bridge {
    FAudioVoiceCallback cb; /* MUST be first member */
    uint32_t            slot_idx;
    uint32_t            generation;
    uint32_t            guest_cb_va;
} faudio_cb_bridge_t;

typedef struct {
    int      ready;
    int      dsp_enabled;
    uint32_t channels;
    uint32_t frames;
    uint32_t sample_rate;
    float    attack_coeff;
    float    release_coeff;
    float    lim_env;
    float    dc_x1[DW8_MASTER_MAX_CH];
    float    dc_y1[DW8_MASTER_MAX_CH];
    uint32_t fade_len;
    uint32_t fade_pos;
    uint32_t fade_target;
    uint32_t duck_len;
    uint32_t duck_pos;
    uint32_t duck_target;
    uint32_t blocks_seen;
    float    lim_tp_hist[DW8_MASTER_MAX_CH][12];
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    float    tp_hist[DW8_MASTER_MAX_CH][12];
#endif
} faudio_master_dsp_t;

typedef struct {
    int                 used;
    int                 initialized;
    uint32_t            init_flags;
    uint32_t            guest_obj;
    FAudio             *engine;
    FAudioVoice        *master_voice;
    faudio_master_dsp_t master_dsp;
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    int                 det_guest_running;
    uint32_t            det_sample_accum;
#endif
} faudio_engine_slot_t;

typedef struct {
    int                 used;
    int                 destroying;
    uint32_t            generation;
    dw8_voice_kind_t    kind;
    uint32_t            guest_obj;
    FAudio             *engine;
    FAudioVoice        *voice;
    FAudioVoice        *default_send_dst;
    faudio_cb_bridge_t *cb_bridge;
    uint32_t            input_channels;
    uint32_t            input_sample_rate;
    uint32_t            effect_count;
    uint8_t             effect_kinds[DW8_MAX_VOICE_EFFECTS];
} faudio_voice_slot_t;

typedef struct {
    uint32_t slot_idx;
    uint32_t generation;
    uint32_t guest_cb_va;
    uint32_t vtbl_slot;
    uint32_t nargs; /* extra args after 'this' (0, 1, or 2) */
    uint32_t arg1;
    uint32_t arg2;
} cb_event_t;

typedef struct faudio_eng_cb_bridge {
    FAudioEngineCallback cb; /* MUST be first member */
    uint32_t             eng_cb_idx;
    uint32_t             guest_eng;
    uint32_t             guest_cb_va;
    int                  active;
    int                  destroying;
    int                  pass_end_pending;
} faudio_eng_cb_bridge_t;

struct dw8_faudio_stream {
    pthread_mutex_t    lock;
    FAudio            *engine;
    FAudioSourceVoice *voice;
    uint32_t           channels;
    uint32_t           sample_rate;
    uint32_t           bytes_per_frame;
    int                paused;
    int32_t            volume_mb;
    int32_t            balance_mb;
    uint8_t           *ring_mem;
    uint8_t           *chunk_bufs[DW8_STREAM_RING_CHUNKS];
    uint32_t           chunk_frames[DW8_STREAM_RING_CHUNKS];
    uint32_t           head;
    uint32_t           tail;
    uint32_t           in_flight;
    uint32_t           queued_frames;
    int                stream_id;
};

static pthread_mutex_t        g_faudio_lock = PTHREAD_MUTEX_INITIALIZER;
static faudio_engine_slot_t   g_engines[DW8_MAX_FAUDIO_ENGINES];
static faudio_voice_slot_t    g_voices[DW8_MAX_FAUDIO_VOICES];
static faudio_eng_cb_bridge_t g_eng_cbs[DW8_MAX_ENG_CBS];
static dw8_faudio_stream_t   *g_movie_streams[DW8_MAX_MOVIE_STREAMS];
static int                    g_engine_paused_applied = 0;
static void                 (*g_faudio_pause_cb)(int paused) = NULL;
static dw8_audio_dev_table_t  g_sdl_paused_devs = { NULL, 0u, 0u };
static uint32_t               g_sdl_max_dev_id_seen = 16u;

static uint64_t g_stat_master_voices = 0;
static uint64_t g_stat_submix_voices = 0;
static uint64_t g_stat_source_voices = 0;
static uint64_t g_stat_buffers_submitted = 0;
static uint64_t g_stat_bytes_submitted = 0;
static uint64_t g_stat_callbacks_dispatched = 0;
static uint64_t g_stat_callbacks_dropped = 0;

#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
extern void FAudio_INTERNAL_UpdateEngine(FAudio *audio, float *output);
#if defined(__GNUC__) || defined(__clang__)
__attribute__((weak)) extern void  dw8_crash_set_active_cpu(void *cpu_ptr);
__attribute__((weak)) extern void *dw8_crash_get_active_cpu(void);
#endif
static uint64_t g_det_faudio_pumped_samples = 0ULL;
static uint64_t g_det_faudio_pumped_quanta  = 0ULL;

static inline int faudio_det_active(void) {
    return (dw8_det_is_enabled && dw8_det_is_enabled()) ? 1 : 0;
}

static void faudio_det_pause_all_sdl_devices(void) {
#ifdef DW8_ENABLE_SDL2
    int sdl_out_cnt = SDL_GetNumAudioDevices(0);
    uint32_t upper = (sdl_out_cnt > 0) ? ((uint32_t)sdl_out_cnt + 64u) : 64u;
    for (SDL_AudioDeviceID dev_id = 2u; dev_id <= upper; ++dev_id) {
        if (SDL_GetAudioDeviceStatus(dev_id) == SDL_AUDIO_PLAYING) {
            SDL_PauseAudioDevice(dev_id, 1);
        }
    }
#endif
}
#endif

/* Optional mixed PCM WAV capture when DW8_AUDIO_DUMP_WAV=<path> is set (zero lock overhead when unset) */
static pthread_mutex_t g_wav_lock = PTHREAD_MUTEX_INITIALIZER;
static int             g_wav_active = 0;
static FILE           *g_wav_fp = NULL;
static FAudio         *g_wav_eng = NULL;
static uint32_t        g_wav_rate = 0, g_wav_ch = 0, g_wav_floats = 0, g_wav_bytes = 0;

/* Master bus DSP telemetry (lock-free relaxed atomics updated from mixer thread) */
static uint32_t g_stat_master_peak_pre_bits  = 0u;
static uint32_t g_stat_master_peak_post_bits = 0u;
static uint64_t g_stat_master_lim_blocks     = 0u;
static uint64_t g_stat_master_clipped        = 0u;
static uint64_t g_stat_master_blocks         = 0u;
static int      g_stat_master_enabled        = 0;

static inline void atomic_max_f32_nonneg(uint32_t *dst_bits, float val) {
    if (!(val > 0.0f) || !isfinite(val)) return;
    uint32_t vbits = 0u;
    memcpy(&vbits, &val, sizeof(vbits));
    uint32_t cur = __atomic_load_n(dst_bits, __ATOMIC_RELAXED);
    while (vbits > cur) {
        if (__atomic_compare_exchange_n(dst_bits, &cur, vbits, 1,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            break;
        }
    }
}

static int faudio_mastering_env_enabled(void) {
    const char *force_orig = getenv("DW8_FORCE_ORIG");
    if (force_orig && force_orig[0] == '1' && force_orig[1] == '\0') {
        return 0;
    }
    const char *master_env = getenv("DW8_AUDIO_MASTERING");
    if (master_env && master_env[0] == '0' && master_env[1] == '\0') {
        return 0;
    }
    return 1;
}

static inline float faudio_soft_knee_gain(float level) {
    if (level <= DW8_MASTER_LIM_THRESHOLD) {
        return 1.0f;
    }
    float over = level - DW8_MASTER_LIM_THRESHOLD;
    float mapped = DW8_MASTER_LIM_THRESHOLD +
                   (DW8_MASTER_LIM_HEADROOM * over) / (over + DW8_MASTER_LIM_HEADROOM);
    return mapped / level;
}

static void faudio_wav_write_hdr(FILE *fp, uint32_t rate, uint32_t ch, uint32_t bytes) {
    uint8_t h[44] = { 'R','I','F','F', 0,0,0,0, 'W','A','V','E', 'f','m','t',' ', 16,0,0,0, 3,0, 0,0, 0,0,0,0, 0,0,0,0, 0,0, 32,0, 'd','a','t','a', 0,0,0,0 };
    uint32_t riff = bytes + 36u, br = rate * ch * 4u; uint16_t c16 = (uint16_t)ch, ba = (uint16_t)(ch * 4u);
    memcpy(h + 4, &riff, 4); memcpy(h + 22, &c16, 2); memcpy(h + 24, &rate, 4);
    memcpy(h + 28, &br, 4); memcpy(h + 32, &ba, 2); memcpy(h + 40, &bytes, 4);
    fseek(fp, 0, SEEK_SET); (void)fwrite(h, 1, 44, fp);
}

static void faudio_wav_finalize(void) {
    pthread_mutex_lock(&g_wav_lock);
    __atomic_store_n(&g_wav_active, 0, __ATOMIC_RELEASE);
    if (g_wav_fp) {
        g_wav_eng = NULL;
        faudio_wav_write_hdr(g_wav_fp, g_wav_rate, g_wav_ch, g_wav_bytes);
        fflush(g_wav_fp);
        fclose(g_wav_fp);
        g_wav_fp = NULL;
    }
    pthread_mutex_unlock(&g_wav_lock);
}

static void faudio_master_process_block(faudio_master_dsp_t *dsp, float *out) {
    const uint32_t total_ch = dsp->channels;
    const uint32_t proc_ch  = (total_ch <= DW8_MASTER_MAX_CH) ? total_ch : DW8_MASTER_MAX_CH;
    const uint32_t frames   = dsp->frames;
    if (!out || total_ch == 0u || frames == 0u) return;

    const uint32_t fade_len    = dsp->fade_len ? dsp->fade_len : 1u;
    const uint32_t fade_target = __atomic_load_n(&dsp->fade_target, __ATOMIC_ACQUIRE);
    uint32_t       fade_pos    = __atomic_load_n(&dsp->fade_pos, __ATOMIC_RELAXED);
    const int      fade_steady_unity = (fade_pos == fade_len && fade_target == fade_len);
    const uint32_t duck_len    = dsp->duck_len ? dsp->duck_len : 1u;
    const uint32_t duck_target = __atomic_load_n(&dsp->duck_target, __ATOMIC_ACQUIRE);
    uint32_t       duck_pos    = __atomic_load_n(&dsp->duck_pos, __ATOMIC_RELAXED);
    const float    atk = dsp->attack_coeff;
    const float    rel = dsp->release_coeff;
    float          env = dsp->lim_env;

    float    block_pre_peak   = 0.0f;
    float    block_post_peak  = 0.0f;
    int      block_lim_active = 0;
    uint64_t block_clipped    = 0u;

    for (uint32_t f = 0u; f < frames; ++f) {
        float *fp = out + (size_t)f * (size_t)total_ch;
        float frame_peak = 0.0f;

        /* 1. Per-channel 20 Hz DC blocker + non-finite guard + linked peak detector */
#if defined(__aarch64__) && defined(__ARM_NEON)
        const uint32x4_t exp_mask = vdupq_n_u32(0x7F800000u);
        const float32x4_t v_zero  = vdupq_n_f32(0.0f);
        uint32_t c = 0u;
        for (; c + 4u <= proc_ch; c += 4u) {
            float32x4_t vx = vld1q_f32(fp + c);
            uint32x4_t badx = vceqq_u32(vandq_u32(vreinterpretq_u32_f32(vx), exp_mask), exp_mask);
            vx = vbslq_f32(badx, v_zero, vx);
            float32x4_t vx1 = vld1q_f32(&dsp->dc_x1[c]);
            float32x4_t vy1 = vld1q_f32(&dsp->dc_y1[c]);
            float32x4_t vy  = vmlaq_n_f32(vsubq_f32(vx, vx1), vy1, DW8_MASTER_DC_R);
            uint32x4_t bady = vceqq_u32(vandq_u32(vreinterpretq_u32_f32(vy), exp_mask), exp_mask);
            vy = vbslq_f32(bady, v_zero, vy);
            vst1q_f32(&dsp->dc_x1[c], vx);
            vst1q_f32(&dsp->dc_y1[c], vy);
            vst1q_f32(fp + c, vy);
            float p4 = vmaxvq_f32(vabsq_f32(vy));
            if (p4 > frame_peak) frame_peak = p4;
        }
        for (; c < proc_ch; ++c) {
            float x = fp[c];
            if (!isfinite(x)) x = 0.0f;
            float y = x - dsp->dc_x1[c] + DW8_MASTER_DC_R * dsp->dc_y1[c];
            if (!isfinite(y)) y = 0.0f;
            dsp->dc_x1[c] = x;
            dsp->dc_y1[c] = y;
            fp[c] = y;
            float a = fabsf(y);
            if (a > frame_peak) frame_peak = a;
        }
#else
        for (uint32_t c = 0u; c < proc_ch; ++c) {
            float x = fp[c];
            if (!isfinite(x)) x = 0.0f;
            float y = x - dsp->dc_x1[c] + DW8_MASTER_DC_R * dsp->dc_y1[c];
            if (!isfinite(y)) y = 0.0f;
            dsp->dc_x1[c] = x;
            dsp->dc_y1[c] = y;
            fp[c] = y;
            float a = fabsf(y);
            if (a > frame_peak) frame_peak = a;
        }
#endif
        if (frame_peak > block_pre_peak) block_pre_peak = frame_peak;

        /* 1b. 4x oversampled polyphase FIR true-peak detector across proc_ch */
        float tp_peak = frame_peak;
        for (uint32_t c = 0u; c < proc_ch; ++c) {
            float *hc = dsp->lim_tp_hist[c];
            memmove(&hc[0], &hc[1], 11u * sizeof(float));
            hc[11] = fp[c];
            for (int p = 0; p < 3; ++p) {
                const float *taps = k_master_tp_fir_3x12[p];
                float acc = taps[0]  * hc[0]  + taps[1]  * hc[1]  + taps[2]  * hc[2]  +
                            taps[3]  * hc[3]  + taps[4]  * hc[4]  + taps[5]  * hc[5]  +
                            taps[6]  * hc[6]  + taps[7]  * hc[7]  + taps[8]  * hc[8]  +
                            taps[9]  * hc[9]  + taps[10] * hc[10] + taps[11] * hc[11];
                float ap = fabsf(acc);
                if (ap > tp_peak) tp_peak = ap;
            }
        }

        /* 2. Multi-channel-linked true-peak soft-knee limiter (0.5 ms atk / 60 ms rel) */
        float coeff = (tp_peak > env) ? atk : rel;
        env = tp_peak + coeff * (env - tp_peak);
        float g_env  = faudio_soft_knee_gain(env);
        float g_inst = faudio_soft_knee_gain(tp_peak);
        float g      = (g_env < g_inst) ? g_env : g_inst;
        if (g < 0.9999f) block_lim_active = 1;

        /* 3. 5 ms click-free cosine micro-fade (240 frames @ 48 kHz) */
        float fade_gain = 1.0f;
        if (!fade_steady_unity) {
            if (fade_pos < fade_target) {
                fade_pos++;
            } else if (fade_pos > fade_target) {
                fade_pos--;
            }
            if (fade_pos == 0u) {
                fade_gain = 0.0f;
            } else if (fade_pos >= fade_len) {
                fade_gain = 1.0f;
            } else {
                fade_gain = 0.5f * (1.0f - cosf(DW8_MASTER_PI * (float)fade_pos / (float)fade_len));
            }
        }
        /* 3b. 15 ms -12.0 dB cosine ducking envelope (720 frames @ 48 kHz) */
        float duck_gain = faudio_duck_step_sample(&duck_pos, duck_target, duck_len);
        float total_g = g * fade_gain * duck_gain;

        /* 4. Apply linked gain + hard ceiling guard (guarantee |out[i]| <= 0.985f) */
#if defined(__aarch64__) && defined(__ARM_NEON)
        const float32x4_t v_pos_ceil = vdupq_n_f32(DW8_MASTER_LIM_CEILING);
        const float32x4_t v_neg_ceil = vdupq_n_f32(-DW8_MASTER_LIM_CEILING);
        uint32_t k = 0u;
        for (; k + 4u <= total_ch; k += 4u) {
            float32x4_t v = vmulq_n_f32(vld1q_f32(fp + k), total_g);
            uint32x4_t bad = vceqq_u32(vandq_u32(vreinterpretq_u32_f32(v), exp_mask), exp_mask);
            v = vbslq_f32(bad, v_zero, v);
            float32x4_t va = vabsq_f32(v);
            uint32x4_t ov = vcgtq_f32(va, v_pos_ceil);
            block_clipped += (uint64_t)(vaddvq_u32(vandq_u32(ov, vdupq_n_u32(1u))));
            v = vminq_f32(vmaxq_f32(v, v_neg_ceil), v_pos_ceil);
            vst1q_f32(fp + k, v);
            float p4 = vmaxvq_f32(vabsq_f32(v));
            if (p4 > block_post_peak) block_post_peak = p4;
        }
        for (; k < total_ch; ++k) {
            float s = fp[k] * total_g;
            if (!isfinite(s)) {
                s = 0.0f;
                block_clipped++;
            } else if (s > DW8_MASTER_LIM_CEILING) {
                s = DW8_MASTER_LIM_CEILING;
                block_clipped++;
            } else if (s < -DW8_MASTER_LIM_CEILING) {
                s = -DW8_MASTER_LIM_CEILING;
                block_clipped++;
            }
            fp[k] = s;
            float a = fabsf(s);
            if (a > block_post_peak) block_post_peak = a;
        }
#else
        for (uint32_t k = 0u; k < total_ch; ++k) {
            float s = fp[k] * total_g;
            if (!isfinite(s)) {
                s = 0.0f;
                block_clipped++;
            } else if (s > DW8_MASTER_LIM_CEILING) {
                s = DW8_MASTER_LIM_CEILING;
                block_clipped++;
            } else if (s < -DW8_MASTER_LIM_CEILING) {
                s = -DW8_MASTER_LIM_CEILING;
                block_clipped++;
            }
            fp[k] = s;
            float a = fabsf(s);
            if (a > block_post_peak) block_post_peak = a;
        }
#endif
    }

    dsp->lim_env = env;
    __atomic_store_n(&dsp->fade_pos, fade_pos, __ATOMIC_RELEASE);
    __atomic_store_n(&dsp->duck_pos, duck_pos, __ATOMIC_RELEASE);
    __atomic_fetch_add(&dsp->blocks_seen, 1u, __ATOMIC_RELAXED);

    atomic_max_f32_nonneg(&g_stat_master_peak_pre_bits,  block_pre_peak);
    atomic_max_f32_nonneg(&g_stat_master_peak_post_bits, block_post_peak);
    if (block_lim_active) {
        __atomic_fetch_add(&g_stat_master_lim_blocks, 1u, __ATOMIC_RELAXED);
    }
    if (block_clipped > 0u) {
        __atomic_fetch_add(&g_stat_master_clipped, block_clipped, __ATOMIC_RELAXED);
    }
    __atomic_fetch_add(&g_stat_master_blocks, 1u, __ATOMIC_RELAXED);
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    {
        float block_tp = dw8_combat_audio_eval_true_peak_block(
            dsp->tp_hist, DW8_MASTER_MAX_CH, out, frames, total_ch);
        dw8_combat_audio_record_block(block_tp, block_clipped);
    }
#endif
}

static void FAUDIOCALL faudio_master_post_proc(FAudioEngineCallEXT def_proc, FAudio *audio,
                                               float *out, void *user) {
    faudio_engine_slot_t *es = (faudio_engine_slot_t *)user;
    def_proc(audio, out);

    if (es && out && __atomic_load_n(&es->master_dsp.ready, __ATOMIC_ACQUIRE) &&
        es->master_dsp.dsp_enabled) {
        faudio_master_process_block(&es->master_dsp, out);
    }

    if (__builtin_expect(__atomic_load_n(&g_wav_active, __ATOMIC_ACQUIRE), 0)) {
        pthread_mutex_lock(&g_wav_lock);
        if (g_wav_fp && g_wav_eng == audio && out && g_wav_floats &&
            fwrite(out, sizeof(float), g_wav_floats, g_wav_fp) == g_wav_floats) {
            g_wav_bytes += g_wav_floats * (uint32_t)sizeof(float);
        }
        pthread_mutex_unlock(&g_wav_lock);
    }
}

/* Dedicated callback dispatcher thread state */
static pthread_mutex_t g_cb_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cb_cond = PTHREAD_COND_INITIALIZER;
static pthread_cond_t  g_cb_done_cond = PTHREAD_COND_INITIALIZER;
static cb_event_t      g_cb_queue[DW8_CB_QUEUE_CAP];
static uint32_t        g_cb_head = 0;
static uint32_t        g_cb_tail = 0;
static uint32_t        g_cb_count = 0;
static int             g_cb_thread_started = 0;
static int             g_cb_shutdown = 0;
static pthread_t       g_cb_thread;
static uint32_t        g_cb_stack_top = 0;
static uint32_t        g_cb_tib_va = 0;
static int32_t         g_inflight_voice_slot = -1;
static uint32_t        g_inflight_voice_gen = 0;
static int32_t         g_inflight_eng_cb_idx = -1;

static void cb_queue_remove_at_locked(uint32_t offset) {
    if (offset >= g_cb_count) return;
    for (uint32_t i = offset; i + 1u < g_cb_count; ++i) {
        uint32_t dst = (g_cb_head + i) % DW8_CB_QUEUE_CAP;
        uint32_t src = (g_cb_head + i + 1u) % DW8_CB_QUEUE_CAP;
        g_cb_queue[dst] = g_cb_queue[src];
    }
    g_cb_count--;
    g_cb_tail = (g_cb_head + g_cb_count) % DW8_CB_QUEUE_CAP;
}

static void cb_queue_purge_voice_locked(uint32_t slot_idx, uint32_t generation) {
    for (uint32_t i = 0; i < g_cb_count; ) {
        uint32_t pos = (g_cb_head + i) % DW8_CB_QUEUE_CAP;
        if (g_cb_queue[pos].slot_idx == slot_idx && g_cb_queue[pos].generation == generation) {
            cb_queue_remove_at_locked(i);
        } else {
            ++i;
        }
    }
}

static void cb_queue_purge_eng_cb_locked(uint32_t eng_cb_idx) {
    for (uint32_t i = 0; i < g_cb_count; ) {
        uint32_t pos = (g_cb_head + i) % DW8_CB_QUEUE_CAP;
        if (g_cb_queue[pos].slot_idx == DW8_CB_SLOT_ENGINE && g_cb_queue[pos].generation == eng_cb_idx) {
            cb_queue_remove_at_locked(i);
        } else {
            ++i;
        }
    }
}

/* ---- Dedicated guest callback dispatcher thread ---- */

static void *faudio_cb_worker(void *arg) {
    (void)arg;
    DW8_X28_ENTER_HOST();
    dw8_x28_ensure_base();
    for (;;) {
        pthread_mutex_lock(&g_cb_lock);
        while (g_cb_count == 0 && !g_cb_shutdown) {
            pthread_cond_wait(&g_cb_cond, &g_cb_lock);
        }
        if (g_cb_shutdown && g_cb_count == 0) {
            pthread_mutex_unlock(&g_cb_lock);
            break;
        }
        cb_event_t ev = g_cb_queue[g_cb_head];
        g_cb_head = (g_cb_head + 1u) % DW8_CB_QUEUE_CAP;
        g_cb_count--;
        if (ev.slot_idx == DW8_CB_SLOT_ENGINE) {
            if (ev.vtbl_slot == 1u && ev.generation < DW8_MAX_ENG_CBS) {
                g_eng_cbs[ev.generation].pass_end_pending = 0;
            }
            g_inflight_eng_cb_idx = (ev.generation < DW8_MAX_ENG_CBS) ? (int32_t)ev.generation : -1;
            g_inflight_voice_slot = -1;
            g_inflight_voice_gen  = 0u;
        } else if (ev.slot_idx < DW8_MAX_FAUDIO_VOICES) {
            g_inflight_voice_slot = (int32_t)ev.slot_idx;
            g_inflight_voice_gen  = ev.generation;
            g_inflight_eng_cb_idx = -1;
        }
        pthread_mutex_unlock(&g_cb_lock);

        /* Verify target voice or engine callback is still alive and not destroying */
        int alive = 0;
        pthread_mutex_lock(&g_faudio_lock);
        if (ev.slot_idx == DW8_CB_SLOT_ENGINE) {
            if (ev.generation < DW8_MAX_ENG_CBS &&
                g_eng_cbs[ev.generation].active &&
                !g_eng_cbs[ev.generation].destroying &&
                g_eng_cbs[ev.generation].guest_cb_va == ev.guest_cb_va) {
                alive = 1;
            }
        } else if (ev.slot_idx < DW8_MAX_FAUDIO_VOICES &&
                   g_voices[ev.slot_idx].used &&
                   !g_voices[ev.slot_idx].destroying &&
                   g_voices[ev.slot_idx].generation == ev.generation) {
            alive = 1;
        }
        pthread_mutex_unlock(&g_faudio_lock);

        if (alive && ev.guest_cb_va && g_dw8_mem_base) {
            dw8_x28_ensure_base();
            uint32_t vtbl = rd32(ev.guest_cb_va);
            if (vtbl) {
                uint32_t fn_va = rd32(vtbl + ev.vtbl_slot * 4u);
                if (fn_va) {
                    CPU cpu;
                    memset(&cpu, 0, sizeof(cpu));
                    cpu.esp     = g_cb_stack_top;
                    cpu.fs_base = g_cb_tib_va;
                    cpu.ecx     = ev.guest_cb_va;
                    cpu.eip     = fn_va;

                    /* x86-32 COM __stdcall: push arguments right-to-left, then 'this', then return VA */
                    if (ev.nargs >= 2u) push32(&cpu, ev.arg2);
                    if (ev.nargs >= 1u) push32(&cpu, ev.arg1);
                    push32(&cpu, ev.guest_cb_va);
                    push32(&cpu, 0x0EFFFFFEu);

                    dw8_x28_dispatch(&cpu, fn_va);
                    __atomic_fetch_add(&g_stat_callbacks_dispatched, 1u, __ATOMIC_RELAXED);
                }
            }
        }

        pthread_mutex_lock(&g_cb_lock);
        g_inflight_voice_slot = -1;
        g_inflight_voice_gen  = 0u;
        g_inflight_eng_cb_idx = -1;
        pthread_cond_broadcast(&g_cb_done_cond);
        pthread_mutex_unlock(&g_cb_lock);
    }
    DW8_X28_EXIT_HOST();
    return NULL;
}

static int ensure_cb_worker_started(void) {
    pthread_mutex_lock(&g_cb_lock);
    if (g_cb_thread_started) {
        pthread_mutex_unlock(&g_cb_lock);
        return 0;
    }
    if (!g_cb_stack_top) {
        uint32_t stack_bottom = 0;
        g_cb_stack_top = dw8_stack_alloc(DW8_CB_STACK_SIZE, &stack_bottom);
        if (!g_cb_stack_top) {
            pthread_mutex_unlock(&g_cb_lock);
            fprintf(stderr, "[faudio] Failed to allocate guest callback stack\n");
            return -1;
        }
        g_cb_tib_va = dw8_tib_alloc(0xFA01u, g_cb_stack_top, stack_bottom);
        if (!g_cb_tib_va) {
            pthread_mutex_unlock(&g_cb_lock);
            fprintf(stderr, "[faudio] Failed to allocate guest callback TIB\n");
            return -1;
        }
    }
    g_cb_shutdown = 0;
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (faudio_det_active()) {
        /* RT-C05: Disable background async callback worker under DW8_DETERMINISTIC=1;
         * callbacks drain synchronously on main thread via dw8_faudio_det_pump_frame(800). */
        pthread_mutex_unlock(&g_cb_lock);
        return 0;
    }
#endif
    if (pthread_create(&g_cb_thread, NULL, faudio_cb_worker, NULL) != 0) {
        pthread_mutex_unlock(&g_cb_lock);
        fprintf(stderr, "[faudio] Failed to spawn callback worker thread\n");
        return -1;
    }
    g_cb_thread_started = 1;
    pthread_mutex_unlock(&g_cb_lock);
    return 0;
}

static int is_critical_voice_cb(uint32_t vtbl_slot) {
    return (vtbl_slot == XA2_VTCB_ON_BUFFER_END || vtbl_slot == XA2_VTCB_ON_STREAM_END);
}

static int evict_coalescible_pass_event_locked(void) {
    for (uint32_t i = 0; i < g_cb_count; ++i) {
        uint32_t pos = (g_cb_head + i) % DW8_CB_QUEUE_CAP;
        cb_event_t *qev = &g_cb_queue[pos];
        if (qev->slot_idx == DW8_CB_SLOT_ENGINE &&
            (qev->vtbl_slot == 0u || qev->vtbl_slot == 1u)) {
            if (qev->vtbl_slot == 1u && qev->generation < DW8_MAX_ENG_CBS) {
                g_eng_cbs[qev->generation].pass_end_pending = 0;
            }
            cb_queue_remove_at_locked(i);
            return 1;
        }
    }
    return 0;
}

static void enqueue_cb_event(const faudio_cb_bridge_t *br, uint32_t vtbl_slot,
                             uint32_t nargs, uint32_t arg1, uint32_t arg2) {
    if (!br || !br->guest_cb_va) return;
    int critical = is_critical_voice_cb(vtbl_slot);
    uint32_t soft_cap = DW8_CB_QUEUE_CAP - DW8_CB_RESERVED_SLOTS;

    pthread_mutex_lock(&g_cb_lock);
    if (!g_cb_shutdown) {
        if (critical && g_cb_count >= soft_cap) {
            /* Evict coalescible PassStart/PassEnd first so critical BufferEnd/StreamEnd never drops */
            (void)evict_coalescible_pass_event_locked();
        }
        uint32_t limit = critical ? DW8_CB_QUEUE_CAP : soft_cap;
        if (critical && g_cb_count >= DW8_CB_QUEUE_CAP) {
            /* Last-resort eviction of oldest non-critical voice event */
            for (uint32_t i = 0; i < g_cb_count; ++i) {
                uint32_t pos = (g_cb_head + i) % DW8_CB_QUEUE_CAP;
                if (g_cb_queue[pos].slot_idx != DW8_CB_SLOT_ENGINE &&
                    !is_critical_voice_cb(g_cb_queue[pos].vtbl_slot)) {
                    cb_queue_remove_at_locked(i);
                    __atomic_fetch_add(&g_stat_callbacks_dropped, 1u, __ATOMIC_RELAXED);
                    break;
                }
            }
        }
        if (g_cb_count < limit) {
            cb_event_t *ev = &g_cb_queue[g_cb_tail];
            ev->slot_idx    = br->slot_idx;
            ev->generation  = br->generation;
            ev->guest_cb_va = br->guest_cb_va;
            ev->vtbl_slot   = vtbl_slot;
            ev->nargs       = nargs;
            ev->arg1        = arg1;
            ev->arg2        = arg2;
            g_cb_tail = (g_cb_tail + 1u) % DW8_CB_QUEUE_CAP;
            g_cb_count++;
            pthread_cond_signal(&g_cb_cond);
        } else {
            __atomic_fetch_add(&g_stat_callbacks_dropped, 1u, __ATOMIC_RELAXED);
            if (critical) {
                fprintf(stderr, "[faudio] CRITICAL: callback queue saturated, dropped vtbl_slot=%u\n", vtbl_slot);
            }
        }
    }
    pthread_mutex_unlock(&g_cb_lock);
}

static void FAUDIOCALL bridge_eng_on_pass_start(FAudioEngineCallback *cb) {
    (void)cb;
}

static void FAUDIOCALL bridge_eng_on_pass_end(FAudioEngineCallback *cb) {
    faudio_eng_cb_bridge_t *b = (faudio_eng_cb_bridge_t *)cb;
    if (!b || !__atomic_load_n(&b->active, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&b->destroying, __ATOMIC_ACQUIRE) || !b->guest_cb_va) {
        return;
    }
    uint32_t soft_cap = DW8_CB_QUEUE_CAP - DW8_CB_RESERVED_SLOTS;
    pthread_mutex_lock(&g_cb_lock);
    /* Coalesce pending OnProcessingPassEnd events and never intrude on reserved critical slots */
    if (!g_cb_shutdown && !b->pass_end_pending && g_cb_count < soft_cap) {
        b->pass_end_pending = 1;
        cb_event_t *ev = &g_cb_queue[g_cb_tail];
        ev->slot_idx    = DW8_CB_SLOT_ENGINE;
        ev->generation  = b->eng_cb_idx;
        ev->guest_cb_va = b->guest_cb_va;
        ev->vtbl_slot   = 1u; /* IXAudio2EngineCallback::OnProcessingPassEnd */
        ev->nargs       = 0u;
        ev->arg1        = 0u;
        ev->arg2        = 0u;
        g_cb_tail = (g_cb_tail + 1u) % DW8_CB_QUEUE_CAP;
        g_cb_count++;
        pthread_cond_signal(&g_cb_cond);
    }
    pthread_mutex_unlock(&g_cb_lock);
}

static void FAUDIOCALL bridge_eng_on_crit_err(FAudioEngineCallback *cb, uint32_t err) {
    faudio_eng_cb_bridge_t *b = (faudio_eng_cb_bridge_t *)cb;
    if (!b || !__atomic_load_n(&b->active, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&b->destroying, __ATOMIC_ACQUIRE) || !b->guest_cb_va) {
        return;
    }
    uint32_t soft_cap = DW8_CB_QUEUE_CAP - DW8_CB_RESERVED_SLOTS;
    pthread_mutex_lock(&g_cb_lock);
    if (!g_cb_shutdown && g_cb_count < soft_cap) {
        cb_event_t *ev = &g_cb_queue[g_cb_tail];
        ev->slot_idx    = DW8_CB_SLOT_ENGINE;
        ev->generation  = b->eng_cb_idx;
        ev->guest_cb_va = b->guest_cb_va;
        ev->vtbl_slot   = 2u; /* IXAudio2EngineCallback::OnCriticalError */
        ev->nargs       = 1u;
        ev->arg1        = err;
        ev->arg2        = 0u;
        g_cb_tail = (g_cb_tail + 1u) % DW8_CB_QUEUE_CAP;
        g_cb_count++;
        pthread_cond_signal(&g_cb_cond);
    }
    pthread_mutex_unlock(&g_cb_lock);
}

static void FAUDIOCALL bridge_on_buffer_start(FAudioVoiceCallback *cb, void *ctx) {
    enqueue_cb_event((const faudio_cb_bridge_t *)cb, XA2_VTCB_ON_BUFFER_START,
                     1u, (uint32_t)(uintptr_t)ctx, 0u);
}

static void FAUDIOCALL bridge_on_buffer_end(FAudioVoiceCallback *cb, void *ctx) {
    enqueue_cb_event((const faudio_cb_bridge_t *)cb, XA2_VTCB_ON_BUFFER_END,
                     1u, (uint32_t)(uintptr_t)ctx, 0u);
}

static void FAUDIOCALL bridge_on_loop_end(FAudioVoiceCallback *cb, void *ctx) {
    enqueue_cb_event((const faudio_cb_bridge_t *)cb, XA2_VTCB_ON_LOOP_END,
                     1u, (uint32_t)(uintptr_t)ctx, 0u);
}

static void FAUDIOCALL bridge_on_stream_end(FAudioVoiceCallback *cb) {
    enqueue_cb_event((const faudio_cb_bridge_t *)cb, XA2_VTCB_ON_STREAM_END,
                     0u, 0u, 0u);
}

static void FAUDIOCALL bridge_on_voice_error(FAudioVoiceCallback *cb, void *ctx, uint32_t err) {
    enqueue_cb_event((const faudio_cb_bridge_t *)cb, XA2_VTCB_ON_VOICE_ERROR,
                     2u, (uint32_t)(uintptr_t)ctx, err);
}

/* ---- Handle table helpers ---- */

static faudio_engine_slot_t *find_engine_locked(uint32_t guest_obj) {
    for (int i = 0; i < DW8_MAX_FAUDIO_ENGINES; ++i) {
        if (g_engines[i].used && g_engines[i].guest_obj == guest_obj) {
            return &g_engines[i];
        }
    }
    return NULL;
}

static FAudio *lookup_engine(uint32_t guest_obj, int ensure_init) {
    FAudio *eng = NULL;
    int need_init = 0;
    int paused = 0;
    pthread_mutex_lock(&g_faudio_lock);
    faudio_engine_slot_t *s = find_engine_locked(guest_obj);
    if (s) {
        eng = s->engine;
        if (ensure_init && !s->initialized) {
            s->initialized = 1;
            need_init = 1;
            paused = (atomic_load_explicit(&g_pause_reasons, memory_order_acquire) != 0u);
        }
    }
    pthread_mutex_unlock(&g_faudio_lock);

    if (eng && need_init) {
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
        if (faudio_det_active()) {
            setenv("DW8_AUDIO_QUANTUM", "800", 1);
#ifdef DW8_ENABLE_SDL2
            SDL_setenv("DW8_AUDIO_QUANTUM", "800", 1);
#endif
            if (FAudio_Initialize(eng, 0u, FAUDIO_DEFAULT_PROCESSOR) == FAUDIO_OK) {
                FAudio_StopEngine(eng);
                pthread_mutex_lock(&g_faudio_lock);
                faudio_engine_slot_t *ds = find_engine_locked(guest_obj);
                if (ds) {
                    ds->det_guest_running = paused ? 0 : 1;
                    ds->det_sample_accum  = 0u;
                }
                pthread_mutex_unlock(&g_faudio_lock);
            }
            return eng;
        }
#endif
        if (FAudio_Initialize(eng, 0u, FAUDIO_DEFAULT_PROCESSOR) == FAUDIO_OK && paused) {
            FAudio_StopEngine(eng);
        }
    }
    return eng;
}

static inline void clear_guest_voice_tag(uint32_t guest_obj) {
    if (guest_obj >= DW8_COM_ARENA_BASE && guest_obj + 12u <= DW8_HEAP_END) {
        wr32(guest_obj + 4u, 0u);
        wr32(guest_obj + 8u, 0u);
    }
}

static int find_voice_idx_locked(uint32_t guest_obj) {
    if (guest_obj >= DW8_COM_ARENA_BASE && guest_obj + 12u <= DW8_HEAP_END) {
        uint32_t tag = rd32(guest_obj + 4u);
        if (DW8_LIKELY((tag & DW8_VOICE_TAG_MASK) == DW8_VOICE_TAG_MAGIC)) {
            uint32_t idx = tag & 0xFFFFu;
            if (DW8_LIKELY(idx < DW8_MAX_FAUDIO_VOICES &&
                           g_voices[idx].used &&
                           g_voices[idx].guest_obj == guest_obj &&
                           g_voices[idx].generation == rd32(guest_obj + 8u))) {
                return (int)idx;
            }
        }
    }
    for (int i = 0; i < DW8_MAX_FAUDIO_VOICES; ++i) {
        if (g_voices[i].used && g_voices[i].guest_obj == guest_obj) {
            return i;
        }
    }
    return -1;
}

static FAudioVoice *lookup_voice(uint32_t guest_obj, dw8_voice_kind_t *out_kind) {
    FAudioVoice *v = NULL;
    dw8_voice_kind_t k = DW8_VOICE_NONE;
    pthread_mutex_lock(&g_faudio_lock);
    int idx = find_voice_idx_locked(guest_obj);
    if (idx >= 0) {
        v = g_voices[idx].voice;
        k = g_voices[idx].kind;
    }
    pthread_mutex_unlock(&g_faudio_lock);
    if (out_kind) *out_kind = k;
    return v;
}

static int alloc_voice_slot_locked(uint32_t guest_obj, dw8_voice_kind_t kind,
                                   FAudio *eng, uint32_t *out_gen) {
    for (int i = 0; i < DW8_MAX_FAUDIO_VOICES; ++i) {
        if (!g_voices[i].used) {
            g_voices[i].used       = 1;
            g_voices[i].generation += 1u;
            if (g_voices[i].generation == 0) g_voices[i].generation = 1u;
            g_voices[i].kind       = kind;
            g_voices[i].guest_obj  = guest_obj;
            g_voices[i].engine           = eng;
            g_voices[i].voice            = NULL;
            g_voices[i].default_send_dst = NULL;
            g_voices[i].cb_bridge        = NULL;
            g_voices[i].input_channels    = 0u;
            g_voices[i].input_sample_rate = 0u;
            g_voices[i].effect_count      = 0u;
            memset(g_voices[i].effect_kinds, 0, sizeof(g_voices[i].effect_kinds));
            if (guest_obj >= DW8_COM_ARENA_BASE && guest_obj + 12u <= DW8_HEAP_END) {
                wr32(guest_obj + 4u, DW8_VOICE_TAG_MAGIC | (uint32_t)i);
                wr32(guest_obj + 8u, g_voices[i].generation);
            }
            if (out_gen) *out_gen = g_voices[i].generation;
            return i;
        }
    }
    return -1;
}

static const FAudioVoiceSends *translate_voice_sends(uint32_t sends_va,
                                                     FAudioVoiceSends *out_sends,
                                                     FAudioSendDescriptor *descs,
                                                     uint32_t max_descs) {
    if (!sends_va) return NULL;
    uint32_t count    = rd32(sends_va + 0u);
    uint32_t list_va  = rd32(sends_va + 4u);
    if (count == 0u || !list_va) {
        out_sends->SendCount = 0u;
        out_sends->pSends    = NULL;
        return out_sends;
    }
    if (count > max_descs) count = max_descs;

    uint32_t valid = 0u;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t flags       = rd32(list_va + i * 8u + 0u) & FAUDIO_SEND_USEFILTER;
        uint32_t dst_guest   = rd32(list_va + i * 8u + 4u);
        FAudioVoice *dst_v   = dst_guest ? lookup_voice(dst_guest, NULL) : NULL;
        if (dst_v) {
            descs[valid].Flags        = flags;
            descs[valid].pOutputVoice = dst_v;
            valid++;
        }
    }
    out_sends->SendCount = valid;
    out_sends->pSends    = (valid > 0u) ? descs : NULL;
    return out_sends;
}

static const FAudioEffectChain *build_effect_chain(
        uint32_t chain_va, uint32_t voice_in_ch, uint32_t voice_rate,
        FAudioEffectChain *out_chain, FAudioEffectDescriptor *out_descs,
        FAPO **out_fapos, uint8_t *out_kinds, uint32_t *out_count) {
    *out_count = 0u;
    if (!chain_va || voice_in_ch == 0u || voice_in_ch > FAUDIO_MAX_AUDIO_CHANNELS) {
        return NULL;
    }
    uint32_t count   = rd32(chain_va + 0u);
    uint32_t desc_va = rd32(chain_va + 4u);
    if (count == 0u || !desc_va) {
        out_chain->EffectCount        = 0u;
        out_chain->pEffectDescriptors = NULL;
        return NULL;
    }
    if (count > DW8_MAX_VOICE_EFFECTS) count = DW8_MAX_VOICE_EFFECTS;

    uint32_t valid = 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        uint32_t xapo_va    = rd32(desc_va + i * 12u + 0u);
        uint32_t init_state = rd32(desc_va + i * 12u + 4u) ? 1u : 0u;
        uint32_t tag        = 0u;
        if (xapo_va >= DW8_COM_ARENA_BASE && xapo_va + 12u <= DW8_HEAP_END) {
            tag = rd32(xapo_va + 8u);
        }

        FAPO *fapo = NULL;
        if (tag == DW8_XAPO_REVERB) {
            if (voice_rate >= FAUDIOFX_REVERB_MIN_FRAMERATE &&
                voice_rate <= FAUDIOFX_REVERB_MAX_FRAMERATE &&
                (voice_in_ch == 1u || voice_in_ch == 2u || voice_in_ch == 6u)) {
                if (FAudioCreateReverb(&fapo, 0u) != FAUDIO_OK) fapo = NULL;
            }
        } else if (tag == DW8_XAPO_VOLUMEMETER) {
            if (FAudioCreateVolumeMeter(&fapo, 0u) != FAUDIO_OK) fapo = NULL;
        }

        if (fapo) {
            out_fapos[valid]                  = fapo;
            out_kinds[valid]                  = (uint8_t)tag;
            out_descs[valid].pEffect          = fapo;
            out_descs[valid].InitialState     = init_state;
            /* Keep OutputChannels == voice_in_ch so SetEffectChain never hits FAudio channel-count asserts */
            out_descs[valid].OutputChannels   = voice_in_ch;
            valid++;
        }
    }

    if (valid == 0u) {
        return NULL;
    }
    *out_count                    = valid;
    out_chain->EffectCount        = valid;
    out_chain->pEffectDescriptors = out_descs;
    return out_chain;
}

static void release_translated_fapos(FAPO **fapos, uint32_t count) {
    for (uint32_t i = 0u; i < count; ++i) {
        if (fapos[i]) {
            fapos[i]->Release(fapos[i]);
            fapos[i] = NULL;
        }
    }
}

/* ---- Engine (IXAudio2) ---- */

int dw8_faudio_engine_create(uint32_t guest_obj) {
#ifdef __ANDROID__
    setenv("AAUDIO_HW_BURST_MIN_USEC", "2000", 0);
#ifdef DW8_ENABLE_SDL2
    SDL_setenv("SDL_AUDIODRIVER", "aaudio", 0);
    SDL_SetHint("SDL_HINT_AUDIO_RESAMPLING_MODE", "fast");
#endif
#endif
    FAudio *eng = NULL;
    uint32_t hr = FAudioCOMConstructEXT(&eng, 7u);
    if (hr != FAUDIO_OK || !eng) {
        fprintf(stderr, "[faudio] FAudioCOMConstructEXT failed: 0x%08X\n", hr);
        return -1;
    }

    pthread_mutex_lock(&g_faudio_lock);
    faudio_engine_slot_t *placed_slot = NULL;
    for (int i = 0; i < DW8_MAX_FAUDIO_ENGINES; ++i) {
        if (!g_engines[i].used) {
            memset(&g_engines[i].master_dsp, 0, sizeof(g_engines[i].master_dsp));
            g_engines[i].used         = 1;
            g_engines[i].initialized  = 0;
            g_engines[i].guest_obj    = guest_obj;
            g_engines[i].engine       = eng;
            g_engines[i].master_voice = NULL;
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
            g_engines[i].det_guest_running = 0;
            g_engines[i].det_sample_accum  = 0u;
#endif
            placed_slot = &g_engines[i];
            break;
        }
    }
    pthread_mutex_unlock(&g_faudio_lock);

    if (!placed_slot) {
        FAudio_Release(eng);
        fprintf(stderr, "[faudio] Engine table full (max %d)\n", DW8_MAX_FAUDIO_ENGINES);
        return -1;
    }

    FAudio_SetEngineProcedureEXT(eng, faudio_master_post_proc, placed_slot);

    fprintf(stderr, "[faudio] Created real FAudio engine %p for guest IXAudio2 0x%08X (FAudio v%u)\n",
            (void *)eng, guest_obj, FAudioLinkedVersion());
    return 0;
}

uint32_t dw8_faudio_engine_addref(uint32_t guest_obj) {
    FAudio *eng = lookup_engine(guest_obj, 0);
    return eng ? FAudio_AddRef(eng) : 2u;
}

uint32_t dw8_faudio_engine_release(uint32_t guest_obj) {
    FAudio *eng = lookup_engine(guest_obj, 0);
    if (!eng) return 0u;
    uint32_t ref = FAudio_Release(eng);
    if (ref == 0u) {
        pthread_mutex_lock(&g_wav_lock);
        if (g_wav_eng == eng) g_wav_eng = NULL;
        pthread_mutex_unlock(&g_wav_lock);
        pthread_mutex_lock(&g_faudio_lock);
        for (int i = 0; i < DW8_MAX_FAUDIO_VOICES; ++i) {
            if (g_voices[i].used && g_voices[i].engine == eng) {
                clear_guest_voice_tag(g_voices[i].guest_obj);
                free(g_voices[i].cb_bridge);
                g_voices[i].cb_bridge = NULL;
                g_voices[i].used      = 0;
                g_voices[i].generation++;
                g_voices[i].voice            = NULL;
                g_voices[i].default_send_dst = NULL;
                g_voices[i].engine           = NULL;
            }
        }
        faudio_engine_slot_t *s = find_engine_locked(guest_obj);
        if (s) {
            __atomic_store_n(&s->master_dsp.ready, 0, __ATOMIC_RELEASE);
            s->used         = 0;
            s->initialized  = 0;
            s->engine       = NULL;
            s->master_voice = NULL;
        }
        for (uint32_t i = 0; i < DW8_MAX_ENG_CBS; ++i) {
            if (g_eng_cbs[i].active && g_eng_cbs[i].guest_eng == guest_obj) {
                __atomic_store_n(&g_eng_cbs[i].active, 0, __ATOMIC_RELEASE);
                g_eng_cbs[i].destroying = 0;
            }
        }
        pthread_mutex_unlock(&g_faudio_lock);
        pthread_mutex_lock(&g_cb_lock);
        for (uint32_t i = 0; i < DW8_MAX_ENG_CBS; ++i) {
            g_eng_cbs[i].pass_end_pending = 0;
        }
        pthread_mutex_unlock(&g_cb_lock);
    }
    return ref;
}

uint32_t dw8_faudio_engine_initialize(uint32_t guest_obj, uint32_t flags, uint32_t processor) {
    (void)processor;
    FAudio *eng = NULL;
    int already = 0;
    pthread_mutex_lock(&g_faudio_lock);
    faudio_engine_slot_t *s = find_engine_locked(guest_obj);
    if (s) {
        eng = s->engine;
        already = s->initialized;
        s->initialized = 1;
    }
    pthread_mutex_unlock(&g_faudio_lock);

    if (!eng) return DW8_E_FAIL;
    if (already) return DW8_S_OK;

    const int force_fast_audio = (getenv("DW8_FAST_AUDIO") &&
                                  strcmp(getenv("DW8_FAST_AUDIO"), "0") != 0);
    if (force_fast_audio) {
        setenv("SDL_AUDIO_SAMPLES", "192", 1); /* Y700 AudioOut_D FastMixer 4.0ms quantum @ 48kHz */
    }
    /* Sanitize flags & processor: FAudio asserts processor == FAUDIO_DEFAULT_PROCESSOR */
    uint32_t safe_flags = flags & FAUDIO_1024_QUANTUM;
    if (force_fast_audio) {
        safe_flags = 0u; /* Force 48kHz default/low-latency quantum instead of 1024 */
    }
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    const int det_mode = faudio_det_active();
    if (det_mode) {
        safe_flags = 0u;
        setenv("DW8_AUDIO_QUANTUM", "800", 1);
#ifdef DW8_ENABLE_SDL2
        SDL_setenv("DW8_AUDIO_QUANTUM", "800", 1);
#endif
    }
#endif
    pthread_mutex_lock(&g_faudio_lock);
    s = find_engine_locked(guest_obj);
    if (s) {
        s->init_flags = safe_flags;
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
        s->det_sample_accum = 0u;
#endif
    }
    int paused = (atomic_load_explicit(&g_pause_reasons, memory_order_acquire) != 0u);
    pthread_mutex_unlock(&g_faudio_lock);
    uint32_t hr = FAudio_Initialize(eng, safe_flags, FAUDIO_DEFAULT_PROCESSOR);
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (det_mode && hr == FAUDIO_OK) {
        FAudio_StopEngine(eng);
        pthread_mutex_lock(&g_faudio_lock);
        s = find_engine_locked(guest_obj);
        if (s) s->det_guest_running = paused ? 0 : 1;
        pthread_mutex_unlock(&g_faudio_lock);
    } else
#endif
    if (hr == FAUDIO_OK && paused) {
        FAudio_StopEngine(eng);
    }
    fprintf(stderr, "[faudio] IXAudio2::Initialize(flags=0x%X -> 0x%X) -> 0x%08X\n",
            flags, safe_flags, hr);
    return hr;
}

uint32_t dw8_faudio_engine_register_cb(uint32_t guest_obj, uint32_t cb_va) {
    FAudio *eng = lookup_engine(guest_obj, 0);
    if (!eng || !cb_va) return DW8_E_INVALIDARG;
    if (ensure_cb_worker_started() != 0) return DW8_E_FAIL;

    faudio_eng_cb_bridge_t *slot = NULL;
    pthread_mutex_lock(&g_faudio_lock);
    for (uint32_t i = 0; i < DW8_MAX_ENG_CBS; ++i) {
        if (g_eng_cbs[i].active &&
            g_eng_cbs[i].guest_eng == guest_obj &&
            g_eng_cbs[i].guest_cb_va == cb_va) {
            pthread_mutex_unlock(&g_faudio_lock);
            return DW8_S_OK;
        }
    }
    for (uint32_t i = 0; i < DW8_MAX_ENG_CBS; ++i) {
        if (!g_eng_cbs[i].active && !g_eng_cbs[i].destroying) {
            slot = &g_eng_cbs[i];
            memset(slot, 0, sizeof(*slot));
            slot->eng_cb_idx = i;
            slot->guest_eng = guest_obj;
            slot->guest_cb_va = cb_va;
            slot->cb.OnProcessingPassStart = bridge_eng_on_pass_start;
            slot->cb.OnProcessingPassEnd   = bridge_eng_on_pass_end;
            slot->cb.OnCriticalError       = bridge_eng_on_crit_err;
            __atomic_store_n(&slot->active, 1, __ATOMIC_RELEASE);
            break;
        }
    }
    pthread_mutex_unlock(&g_faudio_lock);
    if (!slot) return DW8_E_FAIL;
    pthread_mutex_lock(&g_cb_lock);
    slot->pass_end_pending = 0;
    pthread_mutex_unlock(&g_cb_lock);
    return FAudio_RegisterForCallbacks(eng, &slot->cb);
}

void dw8_faudio_engine_unregister_cb(uint32_t guest_obj, uint32_t cb_va) {
    FAudio *eng = lookup_engine(guest_obj, 0);
    if (!eng || !cb_va) return;
    faudio_eng_cb_bridge_t *slot = NULL;
    int32_t idx = -1;
    pthread_mutex_lock(&g_faudio_lock);
    for (uint32_t i = 0; i < DW8_MAX_ENG_CBS; ++i) {
        if (g_eng_cbs[i].active &&
            !g_eng_cbs[i].destroying &&
            g_eng_cbs[i].guest_eng == guest_obj &&
            g_eng_cbs[i].guest_cb_va == cb_va) {
            slot = &g_eng_cbs[i];
            __atomic_store_n(&slot->destroying, 1, __ATOMIC_RELEASE);
            idx = (int32_t)i;
            break;
        }
    }
    pthread_mutex_unlock(&g_faudio_lock);
    if (!slot) return;

    FAudio_UnregisterForCallbacks(eng, &slot->cb);

    pthread_mutex_lock(&g_faudio_lock);
    __atomic_store_n(&slot->active, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&slot->destroying, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_faudio_lock);

    pthread_mutex_lock(&g_cb_lock);
    slot->pass_end_pending = 0;
    cb_queue_purge_eng_cb_locked((uint32_t)idx);
    while (g_cb_thread_started &&
           !pthread_equal(pthread_self(), g_cb_thread) &&
           g_inflight_eng_cb_idx == idx) {
        pthread_cond_wait(&g_cb_done_cond, &g_cb_lock);
    }
    pthread_mutex_unlock(&g_cb_lock);
}

uint32_t dw8_faudio_engine_get_device_count(uint32_t guest_obj, uint32_t *out_count) {
    FAudio *eng = lookup_engine(guest_obj, 0);
    if (!eng) return DW8_E_FAIL;
    uint32_t cnt = 0;
    uint32_t hr = FAudio_GetDeviceCount(eng, &cnt);
    if (out_count) *out_count = cnt;
    return hr;
}

uint32_t dw8_faudio_engine_get_device_details(uint32_t guest_obj, uint32_t index, uint32_t guest_details_va) {
    FAudio *eng = lookup_engine(guest_obj, 0);
    if (!eng || !guest_details_va) return DW8_E_INVALIDARG;

    FAudioDeviceDetails det;
    memset(&det, 0, sizeof(det));
    uint32_t hr = FAudio_GetDeviceDetails(eng, index, &det);
    if (hr != FAUDIO_OK) return hr;

    /* Copy exact packed XAudio2 2.7 XAUDIO2_DEVICE_DETAILS (1068 bytes) */
    memcpy(DW8_PTR(guest_details_va + 0u),    det.DeviceID,    sizeof(det.DeviceID));
    memcpy(DW8_PTR(guest_details_va + 512u),  det.DisplayName, sizeof(det.DisplayName));
    wr32(guest_details_va + 1024u, (uint32_t)det.Role);
    memcpy(DW8_PTR(guest_details_va + 1028u), &det.OutputFormat, sizeof(det.OutputFormat));
    return DW8_S_OK;
}

uint32_t dw8_faudio_engine_create_mastering_voice(uint32_t guest_engine, uint32_t guest_voice_obj,
                                                  uint32_t channels, uint32_t sample_rate,
                                                  uint32_t flags, uint32_t device_index,
                                                  uint32_t effect_chain_va) {
    (void)flags; /* FAudio requires Flags == 0 for mastering voice */
    FAudio *eng = lookup_engine(guest_engine, 1);
    if (!eng) return DW8_E_FAIL;

    /* Y700 AAudio native baseline: default to 48 kHz stereo on Android */
    if (channels == 0u) channels = 2u;
    if (sample_rate == 0u
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
        || faudio_det_active()
#endif
#ifdef __ANDROID__
        || 1
#endif
    ) {
        sample_rate = 48000u;
    }

#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (faudio_det_active()) {
        setenv("DW8_AUDIO_QUANTUM", "800", 1);
#ifdef DW8_ENABLE_SDL2
        SDL_setenv("DW8_AUDIO_QUANTUM", "800", 1);
#endif
        /* Keep eng->active == 0 while SDL opens audio device so background thread mixes 0 blocks */
        FAudio_StopEngine(eng);
    }
#endif

    /* Validate device index against available count */
    uint32_t dev_cnt = 0;
    if (FAudio_GetDeviceCount(eng, &dev_cnt) == FAUDIO_OK && dev_cnt > 0 && device_index >= dev_cnt) {
        device_index = 0;
    }

    FAudioMasteringVoice *mv = NULL;
    uint32_t hr = FAudio_CreateMasteringVoice(eng, &mv, channels, sample_rate, 0u, device_index, NULL);
    if (hr != FAUDIO_OK || !mv) {
        fprintf(stderr, "[faudio] CreateMasteringVoice(ch=%u, rate=%u, dev=%u) FAILED: 0x%08X\n",
                channels, sample_rate, device_index, hr);
        return hr ? hr : DW8_E_FAIL;
    }

#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (faudio_det_active()) {
        FAudio_StopEngine(eng);
        faudio_det_pause_all_sdl_devices();
    }
#endif

    FAudioVoiceDetails vd;
    memset(&vd, 0, sizeof(vd));
    FAudioVoice_GetVoiceDetails(mv, &vd);

    uint32_t q_frames = 0u, q_rate = 0u;
    FAudio_GetProcessingQuantum(eng, &q_frames, &q_rate);
    FAudioDeviceDetails dev_det;
    memset(&dev_det, 0, sizeof(dev_det));
    uint32_t out_ch = vd.InputChannels;
    if (FAudio_GetDeviceDetails(eng, device_index, &dev_det) == FAUDIO_OK &&
        dev_det.OutputFormat.Format.nChannels > 0u) {
        out_ch = dev_det.OutputFormat.Format.nChannels;
    }
    if (q_rate == 0u) q_rate = vd.InputSampleRate ? vd.InputSampleRate : 48000u;
    if (q_frames == 0u) q_frames = q_rate / 100u;

    int dsp_en = faudio_mastering_env_enabled();
    __atomic_store_n(&g_stat_master_enabled, dsp_en, __ATOMIC_RELAXED);

    pthread_mutex_lock(&g_faudio_lock);
    int slot = alloc_voice_slot_locked(guest_voice_obj, DW8_VOICE_MASTER, eng, NULL);
    if (slot >= 0) {
        g_voices[slot].voice             = mv;
        g_voices[slot].input_channels    = vd.InputChannels;
        g_voices[slot].input_sample_rate = vd.InputSampleRate;
        faudio_engine_slot_t *es = find_engine_locked(guest_engine);
        if (es) {
            uint32_t fade_len = (q_rate * DW8_MASTER_FADE_MS) / 1000u;
            if (fade_len == 0u) fade_len = 1u;
            uint32_t duck_len = (q_rate * DW8_DUCK_MS) / 1000u;
            if (duck_len == 0u) duck_len = 1u;
            int cur_paused = (atomic_load_explicit(&g_pause_reasons, memory_order_acquire) != 0u);
            memset(&es->master_dsp, 0, sizeof(es->master_dsp));
            es->master_dsp.dsp_enabled   = dsp_en;
            es->master_dsp.channels      = out_ch ? out_ch : 2u;
            es->master_dsp.frames        = q_frames;
            es->master_dsp.sample_rate   = q_rate;
            es->master_dsp.attack_coeff  = expf(-1.0f / (DW8_MASTER_ATTACK_SEC * (float)q_rate));
            es->master_dsp.release_coeff = expf(-1.0f / (DW8_MASTER_RELEASE_SEC * (float)q_rate));
            es->master_dsp.fade_len      = fade_len;
            es->master_dsp.fade_pos      = cur_paused ? 0u : fade_len;
            es->master_dsp.fade_target   = cur_paused ? 0u : fade_len;
            /* Explicit init AFTER memset so startup RMS is 0.0 dB (never -12.0 dB). */
            es->master_dsp.duck_len      = duck_len;
            es->master_dsp.duck_pos      = duck_len;
            es->master_dsp.duck_target   = duck_len;
            __atomic_store_n(&es->master_dsp.ready, 1, __ATOMIC_RELEASE);
            es->master_voice = mv;
        }
    }
    pthread_mutex_unlock(&g_faudio_lock);

    if (slot < 0) {
        FAudioVoice_DestroyVoice(mv);
        return DW8_E_FAIL;
    }

    if (effect_chain_va) {
        (void)dw8_faudio_voice_set_effect_chain(guest_voice_obj, effect_chain_va);
    }

    const char *wav_path = getenv("DW8_AUDIO_DUMP_WAV");
    if (wav_path && wav_path[0] && !g_wav_fp) {
        pthread_mutex_lock(&g_wav_lock);
        if (!g_wav_fp && (g_wav_fp = fopen(wav_path, "wb")) != NULL) {
            g_wav_eng    = eng;
            g_wav_rate   = q_rate;
            g_wav_ch     = out_ch ? out_ch : 2u;
            g_wav_floats = q_frames * g_wav_ch;
            g_wav_bytes  = 0u;
            faudio_wav_write_hdr(g_wav_fp, g_wav_rate, g_wav_ch, 0u);
            atexit(faudio_wav_finalize);
            __atomic_store_n(&g_wav_active, 1, __ATOMIC_RELEASE);
            fprintf(stderr, "[faudio] Capturing mixed IEEE-float WAV -> %s (%uch @ %uHz, q=%u)\n",
                    wav_path, g_wav_ch, g_wav_rate, q_frames);
        }
        pthread_mutex_unlock(&g_wav_lock);
    }
    __atomic_fetch_add(&g_stat_master_voices, 1u, __ATOMIC_RELAXED);
    fprintf(stderr, "[faudio] CreateMasteringVoice -> guest 0x%08X (%p, %uch @ %uHz, out=%uch, q=%u, mastering=%s)\n",
            guest_voice_obj, (void *)mv, vd.InputChannels, vd.InputSampleRate, out_ch, q_frames,
            dsp_en ? "ON" : "BYPASS");
    return DW8_S_OK;
}

uint32_t dw8_faudio_engine_create_submix_voice(uint32_t guest_engine, uint32_t guest_voice_obj,
                                               uint32_t channels, uint32_t sample_rate,
                                               uint32_t flags, uint32_t processing_stage,
                                               uint32_t sends_va, uint32_t effect_chain_va) {
    FAudio *eng = lookup_engine(guest_engine, 1);
    if (!eng) return DW8_E_FAIL;

    FAudioSendDescriptor descs[DW8_MAX_SEND_DESCS];
    FAudioVoiceSends sends;
    const FAudioVoiceSends *psends = translate_voice_sends(sends_va, &sends, descs, DW8_MAX_SEND_DESCS);

    uint32_t safe_flags = flags & FAUDIO_VOICE_USEFILTER;
    FAudioSubmixVoice *sv = NULL;
    uint32_t hr = FAudio_CreateSubmixVoice(eng, &sv, channels, sample_rate,
                                           safe_flags, processing_stage, psends, NULL);
    if (hr != FAUDIO_OK || !sv) {
        fprintf(stderr, "[faudio] CreateSubmixVoice(ch=%u, rate=%u, stage=%u) FAILED: 0x%08X\n",
                channels, sample_rate, processing_stage, hr);
        return hr ? hr : DW8_E_FAIL;
    }

    FAudioVoiceDetails vd;
    memset(&vd, 0, sizeof(vd));
    FAudioVoice_GetVoiceDetails(sv, &vd);

    pthread_mutex_lock(&g_faudio_lock);
    int slot = alloc_voice_slot_locked(guest_voice_obj, DW8_VOICE_SUBMIX, eng, NULL);
    if (slot >= 0) {
        g_voices[slot].voice             = sv;
        g_voices[slot].input_channels    = vd.InputChannels;
        g_voices[slot].input_sample_rate = vd.InputSampleRate;
        if (psends == NULL) {
            faudio_engine_slot_t *es = find_engine_locked(guest_engine);
            g_voices[slot].default_send_dst = es ? es->master_voice : NULL;
        } else if (psends->SendCount == 1u && psends->pSends) {
            g_voices[slot].default_send_dst = psends->pSends[0].pOutputVoice;
        } else {
            g_voices[slot].default_send_dst = NULL;
        }
    }
    pthread_mutex_unlock(&g_faudio_lock);

    if (slot < 0) {
        FAudioVoice_DestroyVoice(sv);
        return DW8_E_FAIL;
    }

    if (effect_chain_va) {
        (void)dw8_faudio_voice_set_effect_chain(guest_voice_obj, effect_chain_va);
    }

    __atomic_fetch_add(&g_stat_submix_voices, 1u, __ATOMIC_RELAXED);
    return DW8_S_OK;
}

uint32_t dw8_faudio_engine_create_source_voice(uint32_t guest_engine, uint32_t guest_voice_obj,
                                               uint32_t fmt_va, uint32_t flags,
                                               float max_freq_ratio, uint32_t cb_va,
                                               uint32_t sends_va, uint32_t effect_chain_va) {
    FAudio *eng = lookup_engine(guest_engine, 1);
    if (!eng || !fmt_va) return DW8_E_INVALIDARG;

    /* Copy guest WAVEFORMATEX (+ cbSize extension) safely */
    uint8_t fmt_buf[sizeof(FAudioWaveFormatEx) + 512u];
    memset(fmt_buf, 0, sizeof(fmt_buf));
    memcpy(fmt_buf, DW8_PTR(fmt_va), sizeof(FAudioWaveFormatEx));
    FAudioWaveFormatEx *wfx = (FAudioWaveFormatEx *)fmt_buf;

    uint16_t extra = wfx->cbSize;
    if (extra > 512u) {
        extra = 512u;
        wfx->cbSize = extra;
    }
    if (extra > 0u) {
        memcpy(fmt_buf + sizeof(FAudioWaveFormatEx),
               DW8_PTR(fmt_va + (uint32_t)sizeof(FAudioWaveFormatEx)),
               extra);
    }

    /* Validate format tag so FAudio_assert never triggers on unsupported tags */
    if (wfx->wFormatTag != FAUDIO_FORMAT_PCM &&
        wfx->wFormatTag != FAUDIO_FORMAT_MSADPCM &&
        wfx->wFormatTag != FAUDIO_FORMAT_IEEE_FLOAT &&
        wfx->wFormatTag != FAUDIO_FORMAT_EXTENSIBLE) {
        fprintf(stderr, "[faudio] CreateSourceVoice: unsupported wFormatTag=0x%04X\n", wfx->wFormatTag);
        return FAUDIO_E_UNSUPPORTED_FORMAT;
    }
    if (wfx->nChannels == 0 || wfx->nChannels > FAUDIO_MAX_AUDIO_CHANNELS ||
        wfx->nSamplesPerSec < FAUDIO_MIN_SAMPLE_RATE || wfx->nSamplesPerSec > FAUDIO_MAX_SAMPLE_RATE) {
        fprintf(stderr, "[faudio] CreateSourceVoice: invalid format ch=%u rate=%u bits=%u\n",
                wfx->nChannels, wfx->nSamplesPerSec, wfx->wBitsPerSample);
        return FAUDIO_E_INVALID_ARG;
    }

    /* Clamp MaxFrequencyRatio to FAudio valid bounds */
    if (max_freq_ratio <= 0.0f) {
        max_freq_ratio = FAUDIO_DEFAULT_FREQ_RATIO;
    } else if (max_freq_ratio < FAUDIO_MIN_FREQ_RATIO) {
        max_freq_ratio = FAUDIO_MIN_FREQ_RATIO;
    } else if (max_freq_ratio > FAUDIO_MAX_FREQ_RATIO) {
        max_freq_ratio = FAUDIO_MAX_FREQ_RATIO;
    }

    uint32_t safe_flags = flags & (FAUDIO_VOICE_NOPITCH | FAUDIO_VOICE_NOSRC | FAUDIO_VOICE_USEFILTER);

    FAudioSendDescriptor descs[DW8_MAX_SEND_DESCS];
    FAudioVoiceSends sends;
    const FAudioVoiceSends *psends = translate_voice_sends(sends_va, &sends, descs, DW8_MAX_SEND_DESCS);

    /* Reserve voice slot upfront so callback bridge knows slot_idx + generation */
    uint32_t gen = 0;
    pthread_mutex_lock(&g_faudio_lock);
    int slot = alloc_voice_slot_locked(guest_voice_obj, DW8_VOICE_SOURCE, eng, &gen);
    pthread_mutex_unlock(&g_faudio_lock);
    if (slot < 0) {
        fprintf(stderr, "[faudio] Voice table full (max %d)\n", DW8_MAX_FAUDIO_VOICES);
        return DW8_E_FAIL;
    }

    faudio_cb_bridge_t *bridge = NULL;
    if (cb_va) {
        if (ensure_cb_worker_started() == 0) {
            bridge = (faudio_cb_bridge_t *)calloc(1, sizeof(*bridge));
            if (bridge) {
                bridge->slot_idx         = (uint32_t)slot;
                bridge->generation       = gen;
                bridge->guest_cb_va      = cb_va;
                bridge->cb.OnBufferStart = bridge_on_buffer_start;
                bridge->cb.OnBufferEnd   = bridge_on_buffer_end;
                bridge->cb.OnLoopEnd     = bridge_on_loop_end;
                bridge->cb.OnStreamEnd   = bridge_on_stream_end;
                bridge->cb.OnVoiceError  = bridge_on_voice_error;
            }
        }
    }

    FAudioSourceVoice *sv = NULL;
    uint32_t hr = FAudio_CreateSourceVoice(eng, &sv, wfx, safe_flags, max_freq_ratio,
                                           bridge ? &bridge->cb : NULL, psends, NULL);
    if (hr != FAUDIO_OK || !sv) {
        pthread_mutex_lock(&g_faudio_lock);
        clear_guest_voice_tag(guest_voice_obj);
        g_voices[slot].used = 0;
        g_voices[slot].generation++;
        pthread_mutex_unlock(&g_faudio_lock);
        free(bridge);
        fprintf(stderr, "[faudio] CreateSourceVoice(tag=0x%X ch=%u rate=%u bits=%u) FAILED: 0x%08X\n",
                wfx->wFormatTag, wfx->nChannels, wfx->nSamplesPerSec, wfx->wBitsPerSample, hr);
        return hr ? hr : DW8_E_FAIL;
    }

    FAudioVoiceDetails vd;
    memset(&vd, 0, sizeof(vd));
    FAudioVoice_GetVoiceDetails(sv, &vd);

    pthread_mutex_lock(&g_faudio_lock);
    g_voices[slot].voice             = sv;
    g_voices[slot].cb_bridge         = bridge;
    g_voices[slot].input_channels    = vd.InputChannels;
    g_voices[slot].input_sample_rate = vd.InputSampleRate;
    if (psends == NULL) {
        faudio_engine_slot_t *es = find_engine_locked(guest_engine);
        g_voices[slot].default_send_dst = es ? es->master_voice : NULL;
    } else if (psends->SendCount == 1u && psends->pSends) {
        g_voices[slot].default_send_dst = psends->pSends[0].pOutputVoice;
    } else {
        g_voices[slot].default_send_dst = NULL;
    }
    pthread_mutex_unlock(&g_faudio_lock);

    if (effect_chain_va) {
        (void)dw8_faudio_voice_set_effect_chain(guest_voice_obj, effect_chain_va);
    }

    __atomic_fetch_add(&g_stat_source_voices, 1u, __ATOMIC_RELAXED);
    return DW8_S_OK;
}

uint32_t dw8_faudio_engine_start(uint32_t guest_obj) {
    FAudio *eng = lookup_engine(guest_obj, 1);
    if (!eng) return DW8_E_FAIL;
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (faudio_det_active()) {
        pthread_mutex_lock(&g_faudio_lock);
        faudio_engine_slot_t *s = find_engine_locked(guest_obj);
        if (s) s->det_guest_running = 1;
        pthread_mutex_unlock(&g_faudio_lock);
        FAudio_StopEngine(eng);
        return DW8_S_OK;
    }
#endif
    return FAudio_StartEngine(eng);
}

void dw8_faudio_engine_stop(uint32_t guest_obj) {
    FAudio *eng = lookup_engine(guest_obj, 0);
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (faudio_det_active()) {
        pthread_mutex_lock(&g_faudio_lock);
        faudio_engine_slot_t *s = find_engine_locked(guest_obj);
        if (s) s->det_guest_running = 0;
        pthread_mutex_unlock(&g_faudio_lock);
    }
#endif
    if (eng) FAudio_StopEngine(eng);
}

uint32_t dw8_faudio_engine_commit_changes(uint32_t guest_obj, uint32_t op_set) {
    FAudio *eng = lookup_engine(guest_obj, 0);
    return eng ? FAudio_CommitOperationSet(eng, op_set) : DW8_S_OK;
}

void dw8_faudio_engine_get_perf_data(uint32_t guest_obj, uint32_t guest_perf_va) {
    if (!guest_perf_va) return;
    FAudio *eng = lookup_engine(guest_obj, 0);
    if (!eng) {
        memset(DW8_PTR(guest_perf_va), 0, 64);
        return;
    }
    FAudioPerformanceData pd;
    memset(&pd, 0, sizeof(pd));
    FAudio_GetPerformanceData(eng, &pd);
    /* XAUDIO2_PERFORMANCE_DATA (64 bytes) matches FAudioPerformanceData field-for-field */
    memcpy(DW8_PTR(guest_perf_va), &pd, 64);
}

/* ---- Voice (IXAudio2Voice) ---- */

void dw8_faudio_voice_get_details(uint32_t guest_voice, uint32_t det_va) {
    if (!det_va) return;
    FAudioVoice *v = lookup_voice(guest_voice, NULL);
    if (!v) {
        wr32(det_va + 0u, 0u);
        wr32(det_va + 4u, 2u);
        wr32(det_va + 8u, 48000u);
        return;
    }
    FAudioVoiceDetails vd;
    memset(&vd, 0, sizeof(vd));
    FAudioVoice_GetVoiceDetails(v, &vd);
    /* XAudio2 2.7 XAUDIO2_VOICE_DETAILS is 12 bytes (no ActiveFlags field) */
    wr32(det_va + 0u, vd.CreationFlags);
    wr32(det_va + 4u, vd.InputChannels);
    wr32(det_va + 8u, vd.InputSampleRate);
}

uint32_t dw8_faudio_voice_set_output_voices(uint32_t guest_voice, uint32_t sends_va) {
    dw8_voice_kind_t kind = DW8_VOICE_NONE;
    FAudioVoice *v = lookup_voice(guest_voice, &kind);
    if (!v || kind == DW8_VOICE_MASTER) return DW8_S_OK;

    FAudioSendDescriptor descs[DW8_MAX_SEND_DESCS];
    FAudioVoiceSends sends;
    const FAudioVoiceSends *psends = translate_voice_sends(sends_va, &sends, descs, DW8_MAX_SEND_DESCS);
    uint32_t hr = FAudioVoice_SetOutputVoices(v, psends);
    if (hr == FAUDIO_OK) {
        pthread_mutex_lock(&g_faudio_lock);
        int idx = find_voice_idx_locked(guest_voice);
        if (idx >= 0) {
            if (psends == NULL) {
                FAudioVoice *mv = NULL;
                for (int i = 0; i < DW8_MAX_FAUDIO_ENGINES; ++i) {
                    if (g_engines[i].used && g_engines[i].engine == g_voices[idx].engine) {
                        mv = g_engines[i].master_voice;
                        break;
                    }
                }
                g_voices[idx].default_send_dst = mv;
            } else if (psends->SendCount == 1u && psends->pSends) {
                g_voices[idx].default_send_dst = psends->pSends[0].pOutputVoice;
            } else {
                g_voices[idx].default_send_dst = NULL;
            }
        }
        pthread_mutex_unlock(&g_faudio_lock);
    }
    return hr;
}

uint32_t dw8_faudio_voice_set_effect_chain(uint32_t guest_voice, uint32_t chain_va) {
    FAudioVoice *v = NULL;
    uint32_t ch = 0u, rate = 0u;
    pthread_mutex_lock(&g_faudio_lock);
    int idx = find_voice_idx_locked(guest_voice);
    if (idx >= 0) {
        v    = g_voices[idx].voice;
        ch   = g_voices[idx].input_channels;
        rate = g_voices[idx].input_sample_rate;
    }
    pthread_mutex_unlock(&g_faudio_lock);
    if (!v) return DW8_S_OK;

    if (ch == 0u || rate == 0u) {
        FAudioVoiceDetails vd;
        memset(&vd, 0, sizeof(vd));
        FAudioVoice_GetVoiceDetails(v, &vd);
        ch   = vd.InputChannels;
        rate = vd.InputSampleRate;
    }

    FAudioEffectChain chain;
    FAudioEffectDescriptor descs[DW8_MAX_VOICE_EFFECTS];
    FAPO *fapos[DW8_MAX_VOICE_EFFECTS];
    uint8_t kinds[DW8_MAX_VOICE_EFFECTS];
    memset(fapos, 0, sizeof(fapos));
    memset(kinds, 0, sizeof(kinds));
    uint32_t eff_count = 0u;

    const FAudioEffectChain *pchain = build_effect_chain(
        chain_va, ch, rate, &chain, descs, fapos, kinds, &eff_count);

    uint32_t hr = FAudioVoice_SetEffectChain(v, pchain);
    release_translated_fapos(fapos, eff_count);

    if (hr == FAUDIO_OK) {
        pthread_mutex_lock(&g_faudio_lock);
        int cur = find_voice_idx_locked(guest_voice);
        if (cur >= 0 && g_voices[cur].voice == v) {
            g_voices[cur].effect_count = eff_count;
            memcpy(g_voices[cur].effect_kinds, kinds, sizeof(kinds));
        }
        pthread_mutex_unlock(&g_faudio_lock);
    } else {
        hr = DW8_S_OK;
    }
    return hr;
}

uint32_t dw8_faudio_voice_enable_effect(uint32_t guest_voice, uint32_t index, uint32_t op_set) {
    FAudioVoice *v = NULL;
    uint32_t count = 0u;
    pthread_mutex_lock(&g_faudio_lock);
    int idx = find_voice_idx_locked(guest_voice);
    if (idx >= 0) {
        v     = g_voices[idx].voice;
        count = g_voices[idx].effect_count;
    }
    pthread_mutex_unlock(&g_faudio_lock);
    if (!v || index >= count) return DW8_S_OK;
    return FAudioVoice_EnableEffect(v, index, op_set);
}

uint32_t dw8_faudio_voice_disable_effect(uint32_t guest_voice, uint32_t index, uint32_t op_set) {
    FAudioVoice *v = NULL;
    uint32_t count = 0u;
    pthread_mutex_lock(&g_faudio_lock);
    int idx = find_voice_idx_locked(guest_voice);
    if (idx >= 0) {
        v     = g_voices[idx].voice;
        count = g_voices[idx].effect_count;
    }
    pthread_mutex_unlock(&g_faudio_lock);
    if (!v || index >= count) return DW8_S_OK;
    return FAudioVoice_DisableEffect(v, index, op_set);
}

void dw8_faudio_voice_get_effect_state(uint32_t guest_voice, uint32_t index, uint32_t enabled_va) {
    if (!enabled_va) return;
    FAudioVoice *v = NULL;
    uint32_t count = 0u;
    pthread_mutex_lock(&g_faudio_lock);
    int idx = find_voice_idx_locked(guest_voice);
    if (idx >= 0) {
        v     = g_voices[idx].voice;
        count = g_voices[idx].effect_count;
    }
    pthread_mutex_unlock(&g_faudio_lock);
    int32_t enabled = 0;
    if (v && index < count) {
        FAudioVoice_GetEffectState(v, index, &enabled);
    }
    wr32(enabled_va, enabled ? 1u : 0u);
}

uint32_t dw8_faudio_voice_set_effect_params(uint32_t guest_voice, uint32_t index,
                                            uint32_t params_va, uint32_t cb, uint32_t op_set) {
    if (!params_va || cb == 0u) return DW8_S_OK;
    FAudioVoice *v = NULL;
    uint32_t count = 0u;
    uint8_t kind = DW8_XAPO_NONE;
    pthread_mutex_lock(&g_faudio_lock);
    int idx = find_voice_idx_locked(guest_voice);
    if (idx >= 0 && index < g_voices[idx].effect_count) {
        v     = g_voices[idx].voice;
        count = g_voices[idx].effect_count;
        kind  = g_voices[idx].effect_kinds[index];
    }
    pthread_mutex_unlock(&g_faudio_lock);
    if (!v || index >= count) return DW8_S_OK;

    if (kind == DW8_XAPO_REVERB) {
        if (cb >= (uint32_t)sizeof(FAudioFXReverbParameters)) {
            FAudioFXReverbParameters rp;
            memcpy(&rp, DW8_PTR(params_va), sizeof(rp));
            return FAudioVoice_SetEffectParameters(v, index, &rp, (uint32_t)sizeof(rp), op_set);
        }
        return DW8_S_OK;
    }
    /* VolumeMeter is a producer FAPO (m_fProducer=1); FAudio asserts if SetParameters is called */
    return DW8_S_OK;
}

uint32_t dw8_faudio_voice_get_effect_params(uint32_t guest_voice, uint32_t index,
                                            uint32_t params_va, uint32_t cb) {
    if (!params_va || cb == 0u) return DW8_S_OK;
    FAudioVoice *v = NULL;
    uint32_t count = 0u, real_ch = 0u;
    uint8_t kind = DW8_XAPO_NONE;
    pthread_mutex_lock(&g_faudio_lock);
    int idx = find_voice_idx_locked(guest_voice);
    if (idx >= 0 && index < g_voices[idx].effect_count) {
        v       = g_voices[idx].voice;
        count   = g_voices[idx].effect_count;
        kind    = g_voices[idx].effect_kinds[index];
        real_ch = g_voices[idx].input_channels;
    }
    pthread_mutex_unlock(&g_faudio_lock);

    if (v && index < count) {
        if (kind == DW8_XAPO_VOLUMEMETER && cb == 12u) {
            uint32_t p_peak = rd32(params_va + 0u);
            uint32_t p_rms  = rd32(params_va + 4u);
            uint32_t ch     = rd32(params_va + 8u);
            if (real_ch > 0u && real_ch <= FAUDIO_MAX_AUDIO_CHANNELS && ch > 0u && ch <= 16u) {
                float peak_buf[FAUDIO_MAX_AUDIO_CHANNELS];
                float rms_buf[FAUDIO_MAX_AUDIO_CHANNELS];
                memset(peak_buf, 0, sizeof(peak_buf));
                memset(rms_buf, 0, sizeof(rms_buf));
                FAudioFXVolumeMeterLevels lvl;
                lvl.pPeakLevels  = peak_buf;
                lvl.pRMSLevels   = rms_buf;
                lvl.ChannelCount = real_ch;
                uint32_t hr = FAudioVoice_GetEffectParameters(v, index, &lvl, (uint32_t)sizeof(lvl));
                uint32_t copy_ch = (ch < real_ch) ? ch : real_ch;
                if (hr == FAUDIO_OK) {
                    if (p_peak >= 0x10000u) {
                        memcpy(DW8_PTR(p_peak), peak_buf, (size_t)copy_ch * sizeof(float));
                        if (ch > copy_ch) memset((float *)DW8_PTR(p_peak) + copy_ch, 0, (size_t)(ch - copy_ch) * sizeof(float));
                    }
                    if (p_rms >= 0x10000u) {
                        memcpy(DW8_PTR(p_rms), rms_buf, (size_t)copy_ch * sizeof(float));
                        if (ch > copy_ch) memset((float *)DW8_PTR(p_rms) + copy_ch, 0, (size_t)(ch - copy_ch) * sizeof(float));
                    }
                    return DW8_S_OK;
                }
            }
        } else if (kind == DW8_XAPO_REVERB && cb >= (uint32_t)sizeof(FAudioFXReverbParameters)) {
            FAudioFXReverbParameters rp;
            memset(&rp, 0, sizeof(rp));
            if (FAudioVoice_GetEffectParameters(v, index, &rp, (uint32_t)sizeof(rp)) == FAUDIO_OK) {
                memcpy(DW8_PTR(params_va), &rp, sizeof(rp));
                return DW8_S_OK;
            }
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
    } else if (params_va >= 0x10000u && cb > 0u && cb <= 4096u) {
        memset(DW8_PTR(params_va), 0, cb);
    }
    return DW8_S_OK;
}

uint32_t dw8_faudio_voice_set_filter_params(uint32_t guest_voice, uint32_t params_va, uint32_t op_set) {
    FAudioVoice *v = lookup_voice(guest_voice, NULL);
    if (!v || !params_va) return DW8_S_OK;
    FAudioFilterParameters fp;
    fp.Type      = (FAudioFilterType)rd32(params_va + 0u);
    fp.Frequency = (float)rdf32(params_va + 4u);
    fp.OneOverQ  = (float)rdf32(params_va + 8u);
    if (fp.Frequency < 0.0f) fp.Frequency = 0.0f;
    if (fp.Frequency > FAUDIO_MAX_FILTER_FREQUENCY) fp.Frequency = FAUDIO_MAX_FILTER_FREQUENCY;
    if (fp.OneOverQ <= 0.0f) fp.OneOverQ = 0.0001f;
    if (fp.OneOverQ > FAUDIO_MAX_FILTER_ONEOVERQ) fp.OneOverQ = FAUDIO_MAX_FILTER_ONEOVERQ;
    return FAudioVoice_SetFilterParameters(v, &fp, op_set);
}

void dw8_faudio_voice_get_filter_params(uint32_t guest_voice, uint32_t params_va) {
    if (!params_va) return;
    FAudioVoice *v = lookup_voice(guest_voice, NULL);
    if (!v) {
        wr32(params_va + 0u, FAUDIO_DEFAULT_FILTER_TYPE);
        wrf32(params_va + 4u, FAUDIO_DEFAULT_FILTER_FREQUENCY);
        wrf32(params_va + 8u, FAUDIO_DEFAULT_FILTER_ONEOVERQ);
        return;
    }
    FAudioFilterParameters fp;
    memset(&fp, 0, sizeof(fp));
    FAudioVoice_GetFilterParameters(v, &fp);
    wr32(params_va + 0u, (uint32_t)fp.Type);
    wrf32(params_va + 4u, fp.Frequency);
    wrf32(params_va + 8u, fp.OneOverQ);
}

uint32_t dw8_faudio_voice_set_output_filter_params(uint32_t guest_voice, uint32_t dst_voice,
                                                   uint32_t params_va, uint32_t op_set) {
    FAudioVoice *v = lookup_voice(guest_voice, NULL);
    if (!v || !params_va) return DW8_S_OK;
    FAudioVoice *dst = dst_voice ? lookup_voice(dst_voice, NULL) : NULL;
    FAudioFilterParameters fp;
    fp.Type      = (FAudioFilterType)rd32(params_va + 0u);
    fp.Frequency = (float)rdf32(params_va + 4u);
    fp.OneOverQ  = (float)rdf32(params_va + 8u);
    return FAudioVoice_SetOutputFilterParameters(v, dst, &fp, op_set);
}

void dw8_faudio_voice_get_output_filter_params(uint32_t guest_voice, uint32_t dst_voice,
                                               uint32_t params_va) {
    if (!params_va) return;
    FAudioVoice *v = lookup_voice(guest_voice, NULL);
    if (!v) return;
    FAudioVoice *dst = dst_voice ? lookup_voice(dst_voice, NULL) : NULL;
    FAudioFilterParameters fp;
    memset(&fp, 0, sizeof(fp));
    FAudioVoice_GetOutputFilterParameters(v, dst, &fp);
    wr32(params_va + 0u, (uint32_t)fp.Type);
    wrf32(params_va + 4u, fp.Frequency);
    wrf32(params_va + 8u, fp.OneOverQ);
}

uint32_t dw8_faudio_voice_set_volume(uint32_t guest_voice, float volume, uint32_t op_set) {
    FAudioVoice *v = lookup_voice(guest_voice, NULL);
    if (!v) return DW8_S_OK;
    return FAudioVoice_SetVolume(v, volume, op_set);
}

void dw8_faudio_voice_get_volume(uint32_t guest_voice, float *out_volume) {
    float vol = 1.0f;
    FAudioVoice *v = lookup_voice(guest_voice, NULL);
    if (v) FAudioVoice_GetVolume(v, &vol);
    if (out_volume) *out_volume = vol;
}

uint32_t dw8_faudio_voice_set_channel_volumes(uint32_t guest_voice, uint32_t channels,
                                              uint32_t vols_va, uint32_t op_set) {
    dw8_voice_kind_t kind = DW8_VOICE_NONE;
    FAudioVoice *v = lookup_voice(guest_voice, &kind);
    if (!v || kind == DW8_VOICE_MASTER || !vols_va ||
        channels == 0u || channels > FAUDIO_MAX_AUDIO_CHANNELS) {
        return DW8_S_OK;
    }

    /* Upstream FAudio skips the Channels != voice->outputChannels guard when
     * audio->version <= 7 (XAudio2 2.7), causing a heap buffer overflow in
     * FAudioVoice_SetChannelVolumes whenever DW8 passes an XAPO-expanded
     * channel count (e.g. 6ch into a 2ch submix voice whose XAPO chain was
     * stripped). Always clamp/pad to the real FAudio voice channel count. */
    FAudioVoiceDetails vd;
    memset(&vd, 0, sizeof(vd));
    FAudioVoice_GetVoiceDetails(v, &vd);
    uint32_t real_ch = vd.InputChannels;
    if (real_ch == 0u || real_ch > FAUDIO_MAX_AUDIO_CHANNELS) return DW8_S_OK;

    float vols[FAUDIO_MAX_AUDIO_CHANNELS];
    uint32_t copy_ch = (channels < real_ch) ? channels : real_ch;
    memcpy(vols, DW8_PTR(vols_va), copy_ch * sizeof(float));
    for (uint32_t i = copy_ch; i < real_ch; ++i) {
        vols[i] = 1.0f;
    }
    return FAudioVoice_SetChannelVolumes(v, real_ch, vols, op_set);
}

void dw8_faudio_voice_get_channel_volumes(uint32_t guest_voice, uint32_t channels, uint32_t vols_va) {
    if (!vols_va || channels == 0u || channels > FAUDIO_MAX_AUDIO_CHANNELS) return;
    dw8_voice_kind_t kind = DW8_VOICE_NONE;
    FAudioVoice *v = lookup_voice(guest_voice, &kind);
    float out_vols[FAUDIO_MAX_AUDIO_CHANNELS];
    for (uint32_t i = 0; i < channels; ++i) out_vols[i] = 1.0f;
    if (v && kind != DW8_VOICE_MASTER) {
        FAudioVoiceDetails vd;
        memset(&vd, 0, sizeof(vd));
        FAudioVoice_GetVoiceDetails(v, &vd);
        uint32_t real_ch = vd.InputChannels;
        if (real_ch > 0u && real_ch <= FAUDIO_MAX_AUDIO_CHANNELS) {
            float real_vols[FAUDIO_MAX_AUDIO_CHANNELS];
            FAudioVoice_GetChannelVolumes(v, real_ch, real_vols);
            uint32_t copy_ch = (channels < real_ch) ? channels : real_ch;
            memcpy(out_vols, real_vols, copy_ch * sizeof(float));
        }
    }
    memcpy(DW8_PTR(vols_va), out_vols, channels * sizeof(float));
}

static FAudioVoice *lookup_default_send_dst(uint32_t guest_voice) {
    FAudioVoice *res = NULL;
    pthread_mutex_lock(&g_faudio_lock);
    int idx = find_voice_idx_locked(guest_voice);
    if (idx >= 0) res = g_voices[idx].default_send_dst;
    pthread_mutex_unlock(&g_faudio_lock);
    return res;
}

uint32_t dw8_faudio_voice_set_output_matrix(uint32_t guest_voice, uint32_t dst_voice,
                                            uint32_t src_ch, uint32_t dst_ch,
                                            uint32_t matrix_va, uint32_t op_set) {
    dw8_voice_kind_t kind = DW8_VOICE_NONE;
    FAudioVoice *v = lookup_voice(guest_voice, &kind);
    if (!v || kind == DW8_VOICE_MASTER || !matrix_va || src_ch == 0u || dst_ch == 0u) return DW8_S_OK;
    if (src_ch > FAUDIO_MAX_AUDIO_CHANNELS || dst_ch > FAUDIO_MAX_AUDIO_CHANNELS) return DW8_E_INVALIDARG;
    FAudioVoice *dst = dst_voice ? lookup_voice(dst_voice, NULL) : NULL;
    if (dst_voice != 0u && !dst) return DW8_S_OK;
    FAudioVoice *eff_dst = dst ? dst : lookup_default_send_dst(guest_voice);
    if (!eff_dst) return DW8_S_OK;

    /* Query real FAudio voice channel dimensions upfront so both immediate and
     * queued OperationSet calls always match real_src x real_dst safely. */
    FAudioVoiceDetails vd_src, vd_dst;
    memset(&vd_src, 0, sizeof(vd_src));
    FAudioVoice_GetVoiceDetails(v, &vd_src);
    uint32_t real_src = vd_src.InputChannels;
    uint32_t real_dst = dst_ch;
    if (eff_dst) {
        memset(&vd_dst, 0, sizeof(vd_dst));
        FAudioVoice_GetVoiceDetails(eff_dst, &vd_dst);
        if (vd_dst.InputChannels > 0u) real_dst = vd_dst.InputChannels;
    }

    size_t count = (size_t)src_ch * (size_t)dst_ch;
    float stack_mat[64];
    float *mat = (count <= 64u) ? stack_mat : (float *)malloc(count * sizeof(float));
    if (!mat) return DW8_E_FAIL;
    memcpy(mat, DW8_PTR(matrix_va), count * sizeof(float));

    uint32_t hr = DW8_S_OK;
    if (real_src > 0u && real_dst > 0u &&
        (src_ch != real_src || dst_ch != real_dst)) {
        if (real_src <= FAUDIO_MAX_AUDIO_CHANNELS && real_dst <= FAUDIO_MAX_AUDIO_CHANNELS) {
            size_t rcount = (size_t)real_src * (size_t)real_dst;
            float rstack[64];
            float *remapped = (rcount <= 64u) ? rstack : (float *)malloc(rcount * sizeof(float));
            if (remapped) {
                memset(remapped, 0, rcount * sizeof(float));
                for (uint32_t d = 0; d < real_dst; ++d) {
                    for (uint32_t s = 0; s < real_src; ++s) {
                        if (d < dst_ch && s < src_ch) {
                            remapped[d * real_src + s] = mat[d * src_ch + s];
                        } else if (d == s) {
                            remapped[d * real_src + s] = 1.0f;
                        }
                    }
                }
                (void)FAudioVoice_SetOutputMatrix(v, dst, real_src, real_dst, remapped, op_set);
                if (remapped != rstack) free(remapped);
            }
        }
    } else {
        hr = FAudioVoice_SetOutputMatrix(v, dst, src_ch, dst_ch, mat, op_set);
        if (hr != FAUDIO_OK) hr = DW8_S_OK;
    }

    if (mat != stack_mat) free(mat);
    return hr;
}

void dw8_faudio_voice_get_output_matrix(uint32_t guest_voice, uint32_t dst_voice,
                                        uint32_t src_ch, uint32_t dst_ch,
                                        uint32_t matrix_va) {
    if (!matrix_va || src_ch == 0u || dst_ch == 0u) return;
    if (src_ch > FAUDIO_MAX_AUDIO_CHANNELS || dst_ch > FAUDIO_MAX_AUDIO_CHANNELS) return;
    dw8_voice_kind_t kind = DW8_VOICE_NONE;
    FAudioVoice *v = lookup_voice(guest_voice, &kind);
    size_t count = (size_t)src_ch * (size_t)dst_ch;
    float stack_mat[64];
    float *mat = (count <= 64u) ? stack_mat : (float *)malloc(count * sizeof(float));
    if (!mat) return;
    memset(mat, 0, count * sizeof(float));

    if (v && kind != DW8_VOICE_MASTER) {
        FAudioVoice *dst = dst_voice ? lookup_voice(dst_voice, NULL) : NULL;
        FAudioVoice *eff_dst = dst ? dst : lookup_default_send_dst(guest_voice);
        if (eff_dst) {
            FAudioVoiceDetails vd_src, vd_dst;
            memset(&vd_src, 0, sizeof(vd_src));
            memset(&vd_dst, 0, sizeof(vd_dst));
            FAudioVoice_GetVoiceDetails(v, &vd_src);
            FAudioVoice_GetVoiceDetails(eff_dst, &vd_dst);
            uint32_t real_src = vd_src.InputChannels;
            uint32_t real_dst = vd_dst.InputChannels;
            if (real_src > 0u && real_dst > 0u &&
                real_src <= FAUDIO_MAX_AUDIO_CHANNELS && real_dst <= FAUDIO_MAX_AUDIO_CHANNELS) {
                size_t rcount = (size_t)real_src * (size_t)real_dst;
                float rstack[64];
                float *rmat = (rcount <= 64u) ? rstack : (float *)malloc(rcount * sizeof(float));
                if (rmat) {
                    memset(rmat, 0, rcount * sizeof(float));
                    FAudioVoice_GetOutputMatrix(v, eff_dst, real_src, real_dst, rmat);
                    uint32_t cd = (dst_ch < real_dst) ? dst_ch : real_dst;
                    uint32_t cs = (src_ch < real_src) ? src_ch : real_src;
                    for (uint32_t d = 0; d < cd; ++d) {
                        for (uint32_t s = 0; s < cs; ++s) {
                            mat[d * src_ch + s] = rmat[d * real_src + s];
                        }
                    }
                    if (rmat != rstack) free(rmat);
                }
            }
        }
    }
    memcpy(DW8_PTR(matrix_va), mat, count * sizeof(float));
    if (mat != stack_mat) free(mat);
}

void dw8_faudio_voice_destroy(uint32_t guest_voice) {
    FAudioVoice *v = NULL;
    faudio_cb_bridge_t *bridge = NULL;
    uint32_t gen = 0u;
    int idx = -1;

    pthread_mutex_lock(&g_faudio_lock);
    idx = find_voice_idx_locked(guest_voice);
    if (idx < 0 || g_voices[idx].destroying) {
        pthread_mutex_unlock(&g_faudio_lock);
        return;
    }
    g_voices[idx].destroying = 1;
    v      = g_voices[idx].voice;
    bridge = g_voices[idx].cb_bridge;
    gen    = g_voices[idx].generation;
    pthread_mutex_unlock(&g_faudio_lock);

    /* Stop FAudio mixer-thread callbacks first before invalidating slot & draining worker */
    if (v) {
        FAudioVoice_DestroyVoice(v);
    }

    pthread_mutex_lock(&g_faudio_lock);
    clear_guest_voice_tag(g_voices[idx].guest_obj);
    g_voices[idx].used             = 0;
    g_voices[idx].destroying       = 0;
    g_voices[idx].generation++;
    g_voices[idx].voice            = NULL;
    g_voices[idx].default_send_dst = NULL;
    g_voices[idx].engine           = NULL;
    g_voices[idx].cb_bridge        = NULL;
    g_voices[idx].input_channels    = 0u;
    g_voices[idx].input_sample_rate = 0u;
    g_voices[idx].effect_count      = 0u;
    memset(g_voices[idx].effect_kinds, 0, sizeof(g_voices[idx].effect_kinds));
    if (v) {
        for (int i = 0; i < DW8_MAX_FAUDIO_ENGINES; ++i) {
            if (g_engines[i].used && g_engines[i].master_voice == v) {
                g_engines[i].master_voice = NULL;
            }
        }
        for (int i = 0; i < DW8_MAX_FAUDIO_VOICES; ++i) {
            if (g_voices[i].used && g_voices[i].default_send_dst == v) {
                g_voices[i].default_send_dst = NULL;
            }
        }
    }
    pthread_mutex_unlock(&g_faudio_lock);

    /* Purge queued events and wait for any in-flight worker callback on this slot/gen */
    pthread_mutex_lock(&g_cb_lock);
    cb_queue_purge_voice_locked((uint32_t)idx, gen);
    while (g_cb_thread_started &&
           !pthread_equal(pthread_self(), g_cb_thread) &&
           g_inflight_voice_slot == idx &&
           g_inflight_voice_gen == gen) {
        pthread_cond_wait(&g_cb_done_cond, &g_cb_lock);
    }
    pthread_mutex_unlock(&g_cb_lock);

    free(bridge);
}

/* ---- SourceVoice (IXAudio2SourceVoice) ---- */

uint32_t dw8_faudio_source_start(uint32_t guest_voice, uint32_t flags, uint32_t op_set) {
    dw8_voice_kind_t kind = DW8_VOICE_NONE;
    FAudioVoice *v = lookup_voice(guest_voice, &kind);
    if (!v || kind != DW8_VOICE_SOURCE) return DW8_S_OK;
    return FAudioSourceVoice_Start(v, flags, op_set);
}

uint32_t dw8_faudio_source_stop(uint32_t guest_voice, uint32_t flags, uint32_t op_set) {
    dw8_voice_kind_t kind = DW8_VOICE_NONE;
    FAudioVoice *v = lookup_voice(guest_voice, &kind);
    if (!v || kind != DW8_VOICE_SOURCE) return DW8_S_OK;
    return FAudioSourceVoice_Stop(v, flags, op_set);
}

uint32_t dw8_faudio_source_submit_buffer(uint32_t guest_voice, uint32_t buf_va, uint32_t buf_wma_va) {
    dw8_voice_kind_t kind = DW8_VOICE_NONE;
    FAudioVoice *v = lookup_voice(guest_voice, &kind);
    if (!v || kind != DW8_VOICE_SOURCE || !buf_va) return DW8_E_INVALIDARG;

    /* 32-bit guest XAUDIO2_BUFFER (36 bytes) */
    FAudioBuffer fb;
    memset(&fb, 0, sizeof(fb));
    fb.Flags       = rd32(buf_va + 0u);
    fb.AudioBytes  = rd32(buf_va + 4u);
    uint32_t data_va = rd32(buf_va + 8u);
    fb.pAudioData  = data_va ? (const uint8_t *)DW8_PTR(data_va) : NULL;
    fb.PlayBegin   = rd32(buf_va + 12u);
    fb.PlayLength  = rd32(buf_va + 16u);
    fb.LoopBegin   = rd32(buf_va + 20u);
    fb.LoopLength  = rd32(buf_va + 24u);
    fb.LoopCount   = rd32(buf_va + 28u);
    uint32_t ctx_va = rd32(buf_va + 32u);
    fb.pContext    = (void *)(uintptr_t)ctx_va;

    FAudioBufferWMA wma;
    const FAudioBufferWMA *pwma = NULL;
    if (buf_wma_va) {
        uint32_t pkt_va = rd32(buf_wma_va + 0u);
        wma.pDecodedPacketCumulativeBytes = pkt_va ? (const uint32_t *)DW8_PTR(pkt_va) : NULL;
        wma.PacketCount = rd32(buf_wma_va + 4u);
        pwma = &wma;
    }

    uint32_t hr = FAudioSourceVoice_SubmitSourceBuffer(v, &fb, pwma);
    if (hr == FAUDIO_OK) {
        __atomic_fetch_add(&g_stat_buffers_submitted, 1u, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_stat_bytes_submitted, (uint64_t)fb.AudioBytes, __ATOMIC_RELAXED);
    }
    return hr;
}

uint32_t dw8_faudio_source_flush_buffers(uint32_t guest_voice) {
    dw8_voice_kind_t kind = DW8_VOICE_NONE;
    FAudioVoice *v = lookup_voice(guest_voice, &kind);
    if (!v || kind != DW8_VOICE_SOURCE) return DW8_S_OK;
    return FAudioSourceVoice_FlushSourceBuffers(v);
}

uint32_t dw8_faudio_source_discontinuity(uint32_t guest_voice) {
    dw8_voice_kind_t kind = DW8_VOICE_NONE;
    FAudioVoice *v = lookup_voice(guest_voice, &kind);
    if (!v || kind != DW8_VOICE_SOURCE) return DW8_S_OK;
    return FAudioSourceVoice_Discontinuity(v);
}

uint32_t dw8_faudio_source_exit_loop(uint32_t guest_voice, uint32_t op_set) {
    dw8_voice_kind_t kind = DW8_VOICE_NONE;
    FAudioVoice *v = lookup_voice(guest_voice, &kind);
    if (!v || kind != DW8_VOICE_SOURCE) return DW8_S_OK;
    return FAudioSourceVoice_ExitLoop(v, op_set);
}

void dw8_faudio_source_get_state(uint32_t guest_voice, uint32_t state_va) {
    if (!state_va) return;
    dw8_voice_kind_t kind = DW8_VOICE_NONE;
    FAudioVoice *v = lookup_voice(guest_voice, &kind);
    if (!v || kind != DW8_VOICE_SOURCE) {
        memset(DW8_PTR(state_va), 0, 16);
        return;
    }
    FAudioVoiceState st;
    memset(&st, 0, sizeof(st));
    FAudioSourceVoice_GetState(v, &st, 0u);
    /* 32-bit guest XAUDIO2_VOICE_STATE (16 bytes): pCurrentBufferContext(4), BuffersQueued(4), SamplesPlayed(8) */
    wr32(state_va + 0u, (uint32_t)(uintptr_t)st.pCurrentBufferContext);
    wr32(state_va + 4u, st.BuffersQueued);
    wr64(state_va + 8u, st.SamplesPlayed);
}

uint32_t dw8_faudio_source_set_freq_ratio(uint32_t guest_voice, float ratio, uint32_t op_set) {
    dw8_voice_kind_t kind = DW8_VOICE_NONE;
    FAudioVoice *v = lookup_voice(guest_voice, &kind);
    if (!v || kind != DW8_VOICE_SOURCE) return DW8_S_OK;
    return FAudioSourceVoice_SetFrequencyRatio(v, ratio, op_set);
}

void dw8_faudio_source_get_freq_ratio(uint32_t guest_voice, float *out_ratio) {
    float r = 1.0f;
    dw8_voice_kind_t kind = DW8_VOICE_NONE;
    FAudioVoice *v = lookup_voice(guest_voice, &kind);
    if (v && kind == DW8_VOICE_SOURCE) {
        FAudioSourceVoice_GetFrequencyRatio(v, &r);
    }
    if (out_ratio) *out_ratio = r;
}

uint32_t dw8_faudio_source_set_sample_rate(uint32_t guest_voice, uint32_t new_rate) {
    dw8_voice_kind_t kind = DW8_VOICE_NONE;
    FAudioVoice *v = lookup_voice(guest_voice, &kind);
    if (!v || kind != DW8_VOICE_SOURCE) return DW8_S_OK;
    return FAudioSourceVoice_SetSourceSampleRate(v, new_rate);
}

void dw8_faudio_register_pause_cb(void (*cb)(int paused)) {
    pthread_mutex_lock(&g_faudio_lock);
    g_faudio_pause_cb = cb;
    pthread_mutex_unlock(&g_faudio_lock);
}

static void faudio_set_engine_duck_targets(int ducked) {
    pthread_mutex_lock(&g_faudio_lock);
    for (int i = 0; i < DW8_MAX_FAUDIO_ENGINES; ++i) {
        if (g_engines[i].used && g_engines[i].initialized) {
            faudio_master_dsp_t *dsp = &g_engines[i].master_dsp;
            if (__atomic_load_n(&dsp->ready, __ATOMIC_ACQUIRE) && dsp->dsp_enabled) {
                uint32_t target = ducked ? 0u : (dsp->duck_len ? dsp->duck_len : 1u);
                __atomic_store_n(&dsp->duck_target, target, __ATOMIC_RELEASE);
            }
        }
    }
    pthread_mutex_unlock(&g_faudio_lock);
}

static void faudio_apply_pause_state(void) {
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (faudio_det_active()) {
        void (*pause_cb)(int) = NULL;
        int p = (atomic_load_explicit(&g_pause_reasons, memory_order_acquire) != 0u) ? 1 : 0;
        pthread_mutex_lock(&g_faudio_lock);
        if (p == g_engine_paused_applied) {
            pthread_mutex_unlock(&g_faudio_lock);
            return;
        }
        g_engine_paused_applied = p;
        pause_cb = g_faudio_pause_cb;
        pthread_mutex_unlock(&g_faudio_lock);
        faudio_det_pause_all_sdl_devices();
        if (pause_cb) pause_cb(p);
        return;
    }
#endif
    for (;;) {
        FAudio *engs[DW8_MAX_FAUDIO_ENGINES];
        faudio_engine_slot_t *slots[DW8_MAX_FAUDIO_ENGINES];
        uint32_t start_blocks[DW8_MAX_FAUDIO_ENGINES];
        int count = 0;
        void (*pause_cb)(int) = NULL;
        int p = (atomic_load_explicit(&g_pause_reasons, memory_order_acquire) != 0u) ? 1 : 0;

        pthread_mutex_lock(&g_faudio_lock);
        if (p == g_engine_paused_applied) {
            pthread_mutex_unlock(&g_faudio_lock);
            return;
        }
        g_engine_paused_applied = p;
        pause_cb = g_faudio_pause_cb;
        for (int i = 0; i < DW8_MAX_FAUDIO_ENGINES; ++i) {
            if (g_engines[i].used && g_engines[i].engine && g_engines[i].initialized) {
                engs[count]  = g_engines[i].engine;
                slots[count] = &g_engines[i];
                start_blocks[count] = __atomic_load_n(&g_engines[i].master_dsp.blocks_seen, __ATOMIC_RELAXED);
                count++;
            }
        }
        pthread_mutex_unlock(&g_faudio_lock);

        if (p) {
            /* Trigger 5 ms click-free cosine fade-out before halting mixer thread */
            int any_fading = 0;
            for (int i = 0; i < count; ++i) {
                faudio_master_dsp_t *dsp = &slots[i]->master_dsp;
                if (__atomic_load_n(&dsp->ready, __ATOMIC_ACQUIRE) && dsp->dsp_enabled) {
                    __atomic_store_n(&dsp->fade_target, 0u, __ATOMIC_RELEASE);
                    if (__atomic_load_n(&dsp->fade_pos, __ATOMIC_ACQUIRE) > 0u) {
                        any_fading = 1;
                    }
                }
            }
            if (any_fading) {
                struct timespec ts = { 0, 1000000L }; /* 1 ms */
                int stalled_ms = 0;
                for (int ms = 0; ms < 12; ++ms) {
                    int pending = 0;
                    int ticked = 0;
                    for (int i = 0; i < count; ++i) {
                        faudio_master_dsp_t *dsp = &slots[i]->master_dsp;
                        if (__atomic_load_n(&dsp->ready, __ATOMIC_ACQUIRE) && dsp->dsp_enabled) {
                            if (__atomic_load_n(&dsp->fade_pos, __ATOMIC_ACQUIRE) > 0u) {
                                pending = 1;
                            }
                            uint32_t cur_blk = __atomic_load_n(&dsp->blocks_seen, __ATOMIC_RELAXED);
                            if (cur_blk != start_blocks[i]) {
                                ticked = 1;
                                start_blocks[i] = cur_blk;
                            }
                        }
                    }
                    if (!pending) break;
                    if (ticked) stalled_ms = 0;
                    else if (++stalled_ms >= 6) break; /* audio device not ticking; avoid stalling lifecycle */
                    nanosleep(&ts, NULL);
                }
            }
            for (int i = 0; i < count; ++i) {
                FAudio_StopEngine(engs[i]);
            }
#ifdef DW8_ENABLE_SDL2
            int sdl_out_cnt = SDL_GetNumAudioDevices(0);
            pthread_mutex_lock(&g_faudio_lock);
            uint32_t upper = (sdl_out_cnt > 0) ? ((uint32_t)sdl_out_cnt + 64u) : 64u;
            if (upper < g_sdl_max_dev_id_seen + 32u) {
                upper = g_sdl_max_dev_id_seen + 32u;
            }
            pthread_mutex_unlock(&g_faudio_lock);
            for (SDL_AudioDeviceID dev_id = 2u; dev_id <= upper; ++dev_id) {
                if (SDL_GetAudioDeviceStatus(dev_id) == SDL_AUDIO_PLAYING) {
                    SDL_PauseAudioDevice(dev_id, 1);
                    pthread_mutex_lock(&g_faudio_lock);
                    (void)dw8_audio_dev_table_add(&g_sdl_paused_devs, (uint32_t)dev_id);
                    if ((uint32_t)dev_id > g_sdl_max_dev_id_seen) {
                        g_sdl_max_dev_id_seen = (uint32_t)dev_id;
                    }
                    pthread_mutex_unlock(&g_faudio_lock);
                    if ((uint32_t)dev_id + 32u > upper && upper < 4096u) {
                        upper = (uint32_t)dev_id + 32u;
                    }
                }
            }
#endif
        } else {
            /* Prime 5 ms click-free cosine fade-in from silence before resuming output */
            for (int i = 0; i < count; ++i) {
                faudio_master_dsp_t *dsp = &slots[i]->master_dsp;
                if (__atomic_load_n(&dsp->ready, __ATOMIC_ACQUIRE) && dsp->dsp_enabled) {
                    __atomic_store_n(&dsp->fade_pos, 0u, __ATOMIC_RELEASE);
                    __atomic_store_n(&dsp->fade_target, dsp->fade_len, __ATOMIC_RELEASE);
                }
            }
#ifdef DW8_ENABLE_SDL2
            dw8_audio_dev_table_t snap = { NULL, 0u, 0u };
            pthread_mutex_lock(&g_faudio_lock);
            if (g_sdl_paused_devs.count > 0u) {
                snap.ids = (uint32_t *)malloc(g_sdl_paused_devs.count * sizeof(uint32_t));
                if (snap.ids) {
                    memcpy(snap.ids, g_sdl_paused_devs.ids, g_sdl_paused_devs.count * sizeof(uint32_t));
                    snap.count = g_sdl_paused_devs.count;
                    snap.cap   = g_sdl_paused_devs.count;
                }
                dw8_audio_dev_table_clear(&g_sdl_paused_devs);
            }
            pthread_mutex_unlock(&g_faudio_lock);
            for (size_t i = 0u; i < snap.count; ++i) {
                SDL_AudioDeviceID dev_id = (SDL_AudioDeviceID)snap.ids[i];
                if (SDL_GetAudioDeviceStatus(dev_id) == SDL_AUDIO_PAUSED) {
                    SDL_PauseAudioDevice(dev_id, 0);
                }
            }
            dw8_audio_dev_table_free(&snap);
#endif
            for (int i = 0; i < count; ++i) {
                FAudio_StartEngine(engs[i]);
            }
        }

        if (pause_cb) {
            pause_cb(p);
        }

        /* Re-check if g_pause_reasons changed concurrently during transition */
        if (((atomic_load_explicit(&g_pause_reasons, memory_order_acquire) != 0u) ? 1 : 0) == p) {
            return;
        }
    }
}

void dw8_faudio_get_master_stats(dw8_faudio_master_stats_t *out_stats) {
    if (!out_stats) return;
    uint32_t pre_bits  = __atomic_load_n(&g_stat_master_peak_pre_bits,  __ATOMIC_RELAXED);
    uint32_t post_bits = __atomic_load_n(&g_stat_master_peak_post_bits, __ATOMIC_RELAXED);
    float pre_f = 0.0f, post_f = 0.0f;
    memcpy(&pre_f,  &pre_bits,  sizeof(pre_f));
    memcpy(&post_f, &post_bits, sizeof(post_f));
    out_stats->peak_pre_limiter      = pre_f;
    out_stats->peak_post_limiter     = post_f;
    out_stats->limiter_active_blocks = __atomic_load_n(&g_stat_master_lim_blocks, __ATOMIC_RELAXED);
    out_stats->clipped_samples       = __atomic_load_n(&g_stat_master_clipped,    __ATOMIC_RELAXED);
    out_stats->blocks_processed      = __atomic_load_n(&g_stat_master_blocks,     __ATOMIC_RELAXED);
    out_stats->mastering_enabled     = __atomic_load_n(&g_stat_master_enabled,    __ATOMIC_RELAXED);
}

void dw8_faudio_shutdown(void) {
    faudio_wav_finalize();

    pthread_mutex_lock(&g_cb_lock);
    int was_started = g_cb_thread_started;
    g_cb_shutdown = 1;
    pthread_cond_broadcast(&g_cb_cond);
    pthread_mutex_unlock(&g_cb_lock);

    if (was_started) {
        pthread_join(g_cb_thread, NULL);
    }

    pthread_mutex_lock(&g_cb_lock);
    g_cb_thread_started   = 0;
    g_cb_shutdown         = 0;
    g_cb_head             = 0u;
    g_cb_tail             = 0u;
    g_cb_count            = 0u;
    g_inflight_voice_slot = -1;
    g_inflight_voice_gen  = 0u;
    g_inflight_eng_cb_idx = -1;
    g_cb_stack_top        = 0u;
    g_cb_tib_va           = 0u;
    pthread_mutex_unlock(&g_cb_lock);

    /* Destroy residual cutscene movie streams BEFORE voices/mastering voice */
    for (int i = 0; i < DW8_MAX_MOVIE_STREAMS; ++i) {
        dw8_faudio_stream_t *st = NULL;
        pthread_mutex_lock(&g_faudio_lock);
        st = g_movie_streams[i];
        g_movie_streams[i] = NULL;
        pthread_mutex_unlock(&g_faudio_lock);
        if (st) {
            dw8_faudio_stream_close(st);
        }
    }

    /* Stop active engines first so SDL2 audio callback stops touching voices before destruction */
    FAudio *engines_to_stop[DW8_MAX_FAUDIO_ENGINES];
    int stop_count = 0;
    pthread_mutex_lock(&g_faudio_lock);
    for (int i = 0; i < DW8_MAX_FAUDIO_ENGINES; ++i) {
        if (g_engines[i].used && g_engines[i].engine) {
            engines_to_stop[stop_count++] = g_engines[i].engine;
        }
    }
    pthread_mutex_unlock(&g_faudio_lock);
    for (int i = 0; i < stop_count; ++i) {
        FAudio_StopEngine(engines_to_stop[i]);
    }

    /* Unregister active engine callbacks before tearing down engines */
    for (uint32_t i = 0; i < DW8_MAX_ENG_CBS; ++i) {
        FAudio *eng = NULL;
        FAudioEngineCallback *cb = NULL;
        pthread_mutex_lock(&g_faudio_lock);
        if (g_eng_cbs[i].active) {
            faudio_engine_slot_t *es = find_engine_locked(g_eng_cbs[i].guest_eng);
            if (es && es->engine) {
                eng = es->engine;
                cb = &g_eng_cbs[i].cb;
            }
            __atomic_store_n(&g_eng_cbs[i].active, 0, __ATOMIC_RELEASE);
            g_eng_cbs[i].destroying = 0;
        }
        pthread_mutex_unlock(&g_faudio_lock);
        if (eng && cb) {
            FAudio_UnregisterForCallbacks(eng, cb);
        }
    }

    /* Destroy residual voices: non-master voices first, master voices last */
    for (int pass = 0; pass < 2; ++pass) {
        for (int i = 0; i < DW8_MAX_FAUDIO_VOICES; ++i) {
            FAudioVoice *v = NULL;
            faudio_cb_bridge_t *bridge = NULL;
            pthread_mutex_lock(&g_faudio_lock);
            if (g_voices[i].used &&
                ((pass == 0 && g_voices[i].kind != DW8_VOICE_MASTER) ||
                 (pass == 1 && g_voices[i].kind == DW8_VOICE_MASTER))) {
                clear_guest_voice_tag(g_voices[i].guest_obj);
                v      = g_voices[i].voice;
                bridge = g_voices[i].cb_bridge;
                g_voices[i].used             = 0;
                g_voices[i].destroying       = 0;
                g_voices[i].generation++;
                g_voices[i].voice            = NULL;
                g_voices[i].default_send_dst = NULL;
                g_voices[i].engine           = NULL;
                g_voices[i].cb_bridge        = NULL;
            }
            pthread_mutex_unlock(&g_faudio_lock);
            if (v) {
                FAudioVoice_DestroyVoice(v);
            }
            free(bridge);
        }
    }

    /* Release remaining engines and reset all global state for safe relaunch */
    FAudio *engines_to_release[DW8_MAX_FAUDIO_ENGINES];
    int eng_count = 0;
    pthread_mutex_lock(&g_faudio_lock);
    for (int i = 0; i < DW8_MAX_FAUDIO_ENGINES; ++i) {
        if (g_engines[i].used && g_engines[i].engine) {
            engines_to_release[eng_count++] = g_engines[i].engine;
        }
    }
    memset(g_engines, 0, sizeof(g_engines));
    memset(g_voices, 0, sizeof(g_voices));
    memset(g_eng_cbs, 0, sizeof(g_eng_cbs));
    atomic_store_explicit(&g_pause_reasons, 0u, memory_order_release);
    atomic_store_explicit(&g_duck_requested, 0, memory_order_release);
    g_engine_paused_applied = 0;
    dw8_audio_dev_table_free(&g_sdl_paused_devs);
    g_sdl_max_dev_id_seen = 16u;
    pthread_mutex_unlock(&g_faudio_lock);

    for (int i = 0; i < eng_count; ++i) {
        for (int r = 0; r < 64 && FAudio_Release(engines_to_release[i]) > 0u; ++r) {
        }
    }
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    __atomic_store_n(&g_det_faudio_pumped_samples, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_det_faudio_pumped_quanta, 0ULL, __ATOMIC_RELEASE);
#endif
}

#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
static void faudio_det_drain_cb_queue_sync(void) {
    pthread_mutex_lock(&g_cb_lock);
    if (g_cb_count == 0u) {
        pthread_mutex_unlock(&g_cb_lock);
        return;
    }
    if (!g_cb_stack_top && g_dw8_mem_base) {
        uint32_t stack_bottom = 0u;
        g_cb_stack_top = dw8_stack_alloc(DW8_CB_STACK_SIZE, &stack_bottom);
        if (g_cb_stack_top) {
            g_cb_tib_va = dw8_tib_alloc(0xFA01u, g_cb_stack_top, stack_bottom);
        }
    }
    pthread_mutex_unlock(&g_cb_lock);

    void *saved_active_cpu = NULL;
#if defined(__GNUC__) || defined(__clang__)
    if ((uintptr_t)dw8_crash_get_active_cpu != 0u) {
        saved_active_cpu = dw8_crash_get_active_cpu();
    }
#endif

    for (uint32_t drained = 0u; drained < DW8_CB_QUEUE_CAP; ++drained) {
        pthread_mutex_lock(&g_cb_lock);
        if (g_cb_count == 0u || g_cb_shutdown) {
            pthread_mutex_unlock(&g_cb_lock);
            break;
        }
        cb_event_t ev = g_cb_queue[g_cb_head];
        g_cb_head = (g_cb_head + 1u) % DW8_CB_QUEUE_CAP;
        g_cb_count--;
        if (ev.slot_idx == DW8_CB_SLOT_ENGINE && ev.vtbl_slot == 1u && ev.generation < DW8_MAX_ENG_CBS) {
            g_eng_cbs[ev.generation].pass_end_pending = 0;
        }
        pthread_mutex_unlock(&g_cb_lock);

        int alive = 0;
        pthread_mutex_lock(&g_faudio_lock);
        if (ev.slot_idx == DW8_CB_SLOT_ENGINE) {
            if (ev.generation < DW8_MAX_ENG_CBS &&
                g_eng_cbs[ev.generation].active &&
                !g_eng_cbs[ev.generation].destroying &&
                g_eng_cbs[ev.generation].guest_cb_va == ev.guest_cb_va) {
                alive = 1;
            }
        } else if (ev.slot_idx < DW8_MAX_FAUDIO_VOICES &&
                   g_voices[ev.slot_idx].used &&
                   !g_voices[ev.slot_idx].destroying &&
                   g_voices[ev.slot_idx].generation == ev.generation) {
            alive = 1;
        }
        pthread_mutex_unlock(&g_faudio_lock);

        if (alive && ev.guest_cb_va && g_dw8_mem_base && g_cb_stack_top && g_cb_tib_va) {
            dw8_x28_ensure_base();
            uint32_t vtbl = rd32(ev.guest_cb_va);
            if (vtbl) {
                uint32_t fn_va = rd32(vtbl + ev.vtbl_slot * 4u);
                if (fn_va) {
                    CPU cb_cpu;
                    memset(&cb_cpu, 0, sizeof(cb_cpu));
                    cb_cpu.esp     = g_cb_stack_top;
                    cb_cpu.fs_base = g_cb_tib_va;
                    cb_cpu.ecx     = ev.guest_cb_va;
                    cb_cpu.eip     = fn_va;

                    if (ev.nargs >= 2u) push32(&cb_cpu, ev.arg2);
                    if (ev.nargs >= 1u) push32(&cb_cpu, ev.arg1);
                    push32(&cb_cpu, ev.guest_cb_va);
                    push32(&cb_cpu, 0x0EFFFFFEu);

#if defined(__GNUC__) || defined(__clang__)
                    if ((uintptr_t)dw8_crash_set_active_cpu != 0u) {
                        dw8_crash_set_active_cpu(&cb_cpu);
                    }
#endif
                    dw8_x28_dispatch(&cb_cpu, fn_va);
#if defined(__GNUC__) || defined(__clang__)
                    if ((uintptr_t)dw8_crash_set_active_cpu != 0u) {
                        dw8_crash_set_active_cpu(saved_active_cpu);
                    }
#endif
                    dw8_x28_ensure_base();
                    __atomic_fetch_add(&g_stat_callbacks_dispatched, 1u, __ATOMIC_RELAXED);
                }
            }
        }
    }
}

void dw8_faudio_det_pump_frame(uint32_t samples) {
    if (!faudio_det_active() || samples == 0u) return;

    if (atomic_load_explicit(&g_pause_reasons, memory_order_acquire) == 0u) {
        struct {
            FAudio  *eng;
            uint32_t q_frames;
            uint32_t out_ch;
            uint32_t quanta;
        } work[DW8_MAX_FAUDIO_ENGINES];
        int work_cnt = 0;

        pthread_mutex_lock(&g_faudio_lock);
        for (int i = 0; i < DW8_MAX_FAUDIO_ENGINES; ++i) {
            if (g_engines[i].used && g_engines[i].initialized &&
                g_engines[i].engine && g_engines[i].master_voice &&
                g_engines[i].det_guest_running) {
                uint32_t qf = g_engines[i].master_dsp.frames ? g_engines[i].master_dsp.frames : 800u;
                uint32_t ch = g_engines[i].master_dsp.channels ? g_engines[i].master_dsp.channels : 2u;
                g_engines[i].det_sample_accum += samples;
                uint32_t nq = g_engines[i].det_sample_accum / qf;
                g_engines[i].det_sample_accum %= qf;
                if (nq > 0u) {
                    work[work_cnt].eng      = g_engines[i].engine;
                    work[work_cnt].q_frames = qf;
                    work[work_cnt].out_ch   = ch;
                    work[work_cnt].quanta   = nq;
                    work_cnt++;
                }
            }
        }
        pthread_mutex_unlock(&g_faudio_lock);

        float stack_mix[800u * DW8_MASTER_MAX_CH];
        for (int i = 0; i < work_cnt; ++i) {
            size_t floats = (size_t)work[i].q_frames * (size_t)work[i].out_ch;
            float *mix_buf = (floats <= (sizeof(stack_mix) / sizeof(stack_mix[0])))
                                 ? stack_mix
                                 : (float *)calloc(floats, sizeof(float));
            if (!mix_buf) continue;
            for (uint32_t q = 0u; q < work[i].quanta; ++q) {
                memset(mix_buf, 0, floats * sizeof(float));
                FAudio_StartEngine(work[i].eng);
                FAudio_INTERNAL_UpdateEngine(work[i].eng, mix_buf);
                FAudio_StopEngine(work[i].eng);
                __atomic_fetch_add(&g_det_faudio_pumped_samples, (uint64_t)work[i].q_frames, __ATOMIC_RELAXED);
                __atomic_fetch_add(&g_det_faudio_pumped_quanta, 1ULL, __ATOMIC_RELAXED);
            }
            if (mix_buf != stack_mix) {
                free(mix_buf);
            }
        }
    }

    faudio_det_drain_cb_queue_sync();
}

void dw8_faudio_det_get_stats(uint64_t *out_samples, uint64_t *out_quanta, uint64_t *out_callbacks) {
    if (out_samples)   *out_samples   = __atomic_load_n(&g_det_faudio_pumped_samples, __ATOMIC_ACQUIRE);
    if (out_quanta)    *out_quanta    = __atomic_load_n(&g_det_faudio_pumped_quanta, __ATOMIC_ACQUIRE);
    if (out_callbacks) *out_callbacks = __atomic_load_n(&g_stat_callbacks_dispatched, __ATOMIC_ACQUIRE);
}
#endif

/* ---- Cutscene PCM Streamer (for DirectShow FFmpeg decoder) ---- */

static void stream_reclaim_locked(dw8_faudio_stream_t *st) {
    if (!st->voice || st->in_flight == 0u) return;
    FAudioVoiceState vst;
    memset(&vst, 0, sizeof(vst));
    FAudioSourceVoice_GetState(st->voice, &vst, FAUDIO_VOICE_NOSAMPLESPLAYED);
    uint32_t queued = vst.BuffersQueued;
    if (queued < st->in_flight) {
        uint32_t done = st->in_flight - queued;
        for (uint32_t i = 0; i < done; ++i) {
            uint32_t f = st->chunk_frames[st->head];
            st->queued_frames = (st->queued_frames >= f) ? (st->queued_frames - f) : 0u;
            st->chunk_frames[st->head] = 0u;
            st->head = (st->head + 1u) % DW8_STREAM_RING_CHUNKS;
        }
        st->in_flight -= done;
    }
}

dw8_faudio_stream_t *dw8_faudio_stream_open(uint32_t channels, uint32_t sample_rate) {
    if (channels == 0u || channels > FAUDIO_MAX_AUDIO_CHANNELS ||
        sample_rate < FAUDIO_MIN_SAMPLE_RATE || sample_rate > FAUDIO_MAX_SAMPLE_RATE) {
        return NULL;
    }

    FAudio *eng = NULL;
    FAudioVoice *mv = NULL;
    int slot = -1;
    pthread_mutex_lock(&g_faudio_lock);
    for (int i = 0; i < DW8_MAX_FAUDIO_ENGINES; ++i) {
        if (g_engines[i].used && g_engines[i].initialized &&
            g_engines[i].engine && g_engines[i].master_voice) {
            eng = g_engines[i].engine;
            mv  = g_engines[i].master_voice;
            break;
        }
    }
    if (eng && mv) {
        for (int i = 0; i < DW8_MAX_MOVIE_STREAMS; ++i) {
            if (!g_movie_streams[i]) {
                slot = i;
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_faudio_lock);

    if (!eng || !mv || slot < 0) {
        return NULL;
    }

    dw8_faudio_stream_t *st = (dw8_faudio_stream_t *)calloc(1, sizeof(*st));
    if (!st) return NULL;
    pthread_mutex_init(&st->lock, NULL);
    st->engine          = eng;
    st->channels        = channels;
    st->sample_rate     = sample_rate;
    st->bytes_per_frame = channels * 2u;
    st->stream_id       = -1;

    size_t chunk_bytes = (size_t)DW8_STREAM_CHUNK_MAX_FRAMES * (size_t)st->bytes_per_frame;
    st->ring_mem = (uint8_t *)calloc(DW8_STREAM_RING_CHUNKS, chunk_bytes);
    if (!st->ring_mem) {
        pthread_mutex_destroy(&st->lock);
        free(st);
        return NULL;
    }
    for (uint32_t i = 0; i < DW8_STREAM_RING_CHUNKS; ++i) {
        st->chunk_bufs[i] = st->ring_mem + (size_t)i * chunk_bytes;
    }

    FAudioWaveFormatEx wfx;
    memset(&wfx, 0, sizeof(wfx));
    wfx.wFormatTag      = FAUDIO_FORMAT_PCM;
    wfx.nChannels       = (uint16_t)channels;
    wfx.nSamplesPerSec  = sample_rate;
    wfx.wBitsPerSample  = 16u;
    wfx.nBlockAlign     = (uint16_t)st->bytes_per_frame;
    wfx.nAvgBytesPerSec = sample_rate * (uint32_t)wfx.nBlockAlign;
    wfx.cbSize          = 0u;

    FAudioSendDescriptor send_desc;
    send_desc.Flags        = 0u;
    send_desc.pOutputVoice = mv;
    FAudioVoiceSends sends;
    sends.SendCount = 1u;
    sends.pSends    = &send_desc;

    FAudioSourceVoice *sv = NULL;
    uint32_t hr = FAudio_CreateSourceVoice(eng, &sv, &wfx, 0u, FAUDIO_DEFAULT_FREQ_RATIO, NULL, &sends, NULL);
    if (hr != FAUDIO_OK || !sv) {
        free(st->ring_mem);
        pthread_mutex_destroy(&st->lock);
        free(st);
        return NULL;
    }

    pthread_mutex_lock(&g_faudio_lock);
    int placed = 0;
    /* Re-verify engine and slot are still valid after unlocking for FAudio_CreateSourceVoice */
    int eng_valid = 0;
    for (int i = 0; i < DW8_MAX_FAUDIO_ENGINES; ++i) {
        if (g_engines[i].used && g_engines[i].engine == eng && g_engines[i].master_voice == mv) {
            eng_valid = 1;
            break;
        }
    }
    if (eng_valid) {
        for (int i = 0; i < DW8_MAX_MOVIE_STREAMS; ++i) {
            if (!g_movie_streams[i]) {
                st->stream_id = i;
                g_movie_streams[i] = st;
                placed = 1;
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_faudio_lock);

    if (!placed) {
        FAudioVoice_DestroyVoice(sv);
        free(st->ring_mem);
        pthread_mutex_destroy(&st->lock);
        free(st);
        return NULL;
    }

    st->voice = sv;
    FAudioSourceVoice_Start(sv, 0u, 0u);
    return st;
}

int dw8_faudio_stream_id(dw8_faudio_stream_t *st) {
    if (!st) return -1;
    return st->stream_id;
}

int64_t dw8_faudio_stream_get_played_100ns(int stream_id) {
    if (stream_id < 0 || stream_id >= (int)DW8_MAX_MOVIE_STREAMS) return -1;
    dw8_faudio_stream_t *st = NULL;
    pthread_mutex_lock(&g_faudio_lock);
    st = g_movie_streams[stream_id];
    pthread_mutex_unlock(&g_faudio_lock);
    if (!st) return -1;

    pthread_mutex_lock(&st->lock);
    if (!st->voice || st->sample_rate == 0u) {
        pthread_mutex_unlock(&st->lock);
        return -1;
    }
    FAudioVoiceState vst;
    memset(&vst, 0, sizeof(vst));
    FAudioSourceVoice_GetState(st->voice, &vst, 0u);
    uint64_t samples = vst.SamplesPlayed;
    uint32_t rate    = st->sample_rate;
    pthread_mutex_unlock(&st->lock);

    return (int64_t)((samples / (uint64_t)rate) * 10000000ULL +
                     ((samples % (uint64_t)rate) * 10000000ULL) / (uint64_t)rate);
}

int dw8_faudio_stream_write_s16(dw8_faudio_stream_t *st, const int16_t *pcm, uint32_t frames) {
    if (!st || !pcm) return -1;
    if (frames == 0u) return 0;

    pthread_mutex_lock(&st->lock);
    if (!st->voice) {
        pthread_mutex_unlock(&st->lock);
        return -1;
    }
    stream_reclaim_locked(st);
    if (st->in_flight >= DW8_STREAM_RING_CHUNKS) {
        pthread_mutex_unlock(&st->lock);
        return 0;
    }

    uint32_t written = 0u;
    const uint8_t *src = (const uint8_t *)pcm;
    while (written < frames && st->in_flight < DW8_STREAM_RING_CHUNKS) {
        uint32_t chunk_f = frames - written;
        if (chunk_f > DW8_STREAM_CHUNK_MAX_FRAMES) {
            chunk_f = DW8_STREAM_CHUNK_MAX_FRAMES;
        }
        uint32_t chunk_bytes = chunk_f * st->bytes_per_frame;
        uint8_t *dst = st->chunk_bufs[st->tail];
        memcpy(dst, src + (size_t)written * (size_t)st->bytes_per_frame, chunk_bytes);

        FAudioBuffer fb;
        memset(&fb, 0, sizeof(fb));
        fb.AudioBytes = chunk_bytes;
        fb.pAudioData = dst;

        uint32_t hr = FAudioSourceVoice_SubmitSourceBuffer(st->voice, &fb, NULL);
        if (hr != FAUDIO_OK) {
            if (written > 0u) break;
            pthread_mutex_unlock(&st->lock);
            return -1;
        }
        st->chunk_frames[st->tail] = chunk_f;
        st->tail = (st->tail + 1u) % DW8_STREAM_RING_CHUNKS;
        st->in_flight++;
        st->queued_frames += chunk_f;
        written += chunk_f;
    }
    pthread_mutex_unlock(&st->lock);
    return (int)written;
}

uint32_t dw8_faudio_stream_queued_frames(dw8_faudio_stream_t *st) {
    if (!st) return 0u;
    pthread_mutex_lock(&st->lock);
    stream_reclaim_locked(st);
    uint32_t qf = st->queued_frames;
    pthread_mutex_unlock(&st->lock);
    return qf;
}

void dw8_faudio_stream_set_volume_mb(dw8_faudio_stream_t *st, int32_t millibels) {
    if (!st) return;
    float vol = (millibels <= -10000) ? 0.0f : ((millibels >= 0) ? 1.0f : powf(10.0f, (float)millibels / 2000.0f));
    pthread_mutex_lock(&st->lock);
    st->volume_mb = millibels;
    if (st->voice) {
        FAudioVoice_SetVolume(st->voice, vol, 0u);
    }
    pthread_mutex_unlock(&st->lock);
}

void dw8_faudio_stream_set_balance_mb(dw8_faudio_stream_t *st, int32_t balance_mb) {
    if (!st) return;
    if (balance_mb < -10000) balance_mb = -10000;
    if (balance_mb >  10000) balance_mb =  10000;
    float atten = (fabsf((float)balance_mb) >= 10000.0f) ? 0.0f : powf(10.0f, -fabsf((float)balance_mb) / 2000.0f);

    pthread_mutex_lock(&st->lock);
    st->balance_mb = balance_mb;
    if (st->voice && st->channels >= 2u) {
        float ch_vols[FAUDIO_MAX_AUDIO_CHANNELS];
        for (uint32_t i = 0; i < st->channels && i < FAUDIO_MAX_AUDIO_CHANNELS; ++i) {
            ch_vols[i] = 1.0f;
        }
        if (balance_mb > 0) {
            ch_vols[0] = atten; /* pan right: attenuate left */
        } else if (balance_mb < 0) {
            ch_vols[1] = atten; /* pan left: attenuate right */
        }
        uint32_t ch = (st->channels <= FAUDIO_MAX_AUDIO_CHANNELS) ? st->channels : FAUDIO_MAX_AUDIO_CHANNELS;
        FAudioVoice_SetChannelVolumes(st->voice, ch, ch_vols, 0u);
    }
    pthread_mutex_unlock(&st->lock);
}

void dw8_faudio_stream_set_paused(dw8_faudio_stream_t *st, int paused) {
    if (!st) return;
    int p = paused ? 1 : 0;
    pthread_mutex_lock(&st->lock);
    if (st->voice && p != st->paused) {
        st->paused = p;
        if (p) {
            FAudioSourceVoice_Stop(st->voice, 0u, 0u);
        } else {
            FAudioSourceVoice_Start(st->voice, 0u, 0u);
        }
    }
    pthread_mutex_unlock(&st->lock);
}

void dw8_faudio_stream_flush(dw8_faudio_stream_t *st) {
    if (!st) return;
    pthread_mutex_lock(&st->lock);
    if (st->voice) {
        FAudioSourceVoice_Stop(st->voice, 0u, 0u);
        FAudioSourceVoice_FlushSourceBuffers(st->voice);
        if (!st->paused) {
            FAudioSourceVoice_Start(st->voice, 0u, 0u);
        }
    }
    st->head          = 0u;
    st->tail          = 0u;
    st->in_flight     = 0u;
    st->queued_frames = 0u;
    memset(st->chunk_frames, 0, sizeof(st->chunk_frames));
    pthread_mutex_unlock(&st->lock);
}

void dw8_faudio_stream_close(dw8_faudio_stream_t *st) {
    if (!st) return;
    pthread_mutex_lock(&g_faudio_lock);
    for (int i = 0; i < DW8_MAX_MOVIE_STREAMS; ++i) {
        if (g_movie_streams[i] == st) {
            g_movie_streams[i] = NULL;
        }
    }
    pthread_mutex_unlock(&g_faudio_lock);

    pthread_mutex_lock(&st->lock);
    FAudioVoice *v = st->voice;
    st->voice = NULL;
    pthread_mutex_unlock(&st->lock);

    if (v) {
        FAudioSourceVoice_Stop(v, 0u, 0u);
        FAudioSourceVoice_FlushSourceBuffers(v);
        FAudioVoice_DestroyVoice(v);
    }
    pthread_mutex_destroy(&st->lock);
    free(st->ring_mem);
    free(st);
}

void dw8_faudio_print_stats(void) {
    uint32_t active_voices = 0;
    pthread_mutex_lock(&g_faudio_lock);
    for (int i = 0; i < DW8_MAX_FAUDIO_VOICES; ++i) {
        if (g_voices[i].used) active_voices++;
    }
    pthread_mutex_unlock(&g_faudio_lock);
    dw8_faudio_master_stats_t ms;
    dw8_faudio_get_master_stats(&ms);
    fprintf(stderr,
            "[faudio] Stats: master=%llu submix=%llu source=%llu active=%u buffers_submitted=%llu bytes_submitted=%llu callbacks=%llu dropped=%llu\n",
            (unsigned long long)g_stat_master_voices,
            (unsigned long long)g_stat_submix_voices,
            (unsigned long long)g_stat_source_voices,
            active_voices,
            (unsigned long long)g_stat_buffers_submitted,
            (unsigned long long)g_stat_bytes_submitted,
            (unsigned long long)g_stat_callbacks_dispatched,
            (unsigned long long)g_stat_callbacks_dropped);
    fprintf(stderr,
            "[faudio] Mastering: enabled=%d blocks=%llu peak_pre_limiter=%.4f peak_post_limiter=%.4f limiter_active_blocks=%llu clipped_samples=%llu\n",
            ms.mastering_enabled,
            (unsigned long long)ms.blocks_processed,
            ms.peak_pre_limiter,
            ms.peak_post_limiter,
            (unsigned long long)ms.limiter_active_blocks,
            (unsigned long long)ms.clipped_samples);
}

#endif /* DW8_ENABLE_FAUDIO */
