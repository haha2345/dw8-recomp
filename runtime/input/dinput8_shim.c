/*
 * runtime/input/dinput8_shim.c
 *
 * Stage-1 DINPUT8.dll shim (DirectInput8Create + synthetic IDirectInput8A &
 * IDirectInputDevice8A COM objects).
 */
#include "../core/dispatch.h"
#include "../core/mem.h"
#include "../win32/win32_common.h"

#include <stdio.h>
#include <string.h>

#define DEF_DI_OK(N) static void di_ok_##N(CPU *c) { DW8_RET_STDCALL(c, N, DW8_S_OK); }
DEF_DI_OK(1) DEF_DI_OK(2) DEF_DI_OK(3) DEF_DI_OK(4) DEF_DI_OK(5)
#undef DEF_DI_OK

static uint32_t g_vtbl_di8    = 0;
static uint32_t g_vtbl_didev8 = 0;

static void di_qi(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), ppv = DW8_ARG(c, 2);
    if (ppv) wr32(ppv, self);
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}
static void di_addref(CPU *c)  { DW8_RET_STDCALL(c, 1, 2u); }
static void di_release(CPU *c) { DW8_RET_STDCALL(c, 1, 1u); }

/* IDirectInputDevice8A::GetDeviceState (9): (this, cbData, lpvData) */
static void didev_GetDeviceState(CPU *c) {
    uint32_t cb  = DW8_ARG(c, 1);
    uint32_t dst = DW8_ARG(c, 2);
    if (dst && cb > 0 && cb <= 4096u) {
        memset(DW8_PTR(dst), 0, cb);
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

/* IDirectInputDevice8A::GetDeviceData (10): (this, cbObjData, rgdod, pdwInOut, dwFlags) */
static void didev_GetDeviceData(CPU *c) {
    uint32_t pdw = DW8_ARG(c, 3);
    if (pdw) wr32(pdw, 0u); /* 0 buffered events */
    DW8_RET_STDCALL(c, 5, DW8_S_OK);
}

static uint32_t get_didev8_vtbl(void) {
    if (g_vtbl_didev8) return g_vtbl_didev8;
    static const dw8_shim_fn fns[32] = {
        di_qi, di_addref, di_release,
        di_ok_2,              /* 3  GetCapabilities(2) */
        di_ok_4,              /* 4  EnumObjects(4) */
        di_ok_3,              /* 5  GetProperty(3) */
        di_ok_3,              /* 6  SetProperty(3) */
        di_ok_1,              /* 7  Acquire(1) */
        di_ok_1,              /* 8  Unacquire(1) */
        didev_GetDeviceState, /* 9  GetDeviceState(3) */
        didev_GetDeviceData,  /* 10 GetDeviceData(5) */
        di_ok_2,              /* 11 SetDataFormat(2) */
        di_ok_2,              /* 12 SetEventNotification(2) */
        di_ok_3,              /* 13 SetCooperativeLevel(3) */
        di_ok_4,              /* 14 GetObjectInfo(4) */
        di_ok_2,              /* 15 GetDeviceInfo(2) */
        di_ok_3,              /* 16 RunControlPanel(3) */
        di_ok_4,              /* 17 Initialize(4) */
        di_ok_5,              /* 18 CreateEffect(5) */
        di_ok_4,              /* 19 EnumEffects(4) */
        di_ok_3,              /* 20 GetEffectInfo(3) */
        di_ok_2,              /* 21 GetForceFeedbackState(2) */
        di_ok_2,              /* 22 SendForceFeedbackCommand(2) */
        di_ok_4,              /* 23 EnumCreatedEffectObjects(4) */
        di_ok_2,              /* 24 Escape(2) */
        di_ok_1,              /* 25 Poll(1) */
        di_ok_4,              /* 26 SendDeviceData(4) */
        di_ok_5,              /* 27 EnumEffectsInFile(5) */
        di_ok_5,              /* 28 WriteEffectToFile(5) */
        di_ok_4,              /* 29 BuildActionMap(4) */
        di_ok_4,              /* 30 SetActionMap(4) */
        di_ok_3,              /* 31 GetImageInfo(3) */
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
    fprintf(stderr, "[dinput8] IDirectInput8A::CreateDevice() -> 0x%08X\n", dev);
    DW8_RET_STDCALL(c, 4, DW8_S_OK);
}

static uint32_t get_di8_vtbl(void) {
    if (g_vtbl_di8) return g_vtbl_di8;
    static const dw8_shim_fn fns[11] = {
        di_qi, di_addref, di_release,
        di8_CreateDevice, /* 3  CreateDevice(4) */
        di_ok_5,          /* 4  EnumDevices(5) */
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
