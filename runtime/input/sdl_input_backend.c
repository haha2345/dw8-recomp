/*
 * runtime/input/sdl_input_backend.c
 *
 * SDL2 window, event pump, keyboard (DIK_*), and gamepad (DIJOYSTATE /
 * DIJOYSTATE2) backend for dw8-recomp, plus automated test injection hooks.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "sdl_input_backend.h"
#include "../d3d9_bridge/ui_glyphs.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---- Thread-safe edge-event FIFO for DirectInput GetDeviceData ---- */
#define DW8_EDGE_FIFO_CAP 512u

typedef struct {
    dw8_input_edge_ev_t buf[DW8_EDGE_FIFO_CAP];
    uint32_t            head;
    uint32_t            tail;
    uint32_t            count;
} dw8_edge_fifo_t;

static pthread_mutex_t g_edge_lock = PTHREAD_MUTEX_INITIALIZER;
static dw8_edge_fifo_t g_kb_fifo;
static dw8_edge_fifo_t g_pad_fifo[2];

static uint32_t edge_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull);
}

static void edge_fifo_push(dw8_edge_fifo_t *f, uint32_t ofs, uint32_t data, uint32_t ts) {
    pthread_mutex_lock(&g_edge_lock);
    if (f->count == DW8_EDGE_FIFO_CAP) {
        f->head = (f->head + 1u) % DW8_EDGE_FIFO_CAP;
        f->count--;
    }
    f->buf[f->tail].ofs          = ofs;
    f->buf[f->tail].data         = data;
    f->buf[f->tail].timestamp_ms = ts;
    f->tail = (f->tail + 1u) % DW8_EDGE_FIFO_CAP;
    f->count++;
    pthread_mutex_unlock(&g_edge_lock);
}

/* ---- Automated testing & Android JNI gamepad/keyboard state (always compiled) ---- */
#define DW8_INPUT_MAX_PADS 2

typedef struct {
    uint8_t  buttons[32];
    int16_t  axes[6];       /* 0=LX, 1=LY, 2=RX, 3=RY, 4=LT(0..32767), 5=RT(0..32767) */
    uint8_t  axis_active[6];
    uint32_t pov;
    uint8_t  pov_active;
    int      connected;
    int      ever;
    uint8_t  trig_btn[2];   /* 0=LT, 1=RT Schmitt hysteresis latch */
} dw8_inj_pad_t;

static pthread_mutex_t g_inj_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t         g_inj_keys[256];
static dw8_inj_pad_t   g_inj_pads[DW8_INPUT_MAX_PADS] = {
    { {0}, {0}, {0}, 0xFFFFFFFFu, 0u, 1, 0, {0, 0} },
    { {0}, {0}, {0}, 0xFFFFFFFFu, 0u, 0, 0, {0, 0} }
};
static dw8_rumble_cb_t    g_rumble_cb    = NULL;
static dw8_rumble_ex_cb_t g_rumble_ex_cb = NULL;

/* Y700 Tablet Touch Overlay lane + Physical Gamepad hot-plug auto-switch */
typedef struct {
    uint8_t  buttons[32];
    int16_t  axes[6];
    uint32_t pov;
    uint32_t prev_xbtns;
    uint32_t prev_pov;
    int      pre_shaped;
} dw8_touch_pad_t;

static dw8_touch_pad_t g_touch_pad = { {0}, {0}, 0xFFFFFFFFu, 0u, 0xFFFFFFFFu, 0 };
static int             g_touch_active    = 0;
static int             g_phys_pad_active = 0;
static int             g_auto_glyph_sync = 1;

typedef struct {
    int16_t prev_lt;
    int16_t prev_rt;
    int     last_side; /* -1 = none, 0 = LT (lZ+), 1 = RT (lZ-) */
} dw8_trig_last_t;

static dw8_trig_last_t g_trig_last[DW8_INPUT_MAX_PADS] = {
    {0, 0, -1},
    {0, 0, -1}
};

int dw8_input_touch_single_deadzone_enabled(void) {
    const char *env = getenv("DW8_TOUCH_SINGLE_DEADZONE");
    if (env && env[0] == '0' && env[1] == '\0') {
        return 0;
    }
    return 1;
}

int dw8_input_get_trigger_mode(void) {
    const char *env = getenv("DW8_TRIGGER_MODE");
    if (env && env[0] != '\0') {
        if (strcmp(env, "cancel") == 0 || strcmp(env, "1") == 0) {
            return 1;
        }
    }
    return 0; /* default: last_wins */
}

int32_t dw8_input_compute_trig_z(int pad_idx, int16_t lt, int16_t rt, int mode) {
    if (lt < 0) lt = 0;
    if (rt < 0) rt = 0;
    if (mode != 0) {
        int32_t diff = (int32_t)lt - (int32_t)rt;
        if (diff < -32768) diff = -32768;
        if (diff >  32767) diff =  32767;
        return diff;
    }
    /* last_wins: preserves Launch.exe Profile 10 lZ+/lZ- trigger polarity */
    const int16_t kFloor = 256;
    int lt_on = (lt > kFloor);
    int rt_on = (rt > kFloor);
    int side = -1;
    if (pad_idx >= 0 && pad_idx < DW8_INPUT_MAX_PADS) {
        pthread_mutex_lock(&g_inj_lock);
        dw8_trig_last_t *st = &g_trig_last[pad_idx];
        int lt_rose = (lt_on && (st->prev_lt <= kFloor || lt > st->prev_lt + 128));
        int rt_rose = (rt_on && (st->prev_rt <= kFloor || rt > st->prev_rt + 128));
        if (lt_rose && !rt_rose) {
            st->last_side = 0;
        } else if (rt_rose && !lt_rose) {
            st->last_side = 1;
        } else if (lt_on && !rt_on) {
            st->last_side = 0;
        } else if (rt_on && !lt_on) {
            st->last_side = 1;
        } else if (!lt_on && !rt_on) {
            st->last_side = -1;
        }
        st->prev_lt = lt;
        st->prev_rt = rt;
        side = st->last_side;
        pthread_mutex_unlock(&g_inj_lock);
    } else {
        if (lt_on && !rt_on) side = 0;
        else if (rt_on && !lt_on) side = 1;
        else if (lt_on && rt_on) side = 0;
    }

    if (!lt_on && !rt_on) return 0;
    if (lt_on && !rt_on)  return (int32_t)lt;
    if (rt_on && !lt_on)  return -(int32_t)rt;
    return (side == 1) ? -(int32_t)rt : (int32_t)lt;
}

static int16_t clamp_f_to_i16(float v, int is_trigger) {
    if (is_trigger) {
        if (v < 0.0f) v = 0.0f;
        if (v > 1.0f) v = 1.0f;
        long r = llround((double)v * 32767.0);
        if (r < 0L) r = 0L;
        if (r > 32767L) r = 32767L;
        return (int16_t)r;
    }
    if (v < -1.0f) v = -1.0f;
    if (v >  1.0f) v =  1.0f;
    long r = llround((double)v * 32767.0);
    if (r < -32767L) r = -32767L;
    if (r >  32767L) r =  32767L;
    return (int16_t)r;
}

static void sync_glyph_polarity_locked(void) {
    if (!g_auto_glyph_sync) return;
    if (dw8_ui_get_glyph_layout() == DW8_UI_GLYPH_LAYOUT_ORIG) return;
    if (g_phys_pad_active) {
        dw8_ui_set_glyph_layout(DW8_UI_GLYPH_LAYOUT_XBOX);
    } else if (g_touch_active) {
        dw8_ui_set_glyph_layout(DW8_UI_GLYPH_LAYOUT_TOUCH);
    }
}

void dw8_input_set_auto_glyph_sync(int enabled) {
    pthread_mutex_lock(&g_inj_lock);
    g_auto_glyph_sync = enabled ? 1 : 0;
    if (g_auto_glyph_sync) {
        sync_glyph_polarity_locked();
    }
    pthread_mutex_unlock(&g_inj_lock);
}

int dw8_input_get_auto_glyph_sync(void) {
    pthread_mutex_lock(&g_inj_lock);
    int v = g_auto_glyph_sync;
    pthread_mutex_unlock(&g_inj_lock);
    return v;
}

void dw8_input_set_touch_active(int active) {
    uint32_t ts = edge_now_ms();
    pthread_mutex_lock(&g_inj_lock);
    int a = active ? 1 : 0;
    g_touch_active = a;
    if (!a) {
        for (uint32_t b = 0u; b < 16u; ++b) {
            if (g_touch_pad.buttons[b]) {
                edge_fifo_push(&g_pad_fifo[0], 0x30u + b, 0x00u, ts);
            }
        }
        if (g_touch_pad.pov != 0xFFFFFFFFu) {
            edge_fifo_push(&g_pad_fifo[0], 0x20u, 0xFFFFFFFFu, ts);
        }
        memset(&g_touch_pad, 0, sizeof(g_touch_pad));
        g_touch_pad.pov = 0xFFFFFFFFu;
        g_touch_pad.prev_pov = 0xFFFFFFFFu;
    } else {
        g_inj_pads[0].connected = 1;
        g_inj_pads[0].ever      = 1;
    }
    sync_glyph_polarity_locked();
    pthread_mutex_unlock(&g_inj_lock);
}

void dw8_input_set_physical_pad_active(int active) {
    pthread_mutex_lock(&g_inj_lock);
    g_phys_pad_active = active ? 1 : 0;
    if (g_phys_pad_active) {
        g_inj_pads[0].connected = 1;
        g_inj_pads[0].ever      = 1;
    }
    sync_glyph_polarity_locked();
    pthread_mutex_unlock(&g_inj_lock);
}

int dw8_input_get_active_mode(void) {
    pthread_mutex_lock(&g_inj_lock);
    int mode = g_phys_pad_active ? DW8_INPUT_MODE_GAMEPAD : DW8_INPUT_MODE_TOUCH;
    pthread_mutex_unlock(&g_inj_lock);
    return mode;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((weak)) extern void dw8_bug_bundle_record_pad_frame(
    uint32_t xbtns, int16_t lx, int16_t ly, int16_t rx, int16_t ry,
    int16_t lt, int16_t rt, uint32_t pov);
#if defined(__aarch64__) && defined(DW8_USE_FIXED_X28)
__attribute__((weak)) extern uint64_t dw8_x28_enter_host(void);
__attribute__((weak)) extern void     dw8_x28_exit_host(uint64_t saved_x28);
#endif
#endif

static uint32_t di_btns_to_xbtns(const uint8_t btns[32], uint32_t pov) {
    uint32_t xbtns = 0u;
    if (btns[0]) xbtns |= DW8_XBTN_A;
    if (btns[1]) xbtns |= DW8_XBTN_B;
    if (btns[2]) xbtns |= DW8_XBTN_X;
    if (btns[3]) xbtns |= DW8_XBTN_Y;
    if (btns[4]) xbtns |= DW8_XBTN_LEFT_SHOULDER;
    if (btns[5]) xbtns |= DW8_XBTN_RIGHT_SHOULDER;
    if (btns[6]) xbtns |= DW8_XBTN_BACK;
    if (btns[7]) xbtns |= DW8_XBTN_START;
    if (btns[8]) xbtns |= DW8_XBTN_LEFT_THUMB;
    if (btns[9]) xbtns |= DW8_XBTN_RIGHT_THUMB;
    if (pov != 0xFFFFFFFFu) {
        if (pov == 0u || pov == 4500u || pov == 31500u)     xbtns |= DW8_XBTN_DPAD_UP;
        if (pov == 9000u || pov == 4500u || pov == 13500u)  xbtns |= DW8_XBTN_DPAD_RIGHT;
        if (pov == 18000u || pov == 13500u || pov == 22500u) xbtns |= DW8_XBTN_DPAD_DOWN;
        if (pov == 27000u || pov == 22500u || pov == 31500u) xbtns |= DW8_XBTN_DPAD_LEFT;
    }
    return xbtns;
}

static void notify_bug_bundle_pad0(uint32_t xbtns,
                                   int16_t lx, int16_t ly,
                                   int16_t rx, int16_t ry,
                                   int16_t lt, int16_t rt,
                                   uint32_t pov) {
#if defined(__GNUC__) || defined(__clang__)
    if (dw8_bug_bundle_record_pad_frame) {
#if defined(__aarch64__) && defined(DW8_USE_FIXED_X28)
        uint64_t saved_x28 = dw8_x28_enter_host ? dw8_x28_enter_host() : 0u;
        dw8_bug_bundle_record_pad_frame(xbtns, lx, ly, rx, ry, lt, rt, pov);
        if (dw8_x28_exit_host) dw8_x28_exit_host(saved_x28);
#else
        dw8_bug_bundle_record_pad_frame(xbtns, lx, ly, rx, ry, lt, rt, pov);
#endif
    }
#else
    (void)xbtns; (void)lx; (void)ly; (void)rx; (void)ry; (void)lt; (void)rt; (void)pov;
#endif
}

void dw8_input_set_touch_state_ex(uint32_t xbtns, float lx, float ly, float rx, float ry, float lt, float rt, int pre_shaped) {
    static const struct { uint32_t mask; uint8_t di_btn; } kBtnMap[10] = {
        { DW8_XBTN_A,              0u },
        { DW8_XBTN_B,              1u },
        { DW8_XBTN_X,              2u },
        { DW8_XBTN_Y,              3u },
        { DW8_XBTN_LEFT_SHOULDER,  4u },
        { DW8_XBTN_RIGHT_SHOULDER, 5u },
        { DW8_XBTN_BACK,           6u },
        { DW8_XBTN_START,          7u },
        { DW8_XBTN_LEFT_THUMB,     8u },
        { DW8_XBTN_RIGHT_THUMB,    9u }
    };

    uint32_t ts = edge_now_ms();
    int up    = (xbtns & DW8_XBTN_DPAD_UP)    != 0u;
    int down  = (xbtns & DW8_XBTN_DPAD_DOWN)  != 0u;
    int left  = (xbtns & DW8_XBTN_DPAD_LEFT)  != 0u;
    int right = (xbtns & DW8_XBTN_DPAD_RIGHT) != 0u;
    uint32_t pov = 0xFFFFFFFFu;
    if      (up && right)   pov = 4500u;
    else if (down && right) pov = 13500u;
    else if (down && left)  pov = 22500u;
    else if (up && left)    pov = 31500u;
    else if (up)            pov = 0u;
    else if (right)         pov = 9000u;
    else if (down)          pov = 18000u;
    else if (left)          pov = 27000u;

    pthread_mutex_lock(&g_inj_lock);
    g_touch_active = 1;
    g_inj_pads[0].connected = 1;
    g_inj_pads[0].ever      = 1;

    for (size_t i = 0; i < sizeof(kBtnMap) / sizeof(kBtnMap[0]); ++i) {
        uint8_t nv = (xbtns & kBtnMap[i].mask) ? 0x80u : 0x00u;
        uint8_t bi = kBtnMap[i].di_btn;
        if (g_touch_pad.buttons[bi] != nv) {
            g_touch_pad.buttons[bi] = nv;
            edge_fifo_push(&g_pad_fifo[0], 0x30u + (uint32_t)bi, (uint32_t)nv, ts);
        }
    }
    if (g_touch_pad.pov != pov) {
        g_touch_pad.pov = pov;
        edge_fifo_push(&g_pad_fifo[0], 0x20u, pov, ts);
    }
    g_touch_pad.prev_xbtns = xbtns;
    g_touch_pad.prev_pov   = pov;

    g_touch_pad.axes[0] = clamp_f_to_i16(lx, 0);
    g_touch_pad.axes[1] = clamp_f_to_i16(ly, 0);
    g_touch_pad.axes[2] = clamp_f_to_i16(rx, 0);
    g_touch_pad.axes[3] = clamp_f_to_i16(ry, 0);
    g_touch_pad.axes[4] = clamp_f_to_i16(lt, 1);
    g_touch_pad.axes[5] = clamp_f_to_i16(rt, 1);
    g_touch_pad.pre_shaped = pre_shaped ? 1 : 0;
    int16_t snap_lx = g_touch_pad.axes[0], snap_ly = g_touch_pad.axes[1];
    int16_t snap_rx = g_touch_pad.axes[2], snap_ry = g_touch_pad.axes[3];
    int16_t snap_lt = g_touch_pad.axes[4], snap_rt = g_touch_pad.axes[5];
    pthread_mutex_unlock(&g_inj_lock);
    notify_bug_bundle_pad0(xbtns, snap_lx, snap_ly, snap_rx, snap_ry, snap_lt, snap_rt, pov);
}

void dw8_input_set_touch_state(uint32_t xbtns, float lx, float ly, float rx, float ry, float lt, float rt) {
    /* TouchOverlayView applies TouchLayoutMath.shapeStickInput() single deadzone */
    dw8_input_set_touch_state_ex(xbtns, lx, ly, rx, ry, lt, rt, 1);
}

void dw8_input_inject_key(uint8_t dik_code, int down) {
    uint8_t nv = down ? 0x80u : 0x00u;
    pthread_mutex_lock(&g_inj_lock);
    int changed = (dik_code != 0u && g_inj_keys[dik_code] != nv);
    g_inj_keys[dik_code] = nv;
    if (changed) {
        edge_fifo_push(&g_kb_fifo, (uint32_t)dik_code, (uint32_t)nv, edge_now_ms());
    }
    pthread_mutex_unlock(&g_inj_lock);
}

void dw8_input_inject_pad_button(int pad_idx, int btn, int pressed) {
    if (pad_idx < 0 || pad_idx >= DW8_INPUT_MAX_PADS) return;
    if (btn < 0 || btn >= 32) return;
    uint8_t nv = pressed ? 0x80u : 0x00u;
    pthread_mutex_lock(&g_inj_lock);
    dw8_inj_pad_t *p = &g_inj_pads[pad_idx];
    p->connected = 1;
    p->ever      = 1;
    int changed = (p->buttons[btn] != nv);
    p->buttons[btn] = nv;
    if (changed) {
        edge_fifo_push(&g_pad_fifo[pad_idx], 0x30u + (uint32_t)btn, (uint32_t)nv, edge_now_ms());
    }
    uint32_t inj_xbtns = (pad_idx == 0) ? di_btns_to_xbtns(p->buttons, p->pov) : 0u;
    int16_t inj_lx = p->axes[0], inj_ly = p->axes[1], inj_rx = p->axes[2], inj_ry = p->axes[3];
    int16_t inj_lt = p->axes[4], inj_rt = p->axes[5];
    uint32_t inj_pov = p->pov;
    pthread_mutex_unlock(&g_inj_lock);
    if (pad_idx == 0) {
        notify_bug_bundle_pad0(inj_xbtns, inj_lx, inj_ly, inj_rx, inj_ry, inj_lt, inj_rt, inj_pov);
    }
}

void dw8_input_inject_pad_axis(int pad_idx, int axis, float value) {
    if (pad_idx < 0 || pad_idx >= DW8_INPUT_MAX_PADS) return;
    if (axis < 0 || axis >= 6) return;
    int16_t iv;
    if (axis >= 4) {
        if (value < 0.0f) value = 0.0f;
        if (value > 1.0f) value = 1.0f;
        long r = llround((double)value * 32767.0);
        if (r < 0L) r = 0L;
        if (r > 32767L) r = 32767L;
        iv = (int16_t)r;
    } else {
        if (value < -1.0f) value = -1.0f;
        if (value >  1.0f) value =  1.0f;
        long r = llround((double)value * 32767.0);
        if (r < -32767L) r = -32767L;
        if (r >  32767L) r =  32767L;
        iv = (int16_t)r;
    }
    pthread_mutex_lock(&g_inj_lock);
    dw8_inj_pad_t *p = &g_inj_pads[pad_idx];
    p->connected         = 1;
    p->ever              = 1;
    p->axes[axis]        = iv;
    p->axis_active[axis] = 1u;
    pthread_mutex_unlock(&g_inj_lock);
}

void dw8_input_inject_pad_pov(int pad_idx, int pov_deg_x100) {
    if (pad_idx < 0 || pad_idx >= DW8_INPUT_MAX_PADS) return;
    uint32_t pv = (pov_deg_x100 < 0) ? 0xFFFFFFFFu : (uint32_t)pov_deg_x100;
    pthread_mutex_lock(&g_inj_lock);
    dw8_inj_pad_t *p = &g_inj_pads[pad_idx];
    p->connected = 1;
    p->ever      = 1;
    int changed = (p->pov != pv);
    p->pov        = pv;
    p->pov_active = (pv != 0xFFFFFFFFu) ? 1u : 0u;
    if (changed) {
        edge_fifo_push(&g_pad_fifo[pad_idx], 0x20u, pv, edge_now_ms());
    }
    pthread_mutex_unlock(&g_inj_lock);
}

void dw8_input_set_pad_connected(int pad_idx, int connected) {
    if (pad_idx < 0 || pad_idx >= DW8_INPUT_MAX_PADS) return;
    uint32_t ts = edge_now_ms();
    pthread_mutex_lock(&g_inj_lock);
    dw8_inj_pad_t *p = &g_inj_pads[pad_idx];
    int c = connected ? 1 : 0;
    if (c && !p->connected && pad_idx > 0) {
        p->ever = 1;
    }
    p->connected = c;
    if (!c) {
        for (uint32_t b = 0u; b < 32u; ++b) {
            if (p->buttons[b]) {
                edge_fifo_push(&g_pad_fifo[pad_idx], 0x30u + b, 0x00u, ts);
            }
        }
        if (p->pov != 0xFFFFFFFFu) {
            edge_fifo_push(&g_pad_fifo[pad_idx], 0x20u, 0xFFFFFFFFu, ts);
        }
        memset(p->buttons, 0, sizeof(p->buttons));
        memset(p->axes, 0, sizeof(p->axes));
        memset(p->axis_active, 0, sizeof(p->axis_active));
        p->pov = 0xFFFFFFFFu;
        p->pov_active = 0u;
        p->trig_btn[0] = 0u;
        p->trig_btn[1] = 0u;
        g_trig_last[pad_idx].prev_lt = 0;
        g_trig_last[pad_idx].prev_rt = 0;
        g_trig_last[pad_idx].last_side = -1;
    }
    pthread_mutex_unlock(&g_inj_lock);
}

void dw8_input_set_rumble_callback(dw8_rumble_cb_t cb) {
    pthread_mutex_lock(&g_inj_lock);
    g_rumble_cb = cb;
    pthread_mutex_unlock(&g_inj_lock);
}

void dw8_input_set_rumble_ex_callback(dw8_rumble_ex_cb_t cb) {
    pthread_mutex_lock(&g_inj_lock);
    g_rumble_ex_cb = cb;
    pthread_mutex_unlock(&g_inj_lock);
}

void dw8_input_inject_button(int btn_idx, int down) {
    dw8_input_inject_pad_button(0, btn_idx, down);
}

void dw8_input_inject_axis(int axis_idx, int16_t value) {
    if (axis_idx < 0 || axis_idx >= 6) return;
    pthread_mutex_lock(&g_inj_lock);
    dw8_inj_pad_t *p = &g_inj_pads[0];
    p->connected               = 1;
    p->ever                    = 1;
    p->axes[axis_idx]          = value;
    p->axis_active[axis_idx]   = 1u;
    pthread_mutex_unlock(&g_inj_lock);
}

void dw8_input_inject_pov(uint32_t pov_hundredths_deg) {
    dw8_input_inject_pad_pov(0, (pov_hundredths_deg == 0xFFFFFFFFu) ? -1 : (int)pov_hundredths_deg);
}

void dw8_input_clear_injected(void) {
    uint32_t ts = edge_now_ms();
    pthread_mutex_lock(&g_inj_lock);
    for (uint32_t k = 1u; k < 256u; ++k) {
        if (g_inj_keys[k]) {
            edge_fifo_push(&g_kb_fifo, k, 0x00u, ts);
        }
    }
    memset(g_inj_keys, 0, sizeof(g_inj_keys));
    for (int pi = 0; pi < DW8_INPUT_MAX_PADS; ++pi) {
        dw8_inj_pad_t *p = &g_inj_pads[pi];
        for (uint32_t b = 0u; b < 32u; ++b) {
            if (p->buttons[b]) {
                edge_fifo_push(&g_pad_fifo[pi], 0x30u + b, 0x00u, ts);
            }
        }
        if (p->pov != 0xFFFFFFFFu) {
            edge_fifo_push(&g_pad_fifo[pi], 0x20u, 0xFFFFFFFFu, ts);
        }
        memset(p->buttons, 0, sizeof(p->buttons));
        memset(p->axes, 0, sizeof(p->axes));
        memset(p->axis_active, 0, sizeof(p->axis_active));
        p->pov = 0xFFFFFFFFu;
        p->pov_active = 0u;
        p->trig_btn[0] = 0u;
        p->trig_btn[1] = 0u;
        g_trig_last[pi].prev_lt = 0;
        g_trig_last[pi].prev_rt = 0;
        g_trig_last[pi].last_side = -1;
    }
    for (uint32_t b = 0u; b < 32u; ++b) {
        if (g_touch_pad.buttons[b]) {
            edge_fifo_push(&g_pad_fifo[0], 0x30u + b, 0x00u, ts);
        }
    }
    if (g_touch_pad.pov != 0xFFFFFFFFu) {
        edge_fifo_push(&g_pad_fifo[0], 0x20u, 0xFFFFFFFFu, ts);
    }
    memset(&g_touch_pad, 0, sizeof(g_touch_pad));
    g_touch_pad.pov = 0xFFFFFFFFu;
    g_touch_pad.prev_pov = 0xFFFFFFFFu;
    pthread_mutex_unlock(&g_inj_lock);
}

int dw8_input_has_injected_gamepad(void) {
    pthread_mutex_lock(&g_inj_lock);
    int used = g_touch_active ? 1 : 0;
    if (!used) {
        for (int i = 0; i < DW8_INPUT_MAX_PADS; ++i) {
            if (g_inj_pads[i].ever) {
                used = 1;
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_inj_lock);
    return used;
}

#ifdef DW8_ENABLE_SDL2

static int32_t scale_axis_to_range(int16_t raw, int32_t range_min, int32_t range_max) {
    if (range_min >= range_max) return 0;
    double mid = 0.5 * ((double)range_min + (double)range_max);
    if (raw == 0) {
        return (int32_t)llround(mid);
    }
    double val;
    if (raw < 0) {
        val = mid + ((double)raw / 32768.0) * (mid - (double)range_min);
    } else {
        val = mid + ((double)raw / 32767.0) * ((double)range_max - mid);
    }
    int32_t out = (int32_t)llround(val);
    if (out < range_min) out = range_min;
    if (out > range_max) out = range_max;
    return out;
}

static void wr_i32_le(uint8_t *base, size_t off, int32_t v) {
    memcpy(base + off, &v, sizeof(v));
}

static void wr_u32_le(uint8_t *base, size_t off, uint32_t v) {
    memcpy(base + off, &v, sizeof(v));
}

static void pack_di_joystate(const int32_t axis_min[6], const int32_t axis_max[6],
                             int16_t lx, int16_t ly, int16_t lz,
                             int16_t rx, int16_t ry, int16_t rz,
                             uint32_t pov, const uint8_t btns[32],
                             uint8_t *dst, uint32_t cb_data) {
    static const int32_t kDefaultMin[6] = {-255, -255, -255, -255, -255, -255};
    static const int32_t kDefaultMax[6] = { 255,  255,  255,  255,  255,  255};
    const int32_t *amin = axis_min ? axis_min : kDefaultMin;
    const int32_t *amax = axis_max ? axis_max : kDefaultMax;

    /* DIJOYSTATE (80 bytes) & DIJOYSTATE2 (272 bytes) share the exact same first 80 bytes */
    if (cb_data >= 24u) {
        wr_i32_le(dst,  0u, scale_axis_to_range(lx, amin[0], amax[0])); /* lX  */
        wr_i32_le(dst,  4u, scale_axis_to_range(ly, amin[1], amax[1])); /* lY  */
        wr_i32_le(dst,  8u, scale_axis_to_range(lz, amin[2], amax[2])); /* lZ  */
        wr_i32_le(dst, 12u, scale_axis_to_range(rx, amin[3], amax[3])); /* lRx */
        wr_i32_le(dst, 16u, scale_axis_to_range(ry, amin[4], amax[4])); /* lRy */
        wr_i32_le(dst, 20u, scale_axis_to_range(rz, amin[5], amax[5])); /* lRz */
    }
    if (cb_data >= 32u) {
        int32_t center = scale_axis_to_range(0, amin[0], amax[0]);
        wr_i32_le(dst, 24u, center); /* rglSlider[0] */
        wr_i32_le(dst, 28u, center); /* rglSlider[1] */
    }
    if (cb_data >= 48u) {
        wr_u32_le(dst, 32u, pov);         /* rgdwPOV[0] */
        wr_u32_le(dst, 36u, 0xFFFFFFFFu); /* rgdwPOV[1] */
        wr_u32_le(dst, 40u, 0xFFFFFFFFu); /* rgdwPOV[2] */
        wr_u32_le(dst, 44u, 0xFFFFFFFFu); /* rgdwPOV[3] */
    }
    if (cb_data > 48u) {
        uint32_t max_btns = cb_data - 48u;
        if (max_btns > 32u) max_btns = 32u;
        memcpy(dst + 48u, btns, max_btns);
    }
}

/* Scaled radial deadzone (0.08..0.98) + circular-to-square mapping so 45-deg
 * Hall-effect diagonal tilt hits 100% run speed in DW8 without axis clamping drift. */
static void scale_stick_radial_square(int16_t raw_x, int16_t raw_y, int16_t *out_x, int16_t *out_y) {
    double nx = (raw_x < 0) ? ((double)raw_x / 32768.0) : ((double)raw_x / 32767.0);
    double ny = (raw_y < 0) ? ((double)raw_y / 32768.0) : ((double)raw_y / 32767.0);
    double r = hypot(nx, ny);
    const double dz_in  = 0.08;
    const double dz_out = 0.98;
    if (r <= dz_in) {
        *out_x = 0;
        *out_y = 0;
        return;
    }
    double r_scaled = (r - dz_in) / (dz_out - dz_in);
    if (r_scaled > 1.0) r_scaled = 1.0;

    double ux = nx / r;
    double uy = ny / r;
    double max_c = fmax(fabs(ux), fabs(uy));
    double scale = (max_c > 1e-6) ? (r_scaled / max_c) : 0.0;
    double sx = ux * scale;
    double sy = uy * scale;
    if (sx < -1.0) sx = -1.0;
    if (sx >  1.0) sx =  1.0;
    if (sy < -1.0) sy = -1.0;
    if (sy >  1.0) sy =  1.0;

    long ix = llround(sx * 32767.0);
    long iy = llround(sy * 32767.0);
    if (ix < -32768L) ix = -32768L;
    if (ix >  32767L) ix =  32767L;
    if (iy < -32768L) iy = -32768L;
    if (iy >  32767L) iy =  32767L;
    *out_x = (int16_t)ix;
    *out_y = (int16_t)iy;
}

static uint8_t g_trig_hyst[DW8_INPUT_MAX_PADS][2];

static void finalize_and_pack_pad(int pad_idx, const int32_t axis_min[6], const int32_t axis_max[6],
                                  int16_t lx, int16_t ly, int16_t rx, int16_t ry,
                                  int16_t lt, int16_t rt, uint32_t pov, uint8_t btns[32],
                                  int ls_pre_shaped, int rs_pre_shaped,
                                  uint8_t *dst, uint32_t cb_data) {
    int16_t lx_s = 0, ly_s = 0, rx_s = 0, ry_s = 0;
    int single_dz = dw8_input_touch_single_deadzone_enabled();
    if (ls_pre_shaped && single_dz) {
        lx_s = lx;
        ly_s = ly;
    } else {
        scale_stick_radial_square(lx, ly, &lx_s, &ly_s);
    }
    if (rs_pre_shaped && single_dz) {
        rx_s = rx;
        ry_s = ry;
    } else {
        scale_stick_radial_square(rx, ry, &rx_s, &ry_s);
    }

    /* Independent Schmitt-trigger hysteresis for L2 (btns[10]) and R2 (btns[11]):
     * pressing both L2 and R2 simultaneously never cancels digital L2/R2 state. */
    if (pad_idx >= 0 && pad_idx < DW8_INPUT_MAX_PADS) {
        if (!g_trig_hyst[pad_idx][0] && lt > 9830) g_trig_hyst[pad_idx][0] = 1u;
        else if (g_trig_hyst[pad_idx][0] && lt < 6553) g_trig_hyst[pad_idx][0] = 0u;
        if (g_trig_hyst[pad_idx][0]) btns[10] = 0x80u;

        if (!g_trig_hyst[pad_idx][1] && rt > 9830) g_trig_hyst[pad_idx][1] = 1u;
        else if (g_trig_hyst[pad_idx][1] && rt < 6553) g_trig_hyst[pad_idx][1] = 0u;
        if (g_trig_hyst[pad_idx][1]) btns[11] = 0x80u;
    } else {
        if (lt > 9830) btns[10] = 0x80u;
        if (rt > 9830) btns[11] = 0x80u;
    }

    int32_t trig_z = dw8_input_compute_trig_z(pad_idx, lt, rt, dw8_input_get_trigger_mode());

    if (pad_idx == 0) {
        notify_bug_bundle_pad0(di_btns_to_xbtns(btns, pov), lx_s, ly_s, rx_s, ry_s, lt, rt, pov);
    }

    /* Launch.exe Profile 10 maps Move=(lX,lY), L2/R2=(lZ+,lZ-), Cam U/D=lRy, Cam L/R=lRz */
    pack_di_joystate(axis_min, axis_max, lx_s, ly_s, (int16_t)trig_z, rx_s, ry_s, rx_s, pov, btns, dst, cb_data);
}

static uint32_t edge_fifo_pop(dw8_edge_fifo_t *f, dw8_input_edge_ev_t *out, uint32_t max_out, int peek) {
    pthread_mutex_lock(&g_edge_lock);
    if (!out && !peek && max_out == 0xFFFFFFFFu) {
        f->head = f->tail = f->count = 0u;
        pthread_mutex_unlock(&g_edge_lock);
        return 0u;
    }
    uint32_t n = (f->count < max_out) ? f->count : max_out;
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t pos = (f->head + i) % DW8_EDGE_FIFO_CAP;
        if (out) out[i] = f->buf[pos];
    }
    if (!peek && n > 0u) {
        f->head = (f->head + n) % DW8_EDGE_FIFO_CAP;
        f->count -= n;
    }
    pthread_mutex_unlock(&g_edge_lock);
    return n;
}

uint32_t dw8_sdl_pop_key_events(dw8_input_edge_ev_t *out, uint32_t max_out, int peek) {
    return edge_fifo_pop(&g_kb_fifo, out, max_out, peek);
}

uint32_t dw8_sdl_pop_pad_events(int pad_idx, dw8_input_edge_ev_t *out, uint32_t max_out, int peek) {
    if (pad_idx < 0 || pad_idx >= DW8_INPUT_MAX_PADS) return 0u;
    return edge_fifo_pop(&g_pad_fifo[pad_idx], out, max_out, peek);
}

void dw8_sdl_clear_edge_events(void) {
    pthread_mutex_lock(&g_edge_lock);
    g_kb_fifo.head = g_kb_fifo.tail = g_kb_fifo.count = 0u;
    for (int i = 0; i < DW8_INPUT_MAX_PADS; ++i) {
        g_pad_fifo[i].head = g_pad_fifo[i].tail = g_pad_fifo[i].count = 0u;
    }
    pthread_mutex_unlock(&g_edge_lock);
    pthread_mutex_lock(&g_inj_lock);
    for (int i = 0; i < DW8_INPUT_MAX_PADS; ++i) {
        g_inj_pads[i].ever = 0;
        g_trig_hyst[i][0]  = 0u;
        g_trig_hyst[i][1]  = 0u;
        g_trig_last[i].prev_lt = 0;
        g_trig_last[i].prev_rt = 0;
        g_trig_last[i].last_side = -1;
    }
    pthread_mutex_unlock(&g_inj_lock);
}

#if !defined(__ANDROID__)

#include <SDL.h>

#define DW8_MAX_SDL_WINDOWS 16
#define DW8_MAX_SDL_PADS    4

typedef struct {
    int         used;
    uint32_t    guest_hwnd;
    SDL_Window *win;
} sdl_win_slot_t;

typedef struct {
    int                 used;
    SDL_JoystickID      instance_id;
    SDL_GameController *ctrl;
    char                name[128];
} sdl_pad_slot_t;

static pthread_mutex_t g_sdl_lock = PTHREAD_MUTEX_INITIALIZER;
static int             g_sdl_video_inited = 0;
static int             g_sdl_pad_inited   = 0;
static int             g_quit_requested   = 0;
static int             g_sdl_focus_lost   = 0;
static sdl_win_slot_t  g_windows[DW8_MAX_SDL_WINDOWS];
static sdl_pad_slot_t  g_pads[DW8_MAX_SDL_PADS];
static uint8_t         g_sdl_dik_state[256];

/* Map SDL_Scancode -> Windows DirectInput DIK_* scancode */
static uint8_t sdl_scancode_to_dik(SDL_Scancode sc) {
    switch (sc) {
        case SDL_SCANCODE_ESCAPE:       return 0x01u;
        case SDL_SCANCODE_1:            return 0x02u;
        case SDL_SCANCODE_2:            return 0x03u;
        case SDL_SCANCODE_3:            return 0x04u;
        case SDL_SCANCODE_4:            return 0x05u;
        case SDL_SCANCODE_5:            return 0x06u;
        case SDL_SCANCODE_6:            return 0x07u;
        case SDL_SCANCODE_7:            return 0x08u;
        case SDL_SCANCODE_8:            return 0x09u;
        case SDL_SCANCODE_9:            return 0x0Au;
        case SDL_SCANCODE_0:            return 0x0Bu;
        case SDL_SCANCODE_MINUS:        return 0x0Cu;
        case SDL_SCANCODE_EQUALS:       return 0x0Du;
        case SDL_SCANCODE_BACKSPACE:    return 0x0Eu;
        case SDL_SCANCODE_TAB:          return 0x0Fu;

        case SDL_SCANCODE_Q:            return 0x10u;
        case SDL_SCANCODE_W:            return 0x11u;
        case SDL_SCANCODE_E:            return 0x12u;
        case SDL_SCANCODE_R:            return 0x13u;
        case SDL_SCANCODE_T:            return 0x14u;
        case SDL_SCANCODE_Y:            return 0x15u;
        case SDL_SCANCODE_U:            return 0x16u;
        case SDL_SCANCODE_I:            return 0x17u;
        case SDL_SCANCODE_O:            return 0x18u;
        case SDL_SCANCODE_P:            return 0x19u;
        case SDL_SCANCODE_LEFTBRACKET:  return 0x1Au;
        case SDL_SCANCODE_RIGHTBRACKET: return 0x1Bu;
        case SDL_SCANCODE_RETURN:       return 0x1Cu;
        case SDL_SCANCODE_LCTRL:        return 0x1Du;

        case SDL_SCANCODE_A:            return 0x1Eu;
        case SDL_SCANCODE_S:            return 0x1Fu;
        case SDL_SCANCODE_D:            return 0x20u;
        case SDL_SCANCODE_F:            return 0x21u;
        case SDL_SCANCODE_G:            return 0x22u;
        case SDL_SCANCODE_H:            return 0x23u;
        case SDL_SCANCODE_J:            return 0x24u;
        case SDL_SCANCODE_K:            return 0x25u;
        case SDL_SCANCODE_L:            return 0x26u;
        case SDL_SCANCODE_SEMICOLON:    return 0x27u;
        case SDL_SCANCODE_APOSTROPHE:   return 0x28u;
        case SDL_SCANCODE_GRAVE:        return 0x29u;
        case SDL_SCANCODE_LSHIFT:       return 0x2Au;
        case SDL_SCANCODE_BACKSLASH:    return 0x2Bu;

        case SDL_SCANCODE_Z:            return 0x2Cu;
        case SDL_SCANCODE_X:            return 0x2Du;
        case SDL_SCANCODE_C:            return 0x2Eu;
        case SDL_SCANCODE_V:            return 0x2Fu;
        case SDL_SCANCODE_B:            return 0x30u;
        case SDL_SCANCODE_N:            return 0x31u;
        case SDL_SCANCODE_M:            return 0x32u;
        case SDL_SCANCODE_COMMA:        return 0x33u;
        case SDL_SCANCODE_PERIOD:       return 0x34u;
        case SDL_SCANCODE_SLASH:        return 0x35u;
        case SDL_SCANCODE_RSHIFT:       return 0x36u;
        case SDL_SCANCODE_KP_MULTIPLY:  return 0x37u;
        case SDL_SCANCODE_LALT:         return 0x38u;
        case SDL_SCANCODE_SPACE:        return 0x39u;
        case SDL_SCANCODE_CAPSLOCK:     return 0x3Au;

        case SDL_SCANCODE_F1:           return 0x3Bu;
        case SDL_SCANCODE_F2:           return 0x3Cu;
        case SDL_SCANCODE_F3:           return 0x3Du;
        case SDL_SCANCODE_F4:           return 0x3Eu;
        case SDL_SCANCODE_F5:           return 0x3Fu;
        case SDL_SCANCODE_F6:           return 0x40u;
        case SDL_SCANCODE_F7:           return 0x41u;
        case SDL_SCANCODE_F8:           return 0x42u;
        case SDL_SCANCODE_F9:           return 0x43u;
        case SDL_SCANCODE_F10:          return 0x44u;
        case SDL_SCANCODE_F11:          return 0x57u;
        case SDL_SCANCODE_F12:          return 0x58u;

        case SDL_SCANCODE_KP_7:         return 0x47u;
        case SDL_SCANCODE_KP_8:         return 0x48u;
        case SDL_SCANCODE_KP_9:         return 0x49u;
        case SDL_SCANCODE_KP_MINUS:     return 0x4Au;
        case SDL_SCANCODE_KP_4:         return 0x4Bu;
        case SDL_SCANCODE_KP_5:         return 0x4Cu;
        case SDL_SCANCODE_KP_6:         return 0x4Du;
        case SDL_SCANCODE_KP_PLUS:      return 0x4Eu;
        case SDL_SCANCODE_KP_1:         return 0x4Fu;
        case SDL_SCANCODE_KP_2:         return 0x50u;
        case SDL_SCANCODE_KP_3:         return 0x51u;
        case SDL_SCANCODE_KP_0:         return 0x52u;
        case SDL_SCANCODE_KP_PERIOD:    return 0x53u;
        case SDL_SCANCODE_KP_ENTER:     return 0x9Cu;
        case SDL_SCANCODE_RCTRL:        return 0x9Du;
        case SDL_SCANCODE_KP_DIVIDE:    return 0xB5u;
        case SDL_SCANCODE_RALT:         return 0xB8u;

        case SDL_SCANCODE_HOME:         return 0xC7u;
        case SDL_SCANCODE_UP:           return 0xC8u;
        case SDL_SCANCODE_PAGEUP:       return 0xC9u;
        case SDL_SCANCODE_LEFT:         return 0xCBu;
        case SDL_SCANCODE_RIGHT:        return 0xCDu;
        case SDL_SCANCODE_END:          return 0xCFu;
        case SDL_SCANCODE_DOWN:         return 0xD0u;
        case SDL_SCANCODE_PAGEDOWN:     return 0xD1u;
        case SDL_SCANCODE_INSERT:       return 0xD2u;
        case SDL_SCANCODE_DELETE:       return 0xD3u;
        default:                        return 0x00u;
    }
}

static void open_controller_index_locked(int joy_index) {
    if (!SDL_IsGameController(joy_index)) return;
    SDL_GameController *ctrl = SDL_GameControllerOpen(joy_index);
    if (!ctrl) return;
    SDL_Joystick *joy = SDL_GameControllerGetJoystick(ctrl);
    SDL_JoystickID id = joy ? SDL_JoystickInstanceID(joy) : -1;

    /* Avoid duplicate open */
    for (int i = 0; i < DW8_MAX_SDL_PADS; ++i) {
        if (g_pads[i].used && g_pads[i].instance_id == id) {
            SDL_GameControllerClose(ctrl);
            return;
        }
    }
    for (int i = 0; i < DW8_MAX_SDL_PADS; ++i) {
        if (!g_pads[i].used) {
            g_pads[i].used        = 1;
            g_pads[i].instance_id = id;
            g_pads[i].ctrl        = ctrl;
            const char *nm = SDL_GameControllerName(ctrl);
            snprintf(g_pads[i].name, sizeof(g_pads[i].name), "%s",
                     nm ? nm : "SDL2 GameController");
            fprintf(stderr, "[sdl2] Connected gamepad slot %d: \"%s\" (id=%d)\n",
                    i, g_pads[i].name, (int)id);
            return;
        }
    }
    SDL_GameControllerClose(ctrl);
}

static void close_controller_id_locked(SDL_JoystickID id) {
    for (int i = 0; i < DW8_MAX_SDL_PADS; ++i) {
        if (g_pads[i].used && g_pads[i].instance_id == id) {
            fprintf(stderr, "[sdl2] Disconnected gamepad slot %d: \"%s\" (id=%d)\n",
                    i, g_pads[i].name, (int)id);
            if (g_pads[i].ctrl) SDL_GameControllerClose(g_pads[i].ctrl);
            g_pads[i].used = 0;
            g_pads[i].ctrl = NULL;
            g_pads[i].instance_id = -1;
            if (i < DW8_INPUT_MAX_PADS) {
                g_trig_hyst[i][0] = 0u;
                g_trig_hyst[i][1] = 0u;
                uint32_t ts = edge_now_ms();
                for (uint32_t b = 0u; b < 32u; ++b) {
                    edge_fifo_push(&g_pad_fifo[i], 0x30u + b, 0x00u, ts);
                }
                edge_fifo_push(&g_pad_fifo[i], 0x20u, 0xFFFFFFFFu, ts);
            }
            return;
        }
    }
}

static int ensure_sdl_video_locked(void) {
    if (g_sdl_video_inited) return 0;
    if (SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
        fprintf(stderr, "[sdl2] SDL_InitSubSystem(VIDEO) failed: %s\n", SDL_GetError());
        return -1;
    }
    g_sdl_video_inited = 1;
    return 0;
}

static void ensure_sdl_pads_locked(void) {
    if (g_sdl_pad_inited) return;
    if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) != 0) {
        fprintf(stderr, "[sdl2] SDL_InitSubSystem(GAMECONTROLLER) failed: %s\n", SDL_GetError());
        return;
    }
    g_sdl_pad_inited = 1;
    int n = SDL_NumJoysticks();
    for (int i = 0; i < n; ++i) {
        open_controller_index_locked(i);
    }
}

void *dw8_sdl_create_window(uint32_t guest_hwnd, int width, int height, const char *title) {
    pthread_mutex_lock(&g_sdl_lock);
    if (ensure_sdl_video_locked() != 0) {
        pthread_mutex_unlock(&g_sdl_lock);
        return NULL;
    }
    ensure_sdl_pads_locked();

    if (width <= 0 || width > 4096)  width  = 1280;
    if (height <= 0 || height > 2160) height = 720;
    const char *win_title = (title && title[0]) ? title : "Dynasty Warriors 8 (dw8-recomp)";

    SDL_Window *win = SDL_CreateWindow(
        win_title,
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        width, height,
        SDL_WINDOW_VULKAN | SDL_WINDOW_SHOWN
    );
    if (!win) {
        fprintf(stderr, "[sdl2] SDL_CreateWindow(VULKAN) failed (%s); retrying without SDL_WINDOW_VULKAN\n",
                SDL_GetError());
        win = SDL_CreateWindow(
            win_title,
            SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
            width, height,
            SDL_WINDOW_SHOWN
        );
    }
    if (!win) {
        fprintf(stderr, "[sdl2] SDL_CreateWindow failed: %s\n", SDL_GetError());
        pthread_mutex_unlock(&g_sdl_lock);
        return NULL;
    }

    for (int i = 0; i < DW8_MAX_SDL_WINDOWS; ++i) {
        if (!g_windows[i].used) {
            g_windows[i].used       = 1;
            g_windows[i].guest_hwnd = guest_hwnd;
            g_windows[i].win        = win;
            break;
        }
    }
    fprintf(stderr, "[sdl2] Created SDL_Window %p (%dx%d, title=\"%s\") for HWND 0x%08X\n",
            (void *)win, width, height, win_title, guest_hwnd);
    pthread_mutex_unlock(&g_sdl_lock);
    return (void *)win;
}

void dw8_sdl_resize_window(uint32_t guest_hwnd, int width, int height) {
    if (width <= 0 || height <= 0 || width > 4096 || height > 2160) return;
    pthread_mutex_lock(&g_sdl_lock);
    for (int i = 0; i < DW8_MAX_SDL_WINDOWS; ++i) {
        if (g_windows[i].used && g_windows[i].guest_hwnd == guest_hwnd && g_windows[i].win) {
            SDL_SetWindowSize(g_windows[i].win, width, height);
            fprintf(stderr, "[sdl2] Resized SDL_Window %p to %dx%d for HWND 0x%08X\n",
                    (void *)g_windows[i].win, width, height, guest_hwnd);
            break;
        }
    }
    pthread_mutex_unlock(&g_sdl_lock);
}

void dw8_sdl_destroy_window(uint32_t guest_hwnd) {
    pthread_mutex_lock(&g_sdl_lock);
    for (int i = 0; i < DW8_MAX_SDL_WINDOWS; ++i) {
        if (g_windows[i].used && g_windows[i].guest_hwnd == guest_hwnd) {
            if (g_windows[i].win) SDL_DestroyWindow(g_windows[i].win);
            g_windows[i].used = 0;
            g_windows[i].win  = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&g_sdl_lock);
}

void *dw8_sdl_get_window(uint32_t guest_hwnd) {
    SDL_Window *res = NULL;
    pthread_mutex_lock(&g_sdl_lock);
    for (int i = 0; i < DW8_MAX_SDL_WINDOWS; ++i) {
        if (g_windows[i].used && g_windows[i].guest_hwnd == guest_hwnd) {
            res = g_windows[i].win;
            break;
        }
    }
    /* Fallback to primary active window if caller passed 0 or unmapped child HWND */
    if (!res) {
        for (int i = 0; i < DW8_MAX_SDL_WINDOWS; ++i) {
            if (g_windows[i].used && g_windows[i].win) {
                res = g_windows[i].win;
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_sdl_lock);
    return (void *)res;
}

void dw8_sdl_pump_events(void) {
    pthread_mutex_lock(&g_sdl_lock);
    if (!g_sdl_video_inited && !g_sdl_pad_inited) {
        pthread_mutex_unlock(&g_sdl_lock);
        return;
    }

    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        switch (ev.type) {
            case SDL_QUIT:
                g_quit_requested = 1;
                break;
            case SDL_WINDOWEVENT:
                if (ev.window.event == SDL_WINDOWEVENT_CLOSE) {
                    g_quit_requested = 1;
                } else if (ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST ||
                           ev.window.event == SDL_WINDOWEVENT_MINIMIZED ||
                           ev.window.event == SDL_WINDOWEVENT_HIDDEN) {
                    uint32_t ts = edge_now_ms();
                    for (uint32_t k = 1u; k < 256u; ++k) {
                        if (g_sdl_dik_state[k]) {
                            edge_fifo_push(&g_kb_fifo, k, 0x00u, ts);
                        }
                    }
                    memset(g_sdl_dik_state, 0, sizeof(g_sdl_dik_state));
                    g_sdl_focus_lost = 1;
                } else if (ev.window.event == SDL_WINDOWEVENT_FOCUS_GAINED ||
                           ev.window.event == SDL_WINDOWEVENT_RESTORED ||
                           ev.window.event == SDL_WINDOWEVENT_SHOWN) {
                    g_sdl_focus_lost = 0;
                }
                break;
            case SDL_KEYDOWN: {
                g_sdl_focus_lost = 0;
                uint8_t dik = sdl_scancode_to_dik(ev.key.keysym.scancode);
                if (dik && g_sdl_dik_state[dik] != 0x80u) {
                    g_sdl_dik_state[dik] = 0x80u;
                    edge_fifo_push(&g_kb_fifo, (uint32_t)dik, 0x80u, edge_now_ms());
                }
                break;
            }
            case SDL_KEYUP: {
                uint8_t dik = sdl_scancode_to_dik(ev.key.keysym.scancode);
                if (dik && g_sdl_dik_state[dik] != 0x00u) {
                    g_sdl_dik_state[dik] = 0x00u;
                    edge_fifo_push(&g_kb_fifo, (uint32_t)dik, 0x00u, edge_now_ms());
                }
                break;
            }
            case SDL_CONTROLLERDEVICEADDED:
                open_controller_index_locked(ev.cdevice.which);
                break;
            case SDL_CONTROLLERDEVICEREMOVED:
                close_controller_id_locked(ev.cdevice.which);
                break;
            default:
                break;
        }
    }
    pthread_mutex_unlock(&g_sdl_lock);
}

int dw8_sdl_consume_quit(int remove_flag) {
    pthread_mutex_lock(&g_sdl_lock);
    int q = g_quit_requested;
    if (q && remove_flag) g_quit_requested = 0;
    pthread_mutex_unlock(&g_sdl_lock);
    return q;
}

void dw8_sdl_get_keyboard_state(uint8_t out_dik[256]) {
    memset(out_dik, 0, 256);

    pthread_mutex_lock(&g_sdl_lock);
    if (g_sdl_video_inited) {
        /* Merge event-tracked state + live SDL_GetKeyboardState snapshot (unless focus lost) */
        for (int i = 0; i < 256; ++i) {
            out_dik[i] = g_sdl_dik_state[i];
        }
        if (!g_sdl_focus_lost) {
            int num_keys = 0;
            const Uint8 *ks = SDL_GetKeyboardState(&num_keys);
            if (ks && num_keys > 0) {
                for (int sc = 0; sc < num_keys; ++sc) {
                    if (ks[sc]) {
                        uint8_t dik = sdl_scancode_to_dik((SDL_Scancode)sc);
                        if (dik) out_dik[dik] = 0x80u;
                    }
                }
            }
        }
    }
    pthread_mutex_unlock(&g_sdl_lock);

    /* Merge automated-test injected keys */
    pthread_mutex_lock(&g_inj_lock);
    for (int i = 0; i < 256; ++i) {
        if (g_inj_keys[i]) out_dik[i] = 0x80u;
    }
    pthread_mutex_unlock(&g_inj_lock);
}

void dw8_sdl_get_gamepad_state(int pad_idx, const int32_t axis_min[6], const int32_t axis_max[6],
                               uint8_t *dst, uint32_t cb_data) {
    if (!dst || cb_data == 0) return;
    memset(dst, 0, cb_data);

    int16_t lx = 0, ly = 0, rx = 0, ry = 0, lt = 0, rt = 0;
    uint8_t btns[32];
    memset(btns, 0, sizeof(btns));
    uint32_t pov = 0xFFFFFFFFu;

    pthread_mutex_lock(&g_sdl_lock);
    ensure_sdl_pads_locked();
    if (pad_idx >= 0 && pad_idx < DW8_MAX_SDL_PADS && g_pads[pad_idx].used && g_pads[pad_idx].ctrl) {
        SDL_GameController *c = g_pads[pad_idx].ctrl;
        lx = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTX);
        ly = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTY);
        rx = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_RIGHTX);
        ry = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_RIGHTY);
        lt = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERLEFT);
        rt = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERRIGHT);

        /* Standard Xbox / Y700 DirectInput button layout */
        if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_A))             btns[0]  = 0x80u;
        if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_B))             btns[1]  = 0x80u;
        if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_X))             btns[2]  = 0x80u;
        if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_Y))             btns[3]  = 0x80u;
        if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_LEFTSHOULDER))  btns[4]  = 0x80u;
        if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) btns[5]  = 0x80u;
        if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_BACK))          btns[6]  = 0x80u;
        if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_START))         btns[7]  = 0x80u;
        if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_LEFTSTICK))     btns[8]  = 0x80u;
        if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_RIGHTSTICK))    btns[9]  = 0x80u;
        if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_GUIDE))         btns[12] = 0x80u;

        int up    = SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_UP);
        int down  = SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_DOWN);
        int left  = SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_LEFT);
        int right = SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_RIGHT);

        if      (up && right)   pov = 4500u;
        else if (down && right) pov = 13500u;
        else if (down && left)  pov = 22500u;
        else if (up && left)    pov = 31500u;
        else if (up)            pov = 0u;
        else if (right)         pov = 9000u;
        else if (down)          pov = 18000u;
        else if (left)          pov = 27000u;
    }
    pthread_mutex_unlock(&g_sdl_lock);

    /* Merge automated-test injected gamepad & Y700 Touch Overlay inputs per slot (0..1) */
    int ls_pre_shaped = 0;
    int rs_pre_shaped = 0;
    if (pad_idx >= 0 && pad_idx < DW8_INPUT_MAX_PADS) {
        pthread_mutex_lock(&g_inj_lock);
        const dw8_inj_pad_t *ip = &g_inj_pads[pad_idx];
        for (int i = 0; i < 32; ++i) {
            if (ip->buttons[i]) btns[i] = 0x80u;
        }
        if (ip->axis_active[0]) lx = ip->axes[0];
        if (ip->axis_active[1]) ly = ip->axes[1];
        if (ip->axis_active[2]) rx = ip->axes[2];
        if (ip->axis_active[3]) ry = ip->axes[3];
        if (ip->axis_active[4]) lt = ip->axes[4];
        if (ip->axis_active[5]) rt = ip->axes[5];
        if (ip->pov_active)     pov = ip->pov;
        if (pad_idx == 0 && g_touch_active) {
            for (int i = 0; i < 32; ++i) {
                if (g_touch_pad.buttons[i]) btns[i] = 0x80u;
            }
            if (abs((int)g_touch_pad.axes[0]) >= abs((int)lx) && g_touch_pad.axes[0] != 0) {
                lx = g_touch_pad.axes[0];
                ls_pre_shaped = g_touch_pad.pre_shaped;
            }
            if (abs((int)g_touch_pad.axes[1]) >= abs((int)ly) && g_touch_pad.axes[1] != 0) {
                ly = g_touch_pad.axes[1];
                ls_pre_shaped = g_touch_pad.pre_shaped;
            }
            if (abs((int)g_touch_pad.axes[2]) >= abs((int)rx) && g_touch_pad.axes[2] != 0) {
                rx = g_touch_pad.axes[2];
                rs_pre_shaped = g_touch_pad.pre_shaped;
            }
            if (abs((int)g_touch_pad.axes[3]) >= abs((int)ry) && g_touch_pad.axes[3] != 0) {
                ry = g_touch_pad.axes[3];
                rs_pre_shaped = g_touch_pad.pre_shaped;
            }
            if (g_touch_pad.axes[4] > lt) lt = g_touch_pad.axes[4];
            if (g_touch_pad.axes[5] > rt) rt = g_touch_pad.axes[5];
            if (pov == 0xFFFFFFFFu && g_touch_pad.pov != 0xFFFFFFFFu) pov = g_touch_pad.pov;
        }
        pthread_mutex_unlock(&g_inj_lock);
    }

    finalize_and_pack_pad(pad_idx, axis_min, axis_max, lx, ly, rx, ry, lt, rt, pov, btns,
                          ls_pre_shaped, rs_pre_shaped, dst, cb_data);
}

int dw8_sdl_get_gamepad_count(void) {
    int count = 0;
    pthread_mutex_lock(&g_sdl_lock);
    ensure_sdl_pads_locked();
    for (int i = 0; i < DW8_MAX_SDL_PADS; ++i) {
        if (g_pads[i].used) count++;
    }
    pthread_mutex_unlock(&g_sdl_lock);
    pthread_mutex_lock(&g_inj_lock);
    int inj_count = 0;
    for (int i = 0; i < DW8_INPUT_MAX_PADS; ++i) {
        if (g_inj_pads[i].ever || (i > 0 && g_inj_pads[i].connected)) inj_count = i + 1;
    }
    pthread_mutex_unlock(&g_inj_lock);
    if (inj_count > count) count = inj_count;
    return count;
}

int dw8_sdl_is_gamepad_connected(int pad_idx) {
    if (pad_idx < 0 || pad_idx >= DW8_MAX_SDL_PADS) return 0;
    pthread_mutex_lock(&g_sdl_lock);
    ensure_sdl_pads_locked();
    int used = (g_pads[pad_idx].used && g_pads[pad_idx].ctrl) ? 1 : 0;
    pthread_mutex_unlock(&g_sdl_lock);
    if (used) return 1;
    if (pad_idx < DW8_INPUT_MAX_PADS) {
        pthread_mutex_lock(&g_inj_lock);
        int inj = (g_inj_pads[pad_idx].ever || (pad_idx > 0 && g_inj_pads[pad_idx].connected)) ? 1 : 0;
        pthread_mutex_unlock(&g_inj_lock);
        return inj;
    }
    return 0;
}

const char *dw8_sdl_get_gamepad_name(int pad_idx) {
    if (pad_idx >= 0 && pad_idx < DW8_INPUT_MAX_PADS) {
        /* Exact match for Launch.exe built-in Xbox 360 DirectInput profile (0x00A02CF4 -> Profile 10) for 1P & 2P */
        return "Controller (XBOX 360 For Windows)";
    }
    return "DW8 SDL2 Gamepad";
}

void dw8_sdl_set_gamepad_rumble_ex(int pad_idx, uint32_t preset_id, uint16_t low_freq, uint16_t high_freq, uint32_t duration_ms) {
    pthread_mutex_lock(&g_inj_lock);
    dw8_rumble_ex_cb_t ex_cb = g_rumble_ex_cb;
    dw8_rumble_cb_t cb = g_rumble_cb;
    pthread_mutex_unlock(&g_inj_lock);
    if (ex_cb) {
        ex_cb(pad_idx, preset_id, low_freq, high_freq, duration_ms);
    }
    if (cb) {
        cb(pad_idx, low_freq, high_freq, duration_ms);
    }
    pthread_mutex_lock(&g_sdl_lock);
    if (g_sdl_pad_inited && pad_idx >= 0 && pad_idx < DW8_MAX_SDL_PADS &&
        g_pads[pad_idx].used && g_pads[pad_idx].ctrl) {
        SDL_GameControllerRumble(g_pads[pad_idx].ctrl, low_freq, high_freq, duration_ms);
    }
    pthread_mutex_unlock(&g_sdl_lock);
}

void dw8_sdl_set_gamepad_rumble(int pad_idx, uint16_t low_freq, uint16_t high_freq, uint32_t duration_ms) {
    dw8_sdl_set_gamepad_rumble_ex(pad_idx, 0u, low_freq, high_freq, duration_ms);
}

void dw8_sdl_shutdown(void) {
    pthread_mutex_lock(&g_sdl_lock);
    for (int i = 0; i < DW8_MAX_SDL_WINDOWS; ++i) {
        if (g_windows[i].used) {
            if (g_windows[i].win) SDL_DestroyWindow(g_windows[i].win);
            g_windows[i].used = 0;
            g_windows[i].win  = NULL;
        }
    }
    for (int i = 0; i < DW8_MAX_SDL_PADS; ++i) {
        if (g_pads[i].used) {
            if (g_pads[i].ctrl) SDL_GameControllerClose(g_pads[i].ctrl);
            g_pads[i].used = 0;
            g_pads[i].ctrl = NULL;
        }
    }
    if (g_sdl_pad_inited) {
        SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
        g_sdl_pad_inited = 0;
    }
    if (g_sdl_video_inited) {
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        g_sdl_video_inited = 0;
    }
    g_quit_requested = 0;
    g_sdl_focus_lost = 0;
    memset(g_sdl_dik_state, 0, sizeof(g_sdl_dik_state));
    pthread_mutex_unlock(&g_sdl_lock);
    dw8_input_clear_injected();
    dw8_sdl_clear_edge_events();
}

#else /* defined(__ANDROID__) */

/*
 * Android native window & input isolation (no SDLActivity):
 * - Window handle comes directly from jni_bridge.cpp's ANativeWindow accessor.
 * - Keyboard/gamepad state is fed thread-safely via MainActivity.kt JNI callbacks
 *   into g_inj_keys[], g_inj_buttons[], g_inj_axes[], and g_inj_pov.
 * - SDL2 video/events/gamecontroller subsystems are NEVER initialized on Android
 *   (SDL2 is reserved strictly for FAudio's AAudio playback backend).
 */
__attribute__((weak)) extern void *dw8_android_get_native_window(void);

static int g_android_quit_requested = 0;

void dw8_android_request_quit(void) {
    pthread_mutex_lock(&g_inj_lock);
    g_android_quit_requested = 1;
    pthread_mutex_unlock(&g_inj_lock);
}

void dw8_android_set_gamepad_connected(int connected) {
    dw8_input_set_pad_connected(0, connected);
}

void *dw8_sdl_create_window(uint32_t guest_hwnd, int width, int height, const char *title) {
    (void)guest_hwnd;
    (void)width;
    (void)height;
    (void)title;
    return dw8_android_get_native_window ? dw8_android_get_native_window() : NULL;
}

void dw8_sdl_resize_window(uint32_t guest_hwnd, int width, int height) {
    (void)guest_hwnd;
    (void)width;
    (void)height;
}

void dw8_sdl_destroy_window(uint32_t guest_hwnd) {
    (void)guest_hwnd;
}

void *dw8_sdl_get_window(uint32_t guest_hwnd) {
    (void)guest_hwnd;
    return dw8_android_get_native_window ? dw8_android_get_native_window() : NULL;
}

void dw8_sdl_pump_events(void) {
    /* Events are pushed directly from MainActivity.kt via JNI callbacks. */
}

int dw8_sdl_consume_quit(int remove_flag) {
    pthread_mutex_lock(&g_inj_lock);
    int q = g_android_quit_requested;
    if (q && remove_flag) {
        g_android_quit_requested = 0;
    }
    pthread_mutex_unlock(&g_inj_lock);
    return q;
}

void dw8_sdl_get_keyboard_state(uint8_t out_dik[256]) {
    memset(out_dik, 0, 256);
    pthread_mutex_lock(&g_inj_lock);
    for (int i = 0; i < 256; ++i) {
        if (g_inj_keys[i]) out_dik[i] = 0x80u;
    }
    pthread_mutex_unlock(&g_inj_lock);
}

void dw8_sdl_get_gamepad_state(int pad_idx, const int32_t axis_min[6], const int32_t axis_max[6],
                               uint8_t *dst, uint32_t cb_data) {
    if (!dst || cb_data == 0) return;
    memset(dst, 0, cb_data);

    int16_t lx = 0, ly = 0, rx = 0, ry = 0, lt = 0, rt = 0;
    uint8_t btns[32];
    memset(btns, 0, sizeof(btns));
    uint32_t pov = 0xFFFFFFFFu;

    int ls_pre_shaped = 0;
    int rs_pre_shaped = 0;
    if (pad_idx >= 0 && pad_idx < DW8_INPUT_MAX_PADS) {
        pthread_mutex_lock(&g_inj_lock);
        const dw8_inj_pad_t *ip = &g_inj_pads[pad_idx];
        if (ip->connected) {
            for (int i = 0; i < 32; ++i) {
                if (ip->buttons[i]) btns[i] = 0x80u;
            }
            if (ip->axis_active[0]) lx = ip->axes[0];
            if (ip->axis_active[1]) ly = ip->axes[1];
            if (ip->axis_active[2]) rx = ip->axes[2];
            if (ip->axis_active[3]) ry = ip->axes[3];
            if (ip->axis_active[4]) lt = ip->axes[4];
            if (ip->axis_active[5]) rt = ip->axes[5];
            if (ip->pov_active)     pov = ip->pov;
        }
        if (pad_idx == 0 && g_touch_active) {
            for (int i = 0; i < 32; ++i) {
                if (g_touch_pad.buttons[i]) btns[i] = 0x80u;
            }
            if (abs((int)g_touch_pad.axes[0]) >= abs((int)lx) && g_touch_pad.axes[0] != 0) {
                lx = g_touch_pad.axes[0];
                ls_pre_shaped = g_touch_pad.pre_shaped;
            }
            if (abs((int)g_touch_pad.axes[1]) >= abs((int)ly) && g_touch_pad.axes[1] != 0) {
                ly = g_touch_pad.axes[1];
                ls_pre_shaped = g_touch_pad.pre_shaped;
            }
            if (abs((int)g_touch_pad.axes[2]) >= abs((int)rx) && g_touch_pad.axes[2] != 0) {
                rx = g_touch_pad.axes[2];
                rs_pre_shaped = g_touch_pad.pre_shaped;
            }
            if (abs((int)g_touch_pad.axes[3]) >= abs((int)ry) && g_touch_pad.axes[3] != 0) {
                ry = g_touch_pad.axes[3];
                rs_pre_shaped = g_touch_pad.pre_shaped;
            }
            if (g_touch_pad.axes[4] > lt) lt = g_touch_pad.axes[4];
            if (g_touch_pad.axes[5] > rt) rt = g_touch_pad.axes[5];
            if (pov == 0xFFFFFFFFu && g_touch_pad.pov != 0xFFFFFFFFu) pov = g_touch_pad.pov;
        }
        pthread_mutex_unlock(&g_inj_lock);
    }

    finalize_and_pack_pad(pad_idx, axis_min, axis_max, lx, ly, rx, ry, lt, rt, pov, btns,
                          ls_pre_shaped, rs_pre_shaped, dst, cb_data);
}

int dw8_sdl_get_gamepad_count(void) {
    int count = 0;
    pthread_mutex_lock(&g_inj_lock);
    for (int i = 0; i < DW8_INPUT_MAX_PADS; ++i) {
        if (g_inj_pads[i].connected || (i == 0 && g_touch_active)) count = i + 1;
    }
    pthread_mutex_unlock(&g_inj_lock);
    return count;
}

int dw8_sdl_is_gamepad_connected(int pad_idx) {
    if (pad_idx < 0 || pad_idx >= DW8_INPUT_MAX_PADS) return 0;
    pthread_mutex_lock(&g_inj_lock);
    int c = g_inj_pads[pad_idx].connected || (pad_idx == 0 && g_touch_active);
    pthread_mutex_unlock(&g_inj_lock);
    return c;
}

const char *dw8_sdl_get_gamepad_name(int pad_idx) {
    if (pad_idx >= 0 && pad_idx < DW8_INPUT_MAX_PADS) {
        /* Exact match for Launch.exe built-in Xbox 360 DirectInput profile (0x00A02CF4 -> Profile 10) for 1P & 2P */
        return "Controller (XBOX 360 For Windows)";
    }
    return "DW8 Android Gamepad";
}

void dw8_sdl_set_gamepad_rumble_ex(int pad_idx, uint32_t preset_id, uint16_t low_freq, uint16_t high_freq, uint32_t duration_ms) {
    pthread_mutex_lock(&g_inj_lock);
    dw8_rumble_ex_cb_t ex_cb = g_rumble_ex_cb;
    dw8_rumble_cb_t cb = g_rumble_cb;
    pthread_mutex_unlock(&g_inj_lock);
    if (ex_cb) {
        ex_cb(pad_idx, preset_id, low_freq, high_freq, duration_ms);
    }
    if (cb) {
        cb(pad_idx, low_freq, high_freq, duration_ms);
    }
}

void dw8_sdl_set_gamepad_rumble(int pad_idx, uint16_t low_freq, uint16_t high_freq, uint32_t duration_ms) {
    dw8_sdl_set_gamepad_rumble_ex(pad_idx, 0u, low_freq, high_freq, duration_ms);
}

void dw8_sdl_shutdown(void) {
    pthread_mutex_lock(&g_inj_lock);
    g_android_quit_requested = 0;
    pthread_mutex_unlock(&g_inj_lock);
    dw8_input_clear_injected();
    dw8_sdl_clear_edge_events();
}

#endif /* !defined(__ANDROID__) */

#endif /* DW8_ENABLE_SDL2 */
