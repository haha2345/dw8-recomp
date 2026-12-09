/*
 * runtime/audio/faudio_backend.c
 *
 * Real FAudio backend for dw8-recomp's XAudio2 2.7 COM shims.
 * Guarded by #ifdef DW8_ENABLE_FAUDIO; compiles cleanly as an empty unit when disabled.
 */
#include "faudio_backend.h"

#ifdef DW8_ENABLE_FAUDIO

#include "../core/cpu.h"
#include "../core/dispatch.h"
#include "../core/mem.h"
#include "../win32/win32_common.h"

#include <FAudio.h>

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DW8_MAX_FAUDIO_ENGINES 16
#define DW8_MAX_FAUDIO_VOICES  1024
#define DW8_VOICE_TAG_MAGIC    0xFA020000u
#define DW8_VOICE_TAG_MASK     0xFFFF0000u
#define DW8_MAX_SEND_DESCS     32
#define DW8_CB_QUEUE_CAP       1024
#define DW8_CB_STACK_SIZE      (256u * 1024u)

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
    int          used;
    int          initialized;
    uint32_t     init_flags;
    uint32_t     guest_obj;
    FAudio      *engine;
    FAudioVoice *master_voice;
} faudio_engine_slot_t;

typedef struct {
    int                 used;
    uint32_t            generation;
    dw8_voice_kind_t    kind;
    uint32_t            guest_obj;
    FAudio             *engine;
    FAudioVoice        *voice;
    FAudioVoice        *default_send_dst;
    faudio_cb_bridge_t *cb_bridge;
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

static pthread_mutex_t      g_faudio_lock = PTHREAD_MUTEX_INITIALIZER;
static faudio_engine_slot_t g_engines[DW8_MAX_FAUDIO_ENGINES];
static faudio_voice_slot_t  g_voices[DW8_MAX_FAUDIO_VOICES];

static uint64_t g_stat_master_voices = 0;
static uint64_t g_stat_submix_voices = 0;
static uint64_t g_stat_source_voices = 0;
static uint64_t g_stat_buffers_submitted = 0;
static uint64_t g_stat_bytes_submitted = 0;
static uint64_t g_stat_callbacks_dispatched = 0;

/* Optional mixed PCM WAV capture when DW8_AUDIO_DUMP_WAV=<path> is set (zero overhead when unset) */
static pthread_mutex_t g_wav_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE           *g_wav_fp = NULL;
static FAudio         *g_wav_eng = NULL;
static uint32_t        g_wav_rate = 0, g_wav_ch = 0, g_wav_floats = 0, g_wav_bytes = 0;

static void faudio_wav_write_hdr(FILE *fp, uint32_t rate, uint32_t ch, uint32_t bytes) {
    uint8_t h[44] = { 'R','I','F','F', 0,0,0,0, 'W','A','V','E', 'f','m','t',' ', 16,0,0,0, 3,0, 0,0, 0,0,0,0, 0,0,0,0, 0,0, 32,0, 'd','a','t','a', 0,0,0,0 };
    uint32_t riff = bytes + 36u, br = rate * ch * 4u; uint16_t c16 = (uint16_t)ch, ba = (uint16_t)(ch * 4u);
    memcpy(h + 4, &riff, 4); memcpy(h + 22, &c16, 2); memcpy(h + 24, &rate, 4);
    memcpy(h + 28, &br, 4); memcpy(h + 32, &ba, 2); memcpy(h + 40, &bytes, 4);
    fseek(fp, 0, SEEK_SET); (void)fwrite(h, 1, 44, fp);
}

static void faudio_wav_finalize(void) {
    pthread_mutex_lock(&g_wav_lock);
    if (g_wav_fp) {
        if (g_wav_eng) { FAudio_SetEngineProcedureEXT(g_wav_eng, NULL, NULL); g_wav_eng = NULL; }
        faudio_wav_write_hdr(g_wav_fp, g_wav_rate, g_wav_ch, g_wav_bytes);
        fflush(g_wav_fp);
        fclose(g_wav_fp);
        g_wav_fp = NULL;
    }
    pthread_mutex_unlock(&g_wav_lock);
}

static void FAUDIOCALL faudio_wav_tee(FAudioEngineCallEXT def_proc, FAudio *audio, float *out, void *u) {
    (void)u; def_proc(audio, out);
    pthread_mutex_lock(&g_wav_lock);
    if (g_wav_fp && out && g_wav_floats && fwrite(out, sizeof(float), g_wav_floats, g_wav_fp) == g_wav_floats)
        g_wav_bytes += g_wav_floats * (uint32_t)sizeof(float);
    pthread_mutex_unlock(&g_wav_lock);
}

/* Dedicated callback dispatcher thread state */
static pthread_mutex_t g_cb_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cb_cond = PTHREAD_COND_INITIALIZER;
static cb_event_t      g_cb_queue[DW8_CB_QUEUE_CAP];
static uint32_t        g_cb_head = 0;
static uint32_t        g_cb_tail = 0;
static uint32_t        g_cb_count = 0;
static int             g_cb_thread_started = 0;
static int             g_cb_shutdown = 0;
static pthread_t       g_cb_thread;
static uint32_t        g_cb_stack_top = 0;
static uint32_t        g_cb_tib_va = 0;

/* ---- Dedicated guest callback dispatcher thread ---- */

static void *faudio_cb_worker(void *arg) {
    (void)arg;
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
        pthread_mutex_unlock(&g_cb_lock);

        /* Verify voice is still alive with matching generation */
        int alive = 0;
        pthread_mutex_lock(&g_faudio_lock);
        if (ev.slot_idx < DW8_MAX_FAUDIO_VOICES &&
            g_voices[ev.slot_idx].used &&
            g_voices[ev.slot_idx].generation == ev.generation) {
            alive = 1;
        }
        pthread_mutex_unlock(&g_faudio_lock);

        if (!alive || !ev.guest_cb_va || !g_dw8_mem_base) {
            continue;
        }

        uint32_t vtbl = rd32(ev.guest_cb_va);
        if (!vtbl) continue;
        uint32_t fn_va = rd32(vtbl + ev.vtbl_slot * 4u);
        if (!fn_va) continue;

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

        dispatch(&cpu, fn_va);
        __atomic_fetch_add(&g_stat_callbacks_dispatched, 1u, __ATOMIC_RELAXED);
    }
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
    if (pthread_create(&g_cb_thread, NULL, faudio_cb_worker, NULL) != 0) {
        pthread_mutex_unlock(&g_cb_lock);
        fprintf(stderr, "[faudio] Failed to spawn callback worker thread\n");
        return -1;
    }
    g_cb_thread_started = 1;
    pthread_mutex_unlock(&g_cb_lock);
    return 0;
}

static void enqueue_cb_event(const faudio_cb_bridge_t *br, uint32_t vtbl_slot,
                             uint32_t nargs, uint32_t arg1, uint32_t arg2) {
    if (!br || !br->guest_cb_va) return;
    pthread_mutex_lock(&g_cb_lock);
    if (!g_cb_shutdown && g_cb_count < DW8_CB_QUEUE_CAP) {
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
    pthread_mutex_lock(&g_faudio_lock);
    faudio_engine_slot_t *s = find_engine_locked(guest_obj);
    if (s) {
        eng = s->engine;
        if (ensure_init && !s->initialized) {
            s->initialized = 1;
            need_init = 1;
        }
    }
    pthread_mutex_unlock(&g_faudio_lock);

    if (eng && need_init) {
        FAudio_Initialize(eng, 0u, FAUDIO_DEFAULT_PROCESSOR);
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

/* ---- Engine (IXAudio2) ---- */

int dw8_faudio_engine_create(uint32_t guest_obj) {
    FAudio *eng = NULL;
    uint32_t hr = FAudioCOMConstructEXT(&eng, 7u);
    if (hr != FAUDIO_OK || !eng) {
        fprintf(stderr, "[faudio] FAudioCOMConstructEXT failed: 0x%08X\n", hr);
        return -1;
    }

    pthread_mutex_lock(&g_faudio_lock);
    int placed = 0;
    for (int i = 0; i < DW8_MAX_FAUDIO_ENGINES; ++i) {
        if (!g_engines[i].used) {
            g_engines[i].used         = 1;
            g_engines[i].initialized  = 0;
            g_engines[i].guest_obj    = guest_obj;
            g_engines[i].engine       = eng;
            g_engines[i].master_voice = NULL;
            placed = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_faudio_lock);

    if (!placed) {
        FAudio_Release(eng);
        fprintf(stderr, "[faudio] Engine table full (max %d)\n", DW8_MAX_FAUDIO_ENGINES);
        return -1;
    }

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
            s->used         = 0;
            s->initialized  = 0;
            s->engine       = NULL;
            s->master_voice = NULL;
        }
        pthread_mutex_unlock(&g_faudio_lock);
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

    /* Sanitize flags & processor: FAudio asserts processor == FAUDIO_DEFAULT_PROCESSOR */
    uint32_t safe_flags = flags & FAUDIO_1024_QUANTUM;
    pthread_mutex_lock(&g_faudio_lock);
    s = find_engine_locked(guest_obj);
    if (s) s->init_flags = safe_flags;
    pthread_mutex_unlock(&g_faudio_lock);
    uint32_t hr = FAudio_Initialize(eng, safe_flags, FAUDIO_DEFAULT_PROCESSOR);
    fprintf(stderr, "[faudio] IXAudio2::Initialize(flags=0x%X -> 0x%X) -> 0x%08X\n",
            flags, safe_flags, hr);
    return hr;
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
                                                  uint32_t flags, uint32_t device_index) {
    (void)flags; /* FAudio requires Flags == 0 for mastering voice */
    FAudio *eng = lookup_engine(guest_engine, 1);
    if (!eng) return DW8_E_FAIL;

    /* Validate device index against available count */
    uint32_t dev_cnt = 0;
    if (FAudio_GetDeviceCount(eng, &dev_cnt) == FAUDIO_OK && dev_cnt > 0 && device_index >= dev_cnt) {
        device_index = 0;
    }

    FAudioMasteringVoice *mv = NULL;
    /* Strip stubbed guest XAPO effect chains by passing NULL */
    uint32_t hr = FAudio_CreateMasteringVoice(eng, &mv, channels, sample_rate, 0u, device_index, NULL);
    if (hr != FAUDIO_OK || !mv) {
        fprintf(stderr, "[faudio] CreateMasteringVoice(ch=%u, rate=%u, dev=%u) FAILED: 0x%08X\n",
                channels, sample_rate, device_index, hr);
        return hr ? hr : DW8_E_FAIL;
    }

    pthread_mutex_lock(&g_faudio_lock);
    int slot = alloc_voice_slot_locked(guest_voice_obj, DW8_VOICE_MASTER, eng, NULL);
    if (slot >= 0) {
        g_voices[slot].voice = mv;
        faudio_engine_slot_t *es = find_engine_locked(guest_engine);
        if (es) es->master_voice = mv;
    }
    pthread_mutex_unlock(&g_faudio_lock);

    if (slot < 0) {
        FAudioVoice_DestroyVoice(mv);
        return DW8_E_FAIL;
    }

    FAudioVoiceDetails vd;
    FAudioVoice_GetVoiceDetails(mv, &vd);
    const char *wav_path = getenv("DW8_AUDIO_DUMP_WAV");
    if (wav_path && wav_path[0] && !g_wav_fp) {
        uint32_t init_flags = 0;
        pthread_mutex_lock(&g_faudio_lock);
        faudio_engine_slot_t *es = find_engine_locked(guest_engine);
        if (es) init_flags = es->init_flags;
        pthread_mutex_unlock(&g_faudio_lock);
        pthread_mutex_lock(&g_wav_lock);
        if (!g_wav_fp && (g_wav_fp = fopen(wav_path, "wb")) != NULL) {
            uint32_t q = (init_flags & FAUDIO_1024_QUANTUM) ? (uint32_t)(vd.InputSampleRate / (1000.0 / (64.0 / 3.0))) : (vd.InputSampleRate / 100u);
            g_wav_eng = eng; g_wav_rate = vd.InputSampleRate; g_wav_ch = vd.InputChannels; g_wav_floats = q * vd.InputChannels; g_wav_bytes = 0;
            faudio_wav_write_hdr(g_wav_fp, g_wav_rate, g_wav_ch, 0u);
            atexit(faudio_wav_finalize);
            FAudio_SetEngineProcedureEXT(eng, faudio_wav_tee, NULL);
            fprintf(stderr, "[faudio] Capturing mixed IEEE-float WAV -> %s (%uch @ %uHz)\n", wav_path, g_wav_ch, g_wav_rate);
        }
        pthread_mutex_unlock(&g_wav_lock);
    }
    __atomic_fetch_add(&g_stat_master_voices, 1u, __ATOMIC_RELAXED);
    fprintf(stderr, "[faudio] CreateMasteringVoice -> guest 0x%08X (%p, %uch @ %uHz)\n",
            guest_voice_obj, (void *)mv, vd.InputChannels, vd.InputSampleRate);
    return DW8_S_OK;
}

uint32_t dw8_faudio_engine_create_submix_voice(uint32_t guest_engine, uint32_t guest_voice_obj,
                                               uint32_t channels, uint32_t sample_rate,
                                               uint32_t flags, uint32_t processing_stage,
                                               uint32_t sends_va) {
    FAudio *eng = lookup_engine(guest_engine, 1);
    if (!eng) return DW8_E_FAIL;

    FAudioSendDescriptor descs[DW8_MAX_SEND_DESCS];
    FAudioVoiceSends sends;
    const FAudioVoiceSends *psends = translate_voice_sends(sends_va, &sends, descs, DW8_MAX_SEND_DESCS);

    uint32_t safe_flags = flags & FAUDIO_VOICE_USEFILTER;
    FAudioSubmixVoice *sv = NULL;
    /* Strip stubbed guest XAPO effect chains by passing NULL */
    uint32_t hr = FAudio_CreateSubmixVoice(eng, &sv, channels, sample_rate,
                                           safe_flags, processing_stage, psends, NULL);
    if (hr != FAUDIO_OK || !sv) {
        fprintf(stderr, "[faudio] CreateSubmixVoice(ch=%u, rate=%u, stage=%u) FAILED: 0x%08X\n",
                channels, sample_rate, processing_stage, hr);
        return hr ? hr : DW8_E_FAIL;
    }

    pthread_mutex_lock(&g_faudio_lock);
    int slot = alloc_voice_slot_locked(guest_voice_obj, DW8_VOICE_SUBMIX, eng, NULL);
    if (slot >= 0) {
        g_voices[slot].voice = sv;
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
    __atomic_fetch_add(&g_stat_submix_voices, 1u, __ATOMIC_RELAXED);
    return DW8_S_OK;
}

uint32_t dw8_faudio_engine_create_source_voice(uint32_t guest_engine, uint32_t guest_voice_obj,
                                               uint32_t fmt_va, uint32_t flags,
                                               float max_freq_ratio, uint32_t cb_va,
                                               uint32_t sends_va) {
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
    /* Strip stubbed guest XAPO effect chains by passing NULL */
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

    pthread_mutex_lock(&g_faudio_lock);
    g_voices[slot].voice     = sv;
    g_voices[slot].cb_bridge = bridge;
    if (psends == NULL) {
        faudio_engine_slot_t *es = find_engine_locked(guest_engine);
        g_voices[slot].default_send_dst = es ? es->master_voice : NULL;
    } else if (psends->SendCount == 1u && psends->pSends) {
        g_voices[slot].default_send_dst = psends->pSends[0].pOutputVoice;
    } else {
        g_voices[slot].default_send_dst = NULL;
    }
    pthread_mutex_unlock(&g_faudio_lock);

    __atomic_fetch_add(&g_stat_source_voices, 1u, __ATOMIC_RELAXED);
    return DW8_S_OK;
}

uint32_t dw8_faudio_engine_start(uint32_t guest_obj) {
    FAudio *eng = lookup_engine(guest_obj, 1);
    return eng ? FAudio_StartEngine(eng) : DW8_E_FAIL;
}

void dw8_faudio_engine_stop(uint32_t guest_obj) {
    FAudio *eng = lookup_engine(guest_obj, 0);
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

    pthread_mutex_lock(&g_faudio_lock);
    int idx = find_voice_idx_locked(guest_voice);
    if (idx >= 0) {
        v      = g_voices[idx].voice;
        bridge = g_voices[idx].cb_bridge;
        clear_guest_voice_tag(g_voices[idx].guest_obj);
        g_voices[idx].used             = 0;
        g_voices[idx].generation++;
        g_voices[idx].voice            = NULL;
        g_voices[idx].default_send_dst = NULL;
        g_voices[idx].engine           = NULL;
        g_voices[idx].cb_bridge        = NULL;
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
    }
    pthread_mutex_unlock(&g_faudio_lock);

    if (v) {
        FAudioVoice_DestroyVoice(v);
    }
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

void dw8_faudio_shutdown(void) {
    faudio_wav_finalize();
    pthread_mutex_lock(&g_cb_lock);
    int was_started = g_cb_thread_started;
    g_cb_shutdown = 1;
    pthread_cond_broadcast(&g_cb_cond);
    pthread_mutex_unlock(&g_cb_lock);

    if (was_started) {
        pthread_join(g_cb_thread, NULL);
        pthread_mutex_lock(&g_cb_lock);
        g_cb_thread_started = 0;
        g_cb_head = g_cb_tail = g_cb_count = 0;
        pthread_mutex_unlock(&g_cb_lock);
    }
}

void dw8_faudio_print_stats(void) {
    uint32_t active_voices = 0;
    pthread_mutex_lock(&g_faudio_lock);
    for (int i = 0; i < DW8_MAX_FAUDIO_VOICES; ++i) {
        if (g_voices[i].used) active_voices++;
    }
    pthread_mutex_unlock(&g_faudio_lock);
    fprintf(stderr,
            "[faudio] Stats: master=%llu submix=%llu source=%llu active=%u buffers_submitted=%llu bytes_submitted=%llu callbacks=%llu\n",
            (unsigned long long)g_stat_master_voices,
            (unsigned long long)g_stat_submix_voices,
            (unsigned long long)g_stat_source_voices,
            active_voices,
            (unsigned long long)g_stat_buffers_submitted,
            (unsigned long long)g_stat_bytes_submitted,
            (unsigned long long)g_stat_callbacks_dispatched);
}

#endif /* DW8_ENABLE_FAUDIO */
