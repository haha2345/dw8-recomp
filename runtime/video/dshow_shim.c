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
static const dw8_guid_t kIID_IFileSourceFilter = {
    0x56a868a6u, 0x0ad4u, 0x11ceu, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}
};

static uint32_t g_vtbl_graph   = 0;
static uint32_t g_vtbl_mctrl   = 0;
static uint32_t g_vtbl_mevent  = 0;
static uint32_t g_vtbl_mseek   = 0;
static uint32_t g_vtbl_audio   = 0;
static uint32_t g_vtbl_wmasf   = 0;
static uint32_t g_vtbl_fsf     = 0;
static uint32_t g_vtbl_pin     = 0;

/* Track playback state so EC_COMPLETE fires a few polls AFTER IMediaControl::Run() */
static uint32_t g_dshow_state            = 0; /* 0=Stopped, 1=Paused, 2=Running */
static int      g_dshow_complete_cd      = 0; /* >1: running, ==1: fire EC_COMPLETE, 0: idle */

static void ds_addref(CPU *c)  { DW8_RET_STDCALL(c, 1, 2u); }
static void ds_release(CPU *c) { DW8_RET_STDCALL(c, 1, 1u); }

static void ds_generic_qi(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), ppv = DW8_ARG(c, 2);
    if (ppv) wr32(ppv, self);
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

static void mctrl_Run(CPU *c) {
    g_dshow_state = 2u; /* State_Running */
    g_dshow_complete_cd = 2; /* Poll #1 stays Running so movie loop enters update; Poll #2 fires EC_COMPLETE */
    DW8_RET_STDCALL(c, 1, DW8_S_OK);
}

static void mctrl_Pause(CPU *c) {
    g_dshow_state = 1u; /* State_Paused */
    DW8_RET_STDCALL(c, 1, DW8_S_OK);
}

static void mctrl_Stop(CPU *c) {
    g_dshow_state = 0u; /* State_Stopped */
    g_dshow_complete_cd = 0;
    DW8_RET_STDCALL(c, 1, DW8_S_OK);
}

/* IMediaControl::GetState (10): (this, msTimeout, pfs) */
static void mctrl_GetState(CPU *c) {
    uint32_t pfs = DW8_ARG(c, 2);
    if (pfs) wr32(pfs, g_dshow_state);
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

/* IMediaEvent::GetEvent (8): (this, lEventCode, lParam1, lParam2, msTimeout) */
static void mevent_GetEvent(CPU *c) {
    uint32_t pcode = DW8_ARG(c, 1), p1 = DW8_ARG(c, 2), p2 = DW8_ARG(c, 3);
    if (g_dshow_complete_cd > 1) {
        g_dshow_complete_cd--;
        DW8_RET_STDCALL(c, 5, 0x80004004u); /* E_ABORT: still playing */
        return;
    }
    if (g_dshow_complete_cd == 1) {
        g_dshow_complete_cd = 0;
        g_dshow_state = 0u;
        if (pcode) wr32(pcode, 1u); /* EC_COMPLETE */
        if (p1) wr32(p1, 0u);
        if (p2) wr32(p2, 0u);
        DW8_RET_STDCALL(c, 5, DW8_S_OK);
        return;
    }
    DW8_RET_STDCALL(c, 5, 0x80004004u); /* E_ABORT: no pending event */
}

/* IMediaEvent::WaitForCompletion (9): (this, msTimeout, pEvCode) -> EC_COMPLETE (1) */
static void mevent_WaitForCompletion(CPU *c) {
    uint32_t pcode = DW8_ARG(c, 2);
    if (pcode) wr32(pcode, 1u); /* EC_COMPLETE */
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

/* IMediaSeeking::GetCapabilities (3): (this, pCapabilities) */
static void mseek_GetCapabilities(CPU *c) {
    uint32_t p = DW8_ARG(c, 1);
    if (p) wr32(p, 0x000001FFu);
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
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
        mctrl_Run,     /* 7  Run(1) */
        mctrl_Pause,   /* 8  Pause(1) */
        mctrl_Stop,    /* 9  Stop(1) */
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
        mseek_GetCapabilities,   /* 3  GetCapabilities(2) */
        ds_ok_2, ds_ok_2, ds_ok_2, ds_ok_2, ds_ok_2, ds_ok_2,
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
    g_dshow_state = 0u;
    g_dshow_complete_cd = 0;
    uint32_t obj = alloc_dshow_obj(g_vtbl_graph);
    fprintf(stderr, "[dshow] Created synthetic IGraphBuilder 0x%08X (skip stub)\n", obj);
    return obj;
}

static uint32_t get_pin_vtbl(void) {
    if (g_vtbl_pin) return g_vtbl_pin;
    static const dw8_shim_fn fns[18] = {
        ds_generic_qi, ds_addref, ds_release,
        ds_ok_3, /* 3  Connect(3) */
        ds_ok_3, /* 4  ReceiveConnection(3) */
        ds_ok_1, /* 5  Disconnect(1) */
        ds_ok_2, /* 6  ConnectedTo(2) */
        ds_ok_2, /* 7  ConnectionMediaType(2) */
        ds_ok_2, /* 8  QueryPinInfo(2) */
        ds_ok_2, /* 9  QueryDirection(2) */
        ds_ok_2, /* 10 QueryId(2) */
        ds_ok_2, /* 11 QueryAccept(2) */
        ds_ok_2, /* 12 EnumMediaTypes(2) */
        ds_ok_3, /* 13 QueryInternalConnections(3) */
        ds_ok_1, /* 14 EndOfStream(1) */
        ds_ok_1, /* 15 BeginFlush(1) */
        ds_ok_1, /* 16 EndFlush(1) */
        ds_ok_6, /* 17 NewSegment(6) */
    };
    g_vtbl_pin = dw8_com_build_vtable("IPin", NULL, fns, 18);
    return g_vtbl_pin;
}

static uint32_t get_fsf_vtbl(void) {
    if (g_vtbl_fsf) return g_vtbl_fsf;
    static const dw8_shim_fn fns[5] = {
        ds_generic_qi, ds_addref, ds_release,
        ds_ok_3, /* 3  Load(this, pszFileName, pmt) */
        ds_ok_3, /* 4  GetCurFile(this, ppszFileName, pmt) */
    };
    g_vtbl_fsf = dw8_com_build_vtable("IFileSourceFilter", NULL, fns, 5);
    return g_vtbl_fsf;
}

static void wmasf_QueryInterface(CPU *c) {
    uint32_t self    = DW8_ARG(c, 0);
    uint32_t riid_va = DW8_ARG(c, 1);
    uint32_t ppv     = DW8_ARG(c, 2);
    if (!ppv) { DW8_RET_STDCALL(c, 3, DW8_E_POINTER); return; }

    dw8_guid_t riid;
    dw8_read_guid(riid_va, &riid);
    if (dw8_guid_eq(&riid, &kIID_IFileSourceFilter)) {
        wr32(ppv, alloc_dshow_obj(get_fsf_vtbl()));
    } else {
        wr32(ppv, self);
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

/* IBaseFilter::FindPin (11): (this, Id, ppPin) */
static void wmasf_FindPin(CPU *c) {
    uint32_t ppPin = DW8_ARG(c, 2);
    if (ppPin) wr32(ppPin, alloc_dshow_obj(get_pin_vtbl()));
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

uint32_t dw8_dshow_create_wmasf_reader(const dw8_guid_t *riid) {
    (void)riid;
    if (!g_vtbl_wmasf) {
        static const dw8_shim_fn fns[15] = {
            wmasf_QueryInterface, ds_addref, ds_release,
            ds_ok_2,       /* 3  GetClassID(2) */
            ds_ok_1,       /* 4  Stop(1) */
            ds_ok_1,       /* 5  Pause(1) */
            ds_ok_3,       /* 6  Run(this, tStart_lo, tStart_hi) */
            ds_ok_3,       /* 7  GetState(3) */
            ds_ok_2,       /* 8  SetSyncSource(2) */
            ds_ok_2,       /* 9  GetSyncSource(2) */
            ds_ok_2,       /* 10 EnumPins(2) */
            wmasf_FindPin, /* 11 FindPin(3) */
            ds_ok_2,       /* 12 QueryFilterInfo(2) */
            ds_ok_3,       /* 13 JoinFilterGraph(3) */
            ds_ok_2,       /* 14 QueryVendorInfo(2) */
        };
        g_vtbl_wmasf = dw8_com_build_vtable("WMAsfReader", NULL, fns, 15);
    }
    uint32_t obj = alloc_dshow_obj(g_vtbl_wmasf);
    fprintf(stderr, "[dshow] Created synthetic WMAsfReader 0x%08X (skip stub)\n", obj);
    return obj;
}
