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

#include <stdio.h>
#include <string.h>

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
            dw8_sdl_get_keyboard_state((uint8_t *)DW8_PTR(dst));
        } else if (d && d->kind == DW8_DI_DEV_GAMEPAD && cb >= 64u) {
            dw8_sdl_get_gamepad_state(d->pad_idx, d->axis_min, d->axis_max,
                                      (uint8_t *)DW8_PTR(dst), cb);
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
    uint32_t pdw = DW8_ARG(c, 3);
    if (pdw) wr32(pdw, 0u); /* 0 buffered events */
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
        di_ok_4,               /* 4  EnumObjects(4) */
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
            g_di_devs[i].used      = 1;
            g_di_devs[i].guest_obj = dev;
            g_di_devs[i].kind      = kind;
            g_di_devs[i].pad_idx   = pad_idx;
            g_di_devs[i].axis_min  = 0;
            g_di_devs[i].axis_max  = 65535;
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
