/*
 * runtime/input/dinput8_shim.c
 *
 * DINPUT8.dll shim (DirectInput8Create + IDirectInput8A & IDirectInputDevice8A).
 *
 * When compiled with -DDW8_ENABLE_SDL2, bridges real SDL2 keyboard (DIK_*) and
 * SDL_GameController (DIJOYSTATE / DIJOYSTATE2) input plus automated test
 * injection hooks. Otherwise preserves exact Stage-1 headless stub behavior.
 */
#include "../core/dispatch.h"
#include "../core/dw8_stub_tracker.h"
#include "../core/mem.h"
#include "../win32/win32_common.h"
#include "sdl_input_backend.h"
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
#include "../../host_pc/dw8_mem_scan.h"
#include "../../host_pc/dw8_nav_bot.h"
#include "../../host_pc/dw8_test_bot.h"
#include "../../host_pc/dw8_combat_bot.h"
#endif

/* Optional weak hooks into runtime/core/dw8_level_watch.c (keeps standalone
 * Phase A harness linking mem.c + dinput8_shim.c green without extra TU). */
__attribute__((weak)) extern int  dw8_level_watch_on_frame(int is_loading_or_prep, uint32_t world_va);
__attribute__((weak)) extern void dw8_level_watch_global_reset(void);

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

extern int  dw8_dshow_is_playing(void);
extern void dw8_vcomp_check_ktgl_ctx(void);

#define DEF_DI_STUB(NAME, N, ID) static void NAME(CPU *c) { dw8_stub_hit((ID), DW8_STUB_CALLER_EIP(c)); DW8_RET_STDCALL(c, N, DW8_S_OK); }
#ifdef DW8_ENABLE_SDL2
DEF_DI_STUB(di_eff_1, 1, DW8_STUB_DINPUT8_EFFECT_STUB)
DEF_DI_STUB(di_eff_2, 2, DW8_STUB_DINPUT8_EFFECT_STUB)
DEF_DI_STUB(di_eff_4, 4, DW8_STUB_DINPUT8_EFFECT_STUB)
#endif
DEF_DI_STUB(di_dev_1, 1, DW8_STUB_DINPUT8_DEV_STUB)
DEF_DI_STUB(di_dev_2, 2, DW8_STUB_DINPUT8_DEV_STUB)
DEF_DI_STUB(di_dev_3, 3, DW8_STUB_DINPUT8_DEV_STUB)
DEF_DI_STUB(di_dev_4, 4, DW8_STUB_DINPUT8_DEV_STUB)
DEF_DI_STUB(di_dev_5, 5, DW8_STUB_DINPUT8_DEV_STUB)
DEF_DI_STUB(di_ok_2, 2, DW8_STUB_DINPUT8_STUB)
DEF_DI_STUB(di_ok_3, 3, DW8_STUB_DINPUT8_STUB)
DEF_DI_STUB(di_ok_4, 4, DW8_STUB_DINPUT8_STUB)
DEF_DI_STUB(di_ok_5, 5, DW8_STUB_DINPUT8_STUB)
#undef DEF_DI_STUB

static uint32_t g_vtbl_di8    = 0;
static uint32_t g_vtbl_didev8 = 0;
static uint32_t g_vtbl_dieff  = 0;

#define DW8_DI_FREELIST_CAP 64u
static pthread_mutex_t g_di_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_di_freelist[DW8_DI_FREELIST_CAP];
static uint32_t g_di_free_count = 0;
static int      g_script_has_pad = 0;

static uint32_t alloc_di_com_obj(uint32_t vtbl) {
    uint32_t obj = 0u;
    pthread_mutex_lock(&g_di_lock);
    if (g_di_free_count > 0u) {
        obj = g_di_freelist[--g_di_free_count];
    }
    pthread_mutex_unlock(&g_di_lock);
    if (obj == 0u) {
        obj = dw8_com_alloc(16u);
    }
    if (obj == 0u) return 0u;
    wr32(obj + 0u, vtbl);
    wr32(obj + 4u, 1u);
    wr32(obj + 8u, 0u);
    wr32(obj + 12u, 0u);
    return obj;
}

static uint32_t di_addref_va(uint32_t obj) {
    if (!dw8_com_is_valid_ptr(obj, 8u)) return 2u;
    pthread_mutex_lock(&g_di_lock);
    uint32_t rc = rd32(obj + 4u) + 1u;
    wr32(obj + 4u, rc);
    pthread_mutex_unlock(&g_di_lock);
    return rc;
}

#ifdef DW8_ENABLE_SDL2

#define DW8_MAX_DI_DEVS    32
#define DW8_MAX_DI_EFFECTS 16

typedef enum {
    DW8_DI_DEV_UNKNOWN  = 0,
    DW8_DI_DEV_KEYBOARD = 1,
    DW8_DI_DEV_MOUSE    = 2,
    DW8_DI_DEV_GAMEPAD  = 3
} dw8_di_dev_kind_t;

typedef struct {
    int               used;
    uint32_t          guest_obj;
    dw8_di_dev_kind_t kind;
    int               pad_idx;
    int32_t           axis_min[6];
    int32_t           axis_max[6];
    uint32_t          seq;
    uint8_t           prev_keys[256];
    uint8_t           prev_btns[32];
    uint32_t          prev_pov;
} dw8_di_dev_t;

typedef struct {
    int        used;
    uint32_t   guest_obj;
    int        pad_idx;
    uint32_t   preset_id;
    dw8_guid_t guid;
    uint32_t   duration_us;
    uint32_t   gain;       /* 0..10000 */
    int32_t    magnitude;  /* -10000..10000 */
    int        playing;
} dw8_di_effect_t;

static dw8_di_dev_t    g_di_devs[DW8_MAX_DI_DEVS];
static dw8_di_effect_t g_di_effects[DW8_MAX_DI_EFFECTS];

/* GUID_ConstantForce: 13541C20-8E33-11D0-9AD0-00A0C9A06E35 */
static const dw8_guid_t kGUID_ConstantForce = {
    0x13541C20u, 0x8E33u, 0x11D0u, {0x9A, 0xD0, 0x00, 0xA0, 0xC9, 0xA0, 0x6E, 0x35}
};

/* GUID_SysMouse:    6f1d2b60-d5a0-11cf-bfc7-444553540000 */
static const dw8_guid_t kGUID_SysMouse = {
    0x6f1d2b60u, 0xd5a0u, 0x11cfu, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}
};
/* GUID_SysKeyboard: 6f1d2b61-d5a0-11cf-bfc7-444553540000 */
static const dw8_guid_t kGUID_SysKeyboard = {
    0x6f1d2b61u, 0xd5a0u, 0x11cfu, {0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}
};

static dw8_guid_t make_gamepad_guid(int pad_idx) {
    dw8_guid_t g = {
        0x44573800u + (uint32_t)(pad_idx & 0xFF),
        0x5041u,
        0x4430u,
        {'D', 'W', '8', 'G', 'A', 'M', 'E', (uint8_t)('0' + (pad_idx & 0x7))}
    };
    return g;
}

static void write_guid(uint32_t va, const dw8_guid_t *g) {
    wr32(va + 0u, g->data1);
    wr16(va + 4u, g->data2);
    wr16(va + 6u, g->data3);
    memcpy(DW8_PTR(va + 8u), g->data4, 8u);
}

static dw8_di_dev_t *find_di_dev(uint32_t guest_obj) {
    for (int i = 0; i < DW8_MAX_DI_DEVS; ++i) {
        if (g_di_devs[i].used && g_di_devs[i].guest_obj == guest_obj) {
            return &g_di_devs[i];
        }
    }
    return NULL;
}

static dw8_di_effect_t *find_di_effect(uint32_t guest_obj) {
    for (int i = 0; i < DW8_MAX_DI_EFFECTS; ++i) {
        if (g_di_effects[i].used && g_di_effects[i].guest_obj == guest_obj) {
            return &g_di_effects[i];
        }
    }
    return NULL;
}

static void fill_device_instance_a(uint32_t dst_va, dw8_di_dev_kind_t kind, int pad_idx) {
    /* DIDEVICEINSTANCEA is 580 bytes on x86-32 */
    memset(DW8_PTR(dst_va), 0, 580u);
    wr32(dst_va + 0u, 580u); /* dwSize */

    dw8_guid_t g;
    uint32_t dev_type = 0;
    const char *inst_name = "DW8 Device";
    uint16_t usage_page = 0x01u;
    uint16_t usage      = 0x05u;

    if (kind == DW8_DI_DEV_KEYBOARD) {
        g          = kGUID_SysKeyboard;
        dev_type   = 0x00000413u; /* DI8DEVTYPE_KEYBOARD | DI8DEVTYPEKEYBOARD_PCENH */
        inst_name  = "Keyboard";
        usage      = 0x06u;
    } else if (kind == DW8_DI_DEV_MOUSE) {
        g          = kGUID_SysMouse;
        dev_type   = 0x00000212u; /* DI8DEVTYPE_MOUSE | DI8DEVTYPEMOUSE_TRADITIONAL */
        inst_name  = "Mouse";
        usage      = 0x02u;
    } else {
        g          = make_gamepad_guid(pad_idx);
        dev_type   = 0x00010215u; /* DI8DEVTYPE_GAMEPAD | DI8DEVTYPEGAMEPAD_STANDARD | DIDEVTYPE_HID */
        inst_name  = dw8_sdl_get_gamepad_name(pad_idx);
        usage      = 0x05u;
    }

    write_guid(dst_va + 4u,  &g); /* guidInstance */
    write_guid(dst_va + 20u, &g); /* guidProduct */
    wr32(dst_va + 36u, dev_type);
    snprintf((char *)DW8_PTR(dst_va + 40u),  260u, "%s", inst_name);
    snprintf((char *)DW8_PTR(dst_va + 300u), 260u, "%s", inst_name);
    wr16(dst_va + 576u, usage_page);
    wr16(dst_va + 578u, usage);
}

#endif /* DW8_ENABLE_SDL2 */

static void di_qi(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), ppv = DW8_ARG(c, 2);
    if (!ppv) { DW8_RET_STDCALL(c, 3, DW8_E_POINTER); return; }
    di_addref_va(self);
    wr32(ppv, self);
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void di_addref(CPU *c) {
    DW8_RET_STDCALL(c, 1, di_addref_va(DW8_ARG(c, 0)));
}
static void di_release(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
    uint32_t rc = 0u;
    if (dw8_com_is_valid_ptr(self, 8u)) {
        int recycle_to_com = 0;
        int stop_rumble = 0;
        int stop_pad_idx = 0;
        pthread_mutex_lock(&g_di_lock);
        uint32_t cur = rd32(self + 4u);
        if (cur > 0u) {
            rc = cur - 1u;
            wr32(self + 4u, rc);
            if (rc == 0u) {
#ifdef DW8_ENABLE_SDL2
                for (int i = 0; i < DW8_MAX_DI_DEVS; ++i) {
                    if (g_di_devs[i].used && g_di_devs[i].guest_obj == self) {
                        memset(&g_di_devs[i], 0, sizeof(g_di_devs[i]));
                        break;
                    }
                }
                for (int i = 0; i < DW8_MAX_DI_EFFECTS; ++i) {
                    if (g_di_effects[i].used && g_di_effects[i].guest_obj == self) {
                        if (g_di_effects[i].playing) {
                            stop_rumble = 1;
                            stop_pad_idx = g_di_effects[i].pad_idx;
                        }
                        memset(&g_di_effects[i], 0, sizeof(g_di_effects[i]));
                        break;
                    }
                }
#endif
                if (dw8_com_is_valid_ptr(self, 16u)) {
                    if (g_di_free_count < DW8_DI_FREELIST_CAP) {
                        g_di_freelist[g_di_free_count++] = self;
                    } else {
                        recycle_to_com = 1;
                    }
                }
            }
        }
        pthread_mutex_unlock(&g_di_lock);
#ifdef DW8_ENABLE_SDL2
        if (stop_rumble) {
            dw8_sdl_set_gamepad_rumble_ex(stop_pad_idx, 0u, 0u, 0u, 0u);
        }
#else
        (void)stop_rumble;
        (void)stop_pad_idx;
#endif
        if (recycle_to_com) {
            dw8_com_free(self, 16u);
        }
    }
    DW8_RET_STDCALL(c, 1, rc);
}

/* IDirectInputDevice8A::GetCapabilities (3): (this, lpDIDevCaps) */
static void didev_GetCapabilities(CPU *c) {
#ifdef DW8_ENABLE_SDL2
    uint32_t self = DW8_ARG(c, 0);
    uint32_t caps = DW8_ARG(c, 1);
    dw8_di_dev_t *d = find_di_dev(self);
    if (caps && d) {
        uint32_t sz = rd32(caps + 0u);
        if (sz >= 44u && sz <= 128u) {
            memset(DW8_PTR(caps + 4u), 0, sz - 4u);
            wr32(caps + 4u, 0x00000001u); /* DIDC_ATTACHED */
            if (d->kind == DW8_DI_DEV_KEYBOARD) {
                wr32(caps + 8u,  0x00000413u);
                wr32(caps + 12u, 0u);   /* dwAxes */
                wr32(caps + 16u, 128u); /* dwButtons */
                wr32(caps + 20u, 0u);   /* dwPOVs */
            } else if (d->kind == DW8_DI_DEV_MOUSE) {
                wr32(caps + 8u,  0x00000212u);
                wr32(caps + 12u, 3u);
                wr32(caps + 16u, 5u);
                wr32(caps + 20u, 0u);
            } else {
                uint32_t ff_flag = 0x00000100u; /* DIDC_FORCEFEEDBACK */
                const char *fvp = getenv("DW8_FORCE_VIRTUAL_PAD");
                int virt_pad = (d->pad_idx == 0 && (g_script_has_pad || (fvp && strcmp(fvp, "1") == 0)));
                uint32_t attached = (dw8_sdl_is_gamepad_connected(d->pad_idx) || virt_pad) ? 0x00000001u : 0x00000000u;
                wr32(caps + 4u,  attached | ff_flag);
                wr32(caps + 8u,  0x00010215u);
                wr32(caps + 12u, 6u);  /* dwAxes */
                wr32(caps + 16u, 16u); /* dwButtons */
                wr32(caps + 20u, 1u);  /* dwPOVs */
            }
        }
    }
#endif
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

/* IDirectInputDevice8A::EnumObjects (4): (this, lpCallback, pvRef, dwFlags) */
static void didev_EnumObjects(CPU *c) {
#ifdef DW8_ENABLE_SDL2
    uint32_t self   = DW8_ARG(c, 0);
    uint32_t cb_va  = DW8_ARG(c, 1);
    uint32_t pv_ref = DW8_ARG(c, 2);
    uint32_t flags  = DW8_ARG(c, 3);
    dw8_di_dev_t *d = find_di_dev(self);
    if (d && d->kind == DW8_DI_DEV_GAMEPAD && cb_va) {
        /* Enumerate axes (0..5), POV hat (32), and 16 buttons (48..63) via 316-byte DIDEVICEOBJECTINSTANCEA */
        uint32_t doi_va = dw8_heap_alloc(316u, 1);
        if (doi_va) {
            int cont = 1;
            if (flags == 0u || (flags & 0x03u)) {
                static const char *const axis_names[6] = {
                    "X Axis", "Y Axis", "Z Axis", "X Rotation", "Y Rotation", "Z Rotation"
                };
                for (uint32_t a = 0; a < 6u && cont; ++a) {
                    memset(DW8_PTR(doi_va), 0, 316u);
                    wr32(doi_va + 0x00u, 316u);                   /* dwSize */
                    wr32(doi_va + 0x14u, a * 4u);                 /* dwOfs (0..20) */
                    wr32(doi_va + 0x18u, 0x00000002u | (a << 8)); /* DIDFT_ABSAXIS | DIDFT_MAKEINSTANCE(a) */
                    wr32(doi_va + 0x1Cu, (a < 2u) ? 0x00000001u : 0u); /* DIDOI_FFACTUATOR on X/Y */
                    snprintf((char *)DW8_PTR(doi_va + 0x20u), 260u, "%s", axis_names[a]);

                    uint32_t saved_ebx = c->ebx, saved_esi = c->esi, saved_edi = c->edi, saved_ebp = c->ebp;
                    push32(c, pv_ref);
                    push32(c, doi_va);
                    push32(c, 0x0EFFFFFEu);
                    dispatch(c, cb_va);
                    cont = (c->eax != 0u);
                    c->ebx = saved_ebx; c->esi = saved_esi; c->edi = saved_edi; c->ebp = saved_ebp;
                }
            }
            if (cont && (flags == 0u || (flags & 0x10u))) {
                memset(DW8_PTR(doi_va), 0, 316u);
                wr32(doi_va + 0x00u, 316u);
                wr32(doi_va + 0x14u, 32u);        /* rgdwPOV[0] */
                wr32(doi_va + 0x18u, 0x00000010u); /* DIDFT_POV | inst 0 */
                wr32(doi_va + 0x1Cu, 0u);
                snprintf((char *)DW8_PTR(doi_va + 0x20u), 260u, "Hat Switch");

                uint32_t saved_ebx = c->ebx, saved_esi = c->esi, saved_edi = c->edi, saved_ebp = c->ebp;
                push32(c, pv_ref);
                push32(c, doi_va);
                push32(c, 0x0EFFFFFEu);
                dispatch(c, cb_va);
                cont = (c->eax != 0u);
                c->ebx = saved_ebx; c->esi = saved_esi; c->edi = saved_edi; c->ebp = saved_ebp;
            }
            if (cont && (flags == 0u || (flags & 0x0Cu))) {
                for (uint32_t b = 0; b < 16u && cont; ++b) {
                    memset(DW8_PTR(doi_va), 0, 316u);
                    wr32(doi_va + 0x00u, 316u);
                    wr32(doi_va + 0x14u, 48u + b);               /* rgbButtons[b] */
                    wr32(doi_va + 0x18u, 0x00000008u | (b << 8)); /* DIDFT_PSHBUTTON | DIDFT_MAKEINSTANCE(b) */
                    wr32(doi_va + 0x1Cu, 0u);
                    snprintf((char *)DW8_PTR(doi_va + 0x20u), 260u, "Button %u", b + 1u);

                    uint32_t saved_ebx = c->ebx, saved_esi = c->esi, saved_edi = c->edi, saved_ebp = c->ebp;
                    push32(c, pv_ref);
                    push32(c, doi_va);
                    push32(c, 0x0EFFFFFEu);
                    dispatch(c, cb_va);
                    cont = (c->eax != 0u);
                    c->ebx = saved_ebx; c->esi = saved_esi; c->edi = saved_edi; c->ebp = saved_ebp;
                }
            }
            dw8_heap_free(doi_va);
        }
    }
#endif
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}

#ifdef DW8_ENABLE_SDL2
/* Resolve DIPROPHEADER dwHow (0=DEVICE, 1=BYOFFSET, 2=BYID) -> axis 0..5, -2 for all, -1 if invalid */
static int resolve_di_axis_idx(uint32_t dw_how, uint32_t dw_obj) {
    if (dw_how == 0u) {
        return -2; /* DIPH_DEVICE */
    }
    if (dw_how == 1u) {
        /* DIPH_BYOFFSET: lX=0, lY=4, lZ=8, lRx=12, lRy=16, lRz=20 */
        if (dw_obj <= 20u && (dw_obj & 3u) == 0u) {
            return (int)(dw_obj / 4u);
        }
        return -1;
    }
    if (dw_how == 2u) {
        /* DIPH_BYID: instance index in bits 8..15, axis type bits 0..1 */
        uint32_t inst = (dw_obj >> 8) & 0xFFu;
        if (inst < 6u && ((dw_obj & 0x03u) != 0u || (dw_obj & 0xFFu) == 0u)) {
            return (int)inst;
        }
        return -1;
    }
    return -1;
}
#endif

/* IDirectInputDevice8A::GetProperty (5): (this, rguidProp, pdiph) */
static void didev_GetProperty(CPU *c) {
#ifdef DW8_ENABLE_SDL2
    uint32_t self  = DW8_ARG(c, 0);
    uint32_t prop  = DW8_ARG(c, 1);
    uint32_t pdiph = DW8_ARG(c, 2);
    dw8_di_dev_t *d = find_di_dev(self);
    if (d && pdiph && prop == 4u) { /* DIPROP_RANGE */
        uint32_t sz = rd32(pdiph + 0u);
        if (sz >= 24u) {
            uint32_t dw_obj = rd32(pdiph + 8u);
            uint32_t dw_how = rd32(pdiph + 12u);
            int ax = resolve_di_axis_idx(dw_how, dw_obj);
            if (ax == -2) ax = 0;
            if (ax >= 0 && ax < 6) {
                wr32(pdiph + 16u, (uint32_t)d->axis_min[ax]);
                wr32(pdiph + 20u, (uint32_t)d->axis_max[ax]);
            }
        }
    }
#endif
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

/* IDirectInputDevice8A::SetProperty (6): (this, rguidProp, pdiph) */
static void didev_SetProperty(CPU *c) {
#ifdef DW8_ENABLE_SDL2
    uint32_t self  = DW8_ARG(c, 0);
    uint32_t prop  = DW8_ARG(c, 1);
    uint32_t pdiph = DW8_ARG(c, 2);
    dw8_di_dev_t *d = find_di_dev(self);
    if (d && pdiph && prop == 4u) { /* DIPROP_RANGE */
        uint32_t sz = rd32(pdiph + 0u);
        if (sz >= 24u) {
            uint32_t dw_obj = rd32(pdiph + 8u);
            uint32_t dw_how = rd32(pdiph + 12u);
            int32_t lmin = (int32_t)rd32(pdiph + 16u);
            int32_t lmax = (int32_t)rd32(pdiph + 20u);
            if (lmin < lmax) {
                int ax = resolve_di_axis_idx(dw_how, dw_obj);
                if (ax == -2) {
                    for (int a = 0; a < 6; ++a) {
                        d->axis_min[a] = lmin;
                        d->axis_max[a] = lmax;
                    }
                } else if (ax >= 0 && ax < 6) {
                    d->axis_min[ax] = lmin;
                    d->axis_max[ax] = lmax;
                }
            }
        }
    }
#endif
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

#ifndef DW8_ENABLE_SDL2
/* Headless / QEMU input-script state (used when SDL2 is not linked) */
static uint8_t  g_hl_keys[256];
static uint32_t g_hl_seq = 0u;
typedef struct { uint32_t ofs; uint32_t data; uint32_t seq; } hl_ev_t;
static hl_ev_t  g_hl_ev_ring[128];
static uint32_t g_hl_ev_head = 0u, g_hl_ev_tail = 0u;

static void hl_push_key(uint8_t dik, int down) {
    uint8_t val = down ? 0x80u : 0x00u;
    if (g_hl_keys[dik] == val) return;
    g_hl_keys[dik] = val;
    uint32_t next = (g_hl_ev_head + 1u) & 127u;
    if (next != g_hl_ev_tail) {
        g_hl_ev_ring[g_hl_ev_head].ofs = dik;
        g_hl_ev_ring[g_hl_ev_head].data = val;
        g_hl_ev_ring[g_hl_ev_head].seq = ++g_hl_seq;
        g_hl_ev_head = next;
    }
}
#endif

/* IDirectInputDevice8A::GetDeviceState (9): (this, cbData, lpvData) */
static void didev_GetDeviceState(CPU *c) {
    uint32_t cb  = DW8_ARG(c, 1);
    uint32_t dst = DW8_ARG(c, 2);
#ifdef DW8_ENABLE_SDL2
    uint32_t self = DW8_ARG(c, 0);
    dw8_sdl_pump_events();
    if (dst && cb > 0 && cb <= 4096u) {
        dw8_di_dev_t *d = find_di_dev(self);
        if (d && d->kind == DW8_DI_DEV_KEYBOARD && cb == 256u) {
            static uint32_t s_kb_polls = 0;
            dw8_sdl_get_keyboard_state((uint8_t *)DW8_PTR(dst));
            if (++s_kb_polls <= 2) {
                fprintf(stderr, "[dinput8] Keyboard GetDeviceState poll #%u\n", s_kb_polls);
            }
        } else if (d && d->kind == DW8_DI_DEV_GAMEPAD && cb >= 64u) {
            static uint32_t s_pad_polls = 0;
            dw8_sdl_get_gamepad_state(d->pad_idx, d->axis_min, d->axis_max,
                                      (uint8_t *)DW8_PTR(dst), cb);
            if (++s_pad_polls <= 2) {
                fprintf(stderr, "[dinput8] Gamepad GetDeviceState poll #%u (cb=%u)\n", s_pad_polls, cb);
            }
        } else {
            memset(DW8_PTR(dst), 0, cb);
        }
    }
#else
    if (dst && cb > 0 && cb <= 4096u) {
        if (cb == 256u) {
            memcpy(DW8_PTR(dst), g_hl_keys, 256u);
        } else {
            memset(DW8_PTR(dst), 0, cb);
        }
    }
#endif
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

static void write_didod_entry(uint32_t rgdod, uint32_t idx, uint32_t cb_obj,
                              uint32_t ofs, uint32_t data, uint32_t ts, uint32_t seq) {
    if (!rgdod) return;
    uint32_t dst = rgdod + idx * cb_obj;
    wr32(dst + 0u,  ofs);
    wr32(dst + 4u,  data);
    wr32(dst + 8u,  ts);
    wr32(dst + 12u, seq);
    if (cb_obj >= 20u) wr32(dst + 16u, 0u);
}

/* IDirectInputDevice8A::GetDeviceData (10): (this, cbObjData, rgdod, pdwInOut, dwFlags) */
static void didev_GetDeviceData(CPU *c) {
    uint32_t self    = DW8_ARG(c, 0);
    uint32_t cb_obj  = DW8_ARG(c, 1);
    uint32_t rgdod   = DW8_ARG(c, 2);
    uint32_t pdw     = DW8_ARG(c, 3);
    uint32_t flags   = DW8_ARG(c, 4);
    uint32_t max_out = pdw ? rd32(pdw) : 0u;
    uint32_t written = 0u;

#ifdef DW8_ENABLE_SDL2
    dw8_sdl_pump_events();
    dw8_di_dev_t *d = find_di_dev(self);
    int is_peek = (flags & 1u) != 0u; /* DIGDD_PEEK */
    uint32_t ts = (uint32_t)dw8_monotonic_ms();

    if (d && cb_obj >= 16u && max_out > 0u) {
        if (d->kind == DW8_DI_DEV_KEYBOARD) {
            if (!rgdod && max_out == 0xFFFFFFFFu && !is_peek) {
                dw8_sdl_pop_key_events(NULL, 0xFFFFFFFFu, 0);
                memset(d->prev_keys, 0, sizeof(d->prev_keys));
            } else {
                dw8_input_edge_ev_t evs[64];
                while (written < max_out) {
                    uint32_t chunk = max_out - written;
                    if (chunk > 64u) chunk = 64u;
                    uint32_t got = dw8_sdl_pop_key_events(evs, chunk, is_peek);
                    if (got == 0u) break;
                    for (uint32_t i = 0; i < got; ++i) {
                        uint32_t ev_ts = evs[i].timestamp_ms ? evs[i].timestamp_ms : ts;
                        write_didod_entry(rgdod, written, cb_obj, evs[i].ofs, evs[i].data, ev_ts, ++d->seq);
                        if (!is_peek && evs[i].ofs < 256u) {
                            d->prev_keys[evs[i].ofs] = (uint8_t)evs[i].data;
                        }
                        written++;
                    }
                    if (is_peek) break;
                }
            }
        } else if (d->kind == DW8_DI_DEV_GAMEPAD) {
            if (!rgdod && max_out == 0xFFFFFFFFu && !is_peek) {
                dw8_sdl_pop_pad_events(d->pad_idx, NULL, 0xFFFFFFFFu, 0);
                memset(d->prev_btns, 0, sizeof(d->prev_btns));
                d->prev_pov = 0xFFFFFFFFu;
            } else {
                uint32_t seen_btn_mask = 0u;
                int seen_pov = 0;
                dw8_input_edge_ev_t evs[64];
                while (written < max_out) {
                    uint32_t chunk = max_out - written;
                    if (chunk > 64u) chunk = 64u;
                    uint32_t got = dw8_sdl_pop_pad_events(d->pad_idx, evs, chunk, is_peek);
                    if (got == 0u) break;
                    for (uint32_t i = 0; i < got; ++i) {
                        uint32_t ev_ts = evs[i].timestamp_ms ? evs[i].timestamp_ms : ts;
                        write_didod_entry(rgdod, written, cb_obj, evs[i].ofs, evs[i].data, ev_ts, ++d->seq);
                        if (evs[i].ofs == 0x20u) {
                            seen_pov = 1;
                            if (!is_peek) d->prev_pov = evs[i].data;
                        } else if (evs[i].ofs >= 0x30u && evs[i].ofs < 0x50u) {
                            uint32_t b = evs[i].ofs - 0x30u;
                            seen_btn_mask |= (1u << b);
                            if (!is_peek) d->prev_btns[b] = (uint8_t)evs[i].data;
                        }
                        written++;
                    }
                    if (is_peek) break;
                }

                /* Physical gamepad polling-diff fallback */
                if (written < max_out) {
                    uint8_t st[80];
                    dw8_sdl_get_gamepad_state(d->pad_idx, d->axis_min, d->axis_max, st, sizeof(st));
                    uint32_t cur_pov = 0xFFFFFFFFu;
                    memcpy(&cur_pov, st + 32u, 4u);
                    if (!seen_pov && cur_pov != d->prev_pov && written < max_out) {
                        write_didod_entry(rgdod, written, cb_obj, 0x20u, cur_pov, ts, ++d->seq);
                        if (!is_peek) d->prev_pov = cur_pov;
                        written++;
                    }
                    for (uint32_t b = 0u; b < 32u && written < max_out; ++b) {
                        if (seen_btn_mask & (1u << b)) continue;
                        uint8_t bval = st[48u + b] ? 0x80u : 0x00u;
                        if (bval != d->prev_btns[b]) {
                            write_didod_entry(rgdod, written, cb_obj, 0x30u + b, (uint32_t)bval, ts, ++d->seq);
                            if (!is_peek) d->prev_btns[b] = bval;
                            written++;
                        }
                    }
                }
            }
        }
    }
#else
    (void)self;
    if (cb_obj >= 16u && max_out > 0u) {
        int is_peek = (flags & 1u) != 0u;
        uint32_t tail = g_hl_ev_tail;
        while (written < max_out && tail != g_hl_ev_head) {
            write_didod_entry(rgdod, written, cb_obj,
                              g_hl_ev_ring[tail].ofs, g_hl_ev_ring[tail].data,
                              0u, g_hl_ev_ring[tail].seq);
            tail = (tail + 1u) & 127u;
            written++;
        }
        if (!is_peek) g_hl_ev_tail = tail;
    }
#endif
    if (pdw) wr32(pdw, written);
    DW8_RET_STDCALL(c, 5, DW8_S_OK);
}

/* IDirectInputDevice8A::GetDeviceInfo (15): (this, pdidi) */
static void didev_GetDeviceInfo(CPU *c) {
#ifdef DW8_ENABLE_SDL2
    uint32_t self  = DW8_ARG(c, 0);
    uint32_t pdidi = DW8_ARG(c, 1);
    dw8_di_dev_t *d = find_di_dev(self);
    if (d && pdidi) {
        fill_device_instance_a(pdidi, d->kind, d->pad_idx);
    }
#endif
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

/* IDirectInputDevice8A::Poll (25): (this) */
static void didev_Poll(CPU *c) {
#ifdef DW8_ENABLE_SDL2
    dw8_sdl_pump_events();
#endif
    DW8_RET_STDCALL(c, 1, DW8_S_OK);
}

/* ---- IDirectInputEffect bridge -> SDL_GameControllerRumble & Android Vibrator ---- */
#ifdef DW8_ENABLE_SDL2
static void eff_parse_params(dw8_di_effect_t *eff, uint32_t lpeff, uint32_t dw_flags) {
    if (!eff || !lpeff) return;
    uint32_t sz = rd32(lpeff + 0u);
    if (sz < 36u) return;

    int all = (dw_flags == 0u || (dw_flags & 0x000003FFu) == 0u);
    if (all || (dw_flags & 0x00000001u)) { /* DIEP_DURATION */
        eff->duration_us = rd32(lpeff + 8u);
    }
    if (all || (dw_flags & 0x00000004u)) { /* DIEP_GAIN */
        uint32_t g = rd32(lpeff + 20u);
        eff->gain = (g > 10000u) ? 10000u : g;
    }
    if ((all || (dw_flags & 0x00000100u)) && sz >= 56u) { /* DIEP_TYPESPECIFICPARAMS */
        uint32_t cb_ts  = rd32(lpeff + 48u);
        uint32_t lpv_ts = rd32(lpeff + 52u);
        if (lpv_ts && cb_ts >= 4u) {
            eff->magnitude = (int32_t)rd32(lpv_ts);
        }
    }
}

static void eff_trigger_rumble(const dw8_di_effect_t *eff) {
    if (!eff) return;
    int32_t abs_mag = (eff->magnitude < 0) ? -eff->magnitude : eff->magnitude;
    if (abs_mag > 10000) abs_mag = 10000;
    uint32_t g = eff->gain;
    if (g > 10000u) g = 10000u;

    uint32_t scaled = (uint32_t)(((uint64_t)(uint32_t)abs_mag * (uint64_t)g * 65535ull) / 100000000ull);
    if (scaled > 65535u) scaled = 65535u;

    uint32_t dur_ms;
    if (eff->duration_us == 0xFFFFFFFFu || eff->duration_us == 0u) {
        dur_ms = 2500u;
    } else {
        dur_ms = eff->duration_us / 1000u;
        if (dur_ms == 0u) dur_ms = 16u;
        if (dur_ms > 10000u) dur_ms = 10000u;
    }

    uint16_t low_freq  = (uint16_t)scaled;
    uint16_t high_freq = (uint16_t)((scaled * 3u) / 4u);
    dw8_sdl_set_gamepad_rumble_ex(eff->pad_idx, eff->preset_id, low_freq, high_freq, dur_ms);
}

static void dieff_GetEffectGuid(CPU *c) {
    uint32_t self  = DW8_ARG(c, 0);
    uint32_t pguid = DW8_ARG(c, 1);
    dw8_di_effect_t *eff = find_di_effect(self);
    if (eff && pguid) {
        write_guid(pguid, &eff->guid);
    }
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static void dieff_GetParameters(CPU *c) {
    uint32_t self  = DW8_ARG(c, 0);
    uint32_t lpeff = DW8_ARG(c, 1);
    dw8_di_effect_t *eff = find_di_effect(self);
    if (eff && lpeff && rd32(lpeff + 0u) >= 36u) {
        wr32(lpeff + 8u,  eff->duration_us);
        wr32(lpeff + 20u, eff->gain);
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

static void dieff_SetParameters(CPU *c) {
    uint32_t self     = DW8_ARG(c, 0);
    uint32_t lpeff    = DW8_ARG(c, 1);
    uint32_t dw_flags = DW8_ARG(c, 2);
    dw8_di_effect_t *eff = find_di_effect(self);
    if (eff) {
        eff_parse_params(eff, lpeff, dw_flags);
        if (dw_flags & 0x20000000u) { /* DIEP_START */
            eff->playing = 1;
        }
        if (eff->playing) {
            eff_trigger_rumble(eff);
        }
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

static void dieff_Start(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
    dw8_di_effect_t *eff = find_di_effect(self);
    if (eff) {
        eff->playing = 1;
        eff_trigger_rumble(eff);
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

static void dieff_Stop(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
    dw8_di_effect_t *eff = find_di_effect(self);
    if (eff) {
        eff->playing = 0;
        dw8_sdl_set_gamepad_rumble_ex(eff->pad_idx, eff->preset_id, 0u, 0u, 0u);
    }
    DW8_RET_STDCALL(c, 1, DW8_S_OK);
}

static void dieff_GetEffectStatus(CPU *c) {
    uint32_t pdw = DW8_ARG(c, 1);
    uint32_t st  = 0u;
    uint32_t self = DW8_ARG(c, 0);
    dw8_di_effect_t *eff = find_di_effect(self);
    if (eff && eff->playing) st = 1u; /* DIEGES_PLAYING */
    if (pdw) wr32(pdw, st);
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static void dieff_Unload(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
    dw8_di_effect_t *eff = find_di_effect(self);
    if (eff && eff->playing) {
        eff->playing = 0;
        dw8_sdl_set_gamepad_rumble_ex(eff->pad_idx, eff->preset_id, 0u, 0u, 0u);
    }
    DW8_RET_STDCALL(c, 1, DW8_S_OK);
}

static uint32_t get_dieff_vtbl(void) {
    if (g_vtbl_dieff) return g_vtbl_dieff;
    static const dw8_shim_fn fns[13] = {
        di_qi,                 /* 0  QueryInterface(3) */
        di_addref,             /* 1  AddRef(1) */
        di_release,            /* 2  Release(1) */
        di_eff_4,              /* 3  Initialize(4) */
        dieff_GetEffectGuid,   /* 4  GetEffectGuid(2) */
        dieff_GetParameters,   /* 5  GetParameters(3) */
        dieff_SetParameters,   /* 6  SetParameters(3) */
        dieff_Start,           /* 7  Start(3) */
        dieff_Stop,            /* 8  Stop(1) */
        dieff_GetEffectStatus, /* 9  GetEffectStatus(2) */
        di_eff_1,              /* 10 Download(1) */
        dieff_Unload,          /* 11 Unload(1) */
        di_eff_2,              /* 12 Escape(2) */
    };
    g_vtbl_dieff = dw8_com_build_vtable("IDirectInputEffect", NULL, fns, 13);
    return g_vtbl_dieff;
}
#endif

/* IDirectInputDevice8A::CreateEffect (18): (this, rguid, lpeff, ppdeff, punkOuter) */
static void didev_CreateEffect(CPU *c) {
    uint32_t ppdeff = DW8_ARG(c, 3);
#ifdef DW8_ENABLE_SDL2
    uint32_t self  = DW8_ARG(c, 0);
    uint32_t rguid = DW8_ARG(c, 1);
    uint32_t lpeff = DW8_ARG(c, 2);
    dw8_di_dev_t *d = find_di_dev(self);
    if (d && d->kind == DW8_DI_DEV_GAMEPAD && ppdeff) {
        for (int i = 0; i < DW8_MAX_DI_EFFECTS; ++i) {
            if (!g_di_effects[i].used) {
                uint32_t obj = alloc_di_com_obj(get_dieff_vtbl());
                memset(&g_di_effects[i], 0, sizeof(g_di_effects[i]));
                g_di_effects[i].used        = 1;
                g_di_effects[i].guest_obj   = obj;
                g_di_effects[i].pad_idx     = d->pad_idx;
                g_di_effects[i].preset_id   = (uint32_t)(i + 1);
                g_di_effects[i].guid        = kGUID_ConstantForce;
                if (rguid) dw8_read_guid(rguid, &g_di_effects[i].guid);
                g_di_effects[i].duration_us = 200000u;
                g_di_effects[i].gain        = 10000u;
                g_di_effects[i].magnitude   = 5000;
                eff_parse_params(&g_di_effects[i], lpeff, 0u);
                wr32(ppdeff, obj);
                DW8_RET_STDCALL(c, 5, DW8_S_OK);
                return;
            }
        }
    }
#endif
    if (ppdeff) wr32(ppdeff, 0u);
    dw8_stub_hit(DW8_STUB_DINPUT8_DEV_UNSUPPORTED_E_NOTIMPL, DW8_STUB_CALLER_EIP(c));
    DW8_RET_STDCALL(c, 5, 0x80004001u); /* E_NOTIMPL / DIERR_UNSUPPORTED */
}

/* IDirectInputDevice8A::EnumEffects (19): (this, lpCallback, pvRef, dwEffType) */
static void didev_EnumEffects(CPU *c) {
#ifdef DW8_ENABLE_SDL2
    uint32_t self   = DW8_ARG(c, 0);
    uint32_t cb_va  = DW8_ARG(c, 1);
    uint32_t pv_ref = DW8_ARG(c, 2);
    uint32_t eff_tp = DW8_ARG(c, 3);
    dw8_di_dev_t *d = find_di_dev(self);
    if (d && d->kind == DW8_DI_DEV_GAMEPAD && cb_va && (eff_tp == 0u || (eff_tp & 0xFFu) == 1u)) {
        uint32_t dei_va = dw8_heap_alloc(292u, 1);
        if (dei_va) {
            memset(DW8_PTR(dei_va), 0, 292u);
            wr32(dei_va + 0u, 292u);                 /* dwSize */
            write_guid(dei_va + 4u, &kGUID_ConstantForce);
            wr32(dei_va + 20u, 1u);                  /* DIEFT_CONSTANTFORCE */
            wr32(dei_va + 24u, 0x000003FFu);         /* dwStaticParams */
            wr32(dei_va + 28u, 0x000003FFu);         /* dwDynamicParams */
            snprintf((char *)DW8_PTR(dei_va + 32u), 260u, "Constant Force");

            uint32_t saved_ebx = c->ebx, saved_esi = c->esi, saved_edi = c->edi, saved_ebp = c->ebp;
            push32(c, pv_ref);
            push32(c, dei_va);
            push32(c, 0x0EFFFFFEu);
            dispatch(c, cb_va);
            c->ebx = saved_ebx; c->esi = saved_esi; c->edi = saved_edi; c->ebp = saved_ebp;
            dw8_heap_free(dei_va);
        }
    }
#endif
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}

static uint32_t get_didev8_vtbl(void) {
    if (g_vtbl_didev8) return g_vtbl_didev8;
    static const dw8_shim_fn fns[32] = {
        di_qi, di_addref, di_release,
        didev_GetCapabilities, /* 3  GetCapabilities(2) */
        didev_EnumObjects,     /* 4  EnumObjects(4) */
        didev_GetProperty,     /* 5  GetProperty(3) */
        didev_SetProperty,     /* 6  SetProperty(3) */
        di_dev_1,              /* 7  Acquire(1) */
        di_dev_1,              /* 8  Unacquire(1) */
        didev_GetDeviceState,  /* 9  GetDeviceState(3) */
        didev_GetDeviceData,   /* 10 GetDeviceData(5) */
        di_dev_2,              /* 11 SetDataFormat(2) */
        di_dev_2,              /* 12 SetEventNotification(2) */
        di_dev_3,              /* 13 SetCooperativeLevel(3) */
        di_dev_4,              /* 14 GetObjectInfo(4) */
        didev_GetDeviceInfo,   /* 15 GetDeviceInfo(2) */
        di_dev_3,              /* 16 RunControlPanel(3) */
        di_dev_4,              /* 17 Initialize(4) */
        didev_CreateEffect,    /* 18 CreateEffect(5) */
        didev_EnumEffects,     /* 19 EnumEffects(4) */
        di_dev_3,              /* 20 GetEffectInfo(3) */
        di_dev_2,              /* 21 GetForceFeedbackState(2) */
        di_dev_2,              /* 22 SendForceFeedbackCommand(2) */
        di_dev_4,              /* 23 EnumCreatedEffectObjects(4) */
        di_dev_2,              /* 24 Escape(2) */
        didev_Poll,            /* 25 Poll(1) */
        di_dev_4,              /* 26 SendDeviceData(4) */
        di_dev_5,              /* 27 EnumEffectsInFile(5) */
        di_dev_5,              /* 28 WriteEffectToFile(5) */
        di_dev_4,              /* 29 BuildActionMap(4) */
        di_dev_4,              /* 30 SetActionMap(4) */
        di_dev_3,              /* 31 GetImageInfo(3) */
    };
    g_vtbl_didev8 = dw8_com_build_vtable("IDirectInputDevice8A", NULL, fns, 32);
    return g_vtbl_didev8;
}

/* IDirectInput8A::CreateDevice (3): (this, rguid, lplpDirectInputDevice, pUnkOuter) */
static void dw8_input_ensure_env_scripts_loaded(void);

static void di8_CreateDevice(CPU *c) {
    dw8_input_ensure_env_scripts_loaded();
    uint32_t ppdev = DW8_ARG(c, 2);
    uint32_t dev = alloc_di_com_obj(get_didev8_vtbl());
    if (ppdev) wr32(ppdev, dev);

#ifdef DW8_ENABLE_SDL2
    uint32_t rguid_va = DW8_ARG(c, 1);
    dw8_di_dev_kind_t kind = DW8_DI_DEV_GAMEPAD;
    int pad_idx = 0;
    const char *kname = "gamepad";

    if (rguid_va) {
        dw8_guid_t g;
        dw8_read_guid(rguid_va, &g);
        if (dw8_guid_eq(&g, &kGUID_SysKeyboard)) {
            kind  = DW8_DI_DEV_KEYBOARD;
            kname = "keyboard";
        } else if (dw8_guid_eq(&g, &kGUID_SysMouse)) {
            kind  = DW8_DI_DEV_MOUSE;
            kname = "mouse";
        } else {
            kind = DW8_DI_DEV_GAMEPAD;
            if ((g.data1 & 0xFFFFFF00u) == 0x44573800u) {
                pad_idx = (int)(g.data1 & 0x3u);
            }
            kname = "gamepad";
        }
    }

    for (int i = 0; i < DW8_MAX_DI_DEVS; ++i) {
        if (!g_di_devs[i].used) {
            memset(&g_di_devs[i], 0, sizeof(g_di_devs[i]));
            g_di_devs[i].used      = 1;
            g_di_devs[i].guest_obj = dev;
            g_di_devs[i].kind      = kind;
            g_di_devs[i].pad_idx   = pad_idx;
            for (int a = 0; a < 6; ++a) {
                g_di_devs[i].axis_min[a] = -255;
                g_di_devs[i].axis_max[a] =  255;
            }
            g_di_devs[i].prev_pov  = 0xFFFFFFFFu;
            break;
        }
    }
    fprintf(stderr, "[dinput8] IDirectInput8A::CreateDevice(%s, pad=%d) -> 0x%08X\n",
            kname, pad_idx, dev);
#else
    fprintf(stderr, "[dinput8] IDirectInput8A::CreateDevice() -> 0x%08X\n", dev);
#endif
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}

#ifdef DW8_ENABLE_SDL2
static int invoke_enum_cb(CPU *c, uint32_t cb_va, uint32_t ddi_va, uint32_t pv_ref) {
    /* Invoke guest __stdcall BOOL EnumDevicesCallback(LPCDIDEVICEINSTANCEA, LPVOID) */
    uint32_t saved_ebx = c->ebx;
    uint32_t saved_esi = c->esi;
    uint32_t saved_edi = c->edi;
    uint32_t saved_ebp = c->ebp;

    push32(c, pv_ref);
    push32(c, ddi_va);
    push32(c, 0x0EFFFFFEu);
    dispatch(c, cb_va);
    uint32_t ret = c->eax;

    c->ebx = saved_ebx;
    c->esi = saved_esi;
    c->edi = saved_edi;
    c->ebp = saved_ebp;
    return (ret != 0u); /* DIENUM_CONTINUE == 1, DIENUM_STOP == 0 */
}
#endif

/* IDirectInput8A::EnumDevices (4): (this, dwDevType, lpCallback, pvRef, dwFlags) */
static void di8_EnumDevices(CPU *c) {
#ifdef DW8_ENABLE_SDL2
    uint32_t dev_type = DW8_ARG(c, 1);
    uint32_t cb_va    = DW8_ARG(c, 2);
    uint32_t pv_ref   = DW8_ARG(c, 3);

    if (cb_va) {
        dw8_input_ensure_env_scripts_loaded();
        dw8_sdl_pump_events();
        uint32_t ddi_va = dw8_heap_alloc(580u, 1);
        if (ddi_va) {
            uint32_t primary = dev_type & 0xFFu;
            int cont = 1;

            /* Keyboard */
            if (cont && (dev_type == 0u || dev_type == 3u || primary == 0x13u)) {
                fill_device_instance_a(ddi_va, DW8_DI_DEV_KEYBOARD, 0);
                cont = invoke_enum_cb(c, cb_va, ddi_va, pv_ref);
            }
            /* Mouse */
            if (cont && (dev_type == 0u || dev_type == 2u || primary == 0x12u)) {
                fill_device_instance_a(ddi_va, DW8_DI_DEV_MOUSE, 0);
                cont = invoke_enum_cb(c, cb_va, ddi_va, pv_ref);
            }
            /* Gamepads: expose only when physical pad present, injected/scripted pad active, or DW8_FORCE_VIRTUAL_PAD=1 */
            if (cont && (dev_type == 0u || dev_type == 4u || primary == 0x14u || primary == 0x15u)) {
                int npads = dw8_sdl_get_gamepad_count();
                if (npads < 1) {
                    const char *force_vp = getenv("DW8_FORCE_VIRTUAL_PAD");
                    if ((force_vp && strcmp(force_vp, "1") == 0) ||
                        g_script_has_pad ||
                        dw8_input_has_injected_gamepad()) {
                        npads = 1;
                    }
                }
                if (npads > 2) npads = 2;
                for (int p = 0; p < npads && cont; ++p) {
                    fill_device_instance_a(ddi_va, DW8_DI_DEV_GAMEPAD, p);
                    cont = invoke_enum_cb(c, cb_va, ddi_va, pv_ref);
                }
            }
            dw8_heap_free(ddi_va);
        }
    }
#endif
    DW8_RET_STDCALL(c, 5, DW8_S_OK);
}

static uint32_t get_di8_vtbl(void) {
    if (g_vtbl_di8) return g_vtbl_di8;
    static const dw8_shim_fn fns[11] = {
        di_qi, di_addref, di_release,
        di8_CreateDevice, /* 3  CreateDevice(4) */
        di8_EnumDevices,  /* 4  EnumDevices(5) */
        di_ok_2,          /* 5  GetDeviceStatus(2) */
        di_ok_3,          /* 6  RunControlPanel(3) */
        di_ok_3,          /* 7  Initialize(3) */
        di_ok_4,          /* 8  FindDevice(4) */
        di_ok_5,          /* 9  EnumDevicesBySemantics(5) */
        di_ok_5,          /* 10 ConfigureDevices(5) */
    };
    g_vtbl_di8 = dw8_com_build_vtable("IDirectInput8A", NULL, fns, 11);
    return g_vtbl_di8;
}

static void shim_DirectInput8Create(CPU *c) {
    uint32_t ppv = DW8_ARG(c, 3);
    uint32_t obj = alloc_di_com_obj(get_di8_vtbl());
    if (ppv) wr32(ppv, obj);
    fprintf(stderr, "[dinput8] DirectInput8Create() -> IDirectInput8A 0x%08X\n", obj);
    DW8_RET_STDCALL(c, 5, DW8_S_OK);
}

void dw8_register_dinput8_shims(void) {
    dw8_register_import("DINPUT8.dll", "DirectInput8Create", shim_DirectInput8Create);
}

/* ============================================================================
 * Automated frame-driven input script (--input-script "frame:key:dur,..."
 * or @<file> / <file> multi-line replay stream up to 65,536 events)
 * ============================================================================ */
#define DW8_MAX_SCRIPT_EVENTS 65536u
#define DW8_MAX_SCRIPT_FILE_BYTES (2u * 1024u * 1024u)

typedef enum {
    DW8_INP_KEY = 0,
    DW8_INP_BTN = 1,
    DW8_INP_POV = 2,
    DW8_INP_AXIS = 3
} dw8_inp_kind_t;

typedef struct {
    uint32_t       start_frame;
    uint32_t       end_frame;
    dw8_inp_kind_t kind;
    int32_t        code;  /* DIK code, btn idx, POV angle, or axis idx */
    int32_t        val;   /* axis value for DW8_INP_AXIS */
    int            active;
    char           label[32];
} dw8_script_ev_t;

static dw8_script_ev_t *g_script_evs = NULL;
static uint32_t         g_script_ev_count = 0u;
static uint32_t         g_script_ev_cap = 0u;
static int              g_input_env_checked = 0;

void dw8_input_script_reset(void) {
    if (g_script_evs) {
        free(g_script_evs);
        g_script_evs = NULL;
    }
    g_script_ev_count = 0u;
    g_script_ev_cap = 0u;
    g_script_has_pad = 0;
    g_input_env_checked = 0;
}

static int script_evs_reserve(uint32_t want) {
    if (want <= g_script_ev_cap) return 1;
    uint32_t new_cap = g_script_ev_cap ? g_script_ev_cap * 2u : 256u;
    while (new_cap < want) new_cap *= 2u;
    if (new_cap > DW8_MAX_SCRIPT_EVENTS) new_cap = DW8_MAX_SCRIPT_EVENTS;
    if (want > new_cap) return 0;
    dw8_script_ev_t *nptr = (dw8_script_ev_t *)realloc(g_script_evs, (size_t)new_cap * sizeof(dw8_script_ev_t));
    if (!nptr) return 0;
    g_script_evs = nptr;
    g_script_ev_cap = new_cap;
    return 1;
}

static int parse_axis_val_str(const char *vs, int32_t *out_val) {
    if (!vs || !vs[0]) return 0;
    if (strchr(vs, '.') != NULL) {
        char *endp = NULL;
        double f = strtod(vs, &endp);
        if (!endp || *endp != '\0') return 0;
        if (f < -1.0) f = -1.0;
        if (f > 1.0) f = 1.0;
        *out_val = (int32_t)(f >= 0.0 ? (f * 32767.0 + 0.5) : (f * 32767.0 - 0.5));
        return 1;
    }
    char *endp = NULL;
    long iv = strtol(vs, &endp, 0);
    if (!endp || *endp != '\0') return 0;
    if (iv < -32768L) iv = -32768L;
    if (iv > 32767L) iv = 32767L;
    *out_val = (int32_t)iv;
    return 1;
}

static int parse_key_name(const char *raw, dw8_inp_kind_t *out_kind, int32_t *out_code, int32_t *out_val) {
    const char *s = raw;
    if (strncasecmp(s, "DIK_", 4) == 0) s += 4;

    /* Gamepad buttons: BTN0..BTN31 or friendly aliases */
    if (strncasecmp(s, "BTN", 3) == 0 && isdigit((unsigned char)s[3])) {
        int b = atoi(s + 3);
        if (b >= 0 && b < 32) { *out_kind = DW8_INP_BTN; *out_code = b; *out_val = 1; return 1; }
    }
    if (strcasecmp(s, "PAD_A") == 0 || strcasecmp(s, "GP_A") == 0)         { *out_kind = DW8_INP_BTN; *out_code = 0; return 1; }
    if (strcasecmp(s, "PAD_B") == 0 || strcasecmp(s, "GP_B") == 0)         { *out_kind = DW8_INP_BTN; *out_code = 1; return 1; }
    if (strcasecmp(s, "PAD_X") == 0 || strcasecmp(s, "GP_X") == 0)         { *out_kind = DW8_INP_BTN; *out_code = 2; return 1; }
    if (strcasecmp(s, "PAD_Y") == 0 || strcasecmp(s, "GP_Y") == 0)         { *out_kind = DW8_INP_BTN; *out_code = 3; return 1; }
    if (strcasecmp(s, "PAD_LB") == 0 || strcasecmp(s, "GP_LB") == 0)       { *out_kind = DW8_INP_BTN; *out_code = 4; return 1; }
    if (strcasecmp(s, "PAD_RB") == 0 || strcasecmp(s, "GP_RB") == 0)       { *out_kind = DW8_INP_BTN; *out_code = 5; return 1; }
    if (strcasecmp(s, "PAD_BACK") == 0 || strcasecmp(s, "GP_BACK") == 0 ||
        strcasecmp(s, "PAD_SELECT") == 0 || strcasecmp(s, "GP_SELECT") == 0) { *out_kind = DW8_INP_BTN; *out_code = 6; return 1; }
    if (strcasecmp(s, "PAD_START") == 0 || strcasecmp(s, "GP_START") == 0) { *out_kind = DW8_INP_BTN; *out_code = 7; return 1; }
    if (strcasecmp(s, "PAD_L3") == 0 || strcasecmp(s, "GP_L3") == 0)       { *out_kind = DW8_INP_BTN; *out_code = 8; return 1; }
    if (strcasecmp(s, "PAD_R3") == 0 || strcasecmp(s, "GP_R3") == 0)       { *out_kind = DW8_INP_BTN; *out_code = 9; return 1; }
    if (strcasecmp(s, "PAD_LT") == 0 || strcasecmp(s, "GP_LT") == 0)       { *out_kind = DW8_INP_BTN; *out_code = 10; return 1; }
    if (strcasecmp(s, "PAD_RT") == 0 || strcasecmp(s, "GP_RT") == 0)       { *out_kind = DW8_INP_BTN; *out_code = 11; return 1; }

    /* Gamepad 8-way D-Pad (POV) */
    if (strcasecmp(s, "POV_UP") == 0 || strcasecmp(s, "DPAD_UP") == 0)             { *out_kind = DW8_INP_POV; *out_code = 0;     return 1; }
    if (strcasecmp(s, "POV_NE") == 0 || strcasecmp(s, "DPAD_UP_RIGHT") == 0 ||
        strcasecmp(s, "POV_UP_RIGHT") == 0)                                         { *out_kind = DW8_INP_POV; *out_code = 4500;  return 1; }
    if (strcasecmp(s, "POV_RIGHT") == 0 || strcasecmp(s, "DPAD_RIGHT") == 0)       { *out_kind = DW8_INP_POV; *out_code = 9000;  return 1; }
    if (strcasecmp(s, "POV_SE") == 0 || strcasecmp(s, "DPAD_DOWN_RIGHT") == 0 ||
        strcasecmp(s, "POV_DOWN_RIGHT") == 0)                                       { *out_kind = DW8_INP_POV; *out_code = 13500; return 1; }
    if (strcasecmp(s, "POV_DOWN") == 0 || strcasecmp(s, "DPAD_DOWN") == 0)         { *out_kind = DW8_INP_POV; *out_code = 18000; return 1; }
    if (strcasecmp(s, "POV_SW") == 0 || strcasecmp(s, "DPAD_DOWN_LEFT") == 0 ||
        strcasecmp(s, "POV_DOWN_LEFT") == 0)                                        { *out_kind = DW8_INP_POV; *out_code = 22500; return 1; }
    if (strcasecmp(s, "POV_LEFT") == 0 || strcasecmp(s, "DPAD_LEFT") == 0)         { *out_kind = DW8_INP_POV; *out_code = 27000; return 1; }
    if (strcasecmp(s, "POV_NW") == 0 || strcasecmp(s, "DPAD_UP_LEFT") == 0 ||
        strcasecmp(s, "POV_UP_LEFT") == 0)                                          { *out_kind = DW8_INP_POV; *out_code = 31500; return 1; }

    /* Exact parameterized analog axes: LX=<v>, LY=<v>, RX=<v>, RY=<v>, LT=<v>, RT=<v>, AXIS0..5=<v> */
    const char *eq = strchr(s, '=');
    if (eq && eq > s) {
        char aname[16];
        size_t alen = (size_t)(eq - s);
        if (alen < sizeof(aname)) {
            memcpy(aname, s, alen);
            aname[alen] = '\0';
            int aidx = -1;
            if (strcasecmp(aname, "LX") == 0 || strcasecmp(aname, "AXIS0") == 0) aidx = 0;
            else if (strcasecmp(aname, "LY") == 0 || strcasecmp(aname, "AXIS1") == 0) aidx = 1;
            else if (strcasecmp(aname, "RX") == 0 || strcasecmp(aname, "AXIS2") == 0) aidx = 2;
            else if (strcasecmp(aname, "RY") == 0 || strcasecmp(aname, "AXIS3") == 0) aidx = 3;
            else if (strcasecmp(aname, "LT") == 0 || strcasecmp(aname, "AXIS4") == 0) aidx = 4;
            else if (strcasecmp(aname, "RT") == 0 || strcasecmp(aname, "AXIS5") == 0) aidx = 5;
            int32_t av = 0;
            if (aidx >= 0 && parse_axis_val_str(eq + 1, &av)) {
                *out_kind = DW8_INP_AXIS;
                *out_code = aidx;
                *out_val = av;
                return 1;
            }
        }
    }

    /* Gamepad analog axis presets */
    if (strcasecmp(s, "LX_LEFT") == 0)  { *out_kind = DW8_INP_AXIS; *out_code = 0; *out_val = -32000; return 1; }
    if (strcasecmp(s, "LX_RIGHT") == 0) { *out_kind = DW8_INP_AXIS; *out_code = 0; *out_val =  32000; return 1; }
    if (strcasecmp(s, "LY_UP") == 0)    { *out_kind = DW8_INP_AXIS; *out_code = 1; *out_val = -32000; return 1; }
    if (strcasecmp(s, "LY_DOWN") == 0)  { *out_kind = DW8_INP_AXIS; *out_code = 1; *out_val =  32000; return 1; }
    if (strcasecmp(s, "RX_LEFT") == 0)  { *out_kind = DW8_INP_AXIS; *out_code = 2; *out_val = -32000; return 1; }
    if (strcasecmp(s, "RX_RIGHT") == 0) { *out_kind = DW8_INP_AXIS; *out_code = 2; *out_val =  32000; return 1; }
    if (strcasecmp(s, "RY_UP") == 0)    { *out_kind = DW8_INP_AXIS; *out_code = 3; *out_val = -32000; return 1; }
    if (strcasecmp(s, "RY_DOWN") == 0)  { *out_kind = DW8_INP_AXIS; *out_code = 3; *out_val =  32000; return 1; }
    if (strcasecmp(s, "LT") == 0)       { *out_kind = DW8_INP_AXIS; *out_code = 4; *out_val =  32000; return 1; }
    if (strcasecmp(s, "RT") == 0)       { *out_kind = DW8_INP_AXIS; *out_code = 5; *out_val =  32000; return 1; }

    /* Raw hex DIK scancode */
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        unsigned long v = strtoul(s, NULL, 16);
        if (v > 0 && v < 256) { *out_kind = DW8_INP_KEY; *out_code = (int32_t)v; return 1; }
    }

    /* Keyboard DIK_* names */
    static const struct { const char *name; uint8_t dik; } kmap[] = {
        {"ESC", 0x01}, {"ESCAPE", 0x01},
        {"1", 0x02}, {"2", 0x03}, {"3", 0x04}, {"4", 0x05}, {"5", 0x06},
        {"6", 0x07}, {"7", 0x08}, {"8", 0x09}, {"9", 0x0A}, {"0", 0x0B},
        {"MINUS", 0x0C}, {"EQUALS", 0x0D}, {"BACKSPACE", 0x0E}, {"TAB", 0x0F},
        {"Q", 0x10}, {"W", 0x11}, {"E", 0x12}, {"R", 0x13}, {"T", 0x14},
        {"Y", 0x15}, {"U", 0x16}, {"I", 0x17}, {"O", 0x18}, {"P", 0x19},
        {"RETURN", 0x1C}, {"ENTER", 0x1C}, {"LCTRL", 0x1D}, {"CTRL", 0x1D},
        {"A", 0x1E}, {"S", 0x1F}, {"D", 0x20}, {"F", 0x21}, {"G", 0x22},
        {"H", 0x23}, {"J", 0x24}, {"K", 0x25}, {"L", 0x26},
        {"LSHIFT", 0x2A}, {"SHIFT", 0x2A},
        {"Z", 0x2C}, {"X", 0x2D}, {"C", 0x2E}, {"V", 0x2F}, {"B", 0x30},
        {"N", 0x31}, {"M", 0x32}, {"COMMA", 0x33}, {"PERIOD", 0x34}, {"SLASH", 0x35},
        {"RSHIFT", 0x36}, {"LALT", 0x38}, {"ALT", 0x38}, {"SPACE", 0x39},
        {"F1", 0x3B}, {"F2", 0x3C}, {"F3", 0x3D}, {"F4", 0x3E}, {"F5", 0x3F},
        {"F6", 0x40}, {"F7", 0x41}, {"F8", 0x42}, {"F9", 0x43}, {"F10", 0x44},
        {"F11", 0x57}, {"F12", 0x58}, {"NUMPADENTER", 0x9C},
        {"UP", 0xC8}, {"LEFT", 0xCB}, {"RIGHT", 0xCD}, {"DOWN", 0xD0},
    };
    for (size_t i = 0; i < sizeof(kmap) / sizeof(kmap[0]); ++i) {
        if (strcasecmp(s, kmap[i].name) == 0) {
            *out_kind = DW8_INP_KEY;
            *out_code = (int32_t)kmap[i].dik;
            return 1;
        }
    }
    return 0;
}

static int dw8_input_script_parse_str(const char *spec) {
    if (!spec || !spec[0]) return 0;
    const char *p = spec;
    int added = 0;
    while (*p) {
        while (*p == ',' || *p == ';' || isspace((unsigned char)*p)) p++;
        if (!*p) break;
        /* Strip # and // line comments */
        if (*p == '#' || (*p == '/' && p[1] == '/')) {
            while (*p && *p != '\n' && *p != '\r') p++;
            continue;
        }

        char tok[96];
        size_t ti = 0;
        while (*p && *p != ',' && *p != ';' && *p != '\n' && *p != '\r' && ti + 1 < sizeof(tok)) {
            if (*p == '#') break;
            if (*p == '/' && p[1] == '/') break;
            tok[ti++] = *p++;
        }
        while (ti > 0 && isspace((unsigned char)tok[ti - 1])) ti--;
        tok[ti] = '\0';
        if (ti == 0) continue;

        char *c1 = strchr(tok, ':');
        char *c2 = c1 ? strchr(c1 + 1, ':') : NULL;
        if (!c1) {
            fprintf(stderr, "[input-script] WARNING: ignoring malformed token \"%s\"\n", tok);
            continue;
        }
        *c1 = '\0';
        uint32_t frame = (uint32_t)strtoul(tok, NULL, 10);
        uint32_t dur   = 8u;
        const char *kname = c1 + 1;
        if (c2) {
            *c2 = '\0';
            dur = (uint32_t)strtoul(c2 + 1, NULL, 10);
            if (dur == 0) dur = 1u;
        }

        dw8_inp_kind_t kind = DW8_INP_KEY;
        int32_t code = 0, val = 0;
        if (!parse_key_name(kname, &kind, &code, &val)) {
            fprintf(stderr, "[input-script] WARNING: unknown key/button \"%s\"\n", kname);
            continue;
        }
        if (script_evs_reserve(g_script_ev_count + 1u)) {
            dw8_script_ev_t *ev = &g_script_evs[g_script_ev_count++];
            ev->start_frame = frame;
            ev->end_frame   = frame + dur;
            ev->kind        = kind;
            ev->code        = code;
            ev->val         = val;
            ev->active      = 0;
            snprintf(ev->label, sizeof(ev->label), "%s", kname);
            if (kind == DW8_INP_BTN || kind == DW8_INP_POV || kind == DW8_INP_AXIS) {
                g_script_has_pad = 1;
            }
            added++;
        } else {
            fprintf(stderr, "[input-script] WARNING: exceeded DW8_MAX_SCRIPT_EVENTS (%u), ignoring \"%s\"\n",
                    (unsigned)DW8_MAX_SCRIPT_EVENTS, kname);
            break;
        }
    }
    fprintf(stderr, "[input-script] Scheduled %d input events (total=%u, has_pad=%d)\n",
            added, g_script_ev_count, g_script_has_pad);
    return added;
}

int dw8_input_script_parse(const char *spec) {
    if (!spec || !spec[0]) return 0;
    int force_file = 0;
    const char *path = spec;
    if (path[0] == '@') {
        force_file = 1;
        path++;
    }
    struct stat st;
    if (force_file || (stat(path, &st) == 0 && S_ISREG(st.st_mode))) {
        FILE *fp = fopen(path, "rb");
        if (!fp) {
            fprintf(stderr, "[input-script] ERROR: failed to open replay file \"%s\": %s\n",
                    path, strerror(errno));
            return 0;
        }
        if (fseek(fp, 0, SEEK_END) != 0) {
            fclose(fp);
            return 0;
        }
        long sz = ftell(fp);
        if (sz < 0 || (unsigned long)sz > DW8_MAX_SCRIPT_FILE_BYTES) {
            fclose(fp);
            fprintf(stderr, "[input-script] ERROR: invalid replay file size (%ld) for \"%s\"\n", sz, path);
            return 0;
        }
        if (fseek(fp, 0, SEEK_SET) != 0) {
            fclose(fp);
            return 0;
        }
        char *buf = (char *)malloc((size_t)sz + 1u);
        if (!buf) {
            fclose(fp);
            return 0;
        }
        size_t got = (sz > 0) ? fread(buf, 1u, (size_t)sz, fp) : 0u;
        fclose(fp);
        buf[got] = '\0';
        int rc = dw8_input_script_parse_str(buf);
        free(buf);
        return rc;
    }
    return dw8_input_script_parse_str(spec);
}

/* ============================================================================
 * Safe guest state probe & --state-script EBNF rule engine (WP-A5 §8.3)
 * ============================================================================ */
#define DW8_MAX_STATE_RULES        64u
#define DW8_STATE_DEFAULT_STABLE   3u
#define DW8_STATE_DEFAULT_COOLDOWN 30u
#define DW8_STATE_DEFAULT_MAXFIRES 1u
#define DW8_STATE_MIN_HOLD         1u
#define DW8_STATE_MAX_HOLD         600u

#define DW8_PROBE_WORLD_MGR_VA     0x00AAEEF4u
#define DW8_PROBE_COL_MGR_OFF      0x08u
#define DW8_PROBE_UI_CTX_VA        0x00AAECF0u

typedef enum {
    DW8_STATE_LOADING_OR_PREP = 0,
    DW8_STATE_BOOT_FMV        = 1,
    DW8_STATE_MENU_2D         = 2,
    DW8_STATE_WORLD_3D_ACTIVE = 3,
    DW8_STATE_COMBAT_PEAK     = 4,
    DW8_STATE_ANY             = 5
} dw8_probe_state_t;

typedef enum {
    DW8_SACT_NOOP = 0,
    DW8_SACT_KEY  = 1,
    DW8_SACT_BTN  = 2,
    DW8_SACT_POV  = 3,
    DW8_SACT_AXIS = 4
} dw8_state_act_kind_t;

typedef struct {
    dw8_probe_state_t    state;
    uint32_t             stable_frames;
    uint32_t             cooldown_frames;
    uint32_t             max_fires;
    uint32_t             min_frame;
    uint32_t             min_draws;
    dw8_state_act_kind_t act_kind;
    int32_t              act_code;
    int32_t              act_val;
    uint32_t             hold_frames;
    char                 act_label[48];
    /* Runtime state */
    int                  active;
    uint32_t             active_until_frame;
    uint32_t             fired_count;
    int                  has_fired;
    uint32_t             last_fire_frame;
} dw8_state_rule_t;

static dw8_state_rule_t  g_state_rules[DW8_MAX_STATE_RULES];
static uint32_t          g_state_rule_count = 0u;
static int               g_state_env_checked = 0;
static dw8_probe_state_t g_probe_last_state = DW8_STATE_LOADING_OR_PREP;
static int               g_probe_has_state = 0;
static uint32_t          g_probe_stable_frames = 0u;

static const char *probe_state_name(dw8_probe_state_t s) {
    switch (s) {
        case DW8_STATE_BOOT_FMV:        return "BOOT_FMV";
        case DW8_STATE_MENU_2D:         return "MENU_2D";
        case DW8_STATE_LOADING_OR_PREP: return "LOADING_OR_PREP";
        case DW8_STATE_WORLD_3D_ACTIVE: return "WORLD_3D_ACTIVE";
        case DW8_STATE_COMBAT_PEAK:     return "COMBAT_PEAK";
        case DW8_STATE_ANY:             return "ANY";
        default:                        return "UNKNOWN";
    }
}

int dw8_probe_safe_rd32(uint32_t va, uint32_t *out) {
    if (!out) return 0;
    *out = 0u;
    if (va < DW8_IMAGE_BASE || va > (DW8_HEAP_END - 4u)) return 0;
    if ((va & 3u) != 0u) return 0;
    if (dw8_mem_check_guest_range((uint64_t)va, 4u) != 0) return 0;
    if (!dw8_mem_is_committed(va, 4u)) return 0;
    *out = rd32(va);
    return 1;
}

#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
/* Guarded byte/word/unaligned-dword read & writable-section write probes (Phase C M3.6).
 * Reads reject unmapped/uncommitted pages; writes strictly allow ONLY committed
 * Launch.exe .data/.bss ([0x00A4A000, 0x00D2D000)) and guest heap ([0x10000000, 0x80000000)),
 * NEVER writing into .text ([0x00400000, 0x009D3000)) or .rdata ([0x009D3000, 0x00A4A000)). */
int dw8_probe_safe_rd8(uint32_t va, uint8_t *out) {
    if (!out) return 0;
    *out = 0u;
    if (va < DW8_IMAGE_BASE || va > (DW8_HEAP_END - 1u)) return 0;
    if (dw8_mem_check_guest_range((uint64_t)va, 1u) != 0) return 0;
    if (!dw8_mem_is_committed(va, 1u)) return 0;
    *out = rd8(va);
    return 1;
}

int dw8_probe_safe_rd16(uint32_t va, uint16_t *out) {
    if (!out) return 0;
    *out = 0u;
    if (va < DW8_IMAGE_BASE || va > (DW8_HEAP_END - 2u)) return 0;
    if (dw8_mem_check_guest_range((uint64_t)va, 2u) != 0) return 0;
    if (!dw8_mem_is_committed(va, 2u)) return 0;
    *out = rd16(va);
    return 1;
}

int dw8_probe_safe_rd32_unaligned(uint32_t va, uint32_t *out) {
    if (!out) return 0;
    *out = 0u;
    if (va < DW8_IMAGE_BASE || va > (DW8_HEAP_END - 4u)) return 0;
    if (dw8_mem_check_guest_range((uint64_t)va, 4u) != 0) return 0;
    if (!dw8_mem_is_committed(va, 4u)) return 0;
    *out = rd32(va);
    return 1;
}

static int probe_is_writable_guest_span(uint32_t va, uint32_t size) {
    uint64_t end = (uint64_t)va + (uint64_t)size;
    int in_data_bss = (va >= 0x00A4A000u && end <= 0x00D2D000ULL);
    int in_heap     = (va >= DW8_HEAP_BASE && end <= (uint64_t)DW8_HEAP_END);
    if (!in_data_bss && !in_heap) return 0;
    if (dw8_mem_check_guest_range((uint64_t)va, (uint64_t)size) != 0) return 0;
    if (!dw8_mem_is_committed(va, size)) return 0;
    return 1;
}

static int zero_cheat_enforce_active(void) {
    const char *zc = getenv("DW8_ZERO_CHEAT_ENFORCE");
    return (zc && zc[0] != '\0' && strcmp(zc, "0") != 0) ? 1 : 0;
}

static void zero_cheat_abort_write(const char *where, uint32_t va) {
    fprintf(stderr, "[zero_cheat] FATAL: guest memory write forbidden (%s) at VA=0x%08X\n",
            where ? where : "unknown", va);
    fflush(stderr);
    _exit(4);
}

int dw8_probe_safe_wr8(uint32_t va, uint8_t val) {
    if (zero_cheat_enforce_active()) zero_cheat_abort_write("dw8_probe_safe_wr8", va);
    if (!probe_is_writable_guest_span(va, 1u)) return 0;
    wr8(va, val);
    return 1;
}

int dw8_probe_safe_wr16(uint32_t va, uint16_t val) {
    if (zero_cheat_enforce_active()) zero_cheat_abort_write("dw8_probe_safe_wr16", va);
    if (!probe_is_writable_guest_span(va, 2u)) return 0;
    wr16(va, val);
    return 1;
}

int dw8_probe_safe_wr32(uint32_t va, uint32_t val) {
    if (zero_cheat_enforce_active()) zero_cheat_abort_write("dw8_probe_safe_wr32", va);
    if (!probe_is_writable_guest_span(va, 4u)) return 0;
    wr32(va, val);
    return 1;
}

void dw8_probe_inject_key(uint8_t dik_code, int down) {
#ifdef DW8_ENABLE_SDL2
    dw8_input_inject_key(dik_code, down ? 1 : 0);
#else
    hl_push_key(dik_code, down ? 1 : 0);
#endif
}

void dw8_probe_inject_button(int btn_idx, int down) {
    g_script_has_pad = 1;
#ifdef DW8_ENABLE_SDL2
    dw8_input_inject_button(btn_idx, down ? 1 : 0);
#else
    (void)btn_idx;
    (void)down;
#endif
}
#endif /* DW8_TEST_AUTOMATION */

int dw8_probe_classify_state_for_test(int fmv_playing,
                                      int world_ok, uint32_t world_va,
                                      int col_ok, uint32_t col_va,
                                      int ui_ok, uint32_t ui_va,
                                      uint32_t draws) {
    if (fmv_playing == 1) {
        return (int)DW8_STATE_BOOT_FMV;
    }
    if (fmv_playing == 0 && world_ok && world_va != 0u && col_ok && col_va != 0u && draws >= 1000u) {
        return (int)DW8_STATE_COMBAT_PEAK;
    }
    if (fmv_playing == 0 && world_ok && world_va != 0u && col_ok && col_va != 0u && draws >= 150u && draws <= 999u) {
        return (int)DW8_STATE_WORLD_3D_ACTIVE;
    }
    if (fmv_playing == 0 && (!world_ok || world_va == 0u || !col_ok || col_va == 0u) &&
        ui_ok && ui_va != 0u && draws >= 1u && draws < 150u) {
        return (int)DW8_STATE_MENU_2D;
    }
    return (int)DW8_STATE_LOADING_OR_PREP;
}

int dw8_probe_current_state(uint32_t *out_draws) {
    int fmv = dw8_dshow_is_playing() ? 1 : 0;
    uint32_t draws = dw8_d3d9_get_last_frame_draws();
    if (out_draws) *out_draws = draws;
    uint32_t world_va = 0u, col_va = 0u, ui_va = 0u;
    int world_ok = dw8_probe_safe_rd32(DW8_PROBE_WORLD_MGR_VA, &world_va);
    int col_ok = 0;
    if (world_ok && world_va != 0u && world_va <= (DW8_HEAP_END - DW8_PROBE_COL_MGR_OFF - 4u)) {
        col_ok = dw8_probe_safe_rd32(world_va + DW8_PROBE_COL_MGR_OFF, &col_va);
    }
    int ui_ok = dw8_probe_safe_rd32(DW8_PROBE_UI_CTX_VA, &ui_va);
    return dw8_probe_classify_state_for_test(fmv, world_ok, world_va, col_ok, col_va, ui_ok, ui_va, draws);
}

static void ss_set_err(char *err_buf, size_t err_cap, const char *src,
                       uint32_t line, uint32_t col, const char *msg) {
    if (err_buf && err_cap > 0) {
        snprintf(err_buf, err_cap, "[state-script] %s:%u:%u: %s",
                 (src && src[0]) ? src : "<inline>", line, col, msg);
    }
}

static void ss_skip_hws(const char **pp, uint32_t *col) {
    while (**pp == ' ' || **pp == '\t' || **pp == '\r') {
        (*pp)++;
        (*col)++;
    }
}

static int ss_parse_ident(const char **pp, uint32_t *col, char *out, size_t out_cap) {
    size_t n = 0;
    while (isalnum((unsigned char)**pp) || **pp == '_') {
        if (n + 1 >= out_cap) return -1;
        out[n++] = **pp;
        (*pp)++;
        (*col)++;
    }
    out[n] = '\0';
    return (n > 0) ? 1 : 0;
}

static int ss_parse_uint32(const char **pp, uint32_t *col, uint32_t *out) {
    if (!isdigit((unsigned char)**pp)) return 0;
    uint64_t v = 0;
    while (isdigit((unsigned char)**pp)) {
        uint64_t d = (uint64_t)(**pp - '0');
        if (v > (0xFFFFFFFFull - d) / 10ull) return -1; /* overflow */
        v = v * 10ull + d;
        (*pp)++;
        (*col)++;
    }
    *out = (uint32_t)v;
    return 1;
}

static int ss_parse_i16(const char **pp, uint32_t *col, int32_t *out) {
    int neg = 0;
    if (**pp == '-') {
        neg = 1;
        (*pp)++;
        (*col)++;
    }
    if (!isdigit((unsigned char)**pp)) return 0;
    uint64_t v = 0;
    uint64_t limit = neg ? 32768ull : 32767ull;
    while (isdigit((unsigned char)**pp)) {
        uint64_t d = (uint64_t)(**pp - '0');
        if (v > (limit - d) / 10ull) return -1; /* out of [-32768, 32767] */
        v = v * 10ull + d;
        (*pp)++;
        (*col)++;
    }
    *out = neg ? -(int32_t)v : (int32_t)v;
    return 1;
}

static int ss_lookup_state(const char *s, dw8_probe_state_t *out) {
    if (strcmp(s, "BOOT_FMV") == 0)        { *out = DW8_STATE_BOOT_FMV; return 1; }
    if (strcmp(s, "MENU_2D") == 0)         { *out = DW8_STATE_MENU_2D; return 1; }
    if (strcmp(s, "LOADING_OR_PREP") == 0) { *out = DW8_STATE_LOADING_OR_PREP; return 1; }
    if (strcmp(s, "WORLD_3D_ACTIVE") == 0) { *out = DW8_STATE_WORLD_3D_ACTIVE; return 1; }
    if (strcmp(s, "COMBAT_PEAK") == 0)     { *out = DW8_STATE_COMBAT_PEAK; return 1; }
    if (strcmp(s, "ANY") == 0)             { *out = DW8_STATE_ANY; return 1; }
    return 0;
}

static int ss_lookup_key(const char *s, int32_t *out_dik) {
    static const struct { const char *name; uint8_t dik; } kmap[] = {
        {"SPACE", 0x39}, {"RETURN", 0x1C}, {"ESCAPE", 0x01},
        {"UP", 0xC8}, {"DOWN", 0xD0}, {"LEFT", 0xCB}, {"RIGHT", 0xCD},
        {"J", 0x24}, {"K", 0x25}, {"L", 0x26}, {"I", 0x17},
        {"W", 0x11}, {"A", 0x1E}, {"S", 0x1F}, {"D", 0x20},
        {"F12", 0x58},
    };
    for (size_t i = 0; i < sizeof(kmap) / sizeof(kmap[0]); ++i) {
        if (strcmp(s, kmap[i].name) == 0) {
            *out_dik = (int32_t)kmap[i].dik;
            return 1;
        }
    }
    return 0;
}

static int ss_lookup_btn(const char *s, int32_t *out_btn) {
    static const struct { const char *name; int32_t idx; } bmap[] = {
        {"A", 0}, {"B", 1}, {"X", 2}, {"Y", 3},
        {"LB", 4}, {"RB", 5}, {"BACK", 6}, {"START", 7},
        {"L3", 8}, {"R3", 9},
    };
    for (size_t i = 0; i < sizeof(bmap) / sizeof(bmap[0]); ++i) {
        if (strcmp(s, bmap[i].name) == 0) {
            *out_btn = bmap[i].idx;
            return 1;
        }
    }
    return 0;
}

static int ss_lookup_pov(const char *s, int32_t *out_deg) {
    static const struct { const char *name; int32_t deg; } pmap[] = {
        {"N", 0}, {"NE", 4500}, {"E", 9000}, {"SE", 13500},
        {"S", 18000}, {"SW", 22500}, {"W", 27000}, {"NW", 31500},
    };
    for (size_t i = 0; i < sizeof(pmap) / sizeof(pmap[0]); ++i) {
        if (strcmp(s, pmap[i].name) == 0) {
            *out_deg = pmap[i].deg;
            return 1;
        }
    }
    return 0;
}

static int ss_lookup_axis(const char *s, int32_t *out_axis) {
    static const struct { const char *name; int32_t idx; } amap[] = {
        {"LX", 0}, {"LY", 1}, {"RX", 2}, {"RY", 3}, {"LT", 4}, {"RT", 5},
    };
    for (size_t i = 0; i < sizeof(amap) / sizeof(amap[0]); ++i) {
        if (strcmp(s, amap[i].name) == 0) {
            *out_axis = amap[i].idx;
            return 1;
        }
    }
    return 0;
}

int dw8_state_script_parse_str(const char *script, const char *source_name,
                               char *err_buf, size_t err_cap) {
    if (err_buf && err_cap > 0) err_buf[0] = '\0';
    if (!script) {
        ss_set_err(err_buf, err_cap, source_name, 1u, 1u, "null script pointer");
        return 2;
    }

    dw8_state_rule_t tmp_rules[DW8_MAX_STATE_RULES];
    uint32_t tmp_count = 0u;
    int has_pad = 0;

    const char *p = script;
    uint32_t line = 1u;
    uint32_t col = 1u;

    for (;;) {
        ss_skip_hws(&p, &col);
        if (*p == '\0') break;
        if (*p == '#') {
            while (*p && *p != '\n') { p++; col++; }
            continue;
        }
        if (*p == '\n') { p++; line++; col = 1u; continue; }
        if (*p == ';')  { p++; col++; continue; }

        if (tmp_count >= DW8_MAX_STATE_RULES) {
            ss_set_err(err_buf, err_cap, source_name, line, col,
                       "exceeded maximum rule count (64)");
            return 2;
        }

        uint32_t tok_col = col;
        char tok[64];
        if (ss_parse_ident(&p, &col, tok, sizeof(tok)) != 1 || strcmp(tok, "WHEN") != 0) {
            ss_set_err(err_buf, err_cap, source_name, line, tok_col,
                       "expected 'WHEN' keyword");
            return 2;
        }

        ss_skip_hws(&p, &col);
        tok_col = col;
        if (ss_parse_ident(&p, &col, tok, sizeof(tok)) != 1) {
            ss_set_err(err_buf, err_cap, source_name, line, tok_col,
                       "expected state identifier after 'WHEN'");
            return 2;
        }
        dw8_state_rule_t rule;
        memset(&rule, 0, sizeof(rule));
        rule.stable_frames   = DW8_STATE_DEFAULT_STABLE;
        rule.cooldown_frames = DW8_STATE_DEFAULT_COOLDOWN;
        rule.max_fires       = DW8_STATE_DEFAULT_MAXFIRES;
        if (!ss_lookup_state(tok, &rule.state)) {
            char msg[128];
            snprintf(msg, sizeof(msg), "unknown state '%s'", tok);
            ss_set_err(err_buf, err_cap, source_name, line, tok_col, msg);
            return 2;
        }

        int saw_arrow = 0;
        for (;;) {
            ss_skip_hws(&p, &col);
            if (p[0] == '-' && p[1] == '>') {
                p += 2;
                col += 2u;
                saw_arrow = 1;
                break;
            }
            if (*p == '\0' || *p == '\n' || *p == ';' || *p == '#') {
                ss_set_err(err_buf, err_cap, source_name, line, col,
                           "expected '->' before action");
                return 2;
            }
            tok_col = col;
            if (ss_parse_ident(&p, &col, tok, sizeof(tok)) != 1) {
                ss_set_err(err_buf, err_cap, source_name, line, tok_col,
                           "expected clause keyword or '->'");
                return 2;
            }
            if (strcmp(tok, "STABLE_FRAMES") == 0 || strcmp(tok, "COOLDOWN") == 0 ||
                strcmp(tok, "FRAME") == 0 || strcmp(tok, "DRAWS") == 0) {
                ss_skip_hws(&p, &col);
                if (p[0] != '>' || p[1] != '=') {
                    char msg[128];
                    snprintf(msg, sizeof(msg), "expected '>=' after clause '%s'", tok);
                    ss_set_err(err_buf, err_cap, source_name, line, col, msg);
                    return 2;
                }
                p += 2; col += 2u;
                ss_skip_hws(&p, &col);
                uint32_t v_col = col;
                uint32_t val = 0u;
                int pr = ss_parse_uint32(&p, &col, &val);
                if (pr != 1) {
                    ss_set_err(err_buf, err_cap, source_name, line, v_col,
                               pr < 0 ? "unsigned integer overflow in clause value"
                                      : "expected unsigned integer in clause value");
                    return 2;
                }
                if (strcmp(tok, "STABLE_FRAMES") == 0) rule.stable_frames = val;
                else if (strcmp(tok, "COOLDOWN") == 0) rule.cooldown_frames = val;
                else if (strcmp(tok, "FRAME") == 0)    rule.min_frame = val;
                else                                    rule.min_draws = val;
            } else if (strcmp(tok, "MAX_FIRES") == 0) {
                ss_skip_hws(&p, &col);
                uint32_t v_col = col;
                uint32_t val = 0u;
                int pr = ss_parse_uint32(&p, &col, &val);
                if (pr != 1) {
                    ss_set_err(err_buf, err_cap, source_name, line, v_col,
                               pr < 0 ? "unsigned integer overflow in MAX_FIRES"
                                      : "expected unsigned integer after MAX_FIRES");
                    return 2;
                }
                rule.max_fires = val;
            } else {
                char msg[128];
                snprintf(msg, sizeof(msg), "unknown clause '%s'", tok);
                ss_set_err(err_buf, err_cap, source_name, line, tok_col, msg);
                return 2;
            }
        }

        if (!saw_arrow) {
            ss_set_err(err_buf, err_cap, source_name, line, col, "missing '->'");
            return 2;
        }

        ss_skip_hws(&p, &col);
        tok_col = col;
        char act_kind_tok[32];
        if (ss_parse_ident(&p, &col, act_kind_tok, sizeof(act_kind_tok)) != 1) {
            ss_set_err(err_buf, err_cap, source_name, line, tok_col,
                       "expected action after '->'");
            return 2;
        }

        if (strcmp(act_kind_tok, "NOOP") == 0) {
            rule.act_kind = DW8_SACT_NOOP;
            snprintf(rule.act_label, sizeof(rule.act_label), "NOOP");
        } else if (strcmp(act_kind_tok, "KEY") == 0 || strcmp(act_kind_tok, "BTN") == 0 ||
                   strcmp(act_kind_tok, "POV") == 0) {
            if (*p != ':') {
                ss_set_err(err_buf, err_cap, source_name, line, col,
                           "expected ':' after action type");
                return 2;
            }
            p++; col++;
            uint32_t name_col = col;
            char name_tok[32];
            if (ss_parse_ident(&p, &col, name_tok, sizeof(name_tok)) != 1) {
                ss_set_err(err_buf, err_cap, source_name, line, name_col,
                           "expected action target name after ':'");
                return 2;
            }
            if (strcmp(act_kind_tok, "KEY") == 0) {
                if (!ss_lookup_key(name_tok, &rule.act_code)) {
                    char msg[128];
                    snprintf(msg, sizeof(msg), "unknown key_name '%s'", name_tok);
                    ss_set_err(err_buf, err_cap, source_name, line, name_col, msg);
                    return 2;
                }
                rule.act_kind = DW8_SACT_KEY;
            } else if (strcmp(act_kind_tok, "BTN") == 0) {
                if (!ss_lookup_btn(name_tok, &rule.act_code)) {
                    char msg[128];
                    snprintf(msg, sizeof(msg), "unknown btn_name '%s'", name_tok);
                    ss_set_err(err_buf, err_cap, source_name, line, name_col, msg);
                    return 2;
                }
                rule.act_kind = DW8_SACT_BTN;
                has_pad = 1;
            } else {
                if (!ss_lookup_pov(name_tok, &rule.act_code)) {
                    char msg[128];
                    snprintf(msg, sizeof(msg), "unknown pov_dir '%s'", name_tok);
                    ss_set_err(err_buf, err_cap, source_name, line, name_col, msg);
                    return 2;
                }
                rule.act_kind = DW8_SACT_POV;
                has_pad = 1;
            }
            if (*p != ':') {
                ss_set_err(err_buf, err_cap, source_name, line, col,
                           "expected ':hold_frames' in action");
                return 2;
            }
            p++; col++;
            uint32_t hold_col = col;
            uint32_t hold = 0u;
            int pr = ss_parse_uint32(&p, &col, &hold);
            if (pr != 1 || hold < DW8_STATE_MIN_HOLD || hold > DW8_STATE_MAX_HOLD) {
                ss_set_err(err_buf, err_cap, source_name, line, hold_col,
                           "hold_frames must be an integer in [1, 600]");
                return 2;
            }
            rule.hold_frames = hold;
            snprintf(rule.act_label, sizeof(rule.act_label), "%s:%s:%u",
                     act_kind_tok, name_tok, hold);
        } else if (strcmp(act_kind_tok, "AXIS") == 0) {
            if (*p != ':') {
                ss_set_err(err_buf, err_cap, source_name, line, col,
                           "expected ':' after AXIS");
                return 2;
            }
            p++; col++;
            uint32_t name_col = col;
            char name_tok[32];
            if (ss_parse_ident(&p, &col, name_tok, sizeof(name_tok)) != 1 ||
                !ss_lookup_axis(name_tok, &rule.act_code)) {
                char msg[128];
                snprintf(msg, sizeof(msg), "unknown axis_name '%s'", name_tok);
                ss_set_err(err_buf, err_cap, source_name, line, name_col, msg);
                return 2;
            }
            rule.act_kind = DW8_SACT_AXIS;
            has_pad = 1;
            if (*p != ':') {
                ss_set_err(err_buf, err_cap, source_name, line, col,
                           "expected ':signed_int16' in AXIS action");
                return 2;
            }
            p++; col++;
            uint32_t val_col = col;
            int32_t aval = 0;
            int vr = ss_parse_i16(&p, &col, &aval);
            if (vr != 1) {
                ss_set_err(err_buf, err_cap, source_name, line, val_col,
                           "AXIS value must be signed_int16 in [-32768, 32767]");
                return 2;
            }
            rule.act_val = aval;
            if (*p != ':') {
                ss_set_err(err_buf, err_cap, source_name, line, col,
                           "expected ':hold_frames' in AXIS action");
                return 2;
            }
            p++; col++;
            uint32_t hold_col = col;
            uint32_t hold = 0u;
            int hr = ss_parse_uint32(&p, &col, &hold);
            if (hr != 1 || hold < DW8_STATE_MIN_HOLD || hold > DW8_STATE_MAX_HOLD) {
                ss_set_err(err_buf, err_cap, source_name, line, hold_col,
                           "hold_frames must be an integer in [1, 600]");
                return 2;
            }
            rule.hold_frames = hold;
            snprintf(rule.act_label, sizeof(rule.act_label), "AXIS:%s:%d:%u",
                     name_tok, aval, hold);
        } else {
            char msg[128];
            snprintf(msg, sizeof(msg), "unknown action '%s'", act_kind_tok);
            ss_set_err(err_buf, err_cap, source_name, line, tok_col, msg);
            return 2;
        }

        ss_skip_hws(&p, &col);
        if (*p == '#') {
            while (*p && *p != '\n') { p++; col++; }
        }
        if (*p == ';') {
            p++; col++;
        } else if (*p == '\n') {
            p++; line++; col = 1u;
        } else if (*p != '\0') {
            ss_set_err(err_buf, err_cap, source_name, line, col,
                       "unexpected trailing token after action");
            return 2;
        }

        tmp_rules[tmp_count++] = rule;
    }

    memcpy(g_state_rules, tmp_rules, (size_t)tmp_count * sizeof(dw8_state_rule_t));
    g_state_rule_count = tmp_count;
    g_probe_has_state = 0;
    g_probe_stable_frames = 0u;
    if (has_pad) g_script_has_pad = 1;
    fprintf(stderr, "[state-script] Loaded %u state rules from %s\n",
            tmp_count, (source_name && source_name[0]) ? source_name : "<inline>");
    return 0;
}

int dw8_input_load_state_script(const char *path_or_inline) {
    g_state_env_checked = 1;
    const char *spec = path_or_inline;
    if (!spec || !spec[0]) {
        spec = getenv("DW8_STATE_SCRIPT");
        if (!spec || !spec[0]) return 0;
    }

    int force_file = 0;
    if (spec[0] == '@') {
        force_file = 1;
        spec++;
    }

    struct stat st;
    int is_reg_file = (stat(spec, &st) == 0 && S_ISREG(st.st_mode));
    char err_buf[256];
    err_buf[0] = '\0';

    if (force_file || is_reg_file) {
        FILE *fp = fopen(spec, "rb");
        if (!fp) {
            fprintf(stderr, "[state-script] %s:1:1: failed to open file: %s\n",
                    spec, strerror(errno));
            return 2;
        }
        if (fseek(fp, 0, SEEK_END) != 0) {
            fclose(fp);
            fprintf(stderr, "[state-script] %s:1:1: failed to seek file\n", spec);
            return 2;
        }
        long sz = ftell(fp);
        if (sz < 0 || sz > 262144L) {
            fclose(fp);
            fprintf(stderr, "[state-script] %s:1:1: invalid file size (%ld)\n", spec, sz);
            return 2;
        }
        if (fseek(fp, 0, SEEK_SET) != 0) {
            fclose(fp);
            fprintf(stderr, "[state-script] %s:1:1: failed to rewind file\n", spec);
            return 2;
        }
        char *buf = (char *)malloc((size_t)sz + 1u);
        if (!buf) {
            fclose(fp);
            fprintf(stderr, "[state-script] %s:1:1: out of memory\n", spec);
            return 2;
        }
        size_t got = (sz > 0) ? fread(buf, 1u, (size_t)sz, fp) : 0u;
        fclose(fp);
        buf[got] = '\0';
        int rc = dw8_state_script_parse_str(buf, spec, err_buf, sizeof(err_buf));
        free(buf);
        if (rc != 0) {
            fprintf(stderr, "%s\n", err_buf);
        }
        return rc;
    }

    int rc = dw8_state_script_parse_str(spec, "<inline>", err_buf, sizeof(err_buf));
    if (rc != 0) {
        fprintf(stderr, "%s\n", err_buf);
    }
    return rc;
}

static void state_rule_apply_action(const dw8_state_rule_t *r, int press) {
#ifdef DW8_ENABLE_SDL2
    if (r->act_kind == DW8_SACT_KEY) {
        dw8_input_inject_key((uint8_t)r->act_code, press);
    } else if (r->act_kind == DW8_SACT_BTN) {
        dw8_input_inject_button((int)r->act_code, press);
    } else if (r->act_kind == DW8_SACT_AXIS) {
        dw8_input_inject_axis((int)r->act_code, press ? (int16_t)r->act_val : 0);
    }
#else
    if (r->act_kind == DW8_SACT_KEY) {
        hl_push_key((uint8_t)r->act_code, press);
    }
#endif
}

static void rec_ensure_init(void);

static void dw8_input_ensure_env_scripts_loaded(void) {
    if (!g_input_env_checked) {
        g_input_env_checked = 1;
        const char *env_is = getenv("DW8_INPUT_SCRIPT");
        if (env_is && env_is[0] != '\0') {
            (void)dw8_input_script_parse(env_is);
        }
        const char *env_gr = getenv("DW8_GAMEPAD_REPLAY");
        if (env_gr && env_gr[0] != '\0') {
            (void)dw8_input_script_parse(env_gr);
            g_script_has_pad = 1;
        }
        const char *env_rec = getenv("DW8_RECORD_GAMEPAD_REPLAY");
        if (env_rec && env_rec[0] != '\0') {
            g_script_has_pad = 1;
            rec_ensure_init();
        }
        const char *env_vp = getenv("DW8_VIRTUAL_GAMEPAD");
        if (env_vp && strcmp(env_vp, "1") == 0) {
            g_script_has_pad = 1;
        }
    }
    if (!g_state_env_checked) {
        g_state_env_checked = 1;
        const char *env_ss = getenv("DW8_STATE_SCRIPT");
        if (env_ss && env_ss[0] != '\0') {
            if (dw8_input_load_state_script(env_ss) != 0) {
                exit(2);
            }
        }
    }
}

/* Coalesced virtual gamepad replay recorder (DW8_RECORD_GAMEPAD_REPLAY=<path>) */
static char     g_rec_path[1024];
static int      g_rec_inited = 0;
static FILE    *g_rec_fp = NULL;
static uint32_t g_rec_btn_start[32];
static uint8_t  g_rec_btn_active[32];
static uint32_t g_rec_pov_start = 0u;
static uint32_t g_rec_pov_val   = 0xFFFFFFFFu;
static uint32_t g_rec_axis_start[6];
static int16_t  g_rec_axis_val[6];
static uint8_t  g_rec_axis_active[6];
static uint32_t g_rec_last_frame = 0u;

static const char *rec_btn_name(int idx) {
    static const char *const kNames[12] = {
        "PAD_A", "PAD_B", "PAD_X", "PAD_Y",
        "PAD_LB", "PAD_RB", "PAD_BACK", "PAD_START",
        "PAD_L3", "PAD_R3", "PAD_LT", "PAD_RT"
    };
    if (idx >= 0 && idx < 12) return kNames[idx];
    static char buf[16];
    snprintf(buf, sizeof(buf), "BTN%d", idx);
    return buf;
}

static const char *rec_pov_name(uint32_t pov) {
    switch (pov) {
        case 0u:     return "POV_UP";
        case 4500u:  return "POV_NE";
        case 9000u:  return "POV_RIGHT";
        case 13500u: return "POV_SE";
        case 18000u: return "POV_DOWN";
        case 22500u: return "POV_SW";
        case 27000u: return "POV_LEFT";
        case 31500u: return "POV_NW";
        default:     return NULL;
    }
}

static void rec_emit_span(uint32_t start_f, uint32_t end_f_excl, const char *tok) {
    if (!g_rec_fp || !tok || end_f_excl <= start_f) return;
    fprintf(g_rec_fp, "%u:%s:%u\n", start_f, tok, end_f_excl - start_f);
}

static void rec_ensure_init(void) {
    if (g_rec_inited) return;
    g_rec_inited = 1;
    const char *out = getenv("DW8_RECORD_GAMEPAD_REPLAY");
    if (!out || !out[0]) return;
    snprintf(g_rec_path, sizeof(g_rec_path), "%s", out);
    char tmp_path[1088];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", g_rec_path);
    g_rec_fp = fopen(tmp_path, "wb");
    if (g_rec_fp) {
        fprintf(g_rec_fp, "# dw8-recomp deterministic gamepad replay stream (1-based Present frames)\n");
        g_script_has_pad = 1;
        fprintf(stderr, "[input-rec] Recording virtual gamepad replay -> %s\n", g_rec_path);
    } else {
        fprintf(stderr, "[input-rec] WARNING: failed to open '%s': %s\n", tmp_path, strerror(errno));
    }
}

static void rec_on_frame_tick(uint32_t frame, int any_pov, uint32_t pov_val) {
    rec_ensure_init();
    if (!g_rec_fp) return;
    g_rec_last_frame = frame;
    uint8_t cur_btn[32];
    memset(cur_btn, 0, sizeof(cur_btn));
    int16_t cur_axis[6];
    uint8_t cur_axis_on[6];
    memset(cur_axis, 0, sizeof(cur_axis));
    memset(cur_axis_on, 0, sizeof(cur_axis_on));
    uint32_t eff_pov = any_pov ? pov_val : 0xFFFFFFFFu;

    for (uint32_t i = 0u; i < g_script_ev_count; ++i) {
        const dw8_script_ev_t *ev = &g_script_evs[i];
        int on = (frame >= ev->start_frame && frame < ev->end_frame) ? 1 : 0;
        if (!on) continue;
        if (ev->kind == DW8_INP_BTN && ev->code >= 0 && ev->code < 32) {
            cur_btn[ev->code] = 1u;
        } else if (ev->kind == DW8_INP_AXIS && ev->code >= 0 && ev->code < 6) {
            cur_axis[ev->code] = (int16_t)ev->val;
            cur_axis_on[ev->code] = 1u;
        }
    }
    for (int b = 0; b < 32; ++b) {
        if (cur_btn[b] && !g_rec_btn_active[b]) {
            g_rec_btn_active[b] = 1u;
            g_rec_btn_start[b] = frame;
        } else if (!cur_btn[b] && g_rec_btn_active[b]) {
            rec_emit_span(g_rec_btn_start[b], frame, rec_btn_name(b));
            g_rec_btn_active[b] = 0u;
        }
    }
    if (eff_pov != g_rec_pov_val) {
        if (g_rec_pov_val != 0xFFFFFFFFu) {
            const char *pn = rec_pov_name(g_rec_pov_val);
            if (pn) rec_emit_span(g_rec_pov_start, frame, pn);
        }
        g_rec_pov_val = eff_pov;
        g_rec_pov_start = frame;
    }
    static const char *const kAxisNames[6] = { "LX", "LY", "RX", "RY", "LT", "RT" };
    for (int a = 0; a < 6; ++a) {
        if (g_rec_axis_active[a] && (!cur_axis_on[a] || cur_axis[a] != g_rec_axis_val[a])) {
            char tok[32];
            snprintf(tok, sizeof(tok), "%s=%d", kAxisNames[a], (int)g_rec_axis_val[a]);
            rec_emit_span(g_rec_axis_start[a], frame, tok);
            g_rec_axis_active[a] = 0u;
        }
        if (cur_axis_on[a] && !g_rec_axis_active[a]) {
            g_rec_axis_active[a] = 1u;
            g_rec_axis_val[a] = cur_axis[a];
            g_rec_axis_start[a] = frame;
        }
    }
}

static void rec_flush_and_close(void) {
    if (!g_rec_fp) {
        g_rec_inited = 0;
        return;
    }
    uint32_t end_f = g_rec_last_frame + 1u;
    for (int b = 0; b < 32; ++b) {
        if (g_rec_btn_active[b]) {
            rec_emit_span(g_rec_btn_start[b], end_f, rec_btn_name(b));
            g_rec_btn_active[b] = 0u;
        }
    }
    if (g_rec_pov_val != 0xFFFFFFFFu) {
        const char *pn = rec_pov_name(g_rec_pov_val);
        if (pn) rec_emit_span(g_rec_pov_start, end_f, pn);
        g_rec_pov_val = 0xFFFFFFFFu;
    }
    static const char *const kAxisNames[6] = { "LX", "LY", "RX", "RY", "LT", "RT" };
    for (int a = 0; a < 6; ++a) {
        if (g_rec_axis_active[a]) {
            char tok[32];
            snprintf(tok, sizeof(tok), "%s=%d", kAxisNames[a], (int)g_rec_axis_val[a]);
            rec_emit_span(g_rec_axis_start[a], end_f, tok);
            g_rec_axis_active[a] = 0u;
        }
    }
    fflush(g_rec_fp);
    fclose(g_rec_fp);
    g_rec_fp = NULL;
    char tmp_path[1088];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", g_rec_path);
    if (rename(tmp_path, g_rec_path) == 0) {
        fprintf(stderr, "[input-rec] Saved replay stream -> %s\n", g_rec_path);
    } else {
        fprintf(stderr, "[input-rec] WARNING: rename(%s -> %s) failed: %s\n",
                tmp_path, g_rec_path, strerror(errno));
    }
    g_rec_path[0] = '\0';
    g_rec_inited = 0;
    g_rec_last_frame = 0u;
}

void dw8_input_script_tick(uint32_t frame) {
    dw8_input_ensure_env_scripts_loaded();
    dw8_vcomp_check_ktgl_ctx();
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    int nav_active = 0;
    if (dw8_mem_scan_on_tick) {
        dw8_mem_scan_on_tick(frame);
    }
    if (dw8_nav_global_on_tick) {
        dw8_nav_global_on_tick(frame);
    }
    if (dw8_cheat_tick) {
        dw8_cheat_tick(frame);
    }
    if (dw8_combat_global_on_tick) {
        dw8_combat_global_on_tick(frame);
    }
    if ((dw8_nav_global_is_active && dw8_nav_global_is_active()) ||
        (dw8_combat_global_is_active && dw8_combat_global_is_active())) {
        nav_active = 1;
    }
    if (nav_active) {
        if (dw8_level_watch_on_frame) {
            uint32_t lw_draws = 0u;
            dw8_probe_state_t lw_state = (dw8_probe_state_t)dw8_probe_current_state(&lw_draws);
            uint32_t lw_world_va = 0u;
            (void)dw8_probe_safe_rd32(DW8_PROBE_WORLD_MGR_VA, &lw_world_va);
            (void)dw8_level_watch_on_frame(lw_state == DW8_STATE_LOADING_OR_PREP, lw_world_va);
        }
        return;
    }
    if (g_script_ev_count == 0 && g_state_rule_count == 0) return;
#else
    if (g_script_ev_count == 0 && g_state_rule_count == 0) return;
#endif

    int any_pov_active = 0;
    uint32_t active_pov = 0xFFFFFFFFu;
    int pov_changed = 0;

    for (uint32_t i = 0; i < g_script_ev_count; ++i) {
        dw8_script_ev_t *ev = &g_script_evs[i];
        int should_be_active = (frame >= ev->start_frame && frame < ev->end_frame) ? 1 : 0;
        if (ev->kind == DW8_INP_POV && should_be_active) {
            any_pov_active = 1;
            active_pov = (uint32_t)ev->code;
        }
        if (should_be_active != ev->active) {
            ev->active = should_be_active;
            fprintf(stderr, "[input-script] frame=%u %s %s\n",
                    frame, should_be_active ? "PRESS" : "RELEASE", ev->label);
#ifdef DW8_ENABLE_SDL2
            if (ev->kind == DW8_INP_KEY) {
                dw8_input_inject_key((uint8_t)ev->code, should_be_active);
            } else if (ev->kind == DW8_INP_BTN) {
                dw8_input_inject_button((int)ev->code, should_be_active);
            } else if (ev->kind == DW8_INP_AXIS) {
                dw8_input_inject_axis((int)ev->code, should_be_active ? (int16_t)ev->val : 0);
            } else if (ev->kind == DW8_INP_POV) {
                pov_changed = 1;
            }
#else
            if (ev->kind == DW8_INP_KEY) {
                hl_push_key((uint8_t)ev->code, should_be_active);
            }
            (void)pov_changed;
            (void)any_pov_active;
            (void)active_pov;
#endif
        }
    }

    if (dw8_level_watch_on_frame) {
        uint32_t lw_draws = 0u;
        dw8_probe_state_t lw_state = (dw8_probe_state_t)dw8_probe_current_state(&lw_draws);
        uint32_t lw_world_va = 0u;
        (void)dw8_probe_safe_rd32(DW8_PROBE_WORLD_MGR_VA, &lw_world_va);
        (void)dw8_level_watch_on_frame(lw_state == DW8_STATE_LOADING_OR_PREP, lw_world_va);
    }

    if (g_state_rule_count > 0u) {
        uint32_t draws = 0u;
        dw8_probe_state_t cur_state = (dw8_probe_state_t)dw8_probe_current_state(&draws);
        if (!g_probe_has_state || cur_state != g_probe_last_state) {
            g_probe_has_state = 1;
            g_probe_last_state = cur_state;
            g_probe_stable_frames = 1u;
        } else {
            g_probe_stable_frames++;
        }

        for (uint32_t i = 0; i < g_state_rule_count; ++i) {
            dw8_state_rule_t *r = &g_state_rules[i];
            if (r->active && frame >= r->active_until_frame) {
                r->active = 0;
                fprintf(stderr, "[state-script] frame=%u rule=%u RELEASE %s\n",
                        frame, i, r->act_label);
                if (r->act_kind == DW8_SACT_POV) {
                    pov_changed = 1;
                } else {
                    state_rule_apply_action(r, 0);
                }
            }
            if (r->active && r->act_kind == DW8_SACT_POV) {
                any_pov_active = 1;
                active_pov = (uint32_t)r->act_code;
            }
        }

        for (uint32_t i = 0; i < g_state_rule_count; ++i) {
            dw8_state_rule_t *r = &g_state_rules[i];
            if (r->active) continue;
            if (r->fired_count >= r->max_fires) continue;
            if (r->state != DW8_STATE_ANY && r->state != cur_state) continue;
            if (g_probe_stable_frames < r->stable_frames) continue;
            if (frame < r->min_frame) continue;
            if (draws < r->min_draws) continue;
            if (r->has_fired && (frame < r->last_fire_frame ||
                                 (frame - r->last_fire_frame) < r->cooldown_frames)) {
                continue;
            }
            r->has_fired = 1;
            r->last_fire_frame = frame;
            r->fired_count++;
            if (r->act_kind == DW8_SACT_NOOP) {
                fprintf(stderr, "[state-script] frame=%u rule=%u state=%s draws=%u NOOP\n",
                        frame, i, probe_state_name(cur_state), draws);
            } else {
                r->active = 1;
                r->active_until_frame = frame + r->hold_frames;
                fprintf(stderr, "[state-script] frame=%u rule=%u state=%s draws=%u FIRE %s\n",
                        frame, i, probe_state_name(cur_state), draws, r->act_label);
                if (r->act_kind == DW8_SACT_POV) {
                    any_pov_active = 1;
                    active_pov = (uint32_t)r->act_code;
                    pov_changed = 1;
                } else {
                    state_rule_apply_action(r, 1);
                }
            }
        }
    }
#ifdef DW8_ENABLE_SDL2
    if (pov_changed) {
        dw8_input_inject_pov(any_pov_active ? active_pov : 0xFFFFFFFFu);
    }
#endif
    rec_on_frame_tick(frame, any_pov_active, active_pov);
}

void dw8_dinput8_shutdown(void) {
    rec_flush_and_close();
    if (dw8_level_watch_global_reset) {
        dw8_level_watch_global_reset();
    }
    g_vtbl_di8        = 0u;
    g_vtbl_didev8     = 0u;
    g_vtbl_dieff      = 0u;
    pthread_mutex_lock(&g_di_lock);
    g_di_free_count   = 0u;
    memset(g_di_freelist, 0, sizeof(g_di_freelist));
    pthread_mutex_unlock(&g_di_lock);
    dw8_input_script_reset();
    g_state_rule_count = 0u;
    g_state_env_checked = 0;
    g_probe_has_state = 0;
    g_probe_last_state = DW8_STATE_LOADING_OR_PREP;
    g_probe_stable_frames = 0u;
    memset(g_state_rules, 0, sizeof(g_state_rules));
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (dw8_combat_global_shutdown) {
        dw8_combat_global_shutdown();
    }
    if (dw8_nav_global_shutdown) {
        dw8_nav_global_shutdown();
    }
    if (dw8_mem_scan_shutdown) {
        dw8_mem_scan_shutdown();
    }
#endif
#ifdef DW8_ENABLE_SDL2
    memset(g_di_devs, 0, sizeof(g_di_devs));
    memset(g_di_effects, 0, sizeof(g_di_effects));
    dw8_input_clear_injected();
    dw8_sdl_clear_edge_events();
#endif
}
