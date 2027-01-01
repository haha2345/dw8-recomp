/*
 * runtime/core/dw8_stub_tracker.h
 *
 * Atomic Win32 / D3D9 / COM stub hit counter, risk tier table, and
 * high_risk_hits == 0 exit verification gate (Stage 1b M1b.1).
 *
 * Compiled WITH -ffixed-x28 inside dw8_runtime; callers outside dw8_runtime
 * (e.g., Android jni_bridge.cpp) MUST invoke through X28Call(...).
 */
#ifndef DW8_RECOMP_STUB_TRACKER_H
#define DW8_RECOMP_STUB_TRACKER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    DW8_STUB_RISK_BENIGN = 0,
    DW8_STUB_RISK_LOW    = 1,
    DW8_STUB_RISK_HIGH   = 2
} dw8_stub_risk_t;

typedef enum {
    /* --- HIGH RISK: must remain 0 during gameplay & verification --- */
    DW8_STUB_DISPATCH_UNRESOLVED_IMPORT = 0,
    DW8_STUB_DISPATCH_NULL_COM_HANDLER,
    DW8_STUB_USER32_MESSAGEBOX_A,
    DW8_STUB_USER32_MESSAGEBOX_W,
    DW8_STUB_WINMM_TIME_SET_EVENT,
    DW8_STUB_D3D9DEV_CREATE_ADDITIONAL_SWAP_CHAIN,
    DW8_STUB_D3D9DEV_GET_SWAP_CHAIN,
    DW8_STUB_D3D9DEV_GET_FRONT_BUFFER_DATA,
    DW8_STUB_D3D9DEV_MULTIPLY_TRANSFORM,
    DW8_STUB_D3D9DEV_SET_MATERIAL,
    DW8_STUB_D3D9DEV_GET_MATERIAL,
    DW8_STUB_D3D9DEV_SET_LIGHT,
    DW8_STUB_D3D9DEV_GET_LIGHT,
    DW8_STUB_D3D9DEV_LIGHT_ENABLE,
    DW8_STUB_D3D9DEV_GET_LIGHT_ENABLE,
    DW8_STUB_D3D9DEV_PROCESS_VERTICES,
    DW8_STUB_D3D9DEV_DRAW_RECT_PATCH,
    DW8_STUB_D3D9DEV_DRAW_TRI_PATCH,
    DW8_STUB_D3D9DEV_DELETE_PATCH,
    DW8_STUB_D3D9SURF_GET_DC,
    DW8_STUB_D3D9SURF_RELEASE_DC,

    /* --- LOW / MEDIUM RISK: counted & logged once on first hit --- */
    DW8_STUB_D3D9DEV_GET_NUMBER_OF_SWAP_CHAINS,
    DW8_STUB_D3D9DEV_GET_RASTER_STATUS,
    DW8_STUB_D3D9DEV_SET_CLIP_STATUS,
    DW8_STUB_D3D9DEV_GET_CLIP_STATUS,
    DW8_STUB_D3D9DEV_SET_PALETTE_ENTRIES,
    DW8_STUB_D3D9DEV_GET_PALETTE_ENTRIES,
    DW8_STUB_D3D9DEV_SET_CURRENT_TEXTURE_PALETTE,
    DW8_STUB_D3D9DEV_GET_CURRENT_TEXTURE_PALETTE,
    DW8_STUB_XAUDIO2_IXAPO_STUB,
    DW8_STUB_DSHOW_MEDIACONTROL_STUB,
    DW8_STUB_DSHOW_MEDIAEVENTEX_STUB,
    DW8_STUB_DSHOW_MEDIASEEKING_STUB,
    DW8_STUB_DSHOW_GRAPHBUILDER_STUB,
    DW8_STUB_DSHOW_PIN_STUB,
    DW8_STUB_DSHOW_FILESOURCE_GET_CUR_FILE,
    DW8_STUB_DSHOW_WMASFREADER_STUB,
    DW8_STUB_DINPUT8_DEV_UNSUPPORTED_E_NOTIMPL,
    DW8_STUB_WINMM_TIME_KILL_EVENT,

    /* --- BENIGN / EXPECTED NO-OP: counted silently --- */
    DW8_STUB_D3D9_REGISTER_SOFTWARE_DEVICE,
    DW8_STUB_D3D9DEV_SET_CURSOR_PROPERTIES,
    DW8_STUB_D3D9DEV_SET_CURSOR_POSITION,
    DW8_STUB_D3D9DEV_SHOW_CURSOR,
    DW8_STUB_D3D9DEV_SET_DIALOG_BOX_MODE,
    DW8_STUB_D3D9DEV_SET_SW_VERTEX_PROCESSING,
    DW8_STUB_D3D9DEV_GET_SW_VERTEX_PROCESSING,
    DW8_STUB_D3D9DEV_SET_NPATCH_MODE,
    DW8_STUB_D3D9DEV_GET_NPATCH_MODE,
    DW8_STUB_D3D9RES_PRIVDATA_PRIORITY_PRELOAD,
    DW8_STUB_D3D9TEX_AUTOGEN_FILTER_TYPE,
    DW8_STUB_D3D9QUERY_STUB,
    DW8_STUB_D3D9SHADER_DECL_STUB,
    DW8_STUB_XAUDIO2_SET_DEBUG_CONFIG,
    DW8_STUB_DSHOW_IDISPATCH_STUB,
    DW8_STUB_DINPUT8_STUB,
    DW8_STUB_DINPUT8_DEV_STUB,
    DW8_STUB_DINPUT8_EFFECT_STUB,
    DW8_STUB_USER32_CHROME_NOOP,
    DW8_STUB_GDI32_GET_STOCK_OBJECT,
    DW8_STUB_WINMM_TIME_BEGIN_PERIOD,
    DW8_STUB_WINMM_TIME_END_PERIOD,
    DW8_STUB_OLE32_COINIT_NOOP,
    DW8_STUB_STEAM_API_RET0,
    DW8_STUB_STEAM_API_RET1,
    DW8_STUB_OFFLINE_NET_REJECT,

    DW8_STUB_ID_COUNT
} dw8_stub_id_t;

void        dw8_stub_reset(void);
void        dw8_stub_hit(dw8_stub_id_t id, uint32_t caller_eip);
int         dw8_stub_hit_by_name(const char *canonical_name, uint32_t caller_eip);
uint64_t    dw8_stub_get_tier_hits(dw8_stub_risk_t tier);
uint64_t    dw8_stub_get_high_risk_hits(void);
uint64_t    dw8_stub_get_hits(dw8_stub_id_t id, uint32_t *out_first_caller_eip);
const char *dw8_stub_get_name(dw8_stub_id_t id);
dw8_stub_risk_t dw8_stub_get_risk(dw8_stub_id_t id);
int         dw8_stub_write_report_json(const char *path);
int         dw8_stub_verify_and_report_exit(void);

/* Safe guest return-address helper for x86-32 shim handlers (reads [ESP]) */
#define DW8_STUB_CALLER_EIP(c) \
    (((c) && g_dw8_mem_base && (c)->esp >= DW8_STACK_BASE && \
      (c)->esp + 4u <= DW8_STACK_END) ? rd32((c)->esp) : ((c) ? (c)->eip : 0u))

#ifdef __cplusplus
}
#endif

#endif /* DW8_RECOMP_STUB_TRACKER_H */
