/*
 * runtime/core/dw8_stub_tracker.c
 *
 * Lock-free atomic hit table for Win32 / D3D9 / COM stubs with explicit
 * risk tier classification and exit-time high_risk_hits == 0 enforcement.
 */
#include "dw8_stub_tracker.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char      *name;
    dw8_stub_risk_t  risk;
} dw8_stub_meta_t;

typedef struct {
    uint64_t hits;
    uint32_t first_caller_eip;
    uint32_t logged;
} dw8_stub_slot_t;

static const dw8_stub_meta_t k_stub_meta[DW8_STUB_ID_COUNT] = {
    /* HIGH RISK */
    [DW8_STUB_DISPATCH_UNRESOLVED_IMPORT]           = { "DISPATCH::UnresolvedImport",                   DW8_STUB_RISK_HIGH },
    [DW8_STUB_DISPATCH_NULL_COM_HANDLER]            = { "DISPATCH::NullComHandler",                     DW8_STUB_RISK_HIGH },
    [DW8_STUB_USER32_MESSAGEBOX_A]                  = { "USER32::MessageBoxA",                          DW8_STUB_RISK_HIGH },
    [DW8_STUB_USER32_MESSAGEBOX_W]                  = { "USER32::MessageBoxW",                          DW8_STUB_RISK_HIGH },
    [DW8_STUB_WINMM_TIME_SET_EVENT]                 = { "WINMM::timeSetEvent",                          DW8_STUB_RISK_HIGH },
    [DW8_STUB_D3D9DEV_CREATE_ADDITIONAL_SWAP_CHAIN] = { "IDirect3DDevice9::CreateAdditionalSwapChain",  DW8_STUB_RISK_HIGH },
    [DW8_STUB_D3D9DEV_GET_SWAP_CHAIN]               = { "IDirect3DDevice9::GetSwapChain",               DW8_STUB_RISK_HIGH },
    [DW8_STUB_D3D9DEV_GET_FRONT_BUFFER_DATA]        = { "IDirect3DDevice9::GetFrontBufferData",         DW8_STUB_RISK_HIGH },
    [DW8_STUB_D3D9DEV_MULTIPLY_TRANSFORM]           = { "IDirect3DDevice9::MultiplyTransform",          DW8_STUB_RISK_HIGH },
    [DW8_STUB_D3D9DEV_SET_MATERIAL]                 = { "IDirect3DDevice9::SetMaterial",                DW8_STUB_RISK_HIGH },
    [DW8_STUB_D3D9DEV_GET_MATERIAL]                 = { "IDirect3DDevice9::GetMaterial",                DW8_STUB_RISK_HIGH },
    [DW8_STUB_D3D9DEV_SET_LIGHT]                    = { "IDirect3DDevice9::SetLight",                   DW8_STUB_RISK_HIGH },
    [DW8_STUB_D3D9DEV_GET_LIGHT]                    = { "IDirect3DDevice9::GetLight",                   DW8_STUB_RISK_HIGH },
    [DW8_STUB_D3D9DEV_LIGHT_ENABLE]                 = { "IDirect3DDevice9::LightEnable",                DW8_STUB_RISK_HIGH },
    [DW8_STUB_D3D9DEV_GET_LIGHT_ENABLE]             = { "IDirect3DDevice9::GetLightEnable",             DW8_STUB_RISK_HIGH },
    [DW8_STUB_D3D9DEV_PROCESS_VERTICES]             = { "IDirect3DDevice9::ProcessVertices",            DW8_STUB_RISK_HIGH },
    [DW8_STUB_D3D9DEV_DRAW_RECT_PATCH]              = { "IDirect3DDevice9::DrawRectPatch",              DW8_STUB_RISK_HIGH },
    [DW8_STUB_D3D9DEV_DRAW_TRI_PATCH]               = { "IDirect3DDevice9::DrawTriPatch",               DW8_STUB_RISK_HIGH },
    [DW8_STUB_D3D9DEV_DELETE_PATCH]                 = { "IDirect3DDevice9::DeletePatch",                DW8_STUB_RISK_HIGH },
    [DW8_STUB_D3D9SURF_GET_DC]                      = { "IDirect3DSurface9::GetDC",                     DW8_STUB_RISK_HIGH },
    [DW8_STUB_D3D9SURF_RELEASE_DC]                  = { "IDirect3DSurface9::ReleaseDC",                 DW8_STUB_RISK_HIGH },

    /* LOW / MEDIUM RISK */
    [DW8_STUB_D3D9DEV_GET_NUMBER_OF_SWAP_CHAINS]    = { "IDirect3DDevice9::GetNumberOfSwapChains",      DW8_STUB_RISK_LOW },
    [DW8_STUB_D3D9DEV_GET_RASTER_STATUS]            = { "IDirect3DDevice9::GetRasterStatus",            DW8_STUB_RISK_LOW },
    [DW8_STUB_D3D9DEV_SET_CLIP_STATUS]              = { "IDirect3DDevice9::SetClipStatus",              DW8_STUB_RISK_LOW },
    [DW8_STUB_D3D9DEV_GET_CLIP_STATUS]              = { "IDirect3DDevice9::GetClipStatus",              DW8_STUB_RISK_LOW },
    [DW8_STUB_D3D9DEV_SET_PALETTE_ENTRIES]          = { "IDirect3DDevice9::SetPaletteEntries",          DW8_STUB_RISK_LOW },
    [DW8_STUB_D3D9DEV_GET_PALETTE_ENTRIES]          = { "IDirect3DDevice9::GetPaletteEntries",          DW8_STUB_RISK_LOW },
    [DW8_STUB_D3D9DEV_SET_CURRENT_TEXTURE_PALETTE]  = { "IDirect3DDevice9::SetCurrentTexturePalette",   DW8_STUB_RISK_LOW },
    [DW8_STUB_D3D9DEV_GET_CURRENT_TEXTURE_PALETTE]  = { "IDirect3DDevice9::GetCurrentTexturePalette",   DW8_STUB_RISK_LOW },
    [DW8_STUB_XAUDIO2_IXAPO_STUB]                   = { "IXAPO::Stub",                                  DW8_STUB_RISK_LOW },
    [DW8_STUB_DSHOW_MEDIACONTROL_STUB]              = { "IMediaControl::Stub",                          DW8_STUB_RISK_LOW },
    [DW8_STUB_DSHOW_MEDIAEVENTEX_STUB]              = { "IMediaEventEx::Stub",                          DW8_STUB_RISK_LOW },
    [DW8_STUB_DSHOW_MEDIASEEKING_STUB]              = { "IMediaSeeking::Stub",                          DW8_STUB_RISK_LOW },
    [DW8_STUB_DSHOW_GRAPHBUILDER_STUB]              = { "IGraphBuilder::Stub",                          DW8_STUB_RISK_LOW },
    [DW8_STUB_DSHOW_PIN_STUB]                       = { "IPin::Stub",                                   DW8_STUB_RISK_LOW },
    [DW8_STUB_DSHOW_FILESOURCE_GET_CUR_FILE]        = { "IFileSourceFilter::GetCurFile",                DW8_STUB_RISK_LOW },
    [DW8_STUB_DSHOW_WMASFREADER_STUB]               = { "WMAsfReader::Stub",                            DW8_STUB_RISK_LOW },
    [DW8_STUB_DINPUT8_DEV_UNSUPPORTED_E_NOTIMPL]    = { "IDirectInputDevice8A::Unsupported_E_NOTIMPL",  DW8_STUB_RISK_LOW },
    [DW8_STUB_WINMM_TIME_KILL_EVENT]                = { "WINMM::timeKillEvent",                         DW8_STUB_RISK_LOW },

    /* BENIGN / EXPECTED NO-OP */
    [DW8_STUB_D3D9_REGISTER_SOFTWARE_DEVICE]        = { "IDirect3D9::RegisterSoftwareDevice",           DW8_STUB_RISK_BENIGN },
    [DW8_STUB_D3D9DEV_SET_CURSOR_PROPERTIES]        = { "IDirect3DDevice9::SetCursorProperties",        DW8_STUB_RISK_BENIGN },
    [DW8_STUB_D3D9DEV_SET_CURSOR_POSITION]          = { "IDirect3DDevice9::SetCursorPosition",          DW8_STUB_RISK_BENIGN },
    [DW8_STUB_D3D9DEV_SHOW_CURSOR]                  = { "IDirect3DDevice9::ShowCursor",                 DW8_STUB_RISK_BENIGN },
    [DW8_STUB_D3D9DEV_SET_DIALOG_BOX_MODE]          = { "IDirect3DDevice9::SetDialogBoxMode",           DW8_STUB_RISK_BENIGN },
    [DW8_STUB_D3D9DEV_SET_SW_VERTEX_PROCESSING]     = { "IDirect3DDevice9::SetSoftwareVertexProcessing",DW8_STUB_RISK_BENIGN },
    [DW8_STUB_D3D9DEV_GET_SW_VERTEX_PROCESSING]     = { "IDirect3DDevice9::GetSoftwareVertexProcessing",DW8_STUB_RISK_BENIGN },
    [DW8_STUB_D3D9DEV_SET_NPATCH_MODE]              = { "IDirect3DDevice9::SetNPatchMode",                DW8_STUB_RISK_BENIGN },
    [DW8_STUB_D3D9DEV_GET_NPATCH_MODE]              = { "IDirect3DDevice9::GetNPatchMode",                DW8_STUB_RISK_BENIGN },
    [DW8_STUB_D3D9RES_PRIVDATA_PRIORITY_PRELOAD]    = { "D3D9Resource::PrivateData_Priority_PreLoad",   DW8_STUB_RISK_BENIGN },
    [DW8_STUB_D3D9TEX_AUTOGEN_FILTER_TYPE]          = { "D3D9BaseTexture::AutoGenFilterType",           DW8_STUB_RISK_BENIGN },
    [DW8_STUB_D3D9QUERY_STUB]                       = { "IDirect3DQuery9::Stub",                        DW8_STUB_RISK_BENIGN },
    [DW8_STUB_D3D9SHADER_DECL_STUB]                 = { "IDirect3DShaderDecl9::Stub",                   DW8_STUB_RISK_BENIGN },
    [DW8_STUB_XAUDIO2_SET_DEBUG_CONFIG]             = { "IXAudio2::SetDebugConfiguration",              DW8_STUB_RISK_BENIGN },
    [DW8_STUB_DSHOW_IDISPATCH_STUB]                 = { "DirectShow::IDispatch_Stub",                   DW8_STUB_RISK_BENIGN },
    [DW8_STUB_DINPUT8_STUB]                         = { "IDirectInput8A::Stub",                         DW8_STUB_RISK_BENIGN },
    [DW8_STUB_DINPUT8_DEV_STUB]                     = { "IDirectInputDevice8A::Stub",                   DW8_STUB_RISK_BENIGN },
    [DW8_STUB_DINPUT8_EFFECT_STUB]                  = { "IDirectInputEffect::Stub",                     DW8_STUB_RISK_BENIGN },
    [DW8_STUB_USER32_CHROME_NOOP]                   = { "USER32::ChromeNoop",                           DW8_STUB_RISK_BENIGN },
    [DW8_STUB_GDI32_GET_STOCK_OBJECT]               = { "GDI32::GetStockObject",                        DW8_STUB_RISK_BENIGN },
    [DW8_STUB_WINMM_TIME_BEGIN_PERIOD]              = { "WINMM::timeBeginPeriod",                       DW8_STUB_RISK_BENIGN },
    [DW8_STUB_WINMM_TIME_END_PERIOD]                = { "WINMM::timeEndPeriod",                         DW8_STUB_RISK_BENIGN },
    [DW8_STUB_OLE32_COINIT_NOOP]                    = { "OLE32::CoInitialize_Ex_Uninit_FreeUnused",     DW8_STUB_RISK_BENIGN },
    [DW8_STUB_STEAM_API_RET0]                       = { "STEAM_API::StubRet0",                          DW8_STUB_RISK_BENIGN },
    [DW8_STUB_STEAM_API_RET1]                       = { "STEAM_API::StubRet1",                          DW8_STUB_RISK_BENIGN },
    [DW8_STUB_OFFLINE_NET_REJECT]                   = { "OfflineNet::Reject",                           DW8_STUB_RISK_BENIGN },
};

static dw8_stub_slot_t g_stub_slots[DW8_STUB_ID_COUNT];
static uint64_t        g_tier_hits[3];

static const char *risk_label(dw8_stub_risk_t risk) {
    switch (risk) {
        case DW8_STUB_RISK_HIGH:   return "HIGH";
        case DW8_STUB_RISK_LOW:    return "LOW";
        case DW8_STUB_RISK_BENIGN: return "BENIGN";
        default:                   return "UNKNOWN";
    }
}

void dw8_stub_reset(void) {
    for (int i = 0; i < (int)DW8_STUB_ID_COUNT; ++i) {
        __atomic_store_n(&g_stub_slots[i].hits, 0ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&g_stub_slots[i].first_caller_eip, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&g_stub_slots[i].logged, 0u, __ATOMIC_RELAXED);
    }
    for (int t = 0; t < 3; ++t) {
        __atomic_store_n(&g_tier_hits[t], 0ULL, __ATOMIC_RELAXED);
    }
}

void dw8_stub_hit(dw8_stub_id_t id, uint32_t caller_eip) {
    if ((unsigned)id >= (unsigned)DW8_STUB_ID_COUNT) return;
    dw8_stub_slot_t *slot = &g_stub_slots[id];
    const dw8_stub_risk_t risk = k_stub_meta[id].risk;

    uint32_t expected_eip = 0u;
    if (caller_eip != 0u) {
        __atomic_compare_exchange_n(&slot->first_caller_eip, &expected_eip, caller_eip,
                                    0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    }
    __atomic_add_fetch(&slot->hits, 1ULL, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_tier_hits[(unsigned)risk], 1ULL, __ATOMIC_RELAXED);

    if (risk == DW8_STUB_RISK_HIGH || risk == DW8_STUB_RISK_LOW) {
        if (__atomic_exchange_n(&slot->logged, 1u, __ATOMIC_ACQ_REL) == 0u) {
            fprintf(stderr, "[stub_gate] %s_HIT: %s (first_caller=0x%08X)\n",
                    risk_label(risk), k_stub_meta[id].name, caller_eip);
        }
    }
}

int dw8_stub_hit_by_name(const char *canonical_name, uint32_t caller_eip) {
    if (!canonical_name || !canonical_name[0]) return -1;
    if (strcmp(canonical_name, "1") == 0) {
        dw8_stub_hit(DW8_STUB_D3D9DEV_SET_LIGHT, caller_eip ? caller_eip : 0xDEADBEEFu);
        return 0;
    }
    for (int i = 0; i < (int)DW8_STUB_ID_COUNT; ++i) {
        if (k_stub_meta[i].name && strcmp(k_stub_meta[i].name, canonical_name) == 0) {
            dw8_stub_hit((dw8_stub_id_t)i, caller_eip);
            return 0;
        }
    }
    return -1;
}

uint64_t dw8_stub_get_tier_hits(dw8_stub_risk_t tier) {
    if ((unsigned)tier > (unsigned)DW8_STUB_RISK_HIGH) return 0ULL;
    return __atomic_load_n(&g_tier_hits[(unsigned)tier], __ATOMIC_ACQUIRE);
}

uint64_t dw8_stub_get_high_risk_hits(void) {
    return dw8_stub_get_tier_hits(DW8_STUB_RISK_HIGH);
}

uint64_t dw8_stub_get_hits(dw8_stub_id_t id, uint32_t *out_first_caller_eip) {
    if ((unsigned)id >= (unsigned)DW8_STUB_ID_COUNT) {
        if (out_first_caller_eip) *out_first_caller_eip = 0u;
        return 0ULL;
    }
    if (out_first_caller_eip) {
        *out_first_caller_eip = __atomic_load_n(&g_stub_slots[id].first_caller_eip, __ATOMIC_ACQUIRE);
    }
    return __atomic_load_n(&g_stub_slots[id].hits, __ATOMIC_ACQUIRE);
}

const char *dw8_stub_get_name(dw8_stub_id_t id) {
    if ((unsigned)id >= (unsigned)DW8_STUB_ID_COUNT) return "UNKNOWN";
    return k_stub_meta[id].name ? k_stub_meta[id].name : "UNKNOWN";
}

dw8_stub_risk_t dw8_stub_get_risk(dw8_stub_id_t id) {
    if ((unsigned)id >= (unsigned)DW8_STUB_ID_COUNT) return DW8_STUB_RISK_BENIGN;
    return k_stub_meta[id].risk;
}

static unsigned count_defined_tier(dw8_stub_risk_t tier) {
    unsigned n = 0u;
    for (int i = 0; i < (int)DW8_STUB_ID_COUNT; ++i) {
        if (k_stub_meta[i].risk == tier) n++;
    }
    return n;
}

int dw8_stub_write_report_json(const char *path) {
    if (!path || !path[0]) return -1;
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        fprintf(stderr, "[stub_gate] WARNING: failed to open report path '%s'\n", path);
        return -1;
    }

    const uint64_t high_hits   = dw8_stub_get_tier_hits(DW8_STUB_RISK_HIGH);
    const uint64_t low_hits    = dw8_stub_get_tier_hits(DW8_STUB_RISK_LOW);
    const uint64_t benign_hits = dw8_stub_get_tier_hits(DW8_STUB_RISK_BENIGN);
    unsigned active_count = 0u;
    for (int i = 0; i < (int)DW8_STUB_ID_COUNT; ++i) {
        if (__atomic_load_n(&g_stub_slots[i].hits, __ATOMIC_ACQUIRE) > 0ULL) active_count++;
    }

    fprintf(fp, "{\n");
    fprintf(fp, "  \"ok\": %s,\n", (high_hits == 0ULL) ? "true" : "false");
    fprintf(fp, "  \"total_stubs_defined\": %u,\n", (unsigned)DW8_STUB_ID_COUNT);
    fprintf(fp, "  \"high_risk_stubs_defined\": %u,\n", count_defined_tier(DW8_STUB_RISK_HIGH));
    fprintf(fp, "  \"low_risk_stubs_defined\": %u,\n", count_defined_tier(DW8_STUB_RISK_LOW));
    fprintf(fp, "  \"benign_stubs_defined\": %u,\n", count_defined_tier(DW8_STUB_RISK_BENIGN));
    fprintf(fp, "  \"active_stubs\": %u,\n", active_count);
    fprintf(fp, "  \"high_risk_hits\": %" PRIu64 ",\n", high_hits);
    fprintf(fp, "  \"low_risk_hits\": %" PRIu64 ",\n", low_hits);
    fprintf(fp, "  \"benign_hits\": %" PRIu64 ",\n", benign_hits);
    fprintf(fp, "  \"hits\": [\n");

    int first = 1;
    for (int i = 0; i < (int)DW8_STUB_ID_COUNT; ++i) {
        uint64_t h = __atomic_load_n(&g_stub_slots[i].hits, __ATOMIC_ACQUIRE);
        if (h == 0ULL) continue;
        uint32_t eip = __atomic_load_n(&g_stub_slots[i].first_caller_eip, __ATOMIC_ACQUIRE);
        if (!first) fprintf(fp, ",\n");
        first = 0;
        fprintf(fp,
                "    {\"name\": \"%s\", \"risk\": \"%s\", \"hits\": %" PRIu64 ", \"first_caller_eip\": \"0x%08X\"}",
                k_stub_meta[i].name, risk_label(k_stub_meta[i].risk), h, eip);
    }
    fprintf(fp, "\n  ]\n}\n");
    fclose(fp);
    return 0;
}

int dw8_stub_verify_and_report_exit(void) {
    const uint64_t high_hits   = dw8_stub_get_tier_hits(DW8_STUB_RISK_HIGH);
    const uint64_t low_hits    = dw8_stub_get_tier_hits(DW8_STUB_RISK_LOW);
    const uint64_t benign_hits = dw8_stub_get_tier_hits(DW8_STUB_RISK_BENIGN);
    unsigned active_count = 0u;
    for (int i = 0; i < (int)DW8_STUB_ID_COUNT; ++i) {
        if (__atomic_load_n(&g_stub_slots[i].hits, __ATOMIC_ACQUIRE) > 0ULL) active_count++;
    }

    fprintf(stderr,
            "[stub_gate] %s: high_risk_hits=%" PRIu64 " low_risk_hits=%" PRIu64
            " benign_hits=%" PRIu64 " active_stubs=%u/%u\n",
            (high_hits == 0ULL) ? "PASS" : "FAIL",
            high_hits, low_hits, benign_hits,
            active_count, (unsigned)DW8_STUB_ID_COUNT);

    for (int i = 0; i < (int)DW8_STUB_ID_COUNT; ++i) {
        uint64_t h = __atomic_load_n(&g_stub_slots[i].hits, __ATOMIC_ACQUIRE);
        if (h == 0ULL) continue;
        dw8_stub_risk_t risk = k_stub_meta[i].risk;
        if (risk == DW8_STUB_RISK_HIGH || risk == DW8_STUB_RISK_LOW) {
            uint32_t eip = __atomic_load_n(&g_stub_slots[i].first_caller_eip, __ATOMIC_ACQUIRE);
            fprintf(stderr, "[stub_gate]   [%s] %s hits=%" PRIu64 " first_caller=0x%08X\n",
                    risk_label(risk), k_stub_meta[i].name, h, eip);
        }
    }
    fflush(stderr);

    const char *report_path = getenv("DW8_STUB_REPORT_JSON");
    if (report_path && report_path[0]) {
        (void)dw8_stub_write_report_json(report_path);
    }

    return (high_hits == 0ULL) ? 0 : -1;
}
