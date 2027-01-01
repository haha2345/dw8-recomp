/*
 * runtime/win32/user32_gdi32_shim.c
 *
 * Stage-1 USER32.dll (33 imports) and GDI32.dll (1 import) shims.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "win32_common.h"
#include "dw8_window_bridge.h"
#include "../core/dispatch.h"
#include "../core/dw8_stub_tracker.h"
#include "../core/mem.h"
#ifdef DW8_ENABLE_SDL2
#include "../input/sdl_input_backend.h"
#endif

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#ifdef __ANDROID__
extern void dw8_android_get_window_size(uint32_t *out_w, uint32_t *out_h);
#endif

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

static pthread_mutex_t g_u32_wnd_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_msg_lock     = PTHREAD_MUTEX_INITIALIZER;
static wnd_class_t g_classes[DW8_MAX_WND_CLASSES];
static wnd_obj_t   g_hwnds[DW8_MAX_HWNDS];
static uint32_t    g_next_atom = 0xC001u;
static uint32_t    g_next_hwnd = 0x00200010u;
static uint32_t    g_next_msg  = 0xC100u;
static uint32_t    g_cur_cursor = 0x00010001u;
static int         g_posted_quit = 0;
static uint32_t    g_posted_quit_code = 0;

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
    pthread_mutex_lock(&g_msg_lock);
    if (g_msg_cnt < DW8_MSG_QUEUE_CAP) {
        uint32_t tail = (g_msg_head + g_msg_cnt) % DW8_MSG_QUEUE_CAP;
        g_msg_q[tail].hwnd   = hwnd;
        g_msg_q[tail].msg    = msg;
        g_msg_q[tail].wparam = wparam;
        g_msg_q[tail].lparam = lparam;
        g_msg_cnt++;
        g_msg_tail = (g_msg_head + g_msg_cnt) % DW8_MSG_QUEUE_CAP;
    }
    pthread_mutex_unlock(&g_msg_lock);
}

/* ---- Per-thread Win32 message queues (PostThreadMessageA / MsgWaitForMultipleObjects) ---- */
typedef struct {
    uint32_t msg;
    uint32_t wparam;
    uint32_t lparam;
    uint32_t time_ms;
} dw8_tmsg_t;

#define DW8_TMSG_CAP         128u
#define DW8_MAX_TMSG_THREADS 256u

typedef struct {
    uint32_t   tid;
    int        used;
    uint64_t   last_used_seq;
    dw8_tmsg_t q[DW8_TMSG_CAP];
    uint32_t   head;
    uint32_t   cnt;
} dw8_tmsg_queue_t;

static pthread_mutex_t  g_tmsg_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t   g_tmsg_cv;
static pthread_once_t   g_tmsg_cv_once = PTHREAD_ONCE_INIT;
static dw8_tmsg_queue_t g_tmsg_qs[DW8_MAX_TMSG_THREADS];
static uint64_t         g_tmsg_seq = 1u;
static uint32_t         g_u32_main_tid = 0u;

static void tmsg_init_cv_once(void) {
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&g_tmsg_cv, &attr);
    pthread_condattr_destroy(&attr);
}

static inline void tmsg_ensure_cv_init(void) {
    pthread_once(&g_tmsg_cv_once, tmsg_init_cv_once);
}

static uint32_t u32_current_tid(CPU *c) {
    if (c && c->fs_base >= DW8_TIB_BASE && c->fs_base < DW8_TIB_END) {
        uint32_t t = FS_RD32(c, 0x24u);
        if (t != 0u) return t;
    }
    return 1u;
}

static dw8_tmsg_queue_t *tmsg_get_locked(uint32_t tid, int create) {
    if (!tid) return NULL;
    for (uint32_t i = 0; i < DW8_MAX_TMSG_THREADS; ++i) {
        if (g_tmsg_qs[i].used && g_tmsg_qs[i].tid == tid) {
            g_tmsg_qs[i].last_used_seq = g_tmsg_seq++;
            return &g_tmsg_qs[i];
        }
    }
    if (!create) return NULL;
    int empty_idx = -1;
    int lru_idle_idx = -1;
    uint64_t lru_seq = UINT64_MAX;
    for (uint32_t i = 0; i < DW8_MAX_TMSG_THREADS; ++i) {
        if (!g_tmsg_qs[i].used) {
            empty_idx = (int)i;
            break;
        }
        if (g_tmsg_qs[i].cnt == 0u && g_tmsg_qs[i].last_used_seq < lru_seq) {
            lru_seq = g_tmsg_qs[i].last_used_seq;
            lru_idle_idx = (int)i;
        }
    }
    int slot = (empty_idx >= 0) ? empty_idx : lru_idle_idx;
    if (slot < 0) return NULL;
    memset(&g_tmsg_qs[slot], 0, sizeof(g_tmsg_qs[slot]));
    g_tmsg_qs[slot].used = 1;
    g_tmsg_qs[slot].tid  = tid;
    g_tmsg_qs[slot].last_used_seq = g_tmsg_seq++;
    return &g_tmsg_qs[slot];
}

static int tmsg_has_any_locked(uint32_t tid) {
    dw8_tmsg_queue_t *tq = tmsg_get_locked(tid, 0);
    return (tq && tq->cnt > 0u) ? 1 : 0;
}

static int tmsg_has_any(uint32_t tid) {
    pthread_mutex_lock(&g_tmsg_lock);
    int has = tmsg_has_any_locked(tid);
    pthread_mutex_unlock(&g_tmsg_lock);
    return has;
}

static int tmsg_pop(uint32_t tid, uint32_t msg_min, uint32_t msg_max, int remove, dw8_tmsg_t *out) {
    pthread_mutex_lock(&g_tmsg_lock);
    dw8_tmsg_queue_t *tq = tmsg_get_locked(tid, 1); /* Win32: PeekMessage creates thread queue */
    if (!tq || tq->cnt == 0u) {
        pthread_mutex_unlock(&g_tmsg_lock);
        return 0;
    }
    int found = -1;
    for (uint32_t i = 0; i < tq->cnt; ++i) {
        uint32_t idx = (tq->head + i) % DW8_TMSG_CAP;
        uint32_t m = tq->q[idx].msg;
        if ((msg_min == 0u && msg_max == 0u) || (m >= msg_min && m <= msg_max)) {
            found = (int)i;
            break;
        }
    }
    if (found < 0) {
        pthread_mutex_unlock(&g_tmsg_lock);
        return 0;
    }
    uint32_t fidx = (tq->head + (uint32_t)found) % DW8_TMSG_CAP;
    *out = tq->q[fidx];
    if (remove) {
        for (uint32_t i = (uint32_t)found; i + 1u < tq->cnt; ++i) {
            uint32_t dst = (tq->head + i) % DW8_TMSG_CAP;
            uint32_t src = (tq->head + i + 1u) % DW8_TMSG_CAP;
            tq->q[dst] = tq->q[src];
        }
        tq->cnt--;
        if (tq->cnt == 0u) tq->head = 0u;
    }
    pthread_mutex_unlock(&g_tmsg_lock);
    return 1;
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

    uint32_t atom = 0;
    pthread_mutex_lock(&g_u32_wnd_lock);
    for (int i = 0; i < DW8_MAX_WND_CLASSES; ++i) {
        if (!g_classes[i].used) {
            g_classes[i].used = 1;
            snprintf(g_classes[i].class_name, sizeof(g_classes[i].class_name), "%s", cname);
            g_classes[i].wndproc = wndproc;
            g_classes[i].style = style;
            g_classes[i].atom = g_next_atom++;
            atom = g_classes[i].atom;
            break;
        }
    }
    if (atom == 0u) atom = g_next_atom++;
    pthread_mutex_unlock(&g_u32_wnd_lock);
    fprintf(stderr, "[user32] RegisterClassExW(\"%s\", wndproc=0x%08X) -> atom 0x%X\n",
            cname, wndproc, atom);
    DW8_RET_STDCALL(c, 1, atom);
}

static void u32_GetClassInfoExW(CPU *c) {
    uint32_t cname_va = DW8_ARG(c, 1);
    uint32_t wcx_va   = DW8_ARG(c, 2);
    char cname[128] = "";
    if (cname_va >= 0x10000u) read_win_wstr_smart(cname_va, cname, sizeof(cname));
    int found = 0;
    uint32_t style = 0, wndproc = 0;
    pthread_mutex_lock(&g_u32_wnd_lock);
    for (int i = 0; i < DW8_MAX_WND_CLASSES; ++i) {
        if (g_classes[i].used && strcmp(g_classes[i].class_name, cname) == 0) {
            style = g_classes[i].style;
            wndproc = g_classes[i].wndproc;
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_u32_wnd_lock);
    if (found) {
        if (wcx_va) {
            wr32(wcx_va + 4, style);
            wr32(wcx_va + 8, wndproc);
        }
        DW8_RET_STDCALL(c, 3, 1);
        return;
    }
    DW8_RET_STDCALL(c, 3, 0);
}

static void u32_UnregisterClassA(CPU *c) {
    dw8_stub_hit(DW8_STUB_USER32_CHROME_NOOP, DW8_STUB_CALLER_EIP(c));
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
    if (w == (int32_t)0x80000000u || w <= 0) w = 3040;
    if (h == (int32_t)0x80000000u || h <= 0) h = 1904;

    char cname[128] = "", title[256] = "";
    if (cls_va >= 0x10000u)   read_win_wstr_smart(cls_va, cname, sizeof(cname));
    if (title_va >= 0x10000u) read_win_wstr_smart(title_va, title, sizeof(title));

    pthread_mutex_lock(&g_u32_wnd_lock);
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
    if (g_u32_main_tid == 0u) {
        g_u32_main_tid = u32_current_tid(c);
    }
    pthread_mutex_unlock(&g_u32_wnd_lock);

    fprintf(stderr, "[user32] CreateWindowExW(class=\"%s\", title=\"%s\", %dx%d) -> HWND 0x%08X\n",
            cname, title, w, h, hwnd);
#ifdef DW8_ENABLE_SDL2
    dw8_sdl_create_window(hwnd, w, h, "Dynasty Warriors 8 (dw8-recomp)");
#endif
    DW8_RET_STDCALL(c, 12, hwnd);
}

static void u32_DestroyWindow(CPU *c) {
    uint32_t hwnd = DW8_ARG(c, 0);
    pthread_mutex_lock(&g_u32_wnd_lock);
    wnd_obj_t *w = find_hwnd(hwnd);
    if (w) w->used = 0;
    pthread_mutex_unlock(&g_u32_wnd_lock);
#ifdef DW8_ENABLE_SDL2
    dw8_sdl_destroy_window(hwnd);
#endif
    DW8_RET_STDCALL(c, 1, 1);
}

static void u32_ShowWindow(CPU *c) {
    uint32_t hwnd = DW8_ARG(c, 0);
    uint32_t cmd  = DW8_ARG(c, 1);
    pthread_mutex_lock(&g_u32_wnd_lock);
    int exists = (find_hwnd(hwnd) != NULL);
    pthread_mutex_unlock(&g_u32_wnd_lock);
    if (exists && cmd != 0u) {
        /* Deliver WM_ACTIVATE (WA_ACTIVE=1) so DW8 marks its window active and polls DirectInput! */
        win_enqueue_msg(hwnd, 0x0006u /* WM_ACTIVATE */, 1u /* WA_ACTIVE */, 0u);
    }
    DW8_RET_STDCALL(c, 2, 1);
}

static void u32_SetWindowPos(CPU *c) {
    uint32_t hwnd  = DW8_ARG(c, 0);
    uint32_t flags = DW8_ARG(c, 6);
    int do_resize = 0;
    int32_t rw = 0, rh = 0;
    pthread_mutex_lock(&g_u32_wnd_lock);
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
                do_resize = 1;
                rw = nw;
                rh = nh;
            }
        }
    }
    pthread_mutex_unlock(&g_u32_wnd_lock);
#ifdef DW8_ENABLE_SDL2
    if (do_resize) {
        dw8_sdl_resize_window(hwnd, rw, rh);
    }
#else
    (void)do_resize; (void)rw; (void)rh;
#endif
    DW8_RET_STDCALL(c, 7, 1);
}

static void u32_SetWindowLongA(CPU *c) {
    uint32_t hwnd = DW8_ARG(c, 0);
    int32_t idx   = (int32_t)DW8_ARG(c, 1);
    uint32_t val  = DW8_ARG(c, 2);
    uint32_t prev = 0;
    pthread_mutex_lock(&g_u32_wnd_lock);
    wnd_obj_t *w = find_hwnd(hwnd);
    if (w) {
        if (idx == -16) { prev = w->style; w->style = val; }
        else if (idx == -20) { prev = w->exstyle; w->exstyle = val; }
        else if (idx == -4) { prev = w->wndproc; w->wndproc = val; }
    }
    pthread_mutex_unlock(&g_u32_wnd_lock);
    DW8_RET_STDCALL(c, 3, prev);
}

static void u32_GetMenu(CPU *c) {
    uint32_t hwnd = DW8_ARG(c, 0);
    pthread_mutex_lock(&g_u32_wnd_lock);
    wnd_obj_t *w = find_hwnd(hwnd);
    uint32_t menu = w ? w->menu : 0u;
    pthread_mutex_unlock(&g_u32_wnd_lock);
    DW8_RET_STDCALL(c, 1, menu);
}

static void u32_SetMenu(CPU *c) {
    uint32_t hwnd = DW8_ARG(c, 0);
    uint32_t menu = DW8_ARG(c, 1);
    pthread_mutex_lock(&g_u32_wnd_lock);
    wnd_obj_t *w = find_hwnd(hwnd);
    if (w) w->menu = menu;
    pthread_mutex_unlock(&g_u32_wnd_lock);
    DW8_RET_STDCALL(c, 2, 1);
}

static void u32_FindWindowA(CPU *c) {
    /* Return NULL so single-instance check proceeds normally */
    dw8_stub_hit(DW8_STUB_USER32_CHROME_NOOP, DW8_STUB_CALLER_EIP(c));
    DW8_RET_STDCALL(c, 2, 0);
}

static void u32_IsIconic(CPU *c)           { dw8_stub_hit(DW8_STUB_USER32_CHROME_NOOP, DW8_STUB_CALLER_EIP(c)); DW8_RET_STDCALL(c, 1, 0); }
static void u32_SetForegroundWindow(CPU *c){ dw8_stub_hit(DW8_STUB_USER32_CHROME_NOOP, DW8_STUB_CALLER_EIP(c)); DW8_RET_STDCALL(c, 1, 1); }
static void u32_GetLastActivePopup(CPU *c) { dw8_stub_hit(DW8_STUB_USER32_CHROME_NOOP, DW8_STUB_CALLER_EIP(c)); DW8_RET_STDCALL(c, 1, DW8_ARG(c, 0)); }
static void u32_ClipCursor(CPU *c)         { dw8_stub_hit(DW8_STUB_USER32_CHROME_NOOP, DW8_STUB_CALLER_EIP(c)); DW8_RET_STDCALL(c, 1, 1); }
static void u32_LoadCursorA(CPU *c)        { dw8_stub_hit(DW8_STUB_USER32_CHROME_NOOP, DW8_STUB_CALLER_EIP(c)); DW8_RET_STDCALL(c, 2, 0x00010001u); }
static void u32_LoadIconA(CPU *c)          { dw8_stub_hit(DW8_STUB_USER32_CHROME_NOOP, DW8_STUB_CALLER_EIP(c)); DW8_RET_STDCALL(c, 2, 0x00010002u); }
static void u32_SetCursor(CPU *c) {
    uint32_t prev = g_cur_cursor;
    g_cur_cursor = DW8_ARG(c, 0);
    dw8_stub_hit(DW8_STUB_USER32_CHROME_NOOP, DW8_STUB_CALLER_EIP(c));
    DW8_RET_STDCALL(c, 1, prev);
}

static void u32_GetSystemMetrics(CPU *c) {
    int32_t idx = (int32_t)DW8_ARG(c, 0);
    uint32_t scr_w = 3040u, scr_h = 1904u;
#ifdef __ANDROID__
    dw8_android_get_window_size(&scr_w, &scr_h);
    if (scr_w < 1920u) scr_w = 3040u;
    if (scr_h < 1200u) scr_h = 1904u;
#else
    pthread_mutex_lock(&g_u32_wnd_lock);
    for (int i = 0; i < DW8_MAX_HWNDS; ++i) {
        if (g_hwnds[i].used && g_hwnds[i].w > 0 && g_hwnds[i].h > 0) {
            if ((uint32_t)g_hwnds[i].w > scr_w) scr_w = (uint32_t)g_hwnds[i].w;
            if ((uint32_t)g_hwnds[i].h > scr_h) scr_h = (uint32_t)g_hwnds[i].h;
            break;
        }
    }
    pthread_mutex_unlock(&g_u32_wnd_lock);
#endif
    uint32_t val = 0;
    switch (idx) {
        case 0:  val = scr_w; break; /* SM_CXSCREEN */
        case 1:  val = scr_h; break; /* SM_CYSCREEN */
        case 16: val = scr_w; break; /* SM_CXFULLSCREEN */
        case 17: val = scr_h; break; /* SM_CYFULLSCREEN */
        case 78: val = scr_w; break; /* SM_CXVIRTUALSCREEN */
        case 79: val = scr_h; break; /* SM_CYVIRTUALSCREEN */
        case 80: val = 1u;    break; /* SM_CMONITORS */
        default: val = 0u;    break;
    }
    DW8_RET_STDCALL(c, 1, val);
}

static void u32_AdjustWindowRectEx(CPU *c) {
    (void)DW8_ARG(c, 0);
    dw8_stub_hit(DW8_STUB_USER32_CHROME_NOOP, DW8_STUB_CALLER_EIP(c));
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
    uint32_t msg_va  = DW8_ARG(c, 0);
    uint32_t hwnd    = DW8_ARG(c, 1);
    uint32_t msg_min = DW8_ARG(c, 2);
    uint32_t msg_max = DW8_ARG(c, 3);
    uint32_t remove  = DW8_ARG(c, 4) & 1u; /* PM_REMOVE */
    uint32_t tid     = u32_current_tid(c);

    pthread_mutex_lock(&g_u32_wnd_lock);
    if (g_u32_main_tid == 0u && hwnd != 0xFFFFFFFFu) {
        g_u32_main_tid = tid;
    }
    uint32_t main_tid = g_u32_main_tid;
    pthread_mutex_unlock(&g_u32_wnd_lock);

    /* Only the main UI thread pumps host/SDL window events */
    int is_main = (main_tid == 0u || tid == main_tid);
#ifdef DW8_ENABLE_SDL2
    if (is_main) {
        static uint64_t s_last_pump_ms = 0;
        uint64_t now_ms = dw8_monotonic_ms();
        if (now_ms - s_last_pump_ms >= 8ull) {
            s_last_pump_ms = now_ms;
            dw8_host_pump_events();
        }
    }
#endif

    if (is_main && dw8_win32_is_app_paused() && !dw8_win32_is_shutting_down()) {
        struct timespec pause_ts = { 0, 16000000L };
        nanosleep(&pause_ts, NULL);
        DW8_RET_STDCALL(c, 5, 0);
        return;
    }

    /* 1. Per-thread posted messages (PostThreadMessageA: hWnd == NULL or (HWND)-1) */
    if (hwnd == 0u || hwnd == 0xFFFFFFFFu) {
        dw8_tmsg_t tm;
        if (tmsg_pop(tid, msg_min, msg_max, (int)remove, &tm)) {
            if (msg_va) {
                wr32(msg_va + 0u,  0u);
                wr32(msg_va + 4u,  tm.msg);
                wr32(msg_va + 8u,  tm.wparam);
                wr32(msg_va + 12u, tm.lparam);
                wr32(msg_va + 16u, tm.time_ms);
                wr32(msg_va + 20u, 0u);
                wr32(msg_va + 24u, 0u);
            }
            DW8_RET_STDCALL(c, 5, 1);
            return;
        }
        if (hwnd == 0xFFFFFFFFu) {
            DW8_RET_STDCALL(c, 5, 0);
            return;
        }
    }

    if (!is_main) {
        DW8_RET_STDCALL(c, 5, 0);
        return;
    }

#ifdef DW8_ENABLE_SDL2
    dw8_host_pump_events();
#endif

    pthread_mutex_lock(&g_msg_lock);
    int found = -1;
    for (uint32_t i = 0; i < g_msg_cnt; ++i) {
        uint32_t idx = (g_msg_head + i) % DW8_MSG_QUEUE_CAP;
        const dw8_win_msg_t *cand = &g_msg_q[idx];
        int hwnd_ok = (hwnd == 0u || cand->hwnd == hwnd);
        int range_ok = ((msg_min == 0u && msg_max == 0u) || (cand->msg >= msg_min && cand->msg <= msg_max));
        if (hwnd_ok && range_ok) {
            found = (int)i;
            break;
        }
    }
    if (found >= 0) {
        uint32_t fidx = (g_msg_head + (uint32_t)found) % DW8_MSG_QUEUE_CAP;
        dw8_win_msg_t m = g_msg_q[fidx];
        if (remove) {
            for (uint32_t i = (uint32_t)found; i + 1u < g_msg_cnt; ++i) {
                uint32_t dst = (g_msg_head + i) % DW8_MSG_QUEUE_CAP;
                uint32_t src = (g_msg_head + i + 1u) % DW8_MSG_QUEUE_CAP;
                g_msg_q[dst] = g_msg_q[src];
            }
            g_msg_cnt--;
            if (g_msg_cnt == 0u) g_msg_head = 0u;
            g_msg_tail = (g_msg_head + g_msg_cnt) % DW8_MSG_QUEUE_CAP;
        }
        pthread_mutex_unlock(&g_msg_lock);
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
    pthread_mutex_unlock(&g_msg_lock);

    int has_quit = 0;
    uint32_t quit_code = 0u;
    int quit_range_ok = ((msg_min == 0u && msg_max == 0u) || (0x0012u >= msg_min && 0x0012u <= msg_max));
#ifdef DW8_ENABLE_SDL2
    if (quit_range_ok && dw8_sdl_consume_quit((int)remove)) {
        has_quit = 1;
        quit_code = 0u;
    }
#endif
    if (!has_quit && quit_range_ok) {
        pthread_mutex_lock(&g_msg_lock);
        if (g_posted_quit) {
            has_quit = 1;
            quit_code = g_posted_quit_code;
            if (remove) g_posted_quit = 0;
        }
        pthread_mutex_unlock(&g_msg_lock);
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
    DW8_RET_STDCALL(c, 5, 0);
}
static void u32_TranslateMessage(CPU *c)   { dw8_stub_hit(DW8_STUB_USER32_CHROME_NOOP, DW8_STUB_CALLER_EIP(c)); DW8_RET_STDCALL(c, 1, 0); }
static void u32_DispatchMessageA(CPU *c) {
    uint32_t msg_va = DW8_ARG(c, 0);
    uint32_t ret = 0u;
    if (msg_va) {
        uint32_t hwnd   = rd32(msg_va + 0u);
        uint32_t msg    = rd32(msg_va + 4u);
        uint32_t wparam = rd32(msg_va + 8u);
        uint32_t lparam = rd32(msg_va + 12u);
        pthread_mutex_lock(&g_u32_wnd_lock);
        wnd_obj_t *w = find_hwnd(hwnd);
        uint32_t wndproc = w ? w->wndproc : 0u;
        pthread_mutex_unlock(&g_u32_wnd_lock);
        if (wndproc) {
            fprintf(stderr, "[user32] DispatchMessageA(hwnd=0x%08X, msg=0x%X, wp=0x%X, lp=0x%X) -> wndproc=0x%08X\n",
                    hwnd, msg, wparam, lparam, wndproc);
            uint32_t saved_ebx = c->ebx;
            uint32_t saved_esi = c->esi;
            uint32_t saved_edi = c->edi;
            uint32_t saved_ebp = c->ebp;
            push32(c, lparam);
            push32(c, wparam);
            push32(c, msg);
            push32(c, hwnd);
            push32(c, 0x0EFFFFFEu);
            dispatch(c, wndproc);
            ret = c->eax;
            c->ebx = saved_ebx;
            c->esi = saved_esi;
            c->edi = saved_edi;
            c->ebp = saved_ebp;
        }
    }
    DW8_RET_STDCALL(c, 1, ret);
}
static void u32_DefWindowProcA(CPU *c)     { dw8_stub_hit(DW8_STUB_USER32_CHROME_NOOP, DW8_STUB_CALLER_EIP(c)); DW8_RET_STDCALL(c, 4, 0); }
static void u32_PostQuitMessage(CPU *c) {
    pthread_mutex_lock(&g_msg_lock);
    g_posted_quit = 1;
    g_posted_quit_code = DW8_ARG(c, 0);
    pthread_mutex_unlock(&g_msg_lock);
    DW8_RET_STDCALL_VOID(c, 1);
}
static void u32_PostThreadMessageA(CPU *c) {
    uint32_t tid = DW8_ARG(c, 0);
    uint32_t msg = DW8_ARG(c, 1);
    uint32_t wp  = DW8_ARG(c, 2);
    uint32_t lp  = DW8_ARG(c, 3);
    int ok = 0;
    tmsg_ensure_cv_init();
    pthread_mutex_lock(&g_tmsg_lock);
    dw8_tmsg_queue_t *tq = tmsg_get_locked(tid, 1);
    if (tq && tq->cnt < DW8_TMSG_CAP) {
        uint32_t tail = (tq->head + tq->cnt) % DW8_TMSG_CAP;
        tq->q[tail].msg     = msg;
        tq->q[tail].wparam  = wp;
        tq->q[tail].lparam  = lp;
        tq->q[tail].time_ms = (uint32_t)dw8_monotonic_ms();
        tq->cnt++;
        ok = 1;
        pthread_cond_broadcast(&g_tmsg_cv);
    }
    pthread_mutex_unlock(&g_tmsg_lock);
    DW8_RET_STDCALL(c, 4, (uint32_t)ok);
}

static void u32_GetQueueStatus(CPU *c) {
    uint32_t flags = DW8_ARG(c, 0);
    uint32_t tid   = u32_current_tid(c);
    uint32_t st    = 0u;
    if (tmsg_has_any(tid)) {
        uint32_t m = flags & (0x0008u | 0x0100u); /* QS_POSTMESSAGE | QS_ALLPOSTMESSAGE */
        st = (m << 16) | m;
    }
    DW8_RET_STDCALL(c, 1, st);
}
static void u32_RegisterWindowMessageA(CPU *c) { DW8_RET_STDCALL(c, 1, g_next_msg++); }

static void u32_MsgWaitForMultipleObjects(CPU *c) {
    uint32_t count    = DW8_ARG(c, 0);
    uint32_t arr_va   = DW8_ARG(c, 1);
    uint32_t waitall  = DW8_ARG(c, 2);
    uint32_t timeout  = DW8_ARG(c, 3);
    uint32_t wakemask = DW8_ARG(c, 4);
    uint32_t tid      = u32_current_tid(c);
    int want_msg      = (wakemask & (0x0008u | 0x0100u | 0x0040u | 0x0400u)) != 0;

    if (count > 64u) count = 64u;
    uint32_t handles[64];
    for (uint32_t i = 0; i < count; ++i) {
        handles[i] = arr_va ? rd32(arr_va + i * 4u) : 0u;
    }

    tmsg_ensure_cv_init();
    uint64_t start = dw8_monotonic_ms();
    for (;;) {
        if (dw8_win32_is_shutting_down()) {
            dw8_win32_worker_exit_if_shutting_down();
            DW8_RET_STDCALL(c, 5, DW8_WAIT_FAILED);
            return;
        }
        if (dw8_win32_is_app_paused()) {
            struct timespec pause_ts = { 0, 16000000L };
            nanosleep(&pause_ts, NULL);
            continue;
        }
        if (count > 0u && arr_va) {
            uint32_t r = dw8_wait_multiple(count, handles, waitall != 0, 0u);
            if (r != DW8_WAIT_TIMEOUT) {
                DW8_RET_STDCALL(c, 5, r);
                return;
            }
        }
        if (want_msg && tmsg_has_any(tid)) {
            DW8_RET_STDCALL(c, 5, DW8_WAIT_OBJECT_0 + count);
            return;
        }
        if (timeout == 0u) {
            DW8_RET_STDCALL(c, 5, DW8_WAIT_TIMEOUT);
            return;
        }
        uint64_t now = dw8_monotonic_ms();
        uint64_t elapsed = now - start;
        if (timeout != 0xFFFFFFFFu && elapsed >= (uint64_t)timeout) {
            DW8_RET_STDCALL(c, 5, DW8_WAIT_TIMEOUT);
            return;
        }
        /* Sleep up to 1ms (or remaining timeout) on g_tmsg_cv so PostThreadMessageA wakes instantly */
        long wait_us = 1000L;
        if (timeout != 0xFFFFFFFFu) {
            uint64_t rem_ms = (uint64_t)timeout - elapsed;
            if (rem_ms == 0u) {
                DW8_RET_STDCALL(c, 5, DW8_WAIT_TIMEOUT);
                return;
            }
            if (rem_ms < 2u) wait_us = 500L;
        }
        pthread_mutex_lock(&g_tmsg_lock);
        if (!dw8_win32_is_shutting_down() && (!want_msg || !tmsg_has_any_locked(tid))) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            ts.tv_nsec += wait_us * 1000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec += ts.tv_nsec / 1000000000L;
                ts.tv_nsec %= 1000000000L;
            }
            pthread_cond_timedwait(&g_tmsg_cv, &g_tmsg_lock, &ts);
        }
        pthread_mutex_unlock(&g_tmsg_lock);
    }
}

static void u32_CharNextA(CPU *c) {
    uint32_t p = DW8_ARG(c, 0);
    if (p) {
        uint8_t b0 = rd8(p);
        if (b0 != 0u) {
            if (b0 >= 0x81u && b0 <= 0xFEu && rd8(p + 1u) != 0u) {
                p += 2u;
            } else {
                p += 1u;
            }
        }
    }
    DW8_RET_STDCALL(c, 1, p);
}

static void u32_MessageBoxA(CPU *c) {
    char text[512], cap[256];
    dw8_read_cstr(DW8_ARG(c, 1), text, sizeof(text));
    dw8_read_cstr(DW8_ARG(c, 2), cap, sizeof(cap));
    uint32_t mb_type = DW8_ARG(c, 3) & 0x0Fu;
    uint32_t ret = (mb_type == 4u || mb_type == 3u) ? 6u /* IDYES */ : 1u /* IDOK */;
    fprintf(stderr, "[MessageBoxA] [%s] %s (type=0x%X -> %u)\n", cap, text, mb_type, ret);
    dw8_stub_hit(DW8_STUB_USER32_MESSAGEBOX_A, DW8_STUB_CALLER_EIP(c));
    DW8_RET_STDCALL(c, 4, ret);
}

static void u32_MessageBoxW(CPU *c) {
    char text[512], cap[256];
    dw8_read_wstr_utf8(DW8_ARG(c, 1), text, sizeof(text));
    dw8_read_wstr_utf8(DW8_ARG(c, 2), cap, sizeof(cap));
    uint32_t mb_type = DW8_ARG(c, 3) & 0x0Fu;
    uint32_t ret = (mb_type == 4u || mb_type == 3u) ? 6u /* IDYES */ : 1u /* IDOK */;
    fprintf(stderr, "[MessageBoxW] [%s] %s (type=0x%X -> %u)\n", cap, text, mb_type, ret);
    dw8_stub_hit(DW8_STUB_USER32_MESSAGEBOX_W, DW8_STUB_CALLER_EIP(c));
    DW8_RET_STDCALL(c, 4, ret);
}

void dw8_user32_reset(void) {
    tmsg_ensure_cv_init();
    pthread_mutex_lock(&g_u32_wnd_lock);
    memset(g_classes, 0, sizeof(g_classes));
    memset(g_hwnds, 0, sizeof(g_hwnds));
    g_next_atom    = 0xC001u;
    g_next_hwnd    = 0x00200010u;
    g_next_msg     = 0xC100u;
    g_cur_cursor   = 0x00010001u;
    g_u32_main_tid = 0u;
    pthread_mutex_unlock(&g_u32_wnd_lock);

    pthread_mutex_lock(&g_msg_lock);
    g_posted_quit      = 0;
    g_posted_quit_code = 0u;
    memset(g_msg_q, 0, sizeof(g_msg_q));
    g_msg_head = 0u;
    g_msg_tail = 0u;
    g_msg_cnt  = 0u;
    pthread_mutex_unlock(&g_msg_lock);

    pthread_mutex_lock(&g_tmsg_lock);
    pthread_cond_broadcast(&g_tmsg_cv);
    memset(g_tmsg_qs, 0, sizeof(g_tmsg_qs));
    g_tmsg_seq = 1u;
    pthread_mutex_unlock(&g_tmsg_lock);
}

/* --- GDI32.dll (1 import) --- */
static void gdi32_GetStockObject(CPU *c) {
    uint32_t idx = DW8_ARG(c, 0);
    dw8_stub_hit(DW8_STUB_GDI32_GET_STOCK_OBJECT, DW8_STUB_CALLER_EIP(c));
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
