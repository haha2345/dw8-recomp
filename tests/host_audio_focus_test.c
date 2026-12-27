/*
 * tests/host_audio_focus_test.c
 *
 * Compiles & links directly with production runtime/audio/faudio_backend.c
 * (-DDW8_AUDIO_HOST_TEST=1). Verifies:
 *   1. Startup first block RMS is 0.0 dB (duck_pos == duck_target == duck_len == 720)
 *   2. CAN_DUCK ramps down to -12.0 +/- 0.15 dB over 15 ms +/- 1 block
 *   3. Max sample-to-sample step during duck/unduck ramps is < 0.05f
 *   4. GAIN restores 0.0 dB smoothly and NEVER clears PAUSE_NOISY / PAUSE_APP / PAUSE_SURFACE
 *   5. Backward-compatible dw8_faudio_set_paused() touches only DW8_PAUSE_APP
 *   6. DW8_AUDIO_FOCUS_DISABLE and DW8_AUDIO_DUCK_DISABLE env flags respected
 *   7. TSan concurrent stress on atomic g_pause_reasons & ducking state
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "runtime/audio/faudio_backend.h"

#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_RATE      48000u
#define TEST_CHANNELS  2u
#define TEST_BLOCK     240u /* 5.0 ms @ 48 kHz -> 3 blocks = 15.0 ms exact (720 frames) */

static float compute_rms_db(const float *buf, uint32_t frames, uint32_t ch) {
    double sum_sq = 0.0;
    size_t total = (size_t)frames * (size_t)ch;
    for (size_t i = 0; i < total; ++i) {
        sum_sq += (double)buf[i] * (double)buf[i];
    }
    double rms = sqrt(sum_sq / (double)total);
    if (rms < 1e-12) return -240.0f;
    return (float)(20.0 * log10(rms));
}

static void fill_unit(float *buf, uint32_t frames, uint32_t ch) {
    size_t total = (size_t)frames * (size_t)ch;
    for (size_t i = 0; i < total; ++i) {
        buf[i] = 1.0f;
    }
}

static void test_startup_rms_and_duck_envelope(void) {
    unsetenv("DW8_AUDIO_FOCUS_DISABLE");
    unsetenv("DW8_AUDIO_DUCK_DISABLE");

    dw8_faudio_duck_state_t st;
    dw8_faudio_duck_state_init(&st, TEST_RATE);
    assert(st.duck_len == 720u);
    assert(st.duck_pos == 720u);
    assert(st.duck_target == 720u);

    float buf[TEST_BLOCK * TEST_CHANNELS];

    /* 1. Startup first block must be strictly 0.0 dB (unity gain) */
    fill_unit(buf, TEST_BLOCK, TEST_CHANNELS);
    dw8_faudio_dsp_apply_duck_test_block(&st, buf, TEST_BLOCK, TEST_CHANNELS);
    float startup_db = compute_rms_db(buf, TEST_BLOCK, TEST_CHANNELS);
    assert(fabsf(startup_db - 0.0f) < 1e-4f);

    /* 2. Trigger CAN_DUCK: must NOT pause, requests ducking */
    dw8_faudio_on_audio_focus_event(DW8_AUDIO_FOCUS_LOSS_TRANSIENT_CAN_DUCK);
    assert(dw8_faudio_get_pause_reasons() == 0u);
    assert(dw8_faudio_is_duck_requested() == 1);
    dw8_faudio_duck_state_set_ducked(&st, dw8_faudio_is_duck_requested());

    /* Ramp down over 3 blocks (720 frames = 15.0 ms) + 1 steady block */
    float max_step = 0.0f;
    float prev_sample = 1.0f;
    int reached_block = -1;
    for (int blk = 1; blk <= 8; ++blk) {
        fill_unit(buf, TEST_BLOCK, TEST_CHANNELS);
        dw8_faudio_dsp_apply_duck_test_block(&st, buf, TEST_BLOCK, TEST_CHANNELS);
        for (uint32_t f = 0; f < TEST_BLOCK; ++f) {
            float s = buf[f * TEST_CHANNELS];
            float step = fabsf(s - prev_sample);
            if (step > max_step) max_step = step;
            prev_sample = s;
        }
        float end_db = 20.0f * log10f(buf[(TEST_BLOCK - 1u) * TEST_CHANNELS]);
        if (reached_block < 0 && fabsf(end_db - (-12.0f)) <= 0.15f) {
            reached_block = blk;
        }
    }
    float settled_duck_db = compute_rms_db(buf, TEST_BLOCK, TEST_CHANNELS);
    float duck_ramp_ms = (float)reached_block * (1000.0f * (float)TEST_BLOCK / (float)TEST_RATE);
    assert(reached_block >= 2 && reached_block <= 4); /* 15 ms +/- 1 block (5 ms) */
    assert(fabsf(settled_duck_db - (-12.0f)) <= 0.15f);
    assert(max_step < 0.05f);

    /* 3. Trigger GAIN: unducks smoothly back to 0.0 dB */
    dw8_faudio_on_audio_focus_event(DW8_AUDIO_FOCUS_GAIN);
    assert(dw8_faudio_is_duck_requested() == 0);
    dw8_faudio_duck_state_set_ducked(&st, dw8_faudio_is_duck_requested());

    int unduck_block = -1;
    for (int blk = 1; blk <= 8; ++blk) {
        fill_unit(buf, TEST_BLOCK, TEST_CHANNELS);
        dw8_faudio_dsp_apply_duck_test_block(&st, buf, TEST_BLOCK, TEST_CHANNELS);
        for (uint32_t f = 0; f < TEST_BLOCK; ++f) {
            float s = buf[f * TEST_CHANNELS];
            float step = fabsf(s - prev_sample);
            if (step > max_step) max_step = step;
            prev_sample = s;
        }
        float end_db = 20.0f * log10f(buf[(TEST_BLOCK - 1u) * TEST_CHANNELS]);
        if (unduck_block < 0 && fabsf(end_db - 0.0f) <= 0.15f) {
            unduck_block = blk;
        }
    }
    float settled_gain_db = compute_rms_db(buf, TEST_BLOCK, TEST_CHANNELS);
    float unduck_ramp_ms = (float)unduck_block * (1000.0f * (float)TEST_BLOCK / (float)TEST_RATE);
    assert(unduck_block >= 2 && unduck_block <= 4);
    assert(fabsf(settled_gain_db - 0.0f) <= 0.05f);
    assert(max_step < 0.05f);

    printf("[audio_focus] METRICS startup=%.4fdB ducked=%.4fdB duck_ms=%.1f "
           "unduck=%.4fdB unduck_ms=%.1f max_step=%.6f duck_len=%u\n",
           startup_db, settled_duck_db, duck_ramp_ms,
           settled_gain_db, unduck_ramp_ms, max_step, st.duck_len);
    printf("[audio_focus] PASS startup_rms_and_duck_envelope\n");
}

static void test_pause_reason_bitmask_semantics(void) {
    unsetenv("DW8_AUDIO_FOCUS_DISABLE");
    unsetenv("DW8_AUDIO_DUCK_DISABLE");

    /* Reset all bits */
    dw8_faudio_set_pause_reason(0xFFFFFFFFu, 0);
    assert(dw8_faudio_get_pause_reasons() == 0u);

    /* GAIN must NEVER clear PAUSE_NOISY, PAUSE_APP, or PAUSE_SURFACE */
    dw8_faudio_set_app_paused(1);
    dw8_faudio_set_surface_paused(1);
    dw8_faudio_on_audio_focus_event(DW8_AUDIO_FOCUS_BECOMING_NOISY);
    dw8_faudio_on_audio_focus_event(DW8_AUDIO_FOCUS_LOSS_TRANSIENT);
    assert(dw8_faudio_get_pause_reasons() ==
           (DW8_PAUSE_APP | DW8_PAUSE_SURFACE | DW8_PAUSE_NOISY | DW8_PAUSE_FOCUS));

    dw8_faudio_on_audio_focus_event(DW8_AUDIO_FOCUS_GAIN);
    assert(dw8_faudio_get_pause_reasons() ==
           (DW8_PAUSE_APP | DW8_PAUSE_SURFACE | DW8_PAUSE_NOISY));

    /* Backward-compatible dw8_faudio_set_paused(0) clears only DW8_PAUSE_APP */
    dw8_faudio_set_paused(0);
    assert(dw8_faudio_get_pause_reasons() == (DW8_PAUSE_SURFACE | DW8_PAUSE_NOISY));

    /* Surface resume clears only DW8_PAUSE_SURFACE */
    dw8_faudio_set_surface_paused(0);
    assert(dw8_faudio_get_pause_reasons() == DW8_PAUSE_NOISY);

    /* Explicit CLEAR_NOISY clears DW8_PAUSE_NOISY */
    dw8_faudio_on_audio_focus_event(DW8_AUDIO_FOCUS_CLEAR_NOISY);
    assert(dw8_faudio_get_pause_reasons() == 0u);

    /* LOSS sets DW8_PAUSE_FOCUS without requesting duck */
    dw8_faudio_on_audio_focus_event(DW8_AUDIO_FOCUS_LOSS);
    assert(dw8_faudio_get_pause_reasons() == DW8_PAUSE_FOCUS);
    assert(dw8_faudio_is_duck_requested() == 0);

    dw8_faudio_on_audio_focus_event(DW8_AUDIO_FOCUS_GAIN);
    assert(dw8_faudio_get_pause_reasons() == 0u);

    /* Env disable flags */
    setenv("DW8_AUDIO_FOCUS_DISABLE", "1", 1);
    dw8_faudio_on_audio_focus_event(DW8_AUDIO_FOCUS_LOSS);
    dw8_faudio_on_audio_focus_event(DW8_AUDIO_FOCUS_LOSS_TRANSIENT_CAN_DUCK);
    assert(dw8_faudio_get_pause_reasons() == 0u);
    assert(dw8_faudio_is_duck_requested() == 0);
    /* BECOMING_NOISY still enforced even if focus disabled */
    dw8_faudio_on_audio_focus_event(DW8_AUDIO_FOCUS_BECOMING_NOISY);
    assert(dw8_faudio_get_pause_reasons() == DW8_PAUSE_NOISY);
    dw8_faudio_on_audio_focus_event(DW8_AUDIO_FOCUS_CLEAR_NOISY);
    unsetenv("DW8_AUDIO_FOCUS_DISABLE");

    setenv("DW8_AUDIO_DUCK_DISABLE", "1", 1);
    dw8_faudio_on_audio_focus_event(DW8_AUDIO_FOCUS_LOSS_TRANSIENT_CAN_DUCK);
    assert(dw8_faudio_is_duck_requested() == 0);
    dw8_faudio_on_audio_focus_event(DW8_AUDIO_FOCUS_LOSS_TRANSIENT);
    assert(dw8_faudio_get_pause_reasons() == DW8_PAUSE_FOCUS);
    dw8_faudio_on_audio_focus_event(DW8_AUDIO_FOCUS_GAIN);
    assert(dw8_faudio_get_pause_reasons() == 0u);
    unsetenv("DW8_AUDIO_DUCK_DISABLE");

    printf("[audio_focus] PASS pause_reason_bitmask_semantics\n");
}

static void *stress_worker(void *arg) {
    int id = *(int *)arg;
    for (int i = 0; i < 50000; ++i) {
        switch ((id + i) & 7) {
        case 0: dw8_faudio_set_app_paused(i & 1); break;
        case 1: dw8_faudio_set_surface_paused(i & 1); break;
        case 2: dw8_faudio_on_audio_focus_event(DW8_AUDIO_FOCUS_LOSS_TRANSIENT); break;
        case 3: dw8_faudio_on_audio_focus_event(DW8_AUDIO_FOCUS_GAIN); break;
        case 4: dw8_faudio_on_audio_focus_event(DW8_AUDIO_FOCUS_LOSS_TRANSIENT_CAN_DUCK); break;
        case 5: dw8_faudio_on_audio_focus_event(DW8_AUDIO_FOCUS_BECOMING_NOISY); break;
        case 6: dw8_faudio_on_audio_focus_event(DW8_AUDIO_FOCUS_CLEAR_NOISY); break;
        case 7:
            (void)dw8_faudio_get_pause_reasons();
            (void)dw8_faudio_is_duck_requested();
            break;
        }
    }
    return NULL;
}

static void test_concurrent_tsan_stress(void) {
    dw8_faudio_set_pause_reason(0xFFFFFFFFu, 0);
    pthread_t threads[4];
    int ids[4] = { 0, 1, 2, 3 };
    for (int i = 0; i < 4; ++i) {
        assert(pthread_create(&threads[i], NULL, stress_worker, &ids[i]) == 0);
    }
    for (int i = 0; i < 4; ++i) {
        assert(pthread_join(threads[i], NULL) == 0);
    }
    /* Clear and verify clean reset */
    dw8_faudio_set_pause_reason(0xFFFFFFFFu, 0);
    dw8_faudio_on_audio_focus_event(DW8_AUDIO_FOCUS_GAIN);
    assert(dw8_faudio_get_pause_reasons() == 0u);
    assert(dw8_faudio_is_duck_requested() == 0);
    printf("[audio_focus] PASS concurrent_tsan_stress (4x50000 ops)\n");
}

int main(void) {
    test_startup_rms_and_duck_envelope();
    test_pause_reason_bitmask_semantics();
    test_concurrent_tsan_stress();
    printf("[audio_focus] ALL TESTS PASS\n");
    return 0;
}
