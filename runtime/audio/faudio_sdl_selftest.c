/*
 * runtime/audio/faudio_sdl_selftest.c
 *
 * Standalone self-test verifying:
 *   1. Real FAudio XAudio2 2.7 COM backend (engine, mastering/submix/source
 *      voices, stubbed XAPO chain safety, PCM submission, playback progression,
 *      GetState, volume/pitch readback, and IXAudio2VoiceCallback dispatch).
 *   2. Real SDL2 window creation via USER32!CreateWindowExW ->
 *      dw8_host_get_native_window() + PeekMessageA / PostQuitMessage event pump.
 *   3. Real DirectInput8 keyboard (DIK_RETURN / DIK_L) & gamepad
 *      (DIJOYSTATE / DIJOYSTATE2 + DIPROP_RANGE + EnumDevices) readback.
 */
#define _GNU_SOURCE
#include "../core/cpu.h"
#include "../core/dispatch.h"
#include "../core/mem.h"
#include "../win32/dw8_window_bridge.h"
#include "../win32/win32_common.h"
#include "faudio_backend.h"
#include "../input/sdl_input_backend.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Empty lifted table + stubs for unrelated subsystems so selftest builds standalone */
const dw8_func_entry_t g_dw8_lifted_funcs[] = { { 0u, NULL } };
const uint32_t         g_dw8_lifted_count   = 0u;

void dw8_register_steam_shims(void) {}
void dw8_register_vcomp_shims(void) {}
void dw8_register_d3d9_shims(void)  {}
uint32_t dw8_dshow_create_filter_graph(const dw8_guid_t *riid) { (void)riid; return 0u; }
uint32_t dw8_dshow_create_wmasf_reader(const dw8_guid_t *riid) { (void)riid; return 0u; }

static int g_failures = 0;

#define CHECK(cond, fmt, ...) do { \
    if (!(cond)) { \
        fprintf(stderr, "[FAIL] " fmt "\n", ##__VA_ARGS__); \
        g_failures++; \
    } else { \
        fprintf(stderr, "[PASS] " fmt "\n", ##__VA_ARGS__); \
    } \
} while (0)

static inline uint32_t f32_to_bits(float f) {
    uint32_t b;
    memcpy(&b, &f, sizeof(b));
    return b;
}

static uint32_t call_stdcall(CPU *c, uint32_t fn_va, const uint32_t *args, int nargs) {
    for (int i = nargs - 1; i >= 0; --i) {
        push32(c, args[i]);
    }
    push32(c, 0x0EFFFFFEu);
    dispatch(c, fn_va);
    return c->eax;
}

static uint32_t call_com(CPU *c, uint32_t obj_va, uint32_t slot, const uint32_t *extra_args, int nextra) {
    uint32_t vtbl = rd32(obj_va);
    uint32_t fn   = rd32(vtbl + slot * 4u);
    uint32_t all[12];
    all[0] = obj_va;
    for (int i = 0; i < nextra; ++i) all[i + 1] = extra_args[i];
    return call_stdcall(c, fn, all, nextra + 1);
}

/* ---- Guest IXAudio2VoiceCallback mock ---- */
static volatile int      g_cb_buf_start_cnt = 0;
static volatile int      g_cb_buf_end_cnt   = 0;
static volatile int      g_cb_stream_end_cnt = 0;
static volatile uint32_t g_cb_last_ctx      = 0u;

static void mock_cb_void1(CPU *c) { DW8_RET_STDCALL_VOID(c, 1); }
static void mock_cb_void2(CPU *c) { DW8_RET_STDCALL_VOID(c, 2); }
static void mock_cb_void3(CPU *c) { DW8_RET_STDCALL_VOID(c, 3); }

static void mock_cb_on_stream_end(CPU *c) {
    __atomic_add_fetch(&g_cb_stream_end_cnt, 1, __ATOMIC_SEQ_CST);
    DW8_RET_STDCALL_VOID(c, 1);
}
static void mock_cb_on_buf_start(CPU *c) {
    __atomic_add_fetch(&g_cb_buf_start_cnt, 1, __ATOMIC_SEQ_CST);
    DW8_RET_STDCALL_VOID(c, 2);
}
static void mock_cb_on_buf_end(CPU *c) {
    uint32_t ctx = DW8_ARG(c, 1);
    __atomic_store_n(&g_cb_last_ctx, ctx, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&g_cb_buf_end_cnt, 1, __ATOMIC_SEQ_CST);
    DW8_RET_STDCALL_VOID(c, 2);
}

/* ---- Guest DirectInput EnumDevices callback mock ---- */
static int        g_enum_pad_count = 0;
static dw8_guid_t g_enum_pad_guid;
static uint32_t   g_enum_pvref_seen = 0u;

static void mock_di_enum_cb(CPU *c) {
    uint32_t ddi_va = DW8_ARG(c, 0);
    uint32_t pvref  = DW8_ARG(c, 1);
    uint32_t sz     = rd32(ddi_va + 0u);
    if (sz == 580u) {
        if (g_enum_pad_count == 0) {
            dw8_read_guid(ddi_va + 4u, &g_enum_pad_guid);
        }
        g_enum_pad_count++;
        g_enum_pvref_seen = pvref;
    }
    DW8_RET_STDCALL(c, 2, 1u); /* DIENUM_CONTINUE */
}

static void test_faudio(CPU *c) {
    fprintf(stderr, "\n=== [1/3] Testing FAudio XAudio2 2.7 COM Backend ===\n");

    uint32_t xa2 = dw8_xaudio2_create_instance(NULL);
    CHECK(xa2 != 0u, "dw8_xaudio2_create_instance -> 0x%08X", xa2);

    /* Initialize(Flags=0, Processor=0xFFFFFFFF) */
    uint32_t init_args[2] = { 0u, 0xFFFFFFFFu };
    uint32_t hr = call_com(c, xa2, 5u, init_args, 2);
    CHECK(hr == DW8_S_OK, "IXAudio2::Initialize -> 0x%08X", hr);

    /* GetDeviceCount */
    uint32_t cnt_va = dw8_heap_alloc(4u, 1);
    hr = call_com(c, xa2, 3u, &cnt_va, 1);
    uint32_t dev_cnt = rd32(cnt_va);
    CHECK(hr == DW8_S_OK && dev_cnt >= 1u, "IXAudio2::GetDeviceCount -> hr=0x%08X count=%u", hr, dev_cnt);

    /* GetDeviceDetails */
    uint32_t det_va = dw8_heap_alloc(1068u, 1);
    uint32_t det_args[2] = { 0u, det_va };
    hr = call_com(c, xa2, 4u, det_args, 2);
    uint16_t dev_ch = rd16(det_va + 1030u);
    uint32_t dev_hz = rd32(det_va + 1032u);
    CHECK(hr == DW8_S_OK && dev_ch >= 1u && dev_hz >= 8000u,
          "IXAudio2::GetDeviceDetails(0) -> hr=0x%08X ch=%u rate=%u", hr, dev_ch, dev_hz);

    /* CreateMasteringVoice with a dummy stubbed XAPO chain to verify safe stripping */
    uint32_t xapo = dw8_xaudio2_create_xapo("AudioVolumeMeter", NULL);
    uint32_t desc_va = dw8_heap_alloc(12u, 1);
    wr32(desc_va + 0u, xapo);
    wr32(desc_va + 4u, 1u);
    wr32(desc_va + 8u, 2u);
    uint32_t chain_va = dw8_heap_alloc(8u, 1);
    wr32(chain_va + 0u, 1u);
    wr32(chain_va + 4u, desc_va);

    uint32_t mv_out = dw8_heap_alloc(4u, 1);
    uint32_t mv_args[6] = { mv_out, 2u, 48000u, 0u, 0u, chain_va };
    hr = call_com(c, xa2, 10u, mv_args, 6);
    uint32_t mv = rd32(mv_out);
    CHECK(hr == DW8_S_OK && mv != 0u, "IXAudio2::CreateMasteringVoice(with stub XAPO) -> hr=0x%08X mv=0x%08X", hr, mv);

    /* GetVoiceDetails (XAudio2 2.7 12-byte layout) */
    uint32_t vd_va = dw8_heap_alloc(16u, 1);
    wr32(vd_va + 12u, 0xDEADBEEFu); /* canary past 12B struct */
    call_com(c, mv, 0u, &vd_va, 1);
    CHECK(rd32(vd_va + 4u) == 2u && rd32(vd_va + 8u) == 48000u && rd32(vd_va + 12u) == 0xDEADBEEFu,
          "MasteringVoice::GetVoiceDetails -> ch=%u rate=%u (canary intact=0x%08X)",
          rd32(vd_va + 4u), rd32(vd_va + 8u), rd32(vd_va + 12u));

    /* CreateSubmixVoice */
    uint32_t sub_out = dw8_heap_alloc(4u, 1);
    uint32_t sub_args[7] = { sub_out, 2u, 48000u, 0u, 0u, 0u, 0u };
    hr = call_com(c, xa2, 9u, sub_args, 7);
    uint32_t sub = rd32(sub_out);
    CHECK(hr == DW8_S_OK && sub != 0u, "IXAudio2::CreateSubmixVoice -> hr=0x%08X sub=0x%08X", hr, sub);

    /* Build guest IXAudio2VoiceCallback */
    static const dw8_shim_fn cb_fns[7] = {
        mock_cb_void2,        /* 0 OnVoiceProcessingPassStart */
        mock_cb_void1,        /* 1 OnVoiceProcessingPassEnd */
        mock_cb_on_stream_end,/* 2 OnStreamEnd */
        mock_cb_on_buf_start, /* 3 OnBufferStart */
        mock_cb_on_buf_end,   /* 4 OnBufferEnd */
        mock_cb_void2,        /* 5 OnLoopEnd */
        mock_cb_void3         /* 6 OnVoiceError */
    };
    uint32_t cb_vtbl = dw8_com_build_vtable("MockVoiceCallback", NULL, cb_fns, 7);
    uint32_t cb_obj  = dw8_com_alloc(8u);
    wr32(cb_obj, cb_vtbl);

    /* Build guest XAUDIO2_VOICE_SENDS -> submix */
    uint32_t send_desc_va = dw8_heap_alloc(8u, 1);
    wr32(send_desc_va + 0u, 0u);
    wr32(send_desc_va + 4u, sub);
    uint32_t sends_va = dw8_heap_alloc(8u, 1);
    wr32(sends_va + 0u, 1u);
    wr32(sends_va + 4u, send_desc_va);

    /* Build guest WAVEFORMATEX: PCM 16-bit stereo 48kHz */
    uint32_t wfx_va = dw8_heap_alloc(18u, 1);
    wr16(wfx_va + 0u,  1u);           /* WAVE_FORMAT_PCM */
    wr16(wfx_va + 2u,  2u);           /* nChannels */
    wr32(wfx_va + 4u,  48000u);       /* nSamplesPerSec */
    wr32(wfx_va + 8u,  48000u * 4u);  /* nAvgBytesPerSec */
    wr16(wfx_va + 12u, 4u);           /* nBlockAlign */
    wr16(wfx_va + 14u, 16u);          /* wBitsPerSample */
    wr16(wfx_va + 16u, 0u);           /* cbSize */

    /* CreateSourceVoice */
    uint32_t sv_out = dw8_heap_alloc(4u, 1);
    uint32_t sv_args[7] = { sv_out, wfx_va, 0u, f32_to_bits(2.0f), cb_obj, sends_va, 0u };
    hr = call_com(c, xa2, 8u, sv_args, 7);
    uint32_t sv = rd32(sv_out);
    CHECK(hr == DW8_S_OK && sv != 0u, "IXAudio2::CreateSourceVoice -> hr=0x%08X sv=0x%08X", hr, sv);

    /* Volume & FrequencyRatio readback */
    uint32_t vol_args[2] = { f32_to_bits(0.75f), 0u };
    hr = call_com(c, sv, 12u, vol_args, 2);
    uint32_t vol_out = dw8_heap_alloc(4u, 1);
    call_com(c, sv, 13u, &vol_out, 1);
    CHECK(hr == DW8_S_OK && fabs(rdf32(vol_out) - 0.75) < 1e-4,
          "SourceVoice SetVolume/GetVolume -> %.3f", rdf32(vol_out));

    uint32_t fr_args[2] = { f32_to_bits(1.25f), 0u };
    hr = call_com(c, sv, 26u, fr_args, 2);
    uint32_t fr_out = dw8_heap_alloc(4u, 1);
    call_com(c, sv, 27u, &fr_out, 1);
    CHECK(hr == DW8_S_OK && fabs(rdf32(fr_out) - 1.25) < 1e-4,
          "SourceVoice SetFrequencyRatio/GetFrequencyRatio -> %.3f", rdf32(fr_out));

    /* Reset ratio to 1.0 and submit 2400 frames (50ms) of 440Hz stereo PCM16 */
    uint32_t fr1_args[2] = { f32_to_bits(1.0f), 0u };
    call_com(c, sv, 26u, fr1_args, 2);

    const uint32_t nframes = 2400u;
    const uint32_t pcm_bytes = nframes * 4u;
    uint32_t pcm_va = dw8_heap_alloc(pcm_bytes, 0);
    int16_t *pcm = (int16_t *)DW8_PTR(pcm_va);
    for (uint32_t i = 0; i < nframes; ++i) {
        int16_t s = (int16_t)(16000.0 * sin(2.0 * 3.14159265 * 440.0 * (double)i / 48000.0));
        pcm[i * 2 + 0] = s;
        pcm[i * 2 + 1] = s;
    }

    /* Submit buffer #1 (Flags = 0, no EOS) so SamplesPlayed stays non-zero after completion */
    uint32_t buf_va = dw8_heap_alloc(36u, 1);
    wr32(buf_va + 0u,  0u);           /* Flags = 0 */
    wr32(buf_va + 4u,  pcm_bytes);    /* AudioBytes */
    wr32(buf_va + 8u,  pcm_va);       /* pAudioData */
    wr32(buf_va + 32u, 0x11111111u);  /* pContext */

    uint32_t sub_buf_args[2] = { buf_va, 0u };
    hr = call_com(c, sv, 21u, sub_buf_args, 2);
    CHECK(hr == DW8_S_OK, "SourceVoice::SubmitSourceBuffer (#1) -> 0x%08X", hr);

    /* Check queued state before Start */
    uint32_t st_va = dw8_heap_alloc(16u, 1);
    call_com(c, sv, 25u, &st_va, 1);
    CHECK(rd32(st_va + 0u) == 0x11111111u && rd32(st_va + 4u) == 1u,
          "SourceVoice::GetState (pre-Start) -> ctx=0x%08X queued=%u",
          rd32(st_va + 0u), rd32(st_va + 4u));

    /* Start playback and wait up to 500ms for buffer #1 to finish */
    uint32_t start_args[2] = { 0u, 0u };
    hr = call_com(c, sv, 19u, start_args, 2);
    CHECK(hr == DW8_S_OK, "SourceVoice::Start -> 0x%08X", hr);

    for (int iter = 0; iter < 50; ++iter) {
        usleep(10000); /* 10ms */
        call_com(c, sv, 25u, &st_va, 1);
        if (rd32(st_va + 4u) == 0u && __atomic_load_n(&g_cb_buf_end_cnt, __ATOMIC_SEQ_CST) >= 1) {
            break;
        }
    }

    call_com(c, sv, 25u, &st_va, 1);
    uint32_t q_after = rd32(st_va + 4u);
    uint64_t played  = rd64(st_va + 8u);
    CHECK(q_after == 0u && played >= nframes,
          "SourceVoice::GetState (post-buf#1) -> queued=%u samplesPlayed=%llu",
          q_after, (unsigned long long)played);

    /* Submit buffer #2 with XAUDIO2_END_OF_STREAM to verify OnStreamEnd + ctx=0xCAFEBABE */
    wr32(buf_va + 0u,  0x0040u);      /* XAUDIO2_END_OF_STREAM */
    wr32(buf_va + 32u, 0xCAFEBABEu);  /* pContext */
    hr = call_com(c, sv, 21u, sub_buf_args, 2);
    CHECK(hr == DW8_S_OK, "SourceVoice::SubmitSourceBuffer (#2 EOS) -> 0x%08X", hr);

    for (int iter = 0; iter < 50; ++iter) {
        usleep(10000);
        if (__atomic_load_n(&g_cb_stream_end_cnt, __ATOMIC_SEQ_CST) >= 1) {
            break;
        }
    }

    CHECK(__atomic_load_n(&g_cb_buf_end_cnt, __ATOMIC_SEQ_CST) >= 2 &&
          __atomic_load_n(&g_cb_last_ctx, __ATOMIC_SEQ_CST) == 0xCAFEBABEu &&
          __atomic_load_n(&g_cb_stream_end_cnt, __ATOMIC_SEQ_CST) >= 1,
          "IXAudio2VoiceCallback bridged -> OnBufferStart=%d OnBufferEnd=%d(ctx=0x%08X) OnStreamEnd=%d",
          g_cb_buf_start_cnt, g_cb_buf_end_cnt, g_cb_last_ctx, g_cb_stream_end_cnt);

    /* Cleanup */
    call_com(c, sv,  20u, start_args, 2); /* Stop */
    call_com(c, sv,  22u, NULL, 0);       /* FlushSourceBuffers */
    call_com(c, sv,  18u, NULL, 0);       /* DestroyVoice */
    call_com(c, sub, 18u, NULL, 0);       /* DestroyVoice */
    call_com(c, mv,  18u, NULL, 0);       /* DestroyVoice */
    call_com(c, xa2, 2u,  NULL, 0);       /* Release */
}

static void test_sdl_window(CPU *c) {
    fprintf(stderr, "\n=== [2/3] Testing SDL2 Window & USER32 Event Pump ===\n");

    uint32_t fn_create  = dw8_lookup_proc_address("USER32.dll", "CreateWindowExW");
    uint32_t fn_peek    = dw8_lookup_proc_address("USER32.dll", "PeekMessageA");
    uint32_t fn_postq   = dw8_lookup_proc_address("USER32.dll", "PostQuitMessage");
    uint32_t fn_destroy = dw8_lookup_proc_address("USER32.dll", "DestroyWindow");
    CHECK(fn_create && fn_peek && fn_postq && fn_destroy, "USER32 thunks resolved");

    uint32_t cls_va   = dw8_guest_strdup_utf16("SM7EX_WIN_TC");
    uint32_t title_va = dw8_guest_strdup_utf16("Dynasty Warriors 8");
    uint32_t cw_args[12] = { 0u, cls_va, title_va, 0x10CF0000u, 0u, 0u, 1280u, 720u, 0u, 0u, 0u, 0u };
    uint32_t hwnd = call_stdcall(c, fn_create, cw_args, 12);
    void *native_win = dw8_host_get_native_window(hwnd);
    CHECK(hwnd != 0u && native_win != NULL,
          "CreateWindowExW -> HWND=0x%08X, dw8_host_get_native_window()=%p", hwnd, native_win);

    /* PeekMessageA with no pending quit -> FALSE */
    uint32_t msg_va = dw8_heap_alloc(28u, 1);
    uint32_t pm_args[5] = { msg_va, hwnd, 0u, 0u, 1u };
    uint32_t got = call_stdcall(c, fn_peek, pm_args, 5);
    CHECK(got == 0u, "PeekMessageA (idle) -> %u", got);

    /* PostQuitMessage(42) -> PeekMessageA returns WM_QUIT (0x12), wParam=42 */
    uint32_t pq_arg = 42u;
    call_stdcall(c, fn_postq, &pq_arg, 1);
    got = call_stdcall(c, fn_peek, pm_args, 5);
    CHECK(got == 1u && rd32(msg_va + 4u) == 0x0012u && rd32(msg_va + 8u) == 42u,
          "PeekMessageA (after PostQuitMessage) -> got=%u msg=0x%04X wParam=%u",
          got, rd32(msg_va + 4u), rd32(msg_va + 8u));

    call_stdcall(c, fn_destroy, &hwnd, 1);
}

static void test_dinput8(CPU *c) {
    fprintf(stderr, "\n=== [3/3] Testing DirectInput8 Keyboard & Gamepad ===\n");

    uint32_t fn_di8 = dw8_lookup_proc_address("DINPUT8.dll", "DirectInput8Create");
    CHECK(fn_di8 != 0u, "DINPUT8!DirectInput8Create resolved");

    uint32_t di8_out = dw8_heap_alloc(4u, 1);
    uint32_t di_args[5] = { 0x00400000u, 0x0800u, 0u, di8_out, 0u };
    uint32_t hr = call_stdcall(c, fn_di8, di_args, 5);
    uint32_t di8 = rd32(di8_out);
    CHECK(hr == DW8_S_OK && di8 != 0u, "DirectInput8Create -> hr=0x%08X obj=0x%08X", hr, di8);

    /* EnumDevices(DI8DEVCLASS_GAMECTRL=4) */
    uint32_t enum_cb_va = dw8_register_com_method("Test", "EnumDevicesCB", mock_di_enum_cb);
    uint32_t enum_args[4] = { 4u, enum_cb_va, 0x12345678u, 0u };
    hr = call_com(c, di8, 4u, enum_args, 4);
    CHECK(hr == DW8_S_OK && g_enum_pad_count >= 1 && g_enum_pvref_seen == 0x12345678u,
          "IDirectInput8A::EnumDevices(GAMECTRL) -> count=%d pvRef=0x%08X",
          g_enum_pad_count, g_enum_pvref_seen);

    /* Create Keyboard device (GUID_SysKeyboard) */
    uint32_t kbd_guid_va = dw8_heap_alloc(16u, 1);
    wr32(kbd_guid_va + 0u, 0x6f1d2b61u);
    wr16(kbd_guid_va + 4u, 0xd5a0u);
    wr16(kbd_guid_va + 6u, 0x11cfu);
    const uint8_t kbd_d4[8] = { 0xbf, 0xc7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 };
    memcpy(DW8_PTR(kbd_guid_va + 8u), kbd_d4, 8u);

    uint32_t kbd_out = dw8_heap_alloc(4u, 1);
    uint32_t cdev_args[3] = { kbd_guid_va, kbd_out, 0u };
    hr = call_com(c, di8, 3u, cdev_args, 3);
    uint32_t kbd = rd32(kbd_out);
    CHECK(hr == DW8_S_OK && kbd != 0u, "CreateDevice(GUID_SysKeyboard) -> 0x%08X", kbd);

    /* Inject DIK_RETURN & DIK_L and verify GetDeviceState(256) */
    dw8_input_clear_injected();
    dw8_input_inject_key(DW8_DIK_RETURN, 1);
    dw8_input_inject_key(DW8_DIK_L, 1);

    uint32_t kbd_state_va = dw8_heap_alloc(256u, 1);
    uint32_t gds_kbd[2] = { 256u, kbd_state_va };
    hr = call_com(c, kbd, 9u, gds_kbd, 2);
    CHECK(hr == DW8_S_OK &&
          rd8(kbd_state_va + DW8_DIK_RETURN) == 0x80u &&
          rd8(kbd_state_va + DW8_DIK_L)      == 0x80u &&
          rd8(kbd_state_va + DW8_DIK_W)      == 0x00u,
          "Keyboard GetDeviceState(256) -> DIK_RETURN=0x%02X DIK_L=0x%02X DIK_W=0x%02X",
          rd8(kbd_state_va + DW8_DIK_RETURN), rd8(kbd_state_va + DW8_DIK_L), rd8(kbd_state_va + DW8_DIK_W));

    /* Create Gamepad device from enumerated GUID */
    uint32_t pad_guid_va = dw8_heap_alloc(16u, 1);
    wr32(pad_guid_va + 0u, g_enum_pad_guid.data1);
    wr16(pad_guid_va + 4u, g_enum_pad_guid.data2);
    wr16(pad_guid_va + 6u, g_enum_pad_guid.data3);
    memcpy(DW8_PTR(pad_guid_va + 8u), g_enum_pad_guid.data4, 8u);

    uint32_t pad_out = dw8_heap_alloc(4u, 1);
    uint32_t cpad_args[3] = { pad_guid_va, pad_out, 0u };
    hr = call_com(c, di8, 3u, cpad_args, 3);
    uint32_t pad = rd32(pad_out);
    CHECK(hr == DW8_S_OK && pad != 0u, "CreateDevice(Gamepad) -> 0x%08X", pad);

    /* Inject button 0 (A), button 7 (Start), LX=+32767, POV=9000 (Right) */
    dw8_input_inject_button(0, 1);
    dw8_input_inject_button(7, 1);
    dw8_input_inject_axis(0, 32767);
    dw8_input_inject_pov(9000u);

    /* DIJOYSTATE (80 bytes, default range 0..65535) */
    uint32_t joy_va = dw8_heap_alloc(272u, 1);
    uint32_t gds_joy[2] = { 80u, joy_va };
    hr = call_com(c, pad, 9u, gds_joy, 2);
    int32_t lx0 = (int32_t)rd32(joy_va + 0u);
    int32_t ly0 = (int32_t)rd32(joy_va + 4u);
    uint32_t pov0 = rd32(joy_va + 32u);
    CHECK(hr == DW8_S_OK && lx0 == 65535 && (ly0 == 32767 || ly0 == 32768) &&
          pov0 == 9000u && rd8(joy_va + 48u + 0u) == 0x80u &&
          rd8(joy_va + 48u + 7u) == 0x80u && rd8(joy_va + 48u + 1u) == 0x00u,
          "Gamepad GetDeviceState(80, 0..65535) -> lX=%d lY=%d POV=%u btn0=0x%02X btn7=0x%02X",
          lx0, ly0, pov0, rd8(joy_va + 48u), rd8(joy_va + 48u + 7u));

    /* SetProperty(DIPROP_RANGE=4, -1000..1000) and read DIJOYSTATE2 (272 bytes) */
    uint32_t prop_va = dw8_heap_alloc(24u, 1);
    wr32(prop_va + 0u,  24u);          /* dwSize */
    wr32(prop_va + 4u,  16u);          /* dwHeaderSize */
    wr32(prop_va + 8u,  0u);           /* dwObj */
    wr32(prop_va + 12u, 0u);           /* DIPH_DEVICE */
    wr32(prop_va + 16u, (uint32_t)-1000);
    wr32(prop_va + 20u, 1000u);
    uint32_t sp_args[2] = { 4u, prop_va };
    hr = call_com(c, pad, 6u, sp_args, 2);
    uint32_t gds_joy2[2] = { 272u, joy_va };
    hr |= call_com(c, pad, 9u, gds_joy2, 2);
    int32_t lx1 = (int32_t)rd32(joy_va + 0u);
    int32_t ly1 = (int32_t)rd32(joy_va + 4u);
    CHECK(hr == DW8_S_OK && lx1 == 1000 && ly1 == 0 && rd8(joy_va + 48u + 7u) == 0x80u,
          "Gamepad GetDeviceState(272, -1000..1000) -> lX=%d lY=%d btn7=0x%02X",
          lx1, ly1, rd8(joy_va + 48u + 7u));

    dw8_input_clear_injected();
}

int main(void) {
    if (dw8_mem_init() != 0 || dw8_dispatch_init() != 0) {
        fprintf(stderr, "Failed to initialize dw8 runtime\n");
        return 1;
    }

    dw8_register_kernel32_shims();
    dw8_register_user32_gdi32_shims();
    dw8_register_advapi32_shell32_winmm_ole32_shims();
    dw8_register_dinput8_shims();

    uint32_t stack_bottom = 0;
    uint32_t stack_top = dw8_stack_alloc(DW8_MAIN_STACK_SIZE, &stack_bottom);
    uint32_t tib_va    = dw8_tib_alloc(1000u, stack_top, stack_bottom);

    CPU cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.esp     = stack_top;
    cpu.fs_base = tib_va;

    test_faudio(&cpu);
    test_sdl_window(&cpu);
    test_dinput8(&cpu);

#ifdef DW8_ENABLE_SDL2
    dw8_sdl_shutdown();
#endif
#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_shutdown();
#endif
    dw8_dispatch_shutdown();
    dw8_mem_shutdown();

    if (g_failures == 0) {
        fprintf(stderr, "\n[OK] ALL FAudio + SDL2 selftest checks PASSED!\n");
        return 0;
    }
    fprintf(stderr, "\n[ERR] %d selftest check(s) FAILED!\n", g_failures);
    return 1;
}
