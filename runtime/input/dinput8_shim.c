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
#include "../core/mem.h"
#include "../win32/win32_common.h"
#include "sdl_input_backend.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define DEF_DI_OK(N) static void di_ok_##N(CPU *c) { DW8_RET_STDCALL(c, N, DW8_S_OK); }
DEF_DI_OK(1) DEF_DI_OK(2) DEF_DI_OK(3) DEF_DI_OK(4) DEF_DI_OK(5)
#undef DEF_DI_OK

static uint32_t g_vtbl_di8    = 0;
static uint32_t g_vtbl_didev8 = 0;

#ifdef DW8_ENABLE_SDL2

#define DW8_MAX_DI_DEVS 32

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
    int32_t           axis_min;
    int32_t           axis_max;
    uint32_t          seq;
    uint8_t           prev_keys[256];
    uint8_t           prev_btns[32];
    uint32_t          prev_pov;
} dw8_di_dev_t;

static dw8_di_dev_t g_di_devs[DW8_MAX_DI_DEVS];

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
    if (ppv) wr32(ppv, self);
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void di_addref(CPU *c)  { DW8_RET_STDCALL(c, 1, 2u); }
static void di_release(CPU *c) { DW8_RET_STDCALL(c, 1, 1u); }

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
    if (d && d->kind == DW8_DI_DEV_GAMEPAD && cb_va && (flags == 0u || (flags & 0x03u))) {
        /* Enumerate 6 absolute axes (X, Y, Z, Rx, Ry, Rz) using 316-byte DIDEVICEOBJECTINSTANCEA */
        uint32_t doi_va = dw8_heap_alloc(316u, 1);
        if (doi_va) {
            static const char *const axis_names[6] = {
                "X Axis", "Y Axis", "Z Axis", "X Rotation", "Y Rotation", "Z Rotation"
            };
            for (uint32_t a = 0; a < 6u; ++a) {
                memset(DW8_PTR(doi_va), 0, 316u);
                wr32(doi_va + 0x00u, 316u);                 /* dwSize */
                wr32(doi_va + 0x14u, a * 4u);               /* dwOfs (0..20) */
                wr32(doi_va + 0x18u, 0x00000002u | (a << 8)); /* DIDFT_ABSAXIS | DIDFT_MAKEINSTANCE(a) */
                wr32(doi_va + 0x1Cu, 0u);                   /* dwFlags */
                snprintf((char *)DW8_PTR(doi_va + 0x20u), 260u, "%s", axis_names[a]);

                uint32_t saved_ebx = c->ebx, saved_esi = c->esi, saved_edi = c->edi, saved_ebp = c->ebp;
                push32(c, pv_ref);
                push32(c, doi_va);
                push32(c, 0x0EFFFFFEu);
                dispatch(c, cb_va);
                uint32_t cont = c->eax;
                c->ebx = saved_ebx; c->esi = saved_esi; c->edi = saved_edi; c->ebp = saved_ebp;
                if (!cont) break;
            }
            dw8_heap_free(doi_va);
        }
    }
#endif
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}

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
            wr32(pdiph + 16u, (uint32_t)d->axis_min);
            wr32(pdiph + 20u, (uint32_t)d->axis_max);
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
            int32_t lmin = (int32_t)rd32(pdiph + 16u);
            int32_t lmax = (int32_t)rd32(pdiph + 20u);
            if (lmin < lmax) {
                d->axis_min = lmin;
                d->axis_max = lmax;
            }
        }
    }
#endif
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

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
        memset(DW8_PTR(dst), 0, cb);
    }
#endif
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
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
            uint8_t cur[256];
            dw8_sdl_get_keyboard_state(cur);
            for (uint32_t k = 1u; k < 256u && written < max_out; ++k) {
                uint8_t cval = cur[k] ? 0x80u : 0x00u;
                if (cval != d->prev_keys[k]) {
                    if (rgdod) {
                        uint32_t dst = rgdod + written * cb_obj;
                        wr32(dst + 0u,  k);
                        wr32(dst + 4u,  (uint32_t)cval);
                        wr32(dst + 8u,  ts);
                        wr32(dst + 12u, ++d->seq);
                        if (cb_obj >= 20u) wr32(dst + 16u, 0u);
                    }
                    if (!is_peek) d->prev_keys[k] = cval;
                    written++;
                }
            }
        } else if (d->kind == DW8_DI_DEV_GAMEPAD) {
            uint8_t st[80];
            dw8_sdl_get_gamepad_state(d->pad_idx, d->axis_min, d->axis_max, st, sizeof(st));
            uint32_t cur_pov = 0xFFFFFFFFu;
            memcpy(&cur_pov, st + 32u, 4u);
            if (cur_pov != d->prev_pov && written < max_out) {
                if (rgdod) {
                    uint32_t dst = rgdod + written * cb_obj;
                    wr32(dst + 0u,  0x20u); /* DIJOFS_POV(0) */
                    wr32(dst + 4u,  cur_pov);
                    wr32(dst + 8u,  ts);
                    wr32(dst + 12u, ++d->seq);
                    if (cb_obj >= 20u) wr32(dst + 16u, 0u);
                }
                if (!is_peek) d->prev_pov = cur_pov;
                written++;
            }
            for (uint32_t b = 0u; b < 32u && written < max_out; ++b) {
                uint8_t bval = st[48u + b] ? 0x80u : 0x00u;
                if (bval != d->prev_btns[b]) {
                    if (rgdod) {
                        uint32_t dst = rgdod + written * cb_obj;
                        wr32(dst + 0u,  0x30u + b); /* DIJOFS_BUTTON(b) */
                        wr32(dst + 4u,  (uint32_t)bval);
                        wr32(dst + 8u,  ts);
                        wr32(dst + 12u, ++d->seq);
                        if (cb_obj >= 20u) wr32(dst + 16u, 0u);
                    }
                    if (!is_peek) d->prev_btns[b] = bval;
                    written++;
                }
            }
        }
    }
#else
    (void)self; (void)cb_obj; (void)rgdod; (void)flags; (void)max_out;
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

/* IDirectInputDevice8A::CreateEffect (18): (this, rguid, lpeff, ppdeff, punkOuter) */
static void didev_CreateEffect(CPU *c) {
    uint32_t ppdeff = DW8_ARG(c, 3);
    if (ppdeff) wr32(ppdeff, 0u);
    DW8_RET_STDCALL(c, 5, 0x80004001u); /* E_NOTIMPL / DIERR_UNSUPPORTED */
}

static uint32_t get_didev8_vtbl(void) {
    if (g_vtbl_didev8) return g_vtbl_didev8;
    static const dw8_shim_fn fns[32] = {
        di_qi, di_addref, di_release,
        didev_GetCapabilities, /* 3  GetCapabilities(2) */
        didev_EnumObjects,     /* 4  EnumObjects(4) */
        didev_GetProperty,     /* 5  GetProperty(3) */
        didev_SetProperty,     /* 6  SetProperty(3) */
        di_ok_1,               /* 7  Acquire(1) */
        di_ok_1,               /* 8  Unacquire(1) */
        didev_GetDeviceState,  /* 9  GetDeviceState(3) */
        didev_GetDeviceData,   /* 10 GetDeviceData(5) */
        di_ok_2,               /* 11 SetDataFormat(2) */
        di_ok_2,               /* 12 SetEventNotification(2) */
        di_ok_3,               /* 13 SetCooperativeLevel(3) */
        di_ok_4,               /* 14 GetObjectInfo(4) */
        didev_GetDeviceInfo,   /* 15 GetDeviceInfo(2) */
        di_ok_3,               /* 16 RunControlPanel(3) */
        di_ok_4,               /* 17 Initialize(4) */
        didev_CreateEffect,    /* 18 CreateEffect(5) */
        di_ok_4,               /* 19 EnumEffects(4) */
        di_ok_3,               /* 20 GetEffectInfo(3) */
        di_ok_2,               /* 21 GetForceFeedbackState(2) */
        di_ok_2,               /* 22 SendForceFeedbackCommand(2) */
        di_ok_4,               /* 23 EnumCreatedEffectObjects(4) */
        di_ok_2,               /* 24 Escape(2) */
        didev_Poll,            /* 25 Poll(1) */
        di_ok_4,               /* 26 SendDeviceData(4) */
        di_ok_5,               /* 27 EnumEffectsInFile(5) */
        di_ok_5,               /* 28 WriteEffectToFile(5) */
        di_ok_4,               /* 29 BuildActionMap(4) */
        di_ok_4,               /* 30 SetActionMap(4) */
        di_ok_3,               /* 31 GetImageInfo(3) */
    };
    g_vtbl_didev8 = dw8_com_build_vtable("IDirectInputDevice8A", NULL, fns, 32);
    return g_vtbl_didev8;
}

/* IDirectInput8A::CreateDevice (3): (this, rguid, lplpDirectInputDevice, pUnkOuter) */
static void di8_CreateDevice(CPU *c) {
    uint32_t ppdev = DW8_ARG(c, 2);
    uint32_t dev = dw8_com_alloc(16u);
    wr32(dev, get_didev8_vtbl());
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
            g_di_devs[i].axis_min  = -255;
            g_di_devs[i].axis_max  = 255;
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
            /* Gamepads (always expose at least slot 0 for hotplug & automated testing) */
            if (cont && (dev_type == 0u || dev_type == 4u || primary == 0x14u || primary == 0x15u)) {
                int npads = dw8_sdl_get_gamepad_count();
                if (npads < 1) npads = 1;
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
    uint32_t obj = dw8_com_alloc(16u);
    wr32(obj, get_di8_vtbl());
    if (ppv) wr32(ppv, obj);
    fprintf(stderr, "[dinput8] DirectInput8Create() -> IDirectInput8A 0x%08X\n", obj);
    DW8_RET_STDCALL(c, 5, DW8_S_OK);
}

void dw8_register_dinput8_shims(void) {
    dw8_register_import("DINPUT8.dll", "DirectInput8Create", shim_DirectInput8Create);
}

/* ============================================================================
 * Automated frame-driven input script (--input-script "frame:key:dur,...")
 * ============================================================================ */
#define DW8_MAX_SCRIPT_EVENTS 256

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

static dw8_script_ev_t g_script_evs[DW8_MAX_SCRIPT_EVENTS];
static uint32_t        g_script_ev_count = 0;

static int parse_key_name(const char *raw, dw8_inp_kind_t *out_kind, int32_t *out_code, int32_t *out_val) {
    const char *s = raw;
    if (strncasecmp(s, "DIK_", 4) == 0) s += 4;

    /* Gamepad buttons: BTN0..BTN15 or friendly aliases */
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
    if (strcasecmp(s, "PAD_BACK") == 0 || strcasecmp(s, "GP_BACK") == 0)   { *out_kind = DW8_INP_BTN; *out_code = 6; return 1; }
    if (strcasecmp(s, "PAD_START") == 0 || strcasecmp(s, "GP_START") == 0) { *out_kind = DW8_INP_BTN; *out_code = 7; return 1; }

    /* Gamepad D-Pad (POV) */
    if (strcasecmp(s, "POV_UP") == 0 || strcasecmp(s, "DPAD_UP") == 0)       { *out_kind = DW8_INP_POV; *out_code = 0;     return 1; }
    if (strcasecmp(s, "POV_RIGHT") == 0 || strcasecmp(s, "DPAD_RIGHT") == 0) { *out_kind = DW8_INP_POV; *out_code = 9000;  return 1; }
    if (strcasecmp(s, "POV_DOWN") == 0 || strcasecmp(s, "DPAD_DOWN") == 0)   { *out_kind = DW8_INP_POV; *out_code = 18000; return 1; }
    if (strcasecmp(s, "POV_LEFT") == 0 || strcasecmp(s, "DPAD_LEFT") == 0)   { *out_kind = DW8_INP_POV; *out_code = 27000; return 1; }

    /* Gamepad analog axes */
    if (strcasecmp(s, "LX_LEFT") == 0)  { *out_kind = DW8_INP_AXIS; *out_code = 0; *out_val = -32000; return 1; }
    if (strcasecmp(s, "LX_RIGHT") == 0) { *out_kind = DW8_INP_AXIS; *out_code = 0; *out_val =  32000; return 1; }
    if (strcasecmp(s, "LY_UP") == 0)    { *out_kind = DW8_INP_AXIS; *out_code = 1; *out_val = -32000; return 1; }
    if (strcasecmp(s, "LY_DOWN") == 0)  { *out_kind = DW8_INP_AXIS; *out_code = 1; *out_val =  32000; return 1; }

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

int dw8_input_script_parse(const char *spec) {
    if (!spec || !spec[0]) return 0;
    const char *p = spec;
    int added = 0;
    while (*p) {
        while (*p == ',' || *p == ';' || isspace((unsigned char)*p)) p++;
        if (!*p) break;

        char tok[96];
        size_t ti = 0;
        while (*p && *p != ',' && *p != ';' && ti + 1 < sizeof(tok)) {
            tok[ti++] = *p++;
        }
        tok[ti] = '\0';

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
        if (g_script_ev_count < DW8_MAX_SCRIPT_EVENTS) {
            dw8_script_ev_t *ev = &g_script_evs[g_script_ev_count++];
            ev->start_frame = frame;
            ev->end_frame   = frame + dur;
            ev->kind        = kind;
            ev->code        = code;
            ev->val         = val;
            ev->active      = 0;
            snprintf(ev->label, sizeof(ev->label), "%s", kname);
            added++;
        }
    }
    fprintf(stderr, "[input-script] Scheduled %d input events (total=%u)\n", added, g_script_ev_count);
    return added;
}

void dw8_input_script_tick(uint32_t frame) {
    if (g_script_ev_count == 0) return;
#ifdef DW8_ENABLE_SDL2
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
            if (ev->kind == DW8_INP_KEY) {
                dw8_input_inject_key((uint8_t)ev->code, should_be_active);
            } else if (ev->kind == DW8_INP_BTN) {
                dw8_input_inject_button((int)ev->code, should_be_active);
            } else if (ev->kind == DW8_INP_AXIS) {
                dw8_input_inject_axis((int)ev->code, should_be_active ? (int16_t)ev->val : 0);
            } else if (ev->kind == DW8_INP_POV) {
                pov_changed = 1;
            }
        }
    }
    if (pov_changed) {
        dw8_input_inject_pov(any_pov_active ? active_pov : 0xFFFFFFFFu);
    }
#else
    (void)frame;
#endif
}
