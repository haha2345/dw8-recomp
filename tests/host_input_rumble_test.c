/*
 * tests/host_input_rumble_test.c
 *
 * M2.10 (WP-B9) production unit & concurrency test suite for ASan+UBSan and TSan:
 *   1. Touch pre_shaped single-deadzone linearity (>0.04 within <= ±1%) and
 *      DW8_TOUCH_SINGLE_DEADZONE=0 legacy double-deadzone fallback.
 *   2. 5-glyph layout table {TOUCH, XBOX, DUALSENSE, GAMESIR_X5L, ORIG} +
 *      256-entry cache capacity check & pixel differentiation.
 *   3. dw8_sched lock-free MPMC rumble ring end-to-end pad_idx, preset_id,
 *      low/high dual-motor passthrough (including concurrent multi-thread stress).
 *   4. trig_z last-wins (default, preserves Profile 10 lZ+/lZ-) and cancel fallback.
 */
#define _POSIX_C_SOURCE 200809L
#include "runtime/d3d9_bridge/ui_glyphs.h"
#include "runtime/input/sdl_input_backend.h"
#include "runtime/sched/dw8_sched.h"

#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Stub for mem.h global referenced by y700_glyphs.c */
uint8_t *g_dw8_mem_base = NULL;

/* Minimal sim-kit stubs so ASan/TSan instrument 100% of linked code */
int dw8_y700_sim_is_enabled(void) { return 0; }
int dw8_y700_sim_get_topology(int *p, int *c, uint32_t *pm, uint32_t *cm, unsigned long *pf, unsigned long *cf) {
    (void)p; (void)c; (void)pm; (void)cm; (void)pf; (void)cf;
    return -1;
}
int dw8_y700_sim_read_sysfs(const char *path, char *out, size_t cap) {
    (void)path; (void)out; (void)cap;
    return -1;
}

static int32_t rd_i32_le(const uint8_t *p) {
    int32_t v = 0;
    memcpy(&v, p, sizeof(v));
    return v;
}

static void test_pre_shaped_single_deadzone(void) {
    dw8_input_clear_injected();
    dw8_input_set_auto_glyph_sync(0);
    dw8_input_set_physical_pad_active(0);
    setenv("DW8_TOUCH_SINGLE_DEADZONE", "1", 1);

    const int32_t amin[6] = {-1000, -1000, -1000, -1000, -1000, -1000};
    const int32_t amax[6] = { 1000,  1000,  1000,  1000,  1000,  1000};
    uint8_t st[80];

    /* Sweep pre_shaped magnitudes > 0.04 (including 0.05..0.95): must be linear <= ±1% */
    const float vals[] = {0.05f, 0.07f, 0.10f, 0.25f, 0.50f, 0.75f, 0.90f, 1.00f};
    for (size_t i = 0; i < sizeof(vals) / sizeof(vals[0]); ++i) {
        float v = vals[i];
        dw8_input_set_touch_state_ex(0u, v, 0.0f, 0.0f, -v, 0.0f, 0.0f, 1);
        dw8_sdl_get_gamepad_state(0, amin, amax, st, sizeof(st));
        float got_lx = (float)rd_i32_le(st + 0u) / 1000.0f;
        float got_ry = (float)rd_i32_le(st + 16u) / 1000.0f;
        assert(fabsf(got_lx - v) <= 0.01f);
        assert(fabsf(got_ry + v) <= 0.01f);
    }

    /* Diagonal check: must NOT distort magnitude via circular-to-square */
    {
        float r = 0.30f;
        float d = r * 0.70710677f;
        dw8_input_set_touch_state_ex(0u, d, d, 0.0f, 0.0f, 0.0f, 0.0f, 1);
        dw8_sdl_get_gamepad_state(0, amin, amax, st, sizeof(st));
        float gx = (float)rd_i32_le(st + 0u) / 1000.0f;
        float gy = (float)rd_i32_le(st + 4u) / 1000.0f;
        float mag = hypotf(gx, gy);
        assert(fabsf(mag - r) <= 0.01f);
    }

    /* Legacy fallback: DW8_TOUCH_SINGLE_DEADZONE=0 re-applies C-layer 0.08 deadzone */
    setenv("DW8_TOUCH_SINGLE_DEADZONE", "0", 1);
    dw8_input_set_touch_state_ex(0u, 0.06f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1);
    dw8_sdl_get_gamepad_state(0, amin, amax, st, sizeof(st));
    assert(rd_i32_le(st + 0u) == 0);

    setenv("DW8_TOUCH_SINGLE_DEADZONE", "1", 1);
    dw8_input_set_touch_active(0);
    dw8_input_clear_injected();
    printf("[input_rumble] PASS pre_shaped_single_deadzone\n");
}

static void test_five_glyph_table_and_cache_cap(void) {
    assert(DW8_UI_GLYPH_LAYOUT_COUNT == 5);
    assert(DW8_UI_GLYPH_CACHE_CAP == 256u);

    const int layouts[5] = {
        DW8_UI_GLYPH_LAYOUT_TOUCH,
        DW8_UI_GLYPH_LAYOUT_XBOX,
        DW8_UI_GLYPH_LAYOUT_DUALSENSE,
        DW8_UI_GLYPH_LAYOUT_GAMESIR_X5L,
        DW8_UI_GLYPH_LAYOUT_ORIG
    };
    const char *env_names[5] = { "touch", "xbox", "dualsense", "gamesir_x5l", "orig" };

    uint8_t px[5][32u * 32u * 4u];
    for (int i = 0; i < 5; ++i) {
        dw8_ui_set_glyph_layout(layouts[i]);
        assert(dw8_ui_get_glyph_layout() == layouts[i]);
        memset(px[i], 0, sizeof(px[i]));
        dw8_ui_render_glyph_bgra(DW8_UI_BTN_SOUTH, layouts[i], 32u, 32u, px[i]);
        (void)env_names[i];
    }

    /* ORIG must emit transparent empty buffer; all 4 custom layouts must be non-empty and distinct */
    int orig_nz = 0;
    for (size_t k = 0; k < sizeof(px[4]); ++k) {
        if (px[4][k] != 0u) orig_nz++;
    }
    assert(orig_nz == 0);

    for (int i = 0; i < 4; ++i) {
        int nz = 0;
        for (size_t k = 0; k < sizeof(px[i]); ++k) {
            if (px[i][k] != 0u) nz++;
        }
        assert(nz > 100);
        for (int j = i + 1; j < 4; ++j) {
            assert(memcmp(px[i], px[j], sizeof(px[i])) != 0);
        }
    }

    /* Verify 4 custom layouts * (DW8_UI_BTN_COUNT - 1) fits inside 256-entry cache */
    uint32_t total_combos = 4u * (uint32_t)(DW8_UI_BTN_COUNT - 1);
    assert(total_combos <= DW8_UI_GLYPH_CACHE_CAP);

    printf("[input_rumble] PASS five_glyph_table_and_cache_cap (combos=%u <= cap=%u)\n",
           total_combos, DW8_UI_GLYPH_CACHE_CAP);
}

static uint64_t g_cb_count = 0;
static int      g_cb_pad = -1;
static uint32_t g_cb_preset = 0;
static uint16_t g_cb_low = 0, g_cb_high = 0;
static uint32_t g_cb_dur = 0;

static void test_rumble_ex_cb(int pad_idx, uint32_t preset_id, uint16_t low_freq, uint16_t high_freq, uint32_t duration_ms) {
    g_cb_count++;
    g_cb_pad = pad_idx;
    g_cb_preset = preset_id;
    g_cb_low = low_freq;
    g_cb_high = high_freq;
    g_cb_dur = duration_ms;
}

typedef struct {
    int32_t pad_idx;
    uint32_t count;
} rumble_prod_arg_t;

static void *rumble_producer(void *arg) {
    const rumble_prod_arg_t *pa = (const rumble_prod_arg_t *)arg;
    for (uint32_t i = 0; i < pa->count; ++i) {
        while (dw8_rumble_push_ex(pa->pad_idx, 100u + (uint32_t)pa->pad_idx,
                                  (uint16_t)(1000u + i), (uint16_t)(2000u + i), 50u + pa->pad_idx) != 0) {
            /* spin until consumer drains ring */
            dw8_rumble_event_t tmp;
            (void)dw8_rumble_pop(&tmp);
        }
    }
    return NULL;
}

static void test_rumble_ring_and_pad_passthrough(void) {
    dw8_input_set_rumble_ex_callback(test_rumble_ex_cb);
    dw8_sdl_set_gamepad_rumble_ex(1, 42u, 33000u, 11000u, 180u);
    assert(g_cb_count == 1u && g_cb_pad == 1 && g_cb_preset == 42u);
    assert(g_cb_low == 33000u && g_cb_high == 11000u && g_cb_dur == 180u);
    dw8_input_set_rumble_ex_callback(NULL);

    assert(dw8_sched_init() == 0);
    assert(dw8_rumble_push_ex(1, 77u, 45000u, 12000u, 220u) == 0);
    dw8_rumble_event_t ev;
    memset(&ev, 0, sizeof(ev));
    assert(dw8_rumble_pop(&ev) == 1);
    assert(ev.pad_idx == 1 && ev.preset_id == 77u);
    assert(ev.left_motor == 45000u && ev.right_motor == 12000u && ev.duration_ms == 220u);

    /* Multi-producer concurrent ring stress (TSan clean) */
    rumble_prod_arg_t a0 = {0, 64u};
    rumble_prod_arg_t a1 = {1, 64u};
    pthread_t t0, t1;
    assert(pthread_create(&t0, NULL, rumble_producer, &a0) == 0);
    assert(pthread_create(&t1, NULL, rumble_producer, &a1) == 0);
    pthread_join(t0, NULL);
    pthread_join(t1, NULL);

    dw8_rumble_event_t drain;
    while (dw8_rumble_pop(&drain)) {
        assert(drain.pad_idx == 0 || drain.pad_idx == 1);
        assert(drain.preset_id == (100u + (uint32_t)drain.pad_idx));
    }
    dw8_sched_shutdown();
    printf("[input_rumble] PASS rumble_ring_and_pad_passthrough\n");
}

static void test_trig_z_last_wins_and_cancel(void) {
    dw8_input_clear_injected();
    setenv("DW8_TRIGGER_MODE", "last_wins", 1);
    assert(dw8_input_get_trigger_mode() == 0);

    /* Press LT -> +LT */
    assert(dw8_input_compute_trig_z(0, 20000, 0, 0) == 20000);
    /* While LT held, press RT -> RT wins (-RT) */
    assert(dw8_input_compute_trig_z(0, 20000, 18000, 0) == -18000);
    /* Release RT while LT still held -> falls back to +LT */
    assert(dw8_input_compute_trig_z(0, 20000, 0, 0) == 20000);
    /* Release both -> 0 */
    assert(dw8_input_compute_trig_z(0, 0, 0, 0) == 0);

    /* Full DIJOYSTATE integration check in last_wins mode */
    const int32_t amin[6] = {-255, -255, -255, -255, -255, -255};
    const int32_t amax[6] = { 255,  255,  255,  255,  255,  255};
    uint8_t st[80];
    dw8_input_inject_pad_axis(0, 4, 0.8f); /* LT */
    dw8_input_inject_pad_axis(0, 5, 0.0f); /* RT */
    dw8_sdl_get_gamepad_state(0, amin, amax, st, sizeof(st));
    assert(rd_i32_le(st + 8u) > 150); /* lZ+ */

    dw8_input_inject_pad_axis(0, 5, 0.9f); /* RT pressed after LT -> last wins lZ- */
    dw8_sdl_get_gamepad_state(0, amin, amax, st, sizeof(st));
    assert(rd_i32_le(st + 8u) < -150); /* lZ- */
    assert(st[48u + 10u] == 0x80u && st[48u + 11u] == 0x80u); /* Digital L2 & R2 both stay active */

    /* Cancel fallback mode */
    setenv("DW8_TRIGGER_MODE", "cancel", 1);
    assert(dw8_input_get_trigger_mode() == 1);
    assert(dw8_input_compute_trig_z(0, 20000, 20000, 1) == 0);
    assert(dw8_input_compute_trig_z(0, 20000, 12000, 1) == 8000);
    assert(dw8_input_compute_trig_z(0, 12000, 20000, 1) == -8000);

    dw8_input_clear_injected();
    unsetenv("DW8_TRIGGER_MODE");
    printf("[input_rumble] PASS trig_z_last_wins_and_cancel\n");
}

int main(void) {
    test_pre_shaped_single_deadzone();
    test_five_glyph_table_and_cache_cap();
    test_rumble_ring_and_pad_passthrough();
    test_trig_z_last_wins_and_cancel();
    printf("[input_rumble] ALL TESTS PASS\n");
    return 0;
}
