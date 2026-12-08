/*
 * runtime/win32/user32_gdi32_shim.c
 *
 * Stage-1 USER32.dll (33 imports) and GDI32.dll (1 import) shims.
 */
#include "win32_common.h"
#include "dw8_window_bridge.h"
#include "../core/dispatch.h"
#include "../core/mem.h"
#ifdef DW8_ENABLE_SDL2
#include "../input/sdl_input_backend.h"
#endif

#include <stdio.h>
#include <string.h>

#define DW8_MAX_WND_CLASSES 32
#define DW8_MAX_HWNDS       32

typedef struct {
    int      used;
    char     class_name[128];
    uint32_t wndproc;
    uint32_t style;
    uint32_t atom;
} wnd_class_t;

typedef struct {
    int      used;
    uint32_t hwnd;
    uint32_t wndproc;
    uint32_t style;
    uint32_t exstyle;
    uint32_t menu;
    int32_t  x, y, w, h;
    char     class_name[128];
    char     title[256];
} wnd_obj_t;

static wnd_class_t g_classes[DW8_MAX_WND_CLASSES];
static wnd_obj_t   g_hwnds[DW8_MAX_HWNDS];
static uint32_t    g_next_atom = 0xC001u;
static uint32_t    g_next_hwnd = 0x00200010u;
static uint32_t    g_next_msg  = 0xC100u;
static uint32_t    g_cur_cursor = 0x00010001u;
#ifdef DW8_ENABLE_SDL2
static int         g_posted_quit = 0;
static uint32_t    g_posted_quit_code = 0;
#endif

typedef struct {
    uint32_t hwnd;
    uint32_t msg;
    uint32_t wparam;
    uint32_t lparam;
} dw8_win_msg_t;

#define DW8_MSG_QUEUE_CAP 32
static dw8_win_msg_t g_msg_q[DW8_MSG_QUEUE_CAP];
static uint32_t      g_msg_head = 0;
static uint32_t      g_msg_tail = 0;
static uint32_t      g_msg_cnt  = 0;

static void win_enqueue_msg(uint32_t hwnd, uint32_t msg, uint32_t wparam, uint32_t lparam) {
    if (g_msg_cnt >= DW8_MSG_QUEUE_CAP) return;
    g_msg_q[g_msg_tail].hwnd   = hwnd;
    g_msg_q[g_msg_tail].msg    = msg;
    g_msg_q[g_msg_tail].wparam = wparam;
    g_msg_q[g_msg_tail].lparam = lparam;
    g_msg_tail = (g_msg_tail + 1u) % DW8_MSG_QUEUE_CAP;
    g_msg_cnt++;
}

/* ---- Host window / event bridge (runtime/win32/dw8_window_bridge.h) ---- */
#ifdef DW8_ENABLE_SDL2
void *dw8_host_get_native_window(uint32_t guest_hwnd) {
    return dw8_sdl_get_window(guest_hwnd);
}

void dw8_host_pump_events(void) {
    dw8_sdl_pump_events();
}
#else
__attribute__((weak)) void *dw8_host_get_native_window(uint32_t guest_hwnd) {
    (void)guest_hwnd;
    return NULL;
}

__attribute__((weak)) void dw8_host_pump_events(void) {
}
#endif

static wnd_obj_t *find_hwnd(uint32_t hwnd) {
    for (int i = 0; i < DW8_MAX_HWNDS; ++i) {
        if (g_hwnds[i].used && g_hwnds[i].hwnd == hwnd) return &g_hwnds[i];
    }
    return NULL;
}

/*
 * Helper for RegisterClassExW / GetClassInfoExW / CreateWindowExW:
 * Launch.exe's TC build passes narrow ASCII/CP932 strings (e.g. "SM7EX_WIN_TC")
 * directly to *W window APIs! Detect whether the string is valid UTF-16LE
 * (high byte 0 for ASCII prefix) vs narrow ANSI bytes, so both match reliably
 * and logs print cleanly.
 */
static void read_win_wstr_smart(uint32_t va, char *dst, size_t cap) {
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (va < 0x10000u) return;
    uint8_t b0 = rd8(va);
    uint8_t b1 = rd8(va + 1u);
    uint8_t b2 = rd8(va + 2u);
    uint8_t b3 = rd8(va + 3u);
    /* If bytes 0..3 are all printable ASCII (e.g. "SM7E"), it's a narrow string cast to LPCWSTR */
    if (b0 >= 0x20 && b0 < 0x7F && b1 >= 0x20 && b1 < 0x7F &&
        (b2 == 0 || (b2 >= 0x20 && b2 < 0x7F)) && (b3 == 0 || b3 >= 0x20)) {
        dw8_read_cstr(va, dst, cap);
        return;
    }
    dw8_read_wstr_utf8(va, dst, cap);
}

static void u32_RegisterClassExW(CPU *c) {
    uint32_t wcx = DW8_ARG(c, 0);
    if (!wcx) { DW8_RET_STDCALL(c, 1, 0); return; }
    uint32_t style    = rd32(wcx + 4);
    uint32_t wndproc  = rd32(wcx + 8);
    uint32_t cname_va = rd32(wcx + 40);
    char cname[128] = "DW8WindowClass";
    if (cname_va >= 0x10000u) read_win_wstr_smart(cname_va, cname, sizeof(cname));

    for (int i = 0; i < DW8_MAX_WND_CLASSES; ++i) {
        if (!g_classes[i].used) {
            g_classes[i].used = 1;
            snprintf(g_classes[i].class_name, sizeof(g_classes[i].class_name), "%s", cname);
            g_classes[i].wndproc = wndproc;
            g_classes[i].style = style;
            g_classes[i].atom = g_next_atom++;
            fprintf(stderr, "[user32] RegisterClassExW(\"%s\", wndproc=0x%08X) -> atom 0x%X\n",
                    cname, wndproc, g_classes[i].atom);
            DW8_RET_STDCALL(c, 1, g_classes[i].atom);
            return;
        }
    }
    DW8_RET_STDCALL(c, 1, g_next_atom++);
}

static void u32_GetClassInfoExW(CPU *c) {
    uint32_t cname_va = DW8_ARG(c, 1);
    uint32_t wcx_va   = DW8_ARG(c, 2);
    char cname[128] = "";
    if (cname_va >= 0x10000u) read_win_wstr_smart(cname_va, cname, sizeof(cname));
    for (int i = 0; i < DW8_MAX_WND_CLASSES; ++i) {
        if (g_classes[i].used && strcmp(g_classes[i].class_name, cname) == 0) {
            if (wcx_va) {
                wr32(wcx_va + 4, g_classes[i].style);
                wr32(wcx_va + 8, g_classes[i].wndproc);
            }
            DW8_RET_STDCALL(c, 3, 1);
            return;
        }
    }
    DW8_RET_STDCALL(c, 3, 0);
}

static void u32_UnregisterClassA(CPU *c) {
    DW8_RET_STDCALL(c, 2, 1);
}

static void u32_CreateWindowExW(CPU *c) {
    uint32_t exstyle  = DW8_ARG(c, 0);
    uint32_t cls_va   = DW8_ARG(c, 1);
    uint32_t title_va = DW8_ARG(c, 2);
    uint32_t style    = DW8_ARG(c, 3);
    int32_t  x        = (int32_t)DW8_ARG(c, 4);
    int32_t  y        = (int32_t)DW8_ARG(c, 5);
    int32_t  w        = (int32_t)DW8_ARG(c, 6);
    int32_t  h        = (int32_t)DW8_ARG(c, 7);
    uint32_t menu     = DW8_ARG(c, 9);

    if (x == (int32_t)0x80000000u) x = 0;
    if (y == (int32_t)0x80000000u) y = 0;
    if (w == (int32_t)0x80000000u || w <= 0) w = 1280;
    if (h == (int32_t)0x80000000u || h <= 0) h = 720;

    char cname[128] = "", title[256] = "";
    if (cls_va >= 0x10000u)   read_win_wstr_smart(cls_va, cname, sizeof(cname));
    if (title_va >= 0x10000u) read_win_wstr_smart(title_va, title, sizeof(title));

    uint32_t wndproc = 0;
    for (int i = 0; i < DW8_MAX_WND_CLASSES; ++i) {
        if (g_classes[i].used && strcmp(g_classes[i].class_name, cname) == 0) {
            wndproc = g_classes[i].wndproc;
            break;
        }
    }

    uint32_t hwnd = g_next_hwnd;
    g_next_hwnd += 0x10u;
    for (int i = 0; i < DW8_MAX_HWNDS; ++i) {
        if (!g_hwnds[i].used) {
            g_hwnds[i].used = 1;
            g_hwnds[i].hwnd = hwnd;
            g_hwnds[i].wndproc = wndproc;
            g_hwnds[i].style = style;
            g_hwnds[i].exstyle = exstyle;
            g_hwnds[i].menu = menu;
            g_hwnds[i].x = x; g_hwnds[i].y = y; g_hwnds[i].w = w; g_hwnds[i].h = h;
            snprintf(g_hwnds[i].class_name, sizeof(g_hwnds[i].class_name), "%s", cname);
            snprintf(g_hwnds[i].title, sizeof(g_hwnds[i].title), "%s", title);
            break;
        }
    }
    fprintf(stderr, "[user32] CreateWindowExW(class=\"%s\", title=\"%s\", %dx%d) -> HWND 0x%08X\n",
            cname, title, w, h, hwnd);
#ifdef DW8_ENABLE_SDL2
    dw8_sdl_create_window(hwnd, w, h, "Dynasty Warriors 8 (dw8-recomp)");
#endif
    DW8_RET_STDCALL(c, 12, hwnd);
}

static void u32_DestroyWindow(CPU *c) {
    uint32_t hwnd = DW8_ARG(c, 0);
    wnd_obj_t *w = find_hwnd(hwnd);
    if (w) w->used = 0;
#ifdef DW8_ENABLE_SDL2
    dw8_sdl_destroy_window(hwnd);
#endif
    DW8_RET_STDCALL(c, 1, 1);
}

static void u32_ShowWindow(CPU *c) {
    uint32_t hwnd = DW8_ARG(c, 0);
    uint32_t cmd  = DW8_ARG(c, 1);
    wnd_obj_t *w = find_hwnd(hwnd);
    if (w && cmd != 0u) {
        /* Deliver WM_ACTIVATE (WA_ACTIVE=1) so DW8 marks its window active and polls DirectInput! */
        win_enqueue_msg(hwnd, 0x0006u /* WM_ACTIVATE */, 1u /* WA_ACTIVE */, 0u);
    }
    DW8_RET_STDCALL(c, 2, 1);
}

static void u32_SetWindowPos(CPU *c) {
    uint32_t hwnd  = DW8_ARG(c, 0);
    uint32_t flags = DW8_ARG(c, 6);
    wnd_obj_t *w = find_hwnd(hwnd);
    if (w) {
        if (!(flags & 0x0002u)) { /* !SWP_NOMOVE */
            w->x = (int32_t)DW8_ARG(c, 2);
            w->y = (int32_t)DW8_ARG(c, 3);
        }
        if (!(flags & 0x0001u)) { /* !SWP_NOSIZE */
            int32_t nw = (int32_t)DW8_ARG(c, 4);
            int32_t nh = (int32_t)DW8_ARG(c, 5);
            if (nw > 0 && nh > 0) {
                w->w = nw;
                w->h = nh;
#ifdef DW8_ENABLE_SDL2
                dw8_sdl_resize_window(hwnd, nw, nh);
#endif
            }
        }
    }
    DW8_RET_STDCALL(c, 7, 1);
}

static void u32_SetWindowLongA(CPU *c) {
    wnd_obj_t *w = find_hwnd(DW8_ARG(c, 0));
    int32_t idx = (int32_t)DW8_ARG(c, 1);
    uint32_t val = DW8_ARG(c, 2);
    uint32_t prev = 0;
    if (w) {
        if (idx == -16) { prev = w->style; w->style = val; }
        else if (idx == -20) { prev = w->exstyle; w->exstyle = val; }
        else if (idx == -4) { prev = w->wndproc; w->wndproc = val; }
    }
    DW8_RET_STDCALL(c, 3, prev);
}

static void u32_GetMenu(CPU *c) {
    wnd_obj_t *w = find_hwnd(DW8_ARG(c, 0));
    DW8_RET_STDCALL(c, 1, w ? w->menu : 0u);
}

static void u32_SetMenu(CPU *c) {
    wnd_obj_t *w = find_hwnd(DW8_ARG(c, 0));
    if (w) w->menu = DW8_ARG(c, 1);
    DW8_RET_STDCALL(c, 2, 1);
}

static void u32_FindWindowA(CPU *c) {
    /* Return NULL so single-instance check proceeds normally */
    DW8_RET_STDCALL(c, 2, 0);
}

static void u32_IsIconic(CPU *c)           { DW8_RET_STDCALL(c, 1, 0); }
static void u32_SetForegroundWindow(CPU *c){ DW8_RET_STDCALL(c, 1, 1); }
static void u32_GetLastActivePopup(CPU *c) { DW8_RET_STDCALL(c, 1, DW8_ARG(c, 0)); }
static void u32_ClipCursor(CPU *c)         { DW8_RET_STDCALL(c, 1, 1); }
static void u32_LoadCursorA(CPU *c)        { DW8_RET_STDCALL(c, 2, 0x00010001u); }
static void u32_LoadIconA(CPU *c)          { DW8_RET_STDCALL(c, 2, 0x00010002u); }
static void u32_SetCursor(CPU *c) {
    uint32_t prev = g_cur_cursor;
    g_cur_cursor = DW8_ARG(c, 0);
    DW8_RET_STDCALL(c, 1, prev);
}

static void u32_GetSystemMetrics(CPU *c) {
    int32_t idx = (int32_t)DW8_ARG(c, 0);
    uint32_t val = 0;
    switch (idx) {
        case 0:  val = 1280u; break; /* SM_CXSCREEN */
        case 1:  val = 720u;  break; /* SM_CYSCREEN */
        case 16: val = 1280u; break; /* SM_CXFULLSCREEN */
        case 17: val = 720u;  break; /* SM_CYFULLSCREEN */
        case 78: val = 1280u; break; /* SM_CXVIRTUALSCREEN */
        case 79: val = 720u;  break; /* SM_CYVIRTUALSCREEN */
        case 80: val = 1u;    break; /* SM_CMONITORS */
        default: val = 0u;    break;
    }
    DW8_RET_STDCALL(c, 1, val);
}

static void u32_AdjustWindowRectEx(CPU *c) {
    (void)DW8_ARG(c, 0);
    DW8_RET_STDCALL(c, 4, 1);
}

static void u32_SetRect(CPU *c) {
    uint32_t rc = DW8_ARG(c, 0);
    if (rc) {
        wr32(rc + 0,  DW8_ARG(c, 1));
        wr32(rc + 4,  DW8_ARG(c, 2));
        wr32(rc + 8,  DW8_ARG(c, 3));
        wr32(rc + 12, DW8_ARG(c, 4));
    }
    DW8_RET_STDCALL(c, 5, 1);
}

static void u32_PeekMessageA(CPU *c) {
    uint32_t msg_va = DW8_ARG(c, 0);
    uint32_t hwnd   = DW8_ARG(c, 1);
    uint32_t remove = DW8_ARG(c, 4) & 1u; /* PM_REMOVE */
#ifdef DW8_ENABLE_SDL2
    dw8_host_pump_events();
#endif

    if (g_msg_cnt > 0) {
        dw8_win_msg_t m = g_msg_q[g_msg_head];
        if (remove) {
            g_msg_head = (g_msg_head + 1u) % DW8_MSG_QUEUE_CAP;
            g_msg_cnt--;
        }
        if (msg_va) {
            wr32(msg_va + 0u,  m.hwnd);
            wr32(msg_va + 4u,  m.msg);
            wr32(msg_va + 8u,  m.wparam);
            wr32(msg_va + 12u, m.lparam);
            wr32(msg_va + 16u, (uint32_t)dw8_monotonic_ms());
            wr32(msg_va + 20u, 0u);
            wr32(msg_va + 24u, 0u);
        }
        DW8_RET_STDCALL(c, 5, 1);
        return;
    }

#ifdef DW8_ENABLE_SDL2
    int has_quit = 0;
    uint32_t quit_code = 0u;
    if (dw8_sdl_consume_quit((int)remove)) {
        has_quit = 1;
        quit_code = 0u;
    } else if (g_posted_quit) {
        has_quit = 1;
        quit_code = g_posted_quit_code;
        if (remove) g_posted_quit = 0;
    }

    if (has_quit) {
        if (msg_va) {
            wr32(msg_va + 0u,  hwnd);
            wr32(msg_va + 4u,  0x0012u); /* WM_QUIT */
            wr32(msg_va + 8u,  quit_code);
            wr32(msg_va + 12u, 0u);
            wr32(msg_va + 16u, (uint32_t)dw8_monotonic_ms());
            wr32(msg_va + 20u, 0u);
            wr32(msg_va + 24u, 0u);
        }
        DW8_RET_STDCALL(c, 5, 1);
        return;
    }
#else
    (void)hwnd;
#endif
    DW8_RET_STDCALL(c, 5, 0);
}
static void u32_TranslateMessage(CPU *c)   { DW8_RET_STDCALL(c, 1, 0); }
static void u32_DispatchMessageA(CPU *c) {
    uint32_t msg_va = DW8_ARG(c, 0);
    uint32_t ret = 0u;
    if (msg_va) {
        uint32_t hwnd   = rd32(msg_va + 0u);
        uint32_t msg    = rd32(msg_va + 4u);
        uint32_t wparam = rd32(msg_va + 8u);
        uint32_t lparam = rd32(msg_va + 12u);
        wnd_obj_t *w = find_hwnd(hwnd);
        if (w && w->wndproc) {
            fprintf(stderr, "[user32] DispatchMessageA(hwnd=0x%08X, msg=0x%X, wp=0x%X, lp=0x%X) -> wndproc=0x%08X\n",
                    hwnd, msg, wparam, lparam, w->wndproc);
            uint32_t saved_ebx = c->ebx;
            uint32_t saved_esi = c->esi;
            uint32_t saved_edi = c->edi;
            uint32_t saved_ebp = c->ebp;
            push32(c, lparam);
            push32(c, wparam);
            push32(c, msg);
            push32(c, hwnd);
            push32(c, 0x0EFFFFFEu);
            dispatch(c, w->wndproc);
            ret = c->eax;
            c->ebx = saved_ebx;
            c->esi = saved_esi;
            c->edi = saved_edi;
            c->ebp = saved_ebp;
        }
    }
    DW8_RET_STDCALL(c, 1, ret);
}
static void u32_DefWindowProcA(CPU *c)     { DW8_RET_STDCALL(c, 4, 0); }
static void u32_PostQuitMessage(CPU *c) {
#ifdef DW8_ENABLE_SDL2
    g_posted_quit = 1;
    g_posted_quit_code = DW8_ARG(c, 0);
#endif
    DW8_RET_STDCALL_VOID(c, 1);
}
static void u32_PostThreadMessageA(CPU *c) { DW8_RET_STDCALL(c, 4, 1); }
static void u32_GetQueueStatus(CPU *c)     { DW8_RET_STDCALL(c, 1, 0); }
static void u32_RegisterWindowMessageA(CPU *c) { DW8_RET_STDCALL(c, 1, g_next_msg++); }

static void u32_MsgWaitForMultipleObjects(CPU *c) {
    uint32_t count   = DW8_ARG(c, 0);
    uint32_t arr_va  = DW8_ARG(c, 1);
    uint32_t waitall = DW8_ARG(c, 2);
    uint32_t timeout = DW8_ARG(c, 3);
    if (count == 0 || !arr_va) {
        DW8_RET_STDCALL(c, 5, DW8_WAIT_TIMEOUT);
        return;
    }
    if (count > 64) count = 64;
    uint32_t handles[64];
    for (uint32_t i = 0; i < count; ++i) handles[i] = rd32(arr_va + i * 4u);
    uint32_t r = dw8_wait_multiple(count, handles, waitall != 0, timeout);
    DW8_RET_STDCALL(c, 5, r);
}

static void u32_CharNextA(CPU *c) {
    uint32_t p = DW8_ARG(c, 0);
    if (p && rd8(p) != 0) p += 1u;
    DW8_RET_STDCALL(c, 1, p);
}

static void u32_MessageBoxA(CPU *c) {
    char text[512], cap[256];
    dw8_read_cstr(DW8_ARG(c, 1), text, sizeof(text));
    dw8_read_cstr(DW8_ARG(c, 2), cap, sizeof(cap));
    fprintf(stderr, "[MessageBoxA] [%s] %s\n", cap, text);
    DW8_RET_STDCALL(c, 4, 1u); /* IDOK */
}

static void u32_MessageBoxW(CPU *c) {
    char text[512], cap[256];
    dw8_read_wstr_utf8(DW8_ARG(c, 1), text, sizeof(text));
    dw8_read_wstr_utf8(DW8_ARG(c, 2), cap, sizeof(cap));
    fprintf(stderr, "[MessageBoxW] [%s] %s\n", cap, text);
    DW8_RET_STDCALL(c, 4, 1u); /* IDOK */
}

/* --- GDI32.dll (1 import) --- */
static void gdi32_GetStockObject(CPU *c) {
    uint32_t idx = DW8_ARG(c, 0);
    DW8_RET_STDCALL(c, 1, 0x00300000u + idx);
}

void dw8_register_user32_gdi32_shims(void) {
#define REG_U32(fn) dw8_register_import("USER32.dll", #fn, u32_##fn)
    REG_U32(AdjustWindowRectEx);
    REG_U32(CharNextA);
    REG_U32(ClipCursor);
    REG_U32(CreateWindowExW);
    REG_U32(DefWindowProcA);
    REG_U32(DestroyWindow);
    REG_U32(DispatchMessageA);
    REG_U32(FindWindowA);
    REG_U32(GetClassInfoExW);
    REG_U32(GetLastActivePopup);
    REG_U32(GetMenu);
    REG_U32(GetQueueStatus);
    REG_U32(GetSystemMetrics);
    REG_U32(IsIconic);
    REG_U32(LoadCursorA);
    REG_U32(LoadIconA);
    REG_U32(MessageBoxA);
    REG_U32(MessageBoxW);
    REG_U32(MsgWaitForMultipleObjects);
    REG_U32(PeekMessageA);
    REG_U32(PostQuitMessage);
    REG_U32(PostThreadMessageA);
    REG_U32(RegisterClassExW);
    REG_U32(RegisterWindowMessageA);
    REG_U32(SetCursor);
    REG_U32(SetForegroundWindow);
    REG_U32(SetMenu);
    REG_U32(SetRect);
    REG_U32(SetWindowLongA);
    REG_U32(SetWindowPos);
    REG_U32(ShowWindow);
    REG_U32(TranslateMessage);
    REG_U32(UnregisterClassA);
#undef REG_U32

    dw8_register_import("GDI32.dll", "GetStockObject", gdi32_GetStockObject);
}
