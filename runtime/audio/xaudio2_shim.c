/*
 * runtime/audio/xaudio2_shim.c
 *
 * Stage-1 XAudio2 2.7 COM stub (IXAudio2 + IXAudio2SourceVoice / Submix /
 * MasteringVoice) with exact __stdcall vtable layouts.
 */
#include "../core/dispatch.h"
#include "../core/mem.h"
#include "../win32/win32_common.h"

#include <stdio.h>
#include <string.h>

#define DEF_XA_OK(N) static void xa_ok_##N(CPU *c) { DW8_RET_STDCALL(c, N, DW8_S_OK); }
DEF_XA_OK(1) DEF_XA_OK(2) DEF_XA_OK(3) DEF_XA_OK(4) DEF_XA_OK(5) DEF_XA_OK(6)
#undef DEF_XA_OK

static uint32_t g_vtbl_xaudio2 = 0;
static uint32_t g_vtbl_voice   = 0;
static uint32_t g_vtbl_xapo    = 0;

/* --- IXAPO / IXAPOParameters (AudioVolumeMeter / AudioReverb) --- */
static void xapo_QueryInterface(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), ppv = DW8_ARG(c, 2);
    if (ppv) wr32(ppv, self);
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void xapo_AddRef(CPU *c)  { DW8_RET_STDCALL(c, 1, 2u); }
static void xapo_Release(CPU *c) { DW8_RET_STDCALL(c, 1, 1u); }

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
    uint32_t obj = dw8_com_alloc(16u);
    wr32(obj, get_xapo_vtbl());
    fprintf(stderr, "[xaudio2] Created synthetic XAPO (%s) 0x%08X\n",
            kind ? kind : "unknown", obj);
    return obj;
}

static void voice_GetEffectState(CPU *c) {
    uint32_t pen = DW8_ARG(c, 2);
    if (pen) wr32(pen, 1u);
    DW8_RET_STDCALL_VOID(c, 3);
}

/* --- IXAudio2Voice / IXAudio2SourceVoice (does NOT inherit IUnknown!) --- */
static void voice_GetVoiceDetails(CPU *c) {
    uint32_t det = DW8_ARG(c, 1);
    if (det) {
        wr32(det + 0, 0u);     /* CreationFlags */
        wr32(det + 4, 2u);     /* InputChannels */
        wr32(det + 8, 48000u); /* InputSampleRate */
    }
    DW8_RET_STDCALL_VOID(c, 2);
}

static void voice_GetVolume(CPU *c) {
    uint32_t pvol = DW8_ARG(c, 1);
    if (pvol) wrf32(pvol, 1.0);
    DW8_RET_STDCALL_VOID(c, 2);
}

static void voice_GetState(CPU *c) {
    uint32_t pstate = DW8_ARG(c, 1);
    if (pstate) memset(DW8_PTR(pstate), 0, 16); /* BuffersQueued = 0 */
    DW8_RET_STDCALL_VOID(c, 2);
}

static void voice_GetFrequencyRatio(CPU *c) {
    uint32_t pr = DW8_ARG(c, 1);
    if (pr) wrf32(pr, 1.0);
    DW8_RET_STDCALL_VOID(c, 2);
}

static uint32_t get_voice_vtbl(void) {
    if (g_vtbl_voice) return g_vtbl_voice;
    static const dw8_shim_fn fns[29] = {
        voice_GetVoiceDetails,   /* 0  GetVoiceDetails(2) */
        xa_ok_2,                 /* 1  SetOutputVoices(2) */
        xa_ok_2,                 /* 2  SetEffectChain(2) */
        xa_ok_3,                 /* 3  EnableEffect(3) */
        xa_ok_3,                 /* 4  DisableEffect(3) */
        voice_GetEffectState,    /* 5  GetEffectState(3) */
        xa_ok_5,                 /* 6  SetEffectParameters(5) */
        xa_ok_4,                 /* 7  GetEffectParameters(4) */
        xa_ok_3,                 /* 8  SetFilterParameters(3) */
        xa_ok_2,                 /* 9  GetFilterParameters(2) */
        xa_ok_4,                 /* 10 SetOutputFilterParameters(4) */
        xa_ok_3,                 /* 11 GetOutputFilterParameters(3) */
        xa_ok_3,                 /* 12 SetVolume(3) */
        voice_GetVolume,         /* 13 GetVolume(2) */
        xa_ok_4,                 /* 14 SetChannelVolumes(4) */
        xa_ok_3,                 /* 15 GetChannelVolumes(3) */
        xa_ok_6,                 /* 16 SetOutputMatrix(6) */
        xa_ok_5,                 /* 17 GetOutputMatrix(5) */
        xa_ok_1,                 /* 18 DestroyVoice(1) */
        /* IXAudio2SourceVoice extensions */
        xa_ok_3,                 /* 19 Start(3) */
        xa_ok_3,                 /* 20 Stop(3) */
        xa_ok_3,                 /* 21 SubmitSourceBuffer(3) */
        xa_ok_1,                 /* 22 FlushSourceBuffers(1) */
        xa_ok_1,                 /* 23 Discontinuity(1) */
        xa_ok_2,                 /* 24 ExitLoop(2) */
        voice_GetState,          /* 25 GetState(2) */
        xa_ok_3,                 /* 26 SetFrequencyRatio(3) */
        voice_GetFrequencyRatio, /* 27 GetFrequencyRatio(2) */
        xa_ok_2,                 /* 28 SetSourceSampleRate(2) */
    };
    g_vtbl_voice = dw8_com_build_vtable("IXAudio2Voice", NULL, fns, 29);
    return g_vtbl_voice;
}

static uint32_t alloc_voice(void) {
    uint32_t obj = dw8_com_alloc(16u);
    wr32(obj, get_voice_vtbl());
    return obj;
}

/* --- IXAudio2 (16 methods) --- */
static void xa2_QueryInterface(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), ppv = DW8_ARG(c, 2);
    if (ppv) wr32(ppv, self);
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void xa2_AddRef(CPU *c)  { DW8_RET_STDCALL(c, 1, 2u); }
static void xa2_Release(CPU *c) { DW8_RET_STDCALL(c, 1, 1u); }

static void xa2_GetDeviceCount(CPU *c) {
    uint32_t pcnt = DW8_ARG(c, 1);
    if (pcnt) wr32(pcnt, 1u);
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static void xa2_GetDeviceDetails(CPU *c) {
    uint32_t det = DW8_ARG(c, 2);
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
}

static void xa2_CreateSourceVoice(CPU *c) {
    uint32_t pp = DW8_ARG(c, 1);
    if (pp) wr32(pp, alloc_voice());
    DW8_RET_STDCALL(c, 8, DW8_S_OK);
}

static void xa2_CreateSubmixVoice(CPU *c) {
    uint32_t pp = DW8_ARG(c, 1);
    if (pp) wr32(pp, alloc_voice());
    DW8_RET_STDCALL(c, 8, DW8_S_OK);
}

static void xa2_CreateMasteringVoice(CPU *c) {
    uint32_t pp = DW8_ARG(c, 1);
    if (pp) wr32(pp, alloc_voice());
    DW8_RET_STDCALL(c, 7, DW8_S_OK);
}

static void xa2_GetPerformanceData(CPU *c) {
    uint32_t p = DW8_ARG(c, 1);
    if (p) memset(DW8_PTR(p), 0, 64);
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
            xa_ok_3,                  /* 5  Initialize(3) */
            xa_ok_2,                  /* 6  RegisterForCallbacks(2) */
            xa_ok_2,                  /* 7  UnregisterForCallbacks(2) */
            xa2_CreateSourceVoice,    /* 8  (8) */
            xa2_CreateSubmixVoice,    /* 9  (8) */
            xa2_CreateMasteringVoice, /* 10 (7) */
            xa_ok_1,                  /* 11 StartEngine(1) */
            xa_ok_1,                  /* 12 StopEngine(1) */
            xa_ok_2,                  /* 13 CommitChanges(2) */
            xa2_GetPerformanceData,   /* 14 (2) */
            xa_ok_3,                  /* 15 SetDebugConfiguration(3) */
        };
        g_vtbl_xaudio2 = dw8_com_build_vtable("IXAudio2", names, fns, 16);
    }
    uint32_t obj = dw8_com_alloc(16u);
    wr32(obj, g_vtbl_xaudio2);
    fprintf(stderr, "[xaudio2] Created synthetic IXAudio2 0x%08X\n", obj);
    return obj;
}
