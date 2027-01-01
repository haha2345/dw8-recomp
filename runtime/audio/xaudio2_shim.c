/*
 * runtime/audio/xaudio2_shim.c
 *
 * XAudio2 2.7 COM shim (IXAudio2 + IXAudio2SourceVoice / Submix /
 * MasteringVoice + stubbed IXAPO) with exact __stdcall vtable layouts.
 *
 * When compiled with -DDW8_ENABLE_FAUDIO, delegates real audio graph & playback
 * to runtime/audio/faudio_backend.c (FAudio over SDL2).
 * Otherwise preserves exact Stage-1 headless stub behavior.
 */
#include "../core/dispatch.h"
#include "../core/dw8_stub_tracker.h"
#include "../core/mem.h"
#include "../win32/win32_common.h"
#include "faudio_backend.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>

#define DEF_XA_OK(N) static void xa_ok_##N(CPU *c) { dw8_stub_hit(DW8_STUB_XAUDIO2_IXAPO_STUB, DW8_STUB_CALLER_EIP(c)); DW8_RET_STDCALL(c, N, DW8_S_OK); }
static void xa_dbg_cfg(CPU *c) { dw8_stub_hit(DW8_STUB_XAUDIO2_SET_DEBUG_CONFIG, DW8_STUB_CALLER_EIP(c)); DW8_RET_STDCALL(c, 3, DW8_S_OK); }
DEF_XA_OK(1) DEF_XA_OK(3) DEF_XA_OK(4) DEF_XA_OK(5) DEF_XA_OK(6)
#undef DEF_XA_OK

#ifdef DW8_ENABLE_FAUDIO
static inline float bits_to_f32(uint32_t bits) {
    float f;
    memcpy(&f, &bits, sizeof(f));
    return f;
}
#endif

static uint32_t g_vtbl_xaudio2 = 0;
static uint32_t g_vtbl_voice   = 0;
static uint32_t g_vtbl_xapo    = 0;

#define DW8_XA2_FREELIST_CAP 512u
static pthread_mutex_t g_xa2_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t        g_xa2_freelist[DW8_XA2_FREELIST_CAP];
static uint32_t        g_xa2_free_count = 0;

static uint32_t alloc_xa2_com_obj(uint32_t vtbl) {
    uint32_t obj = 0u;
    pthread_mutex_lock(&g_xa2_lock);
    if (g_xa2_free_count > 0u) {
        obj = g_xa2_freelist[--g_xa2_free_count];
    }
    pthread_mutex_unlock(&g_xa2_lock);
    if (!obj) {
        obj = dw8_com_alloc(16u);
    }
    wr32(obj + 0u, vtbl);
    wr32(obj + 4u, 0u);
    wr32(obj + 8u, 0u);
    wr32(obj + 12u, 0u);
    return obj;
}

static void free_xa2_com_obj(uint32_t obj) {
    if (obj < DW8_COM_ARENA_BASE || obj + 16u > DW8_COM_ARENA_END) return;
    pthread_mutex_lock(&g_xa2_lock);
    if (g_xa2_free_count < DW8_XA2_FREELIST_CAP) {
        g_xa2_freelist[g_xa2_free_count++] = obj;
    }
    pthread_mutex_unlock(&g_xa2_lock);
}

/* --- IXAPO / IXAPOParameters (AudioVolumeMeter / AudioReverb) --- */
static void xapo_QueryInterface(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), ppv = DW8_ARG(c, 2);
    if (!ppv) { DW8_RET_STDCALL(c, 3, DW8_E_POINTER); return; }
    if (self >= DW8_COM_ARENA_BASE && self + 16u <= DW8_COM_ARENA_END) {
        pthread_mutex_lock(&g_xa2_lock);
        wr32(self + 4u, rd32(self + 4u) + 1u);
        pthread_mutex_unlock(&g_xa2_lock);
    }
    wr32(ppv, self);
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void xapo_AddRef(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), rc = 2u;
    if (self >= DW8_COM_ARENA_BASE && self + 16u <= DW8_COM_ARENA_END) {
        pthread_mutex_lock(&g_xa2_lock);
        rc = rd32(self + 4u) + 1u;
        wr32(self + 4u, rc);
        pthread_mutex_unlock(&g_xa2_lock);
    }
    DW8_RET_STDCALL(c, 1, rc);
}
static void xapo_Release(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), rc = 0u;
    if (self >= DW8_COM_ARENA_BASE && self + 16u <= DW8_COM_ARENA_END) {
        pthread_mutex_lock(&g_xa2_lock);
        uint32_t cur = rd32(self + 4u);
        if (cur > 0u) {
            rc = cur - 1u;
            wr32(self + 4u, rc);
            if (rc == 0u && g_xa2_free_count < DW8_XA2_FREELIST_CAP) {
                g_xa2_freelist[g_xa2_free_count++] = self;
            }
        }
        pthread_mutex_unlock(&g_xa2_lock);
    }
    DW8_RET_STDCALL(c, 1, rc);
}

static void xapo_GetRegistrationProperties(CPU *c) {
    uint32_t pp = DW8_ARG(c, 1);
    if (pp) {
        uint32_t props = dw8_heap_alloc(1060u, 1);
        wr32(props + 1044u, 1u); /* MinInputBufferCount */
        wr32(props + 1048u, 1u); /* MaxInputBufferCount */
        wr32(props + 1052u, 1u); /* MinOutputBufferCount */
        wr32(props + 1056u, 1u); /* MaxOutputBufferCount */
        wr32(pp, props);
    }
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static void xapo_CalcFrames(CPU *c) {
    DW8_RET_STDCALL(c, 2, DW8_ARG(c, 1));
}

static uint32_t get_xapo_vtbl(void) {
    if (g_vtbl_xapo) return g_vtbl_xapo;
    static const char *const names[13] = {
        "QueryInterface", "AddRef", "Release",
        "GetRegistrationProperties", "IsInputFormatSupported", "IsOutputFormatSupported",
        "Initialize", "Reset", "LockForProcess", "UnlockForProcess",
        "Process", "CalcInputFrames", "CalcOutputFrames"
    };
    static const dw8_shim_fn fns[13] = {
        xapo_QueryInterface,            /* 0  (3) */
        xapo_AddRef,                    /* 1  (1) */
        xapo_Release,                   /* 2  (1) */
        xapo_GetRegistrationProperties, /* 3  (2) */
        xa_ok_4,                        /* 4  IsInputFormatSupported(4) */
        xa_ok_4,                        /* 5  IsOutputFormatSupported(4) */
        xa_ok_3,                        /* 6  Initialize(3) */
        xa_ok_1,                        /* 7  Reset(1) */
        xa_ok_5,                        /* 8  LockForProcess(5) */
        xa_ok_1,                        /* 9  UnlockForProcess(1) */
        xa_ok_6,                        /* 10 Process(6) */
        xapo_CalcFrames,                /* 11 CalcInputFrames(2) */
        xapo_CalcFrames,                /* 12 CalcOutputFrames(2) */
    };
    g_vtbl_xapo = dw8_com_build_vtable("IXAPO", names, fns, 13);
    return g_vtbl_xapo;
}

uint32_t dw8_xaudio2_create_xapo(const char *kind, const dw8_guid_t *riid) {
    (void)riid;
    uint32_t obj = alloc_xa2_com_obj(get_xapo_vtbl());
    wr32(obj + 4u, 1u);
    /* Tag obj+8u with XAPO kind for FAudio effect-chain translation: 1=Reverb, 2=VolumeMeter */
    uint32_t tag = 0u;
    if (kind) {
        if (strstr(kind, "Reverb") != NULL) tag = 1u;
        else if (strstr(kind, "VolumeMeter") != NULL) tag = 2u;
    }
    wr32(obj + 8u, tag);
    fprintf(stderr, "[xaudio2] Created XAPO (%s, tag=%u) 0x%08X\n",
            kind ? kind : "unknown", tag, obj);
    return obj;
}

/* --- IXAudio2Voice / IXAudio2SourceVoice (does NOT inherit IUnknown!) --- */
static void voice_GetVoiceDetails(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
    uint32_t det  = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_voice_get_details(self, det);
#else
    (void)self;
    if (det) {
        wr32(det + 0, 0u);     /* CreationFlags */
        wr32(det + 4, 2u);     /* InputChannels */
        wr32(det + 8, 48000u); /* InputSampleRate */
    }
#endif
    DW8_RET_STDCALL_VOID(c, 2);
}

static void voice_SetOutputVoices(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    uint32_t hr = dw8_faudio_voice_set_output_voices(DW8_ARG(c, 0), DW8_ARG(c, 1));
    DW8_RET_STDCALL(c, 2, hr);
#else
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
#endif
}

static void voice_SetEffectChain(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    uint32_t hr = dw8_faudio_voice_set_effect_chain(DW8_ARG(c, 0), DW8_ARG(c, 1));
    DW8_RET_STDCALL(c, 2, hr);
#else
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
#endif
}

static void voice_EnableEffect(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    uint32_t hr = dw8_faudio_voice_enable_effect(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2));
    DW8_RET_STDCALL(c, 3, hr);
#else
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
#endif
}

static void voice_DisableEffect(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    uint32_t hr = dw8_faudio_voice_disable_effect(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2));
    DW8_RET_STDCALL(c, 3, hr);
#else
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
#endif
}

static void voice_GetEffectState(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_voice_get_effect_state(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2));
#else
    uint32_t pen = DW8_ARG(c, 2);
    if (pen) wr32(pen, 1u);
#endif
    DW8_RET_STDCALL_VOID(c, 3);
}

static void voice_SetEffectParameters(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    uint32_t hr = dw8_faudio_voice_set_effect_params(DW8_ARG(c, 0), DW8_ARG(c, 1),
                                                     DW8_ARG(c, 2), DW8_ARG(c, 3), DW8_ARG(c, 4));
    DW8_RET_STDCALL(c, 5, hr);
#else
    DW8_RET_STDCALL(c, 5, DW8_S_OK);
#endif
}

static void voice_GetEffectParameters(CPU *c) {
    uint32_t self    = DW8_ARG(c, 0);
    uint32_t index   = DW8_ARG(c, 1);
    uint32_t pparams = DW8_ARG(c, 2);
    uint32_t cb      = DW8_ARG(c, 3);
#ifdef DW8_ENABLE_FAUDIO
    uint32_t hr = dw8_faudio_voice_get_effect_params(self, index, pparams, cb);
    DW8_RET_STDCALL(c, 4, hr);
#else
    (void)self;
    (void)index;
    if (pparams >= 0x10000u && cb == 12u) {
        /* XAUDIO2FX_VOLUMEMETER_LEVELS (x86-32, 12 bytes):
         *   float *pPeakLevels; float *pRMSLevels; UINT32 ChannelCount;
         * Zero caller-supplied float arrays WITHOUT clobbering the pointers! */
        uint32_t p_peak = rd32(pparams + 0u);
        uint32_t p_rms  = rd32(pparams + 4u);
        uint32_t ch     = rd32(pparams + 8u);
        if (ch > 0u && ch <= 16u) {
            if (p_peak >= 0x10000u) memset(DW8_PTR(p_peak), 0, (size_t)ch * 4u);
            if (p_rms  >= 0x10000u) memset(DW8_PTR(p_rms),  0, (size_t)ch * 4u);
        }
    } else if (pparams >= 0x10000u && cb > 0u && cb <= 4096u) {
        memset(DW8_PTR(pparams), 0, cb);
    }
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
#endif
}

static void voice_SetFilterParameters(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    uint32_t hr = dw8_faudio_voice_set_filter_params(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2));
    DW8_RET_STDCALL(c, 3, hr);
#else
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
#endif
}

static void voice_GetFilterParameters(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_voice_get_filter_params(DW8_ARG(c, 0), DW8_ARG(c, 1));
    DW8_RET_STDCALL_VOID(c, 2);
#else
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
#endif
}

static void voice_SetOutputFilterParameters(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    uint32_t hr = dw8_faudio_voice_set_output_filter_params(DW8_ARG(c, 0), DW8_ARG(c, 1),
                                                            DW8_ARG(c, 2), DW8_ARG(c, 3));
    DW8_RET_STDCALL(c, 4, hr);
#else
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
#endif
}

static void voice_GetOutputFilterParameters(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_voice_get_output_filter_params(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2));
    DW8_RET_STDCALL_VOID(c, 3);
#else
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
#endif
}

static void voice_SetVolume(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    uint32_t hr = dw8_faudio_voice_set_volume(DW8_ARG(c, 0), bits_to_f32(DW8_ARG(c, 1)), DW8_ARG(c, 2));
    DW8_RET_STDCALL(c, 3, hr);
#else
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
#endif
}

static void voice_GetVolume(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
    uint32_t pvol = DW8_ARG(c, 1);
    float vol = 1.0f;
#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_voice_get_volume(self, &vol);
#else
    (void)self;
#endif
    if (pvol) wrf32(pvol, (double)vol);
    DW8_RET_STDCALL_VOID(c, 2);
}

static void voice_SetChannelVolumes(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    uint32_t hr = dw8_faudio_voice_set_channel_volumes(DW8_ARG(c, 0), DW8_ARG(c, 1),
                                                       DW8_ARG(c, 2), DW8_ARG(c, 3));
    DW8_RET_STDCALL(c, 4, hr);
#else
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
#endif
}

static void voice_GetChannelVolumes(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_voice_get_channel_volumes(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2));
    DW8_RET_STDCALL_VOID(c, 3);
#else
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
#endif
}

static void voice_SetOutputMatrix(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    uint32_t hr = dw8_faudio_voice_set_output_matrix(DW8_ARG(c, 0), DW8_ARG(c, 1),
                                                     DW8_ARG(c, 2), DW8_ARG(c, 3),
                                                     DW8_ARG(c, 4), DW8_ARG(c, 5));
    DW8_RET_STDCALL(c, 6, hr);
#else
    DW8_RET_STDCALL(c, 6, DW8_S_OK);
#endif
}

static void voice_GetOutputMatrix(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_voice_get_output_matrix(DW8_ARG(c, 0), DW8_ARG(c, 1),
                                       DW8_ARG(c, 2), DW8_ARG(c, 3), DW8_ARG(c, 4));
    DW8_RET_STDCALL_VOID(c, 5);
#else
    DW8_RET_STDCALL(c, 5, DW8_S_OK);
#endif
}

static void voice_DestroyVoice(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_voice_destroy(self);
    free_xa2_com_obj(self);
    DW8_RET_STDCALL_VOID(c, 1);
#else
    free_xa2_com_obj(self);
    DW8_RET_STDCALL(c, 1, DW8_S_OK);
#endif
}

static void voice_Start(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    uint32_t hr = dw8_faudio_source_start(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2));
    DW8_RET_STDCALL(c, 3, hr);
#else
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
#endif
}

static void voice_Stop(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    uint32_t hr = dw8_faudio_source_stop(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2));
    DW8_RET_STDCALL(c, 3, hr);
#else
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
#endif
}

static void voice_SubmitSourceBuffer(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    uint32_t hr = dw8_faudio_source_submit_buffer(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2));
    DW8_RET_STDCALL(c, 3, hr);
#else
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
#endif
}

static void voice_FlushSourceBuffers(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    uint32_t hr = dw8_faudio_source_flush_buffers(DW8_ARG(c, 0));
    DW8_RET_STDCALL(c, 1, hr);
#else
    DW8_RET_STDCALL(c, 1, DW8_S_OK);
#endif
}

static void voice_Discontinuity(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    uint32_t hr = dw8_faudio_source_discontinuity(DW8_ARG(c, 0));
    DW8_RET_STDCALL(c, 1, hr);
#else
    DW8_RET_STDCALL(c, 1, DW8_S_OK);
#endif
}

static void voice_ExitLoop(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    uint32_t hr = dw8_faudio_source_exit_loop(DW8_ARG(c, 0), DW8_ARG(c, 1));
    DW8_RET_STDCALL(c, 2, hr);
#else
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
#endif
}

static void voice_GetState(CPU *c) {
    uint32_t self   = DW8_ARG(c, 0);
    uint32_t pstate = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_source_get_state(self, pstate);
#else
    (void)self;
    if (pstate) memset(DW8_PTR(pstate), 0, 16); /* BuffersQueued = 0 */
#endif
    DW8_RET_STDCALL_VOID(c, 2);
}

static void voice_SetFrequencyRatio(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    uint32_t hr = dw8_faudio_source_set_freq_ratio(DW8_ARG(c, 0), bits_to_f32(DW8_ARG(c, 1)), DW8_ARG(c, 2));
    DW8_RET_STDCALL(c, 3, hr);
#else
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
#endif
}

static void voice_GetFrequencyRatio(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
    uint32_t pr   = DW8_ARG(c, 1);
    float ratio = 1.0f;
#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_source_get_freq_ratio(self, &ratio);
#else
    (void)self;
#endif
    if (pr) wrf32(pr, (double)ratio);
    DW8_RET_STDCALL_VOID(c, 2);
}

static void voice_SetSourceSampleRate(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    uint32_t hr = dw8_faudio_source_set_sample_rate(DW8_ARG(c, 0), DW8_ARG(c, 1));
    DW8_RET_STDCALL(c, 2, hr);
#else
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
#endif
}

static uint32_t get_voice_vtbl(void) {
    if (g_vtbl_voice) return g_vtbl_voice;
    static const char *const names[29] = {
        "GetVoiceDetails", "SetOutputVoices", "SetEffectChain",
        "EnableEffect", "DisableEffect", "GetEffectState",
        "SetEffectParameters", "GetEffectParameters",
        "SetFilterParameters", "GetFilterParameters",
        "SetOutputFilterParameters", "GetOutputFilterParameters",
        "SetVolume", "GetVolume", "SetChannelVolumes", "GetChannelVolumes",
        "SetOutputMatrix", "GetOutputMatrix", "DestroyVoice",
        "Start", "Stop", "SubmitSourceBuffer", "FlushSourceBuffers",
        "Discontinuity", "ExitLoop", "GetState",
        "SetFrequencyRatio", "GetFrequencyRatio", "SetSourceSampleRate"
    };
    static const dw8_shim_fn fns[29] = {
        voice_GetVoiceDetails,           /* 0  GetVoiceDetails(2) */
        voice_SetOutputVoices,           /* 1  SetOutputVoices(2) */
        voice_SetEffectChain,            /* 2  SetEffectChain(2) */
        voice_EnableEffect,              /* 3  EnableEffect(3) */
        voice_DisableEffect,             /* 4  DisableEffect(3) */
        voice_GetEffectState,            /* 5  GetEffectState(3) */
        voice_SetEffectParameters,       /* 6  SetEffectParameters(5) */
        voice_GetEffectParameters,       /* 7  GetEffectParameters(4) */
        voice_SetFilterParameters,       /* 8  SetFilterParameters(3) */
        voice_GetFilterParameters,       /* 9  GetFilterParameters(2) */
        voice_SetOutputFilterParameters, /* 10 SetOutputFilterParameters(4) */
        voice_GetOutputFilterParameters, /* 11 GetOutputFilterParameters(3) */
        voice_SetVolume,                 /* 12 SetVolume(3) */
        voice_GetVolume,                 /* 13 GetVolume(2) */
        voice_SetChannelVolumes,         /* 14 SetChannelVolumes(4) */
        voice_GetChannelVolumes,         /* 15 GetChannelVolumes(3) */
        voice_SetOutputMatrix,           /* 16 SetOutputMatrix(6) */
        voice_GetOutputMatrix,           /* 17 GetOutputMatrix(5) */
        voice_DestroyVoice,              /* 18 DestroyVoice(1) */
        /* IXAudio2SourceVoice extensions */
        voice_Start,                     /* 19 Start(3) */
        voice_Stop,                      /* 20 Stop(3) */
        voice_SubmitSourceBuffer,        /* 21 SubmitSourceBuffer(3) */
        voice_FlushSourceBuffers,        /* 22 FlushSourceBuffers(1) */
        voice_Discontinuity,             /* 23 Discontinuity(1) */
        voice_ExitLoop,                  /* 24 ExitLoop(2) */
        voice_GetState,                  /* 25 GetState(2) */
        voice_SetFrequencyRatio,         /* 26 SetFrequencyRatio(3) */
        voice_GetFrequencyRatio,         /* 27 GetFrequencyRatio(2) */
        voice_SetSourceSampleRate,       /* 28 SetSourceSampleRate(2) */
    };
    g_vtbl_voice = dw8_com_build_vtable("IXAudio2Voice", names, fns, 29);
    return g_vtbl_voice;
}

static uint32_t alloc_voice(void) {
    return alloc_xa2_com_obj(get_voice_vtbl());
}

/* --- IXAudio2 (16 methods) --- */
static void xa2_QueryInterface(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), ppv = DW8_ARG(c, 2);
    if (!ppv) { DW8_RET_STDCALL(c, 3, DW8_E_POINTER); return; }
#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_engine_addref(self);
#endif
    wr32(ppv, self);
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void xa2_AddRef(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    DW8_RET_STDCALL(c, 1, dw8_faudio_engine_addref(DW8_ARG(c, 0)));
#else
    DW8_RET_STDCALL(c, 1, 2u);
#endif
}
static void xa2_Release(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    uint32_t self = DW8_ARG(c, 0);
    uint32_t ref = dw8_faudio_engine_release(self);
    if (ref == 0u) free_xa2_com_obj(self);
    DW8_RET_STDCALL(c, 1, ref);
#else
    DW8_RET_STDCALL(c, 1, 1u);
#endif
}

static void xa2_GetDeviceCount(CPU *c) {
    uint32_t pcnt = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_FAUDIO
    uint32_t cnt = 0;
    uint32_t hr = dw8_faudio_engine_get_device_count(DW8_ARG(c, 0), &cnt);
    if (pcnt) wr32(pcnt, cnt);
    DW8_RET_STDCALL(c, 2, hr);
#else
    if (pcnt) wr32(pcnt, 1u);
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
#endif
}

static void xa2_GetDeviceDetails(CPU *c) {
    uint32_t det = DW8_ARG(c, 2);
#ifdef DW8_ENABLE_FAUDIO
    uint32_t hr = dw8_faudio_engine_get_device_details(DW8_ARG(c, 0), DW8_ARG(c, 1), det);
    DW8_RET_STDCALL(c, 3, hr);
#else
    if (det) {
        /* XAUDIO2_DEVICE_DETAILS: WCHAR DeviceID[256] (512B), WCHAR DisplayName[256] (512B),
           DWORD Role (4B), WAVEFORMATEXTENSIBLE OutputFormat (40B) = 1068 bytes */
        memset(DW8_PTR(det), 0, 1068);
        dw8_write_wstr_from_utf8(det + 0,   256, "dw8_default_audio");
        dw8_write_wstr_from_utf8(det + 512, 256, "DW8 Virtual Audio Device");
        wr32(det + 1024, 0x0Fu);       /* GlobalDefaultDevice */
        /* WAVEFORMATEX at +1028 */
        wr16(det + 1028, 1u);          /* WAVE_FORMAT_PCM */
        wr16(det + 1030, 2u);          /* nChannels = 2 */
        wr32(det + 1032, 48000u);      /* nSamplesPerSec */
        wr32(det + 1036, 48000u * 4u); /* nAvgBytesPerSec */
        wr16(det + 1040, 4u);          /* nBlockAlign */
        wr16(det + 1042, 16u);         /* wBitsPerSample */
        wr16(det + 1044, 0u);          /* cbSize */
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
#endif
}

static void xa2_Initialize(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    uint32_t hr = dw8_faudio_engine_initialize(DW8_ARG(c, 0), DW8_ARG(c, 1), DW8_ARG(c, 2));
    DW8_RET_STDCALL(c, 3, hr);
#else
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
#endif
}

static void xa2_CreateSourceVoice(CPU *c) {
    uint32_t pp = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_FAUDIO
    uint32_t vobj = alloc_voice();
    uint32_t hr = dw8_faudio_engine_create_source_voice(
        DW8_ARG(c, 0),                /* this */
        vobj,
        DW8_ARG(c, 2),                /* pSourceFormat */
        DW8_ARG(c, 3),                /* Flags */
        bits_to_f32(DW8_ARG(c, 4)),   /* MaxFrequencyRatio */
        DW8_ARG(c, 5),                /* pCallback */
        DW8_ARG(c, 6),                /* pSendList */
        DW8_ARG(c, 7)                 /* pEffectChain */
    );
    if (hr != DW8_S_OK) free_xa2_com_obj(vobj);
    if (pp) wr32(pp, (hr == DW8_S_OK) ? vobj : 0u);
    DW8_RET_STDCALL(c, 8, hr);
#else
    if (pp) wr32(pp, alloc_voice());
    DW8_RET_STDCALL(c, 8, DW8_S_OK);
#endif
}

static void xa2_CreateSubmixVoice(CPU *c) {
    uint32_t pp = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_FAUDIO
    uint32_t vobj = alloc_voice();
    uint32_t hr = dw8_faudio_engine_create_submix_voice(
        DW8_ARG(c, 0), /* this */
        vobj,
        DW8_ARG(c, 2), /* InputChannels */
        DW8_ARG(c, 3), /* InputSampleRate */
        DW8_ARG(c, 4), /* Flags */
        DW8_ARG(c, 5), /* ProcessingStage */
        DW8_ARG(c, 6), /* pSendList */
        DW8_ARG(c, 7)  /* pEffectChain */
    );
    if (hr != DW8_S_OK) free_xa2_com_obj(vobj);
    if (pp) wr32(pp, (hr == DW8_S_OK) ? vobj : 0u);
    DW8_RET_STDCALL(c, 8, hr);
#else
    if (pp) wr32(pp, alloc_voice());
    DW8_RET_STDCALL(c, 8, DW8_S_OK);
#endif
}

static void xa2_CreateMasteringVoice(CPU *c) {
    uint32_t pp = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_FAUDIO
    uint32_t vobj = alloc_voice();
    uint32_t hr = dw8_faudio_engine_create_mastering_voice(
        DW8_ARG(c, 0), /* this */
        vobj,
        DW8_ARG(c, 2), /* InputChannels */
        DW8_ARG(c, 3), /* InputSampleRate */
        DW8_ARG(c, 4), /* Flags */
        DW8_ARG(c, 5), /* DeviceIndex */
        DW8_ARG(c, 6)  /* pEffectChain */
    );
    if (hr != DW8_S_OK) free_xa2_com_obj(vobj);
    if (pp) wr32(pp, (hr == DW8_S_OK) ? vobj : 0u);
    DW8_RET_STDCALL(c, 7, hr);
#else
    if (pp) wr32(pp, alloc_voice());
    DW8_RET_STDCALL(c, 7, DW8_S_OK);
#endif
}

static void xa2_StartEngine(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    DW8_RET_STDCALL(c, 1, dw8_faudio_engine_start(DW8_ARG(c, 0)));
#else
    DW8_RET_STDCALL(c, 1, DW8_S_OK);
#endif
}

static void xa2_StopEngine(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_engine_stop(DW8_ARG(c, 0));
    DW8_RET_STDCALL_VOID(c, 1);
#else
    DW8_RET_STDCALL(c, 1, DW8_S_OK);
#endif
}

static void xa2_CommitChanges(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    DW8_RET_STDCALL(c, 2, dw8_faudio_engine_commit_changes(DW8_ARG(c, 0), DW8_ARG(c, 1)));
#else
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
#endif
}

static void xa2_RegisterForCallbacks(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    DW8_RET_STDCALL(c, 2, dw8_faudio_engine_register_cb(DW8_ARG(c, 0), DW8_ARG(c, 1)));
#else
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
#endif
}

static void xa2_UnregisterForCallbacks(CPU *c) {
#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_engine_unregister_cb(DW8_ARG(c, 0), DW8_ARG(c, 1));
#endif
    DW8_RET_STDCALL_VOID(c, 2);
}

static void xa2_GetPerformanceData(CPU *c) {
    uint32_t p = DW8_ARG(c, 1);
#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_engine_get_perf_data(DW8_ARG(c, 0), p);
#else
    if (p) memset(DW8_PTR(p), 0, 64);
#endif
    DW8_RET_STDCALL_VOID(c, 2);
}

uint32_t dw8_xaudio2_create_instance(const dw8_guid_t *riid) {
    (void)riid;
    if (!g_vtbl_xaudio2) {
        static const char *const names[16] = {
            "QueryInterface", "AddRef", "Release", "GetDeviceCount",
            "GetDeviceDetails", "Initialize", "RegisterForCallbacks",
            "UnregisterForCallbacks", "CreateSourceVoice", "CreateSubmixVoice",
            "CreateMasteringVoice", "StartEngine", "StopEngine",
            "CommitChanges", "GetPerformanceData", "SetDebugConfiguration"
        };
        static const dw8_shim_fn fns[16] = {
            xa2_QueryInterface,       /* 0  (3) */
            xa2_AddRef,               /* 1  (1) */
            xa2_Release,              /* 2  (1) */
            xa2_GetDeviceCount,       /* 3  (2) */
            xa2_GetDeviceDetails,     /* 4  (3) */
            xa2_Initialize,           /* 5  Initialize(3) */
            xa2_RegisterForCallbacks, /* 6  RegisterForCallbacks(2) */
            xa2_UnregisterForCallbacks,/* 7  UnregisterForCallbacks(2) */
            xa2_CreateSourceVoice,    /* 8  (8) */
            xa2_CreateSubmixVoice,    /* 9  (8) */
            xa2_CreateMasteringVoice, /* 10 (7) */
            xa2_StartEngine,          /* 11 StartEngine(1) */
            xa2_StopEngine,           /* 12 StopEngine(1) */
            xa2_CommitChanges,        /* 13 CommitChanges(2) */
            xa2_GetPerformanceData,   /* 14 (2) */
            xa_dbg_cfg,               /* 15 SetDebugConfiguration(3) */
        };
        g_vtbl_xaudio2 = dw8_com_build_vtable("IXAudio2", names, fns, 16);
    }
    uint32_t obj = alloc_xa2_com_obj(g_vtbl_xaudio2);
#ifdef DW8_ENABLE_FAUDIO
    if (dw8_faudio_engine_create(obj) != 0) {
        fprintf(stderr, "[xaudio2] WARNING: FAudio creation failed for 0x%08X\n", obj);
        free_xa2_com_obj(obj);
        return 0u;
    }
#else
    fprintf(stderr, "[xaudio2] Created synthetic IXAudio2 0x%08X\n", obj);
#endif
    return obj;
}

void dw8_xaudio2_shutdown(void) {
#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_shutdown();
#endif
    pthread_mutex_lock(&g_xa2_lock);
    g_vtbl_xaudio2 = 0u;
    g_vtbl_voice   = 0u;
    g_vtbl_xapo    = 0u;
    g_xa2_free_count = 0u;
    memset(g_xa2_freelist, 0, sizeof(g_xa2_freelist));
    pthread_mutex_unlock(&g_xa2_lock);
}

void dw8_xaudio2_print_stats(void) {
#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_print_stats();
#else
    fprintf(stderr, "[xaudio2] Stats: headless stub mode (FAudio disabled)\n");
#endif
}
