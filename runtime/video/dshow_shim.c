/*
 * runtime/video/dshow_shim.c
 *
 * Stage-1 DirectShow skip stub (IGraphBuilder, IMediaControl, IMediaEvent/Ex,
 * IMediaSeeking, IBasicAudio, and WMAsfReader IBaseFilter/IFileSourceFilter).
 * Reports EC_COMPLETE so cutscene movie playback completes immediately.
 */
#include "../core/dispatch.h"
#include "../core/mem.h"
#include "../win32/win32_common.h"

#include <stdio.h>
#include <string.h>

#define DEF_DS_OK(N) static void ds_ok_##N(CPU *c) { DW8_RET_STDCALL(c, N, DW8_S_OK); }
DEF_DS_OK(1) DEF_DS_OK(2) DEF_DS_OK(3) DEF_DS_OK(4) DEF_DS_OK(5) DEF_DS_OK(6) DEF_DS_OK(9)
#undef DEF_DS_OK

/* DirectShow IIDs */
static const dw8_guid_t kIID_IMediaControl = {
    0x56a868b1u, 0x0ad4u, 0x11ceu, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}
};
static const dw8_guid_t kIID_IMediaEvent = {
    0x56a868b6u, 0x0ad4u, 0x11ceu, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}
};
static const dw8_guid_t kIID_IMediaEventEx = {
    0x56a868c0u, 0x0ad4u, 0x11ceu, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}
};
static const dw8_guid_t kIID_IMediaSeeking = {
    0x36b73880u, 0xc2c8u, 0x11cfu, {0x8b, 0x46, 0x00, 0x80, 0x5f, 0x6c, 0xef, 0x60}
};
static const dw8_guid_t kIID_IBasicAudio = {
    0x56a868b3u, 0x0ad4u, 0x11ceu, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}
};

static uint32_t g_vtbl_graph   = 0;
static uint32_t g_vtbl_mctrl   = 0;
static uint32_t g_vtbl_mevent  = 0;
static uint32_t g_vtbl_mseek   = 0;
static uint32_t g_vtbl_audio   = 0;
static uint32_t g_vtbl_wmasf   = 0;

static void ds_addref(CPU *c)  { DW8_RET_STDCALL(c, 1, 2u); }
static void ds_release(CPU *c) { DW8_RET_STDCALL(c, 1, 1u); }

static void ds_generic_qi(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), ppv = DW8_ARG(c, 2);
    if (ppv) wr32(ppv, self);
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

/* IMediaControl::GetState (10): (this, msTimeout, pfs) -> State_Stopped (0) */
static void mctrl_GetState(CPU *c) {
    uint32_t pfs = DW8_ARG(c, 2);
    if (pfs) wr32(pfs, 0u);
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

/* IMediaEvent::GetEvent (8): (this, lEventCode, lParam1, lParam2, msTimeout) -> EC_COMPLETE (1) */
static void mevent_GetEvent(CPU *c) {
    uint32_t pcode = DW8_ARG(c, 1), p1 = DW8_ARG(c, 2), p2 = DW8_ARG(c, 3);
    if (pcode) wr32(pcode, 1u); /* EC_COMPLETE */
    if (p1) wr32(p1, 0u);
    if (p2) wr32(p2, 0u);
    DW8_RET_STDCALL(c, 5, DW8_S_OK);
}

/* IMediaEvent::WaitForCompletion (9): (this, msTimeout, pEvCode) -> EC_COMPLETE (1) */
static void mevent_WaitForCompletion(CPU *c) {
    uint32_t pcode = DW8_ARG(c, 2);
    if (pcode) wr32(pcode, 1u); /* EC_COMPLETE */
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

/* IMediaSeeking::GetDuration / GetCurrentPosition / GetStopPosition -> 0 */
static void mseek_Get64(CPU *c) {
    uint32_t p = DW8_ARG(c, 1);
    if (p) wr64(p, 0ull);
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static uint32_t alloc_dshow_obj(uint32_t vtbl) {
    uint32_t o = dw8_com_alloc(16u);
    wr32(o, vtbl);
    return o;
}

static uint32_t get_mctrl_vtbl(void) {
    if (g_vtbl_mctrl) return g_vtbl_mctrl;
    static const dw8_shim_fn fns[16] = {
        ds_generic_qi, ds_addref, ds_release,
        ds_ok_2, ds_ok_4, ds_ok_6, ds_ok_9, /* IDispatch (3..6) */
        ds_ok_1,       /* 7  Run(1) */
        ds_ok_1,       /* 8  Pause(1) */
        ds_ok_1,       /* 9  Stop(1) */
        mctrl_GetState,/* 10 GetState(3) */
        ds_ok_2,       /* 11 RenderFile(2) */
        ds_ok_3,       /* 12 AddSourceFilter(3) */
        ds_ok_2,       /* 13 get_FilterCollection(2) */
        ds_ok_2,       /* 14 get_RegFilterCollection(2) */
        ds_ok_1,       /* 15 StopWhenReady(1) */
    };
    g_vtbl_mctrl = dw8_com_build_vtable("IMediaControl", NULL, fns, 16);
    return g_vtbl_mctrl;
}

static uint32_t get_mevent_vtbl(void) {
    if (g_vtbl_mevent) return g_vtbl_mevent;
    static const dw8_shim_fn fns[16] = {
        ds_generic_qi, ds_addref, ds_release,
        ds_ok_2, ds_ok_4, ds_ok_6, ds_ok_9,
        ds_ok_2,                 /* 7  GetEventHandle(2) */
        mevent_GetEvent,         /* 8  GetEvent(5) */
        mevent_WaitForCompletion,/* 9  WaitForCompletion(3) */
        ds_ok_2,                 /* 10 CancelDefaultHandling(2) */
        ds_ok_2,                 /* 11 RestoreDefaultHandling(2) */
        ds_ok_4,                 /* 12 FreeEventParams(4) */
        ds_ok_4,                 /* 13 SetNotifyWindow(4) */
        ds_ok_2,                 /* 14 SetNotifyFlags(2) */
        ds_ok_2,                 /* 15 GetNotifyFlags(2) */
    };
    g_vtbl_mevent = dw8_com_build_vtable("IMediaEventEx", NULL, fns, 16);
    return g_vtbl_mevent;
}

static uint32_t get_mseek_vtbl(void) {
    if (g_vtbl_mseek) return g_vtbl_mseek;
    static const dw8_shim_fn fns[21] = {
        ds_generic_qi, ds_addref, ds_release,
        ds_ok_2, ds_ok_2, ds_ok_2, ds_ok_2, ds_ok_2, ds_ok_2, ds_ok_2,
        mseek_Get64,             /* 10 GetDuration(2) */
        mseek_Get64,             /* 11 GetStopPosition(2) */
        mseek_Get64,             /* 12 GetCurrentPosition(2) */
        ds_ok_5,                 /* 13 ConvertTimeFormat(5) */
        ds_ok_5,                 /* 14 SetPositions(5) */
        ds_ok_3,                 /* 15 GetPositions(3) */
        ds_ok_3,                 /* 16 GetAvailable(3) */
        ds_ok_3,                 /* 17 SetRate(3) */
        ds_ok_2,                 /* 18 GetRate(2) */
        ds_ok_2,                 /* 19 GetPreroll(2) */
        ds_ok_2,                 /* 20 pad */
    };
    g_vtbl_mseek = dw8_com_build_vtable("IMediaSeeking", NULL, fns, 21);
    return g_vtbl_mseek;
}

static uint32_t get_audio_vtbl(void) {
    if (g_vtbl_audio) return g_vtbl_audio;
    static const dw8_shim_fn fns[11] = {
        ds_generic_qi, ds_addref, ds_release,
        ds_ok_2, ds_ok_4, ds_ok_6, ds_ok_9,
        ds_ok_2, ds_ok_2, ds_ok_2, ds_ok_2
    };
    g_vtbl_audio = dw8_com_build_vtable("IBasicAudio", NULL, fns, 11);
    return g_vtbl_audio;
}

static void graph_QueryInterface(CPU *c) {
    uint32_t self    = DW8_ARG(c, 0);
    uint32_t riid_va = DW8_ARG(c, 1);
    uint32_t ppv     = DW8_ARG(c, 2);
    if (!ppv) { DW8_RET_STDCALL(c, 3, DW8_E_POINTER); return; }

    dw8_guid_t riid;
    dw8_read_guid(riid_va, &riid);

    uint32_t out = self;
    if (dw8_guid_eq(&riid, &kIID_IMediaControl)) {
        out = alloc_dshow_obj(get_mctrl_vtbl());
    } else if (dw8_guid_eq(&riid, &kIID_IMediaEvent) || dw8_guid_eq(&riid, &kIID_IMediaEventEx)) {
        out = alloc_dshow_obj(get_mevent_vtbl());
    } else if (dw8_guid_eq(&riid, &kIID_IMediaSeeking)) {
        out = alloc_dshow_obj(get_mseek_vtbl());
    } else if (dw8_guid_eq(&riid, &kIID_IBasicAudio)) {
        out = alloc_dshow_obj(get_audio_vtbl());
    }
    wr32(ppv, out);
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

uint32_t dw8_dshow_create_filter_graph(const dw8_guid_t *riid) {
    (void)riid;
    if (!g_vtbl_graph) {
        static const dw8_shim_fn fns[18] = {
            graph_QueryInterface, ds_addref, ds_release,
            /* IFilterGraph (3..9) */
            ds_ok_3, /* 3  AddFilter(3) */
            ds_ok_2, /* 4  RemoveFilter(2) */
            ds_ok_2, /* 5  EnumFilters(2) */
            ds_ok_3, /* 6  FindFilterByName(3) */
            ds_ok_4, /* 7  ConnectDirect(4) */
            ds_ok_2, /* 8  Reconnect(2) */
            ds_ok_2, /* 9  Disconnect(2) */
            ds_ok_1, /* 10 SetDefaultSyncSource(1) */
            /* IGraphBuilder (11..17) */
            ds_ok_3, /* 11 Connect(3) */
            ds_ok_2, /* 12 Render(2) */
            ds_ok_3, /* 13 RenderFile(3) */
            ds_ok_4, /* 14 AddSourceFilter(4) */
            ds_ok_2, /* 15 SetLogFile(2) */
            ds_ok_1, /* 16 Abort(1) */
            ds_ok_1, /* 17 ShouldOperationContinue(1) */
        };
        g_vtbl_graph = dw8_com_build_vtable("IGraphBuilder", NULL, fns, 18);
    }
    uint32_t obj = alloc_dshow_obj(g_vtbl_graph);
    fprintf(stderr, "[dshow] Created synthetic IGraphBuilder 0x%08X (skip stub)\n", obj);
    return obj;
}

uint32_t dw8_dshow_create_wmasf_reader(const dw8_guid_t *riid) {
    (void)riid;
    if (!g_vtbl_wmasf) {
        static const dw8_shim_fn fns[16] = {
            ds_generic_qi, ds_addref, ds_release,
            ds_ok_2, ds_ok_1, ds_ok_1, ds_ok_3, ds_ok_3,
            ds_ok_2, ds_ok_2, ds_ok_2, ds_ok_3, ds_ok_3,
            ds_ok_3, ds_ok_2, ds_ok_3
        };
        g_vtbl_wmasf = dw8_com_build_vtable("WMAsfReader", NULL, fns, 16);
    }
    uint32_t obj = alloc_dshow_obj(g_vtbl_wmasf);
    fprintf(stderr, "[dshow] Created synthetic WMAsfReader 0x%08X (skip stub)\n", obj);
    return obj;
}
