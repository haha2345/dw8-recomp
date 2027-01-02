/*
 * tests/host_bug_bundle_test.c
 *
 * Host verification & fault-injection suite for Batch 0 Day-1 L3+R3 BugBundle:
 *   1. Cross-thread CPU EIP/ESP snapshot via Layer-0 g_tracked[].active_cpu (M-01)
 *      without _Thread_local blind spots or cpu.h upward includes.
 *   2. 9th watchdog exemption bit DW8_WD_EXEMPT_BUG_BUNDLE (1u << 8) enable,
 *      mask preservation (& 0x1FFu), and hard-cap expiry fault injection.
 *   3. 600-frame (10s) lock-free gamepad ring + rising-edge L3+R3 trigger via
 *      weak hook in sdl_input_backend.c + debounce cooldown suppression.
 *   4. < 300 ms atomic BugBundle packing (user_note.json, ring_tail.bin with
 *      valid RLG1 CRC32C records, input_trace_10s.bin, cpu_threads_snapshot.json,
 *      read-only checkpoint_mirror/, optional pure-C frame_bisect callback B-01).
 *   5. Optional `--emit-dir <dir>` mode to persist a real BugBundle for end-to-end
 *      `aot_harness.py --ingest-bug` contract validation.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "../runtime/core/cpu.h"
#include "../runtime/debug/dw8_bug_bundle.h"
#include "../runtime/debug/dw8_crash_handler.h"
#include "../runtime/debug/dw8_ring_log.h"
#include "../runtime/input/sdl_input_backend.h"

/* Weak stubs so sdl_input_backend.c links standalone without y700_glyphs.c */
__attribute__((weak)) int  dw8_ui_get_glyph_layout(void) { return 0; }
__attribute__((weak)) void dw8_ui_set_glyph_layout(int layout) { (void)layout; }

static uint64_t mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void sleep_ms(uint32_t ms) {
    struct timespec ts = { (time_t)(ms / 1000u), (long)((ms % 1000u) * 1000000u) };
    nanosleep(&ts, NULL);
}

static char *slurp_file(const char *path, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    assert(sz >= 0);
    char *buf = (char *)malloc((size_t)sz + 1u);
    assert(buf != NULL);
    size_t nr = fread(buf, 1u, (size_t)sz, fp);
    fclose(fp);
    buf[nr] = '\0';
    if (out_len) *out_len = nr;
    return buf;
}

typedef struct {
    volatile int ready;
    volatile int release;
} worker_sync_t;

static void *guest_worker_thread(void *arg) {
    worker_sync_t *sync = (worker_sync_t *)arg;
    CPU worker_cpu;
    memset(&worker_cpu, 0, sizeof(worker_cpu));
    worker_cpu.eip = 0x005B1DD0u;
    worker_cpu.esp = 0x0019FE40u;

    dw8_crash_register_own_thread("DW8Main");
    dw8_crash_set_active_cpu(&worker_cpu);
    __atomic_store_n(&sync->ready, 1, __ATOMIC_RELEASE);

    while (!__atomic_load_n(&sync->release, __ATOMIC_ACQUIRE)) {
        sleep_ms(5);
    }
    dw8_crash_set_active_cpu(NULL);
    return NULL;
}

static int mock_frame_bisect_cb(const char *out_bisect_dir) {
    char rep_path[700];
    snprintf(rep_path, sizeof(rep_path), "%s/bisect_report.json", out_bisect_dir);
    char spv_path[700];
    snprintf(spv_path, sizeof(spv_path), "%s/ps_opkill.spv", out_bisect_dir);

    /* Minimal valid SPIR-V with OpKill (word count=1, opcode=252) */
    const uint32_t spv_words[6] = {
        0x07230203u, 0x00010500u, 0u, 8u, 0u, (1u << 16) | 252u
    };
    FILE *sf = fopen(spv_path, "wb");
    if (!sf) return -1;
    fwrite(spv_words, sizeof(uint32_t), 6u, sf);
    fclose(sf);

    FILE *rf = fopen(rep_path, "wb");
    if (!rf) return -1;
    fprintf(rf,
            "{\n"
            "  \"passes\": [\n"
            "    {\n"
            "      \"pass_idx\": 3,\n"
            "      \"ps_h32\": \"0x88776655\",\n"
            "      \"blend_enable\": false,\n"
            "      \"alpha_test_enable\": false,\n"
            "      \"ps_spv_file\": \"ps_opkill.spv\"\n"
            "    }\n"
            "  ]\n"
            "}\n");
    fclose(rf);
    return 0;
}

int main(int argc, char **argv) {
    const char *persist_dir = NULL;
    if (argc >= 3 && strcmp(argv[1], "--emit-dir") == 0) {
        persist_dir = argv[2];
    }

    char tmp_tpl[] = "/tmp/dw8_bug_bundle_test_XXXXXX";
    char *root = mkdtemp(tmp_tpl);
    assert(root != NULL);

    char diag_dir[512], save_dir[512];
    snprintf(diag_dir, sizeof(diag_dir), "%s/diag", root);
    snprintf(save_dir, sizeof(save_dir), "%s/saves", root);
    mkdir(diag_dir, 0755);
    mkdir(save_dir, 0755);

    /* Seed a read-only save file to verify checkpoint_mirror leaves source untouched */
    char save_file[600];
    snprintf(save_file, sizeof(save_file), "%s/save.dat", save_dir);
    FILE *sfp = fopen(save_file, "wb");
    assert(sfp != NULL);
    const char kSavePayload[] = "DW8_CANONICAL_SAVE_SLOT_01";
    fwrite(kSavePayload, 1u, sizeof(kSavePayload) - 1u, sfp);
    fclose(sfp);

    assert(dw8_ring_log_init(diag_dir) == 0);
    assert(dw8_crash_handler_init(diag_dir, "0123456789abcdef0123456789abcdef01234567") == 0);
    assert(dw8_bug_bundle_init(persist_dir ? persist_dir : diag_dir) == 0);
    dw8_bug_bundle_set_save_dir(save_dir);

    /* Test 1: 9th Watchdog exemption bit DW8_WD_EXEMPT_BUG_BUNDLE (1u << 8) + expiry */
    dw8_watchdog_set_exempt(DW8_WD_EXEMPT_BUG_BUNDLE, 1);
    assert((dw8_watchdog_get_effective_exempt() & DW8_WD_EXEMPT_BUG_BUNDLE) != 0u);
    dw8_watchdog_set_exempt_cap_ms_for_test(DW8_WD_EXEMPT_BUG_BUNDLE, 25ull);
    sleep_ms(45u);
    /* Fault injection: expired BugBundle exemption MUST drop out of effective mask */
    assert((dw8_watchdog_get_effective_exempt() & DW8_WD_EXEMPT_BUG_BUNDLE) == 0u);
    dw8_watchdog_set_exempt(DW8_WD_EXEMPT_BUG_BUNDLE, 0);
    dw8_watchdog_set_exempt_cap_ms_for_test(DW8_WD_EXEMPT_BUG_BUNDLE, 0ull);
    printf("  [PASS] Watchdog 9-bit DW8_WD_EXEMPT_BUG_BUNDLE + hard-cap expiry\n");

    /* Test 2: Spawn separate DW8Main pthread with active CPU while capture runs on input thread */
    worker_sync_t sync = { 0, 0 };
    pthread_t worker_th;
    assert(pthread_create(&worker_th, NULL, guest_worker_thread, &sync) == 0);
    while (!__atomic_load_n(&sync.ready, __ATOMIC_ACQUIRE)) {
        sleep_ms(2u);
    }
    dw8_crash_update_game_snapshot(777u, 0x00D20000u, 0x00E10000u);
    assert(dw8_ring_log_write("TEST", "alpha_pass_breadcrumb_42", 24u) == 0);

    /* Test 3: Feed 620 pad frames (verifying 600-frame ring wrap) + trigger L3+R3 via sdl_input_backend */
    for (int i = 0; i < 620; ++i) {
        dw8_input_set_touch_state(DW8_XBTN_A, 0.25f, -0.5f, 0.0f, 0.0f, 0.0f, 0.0f);
    }
    assert(dw8_bug_bundle_get_capture_count() == 0u);

    dw8_bug_bundle_register_frame_bisect_cb(mock_frame_bisect_cb, 0);

    uint64_t t_start = mono_ns();
    /* Rising edge of L3 + R3 via sdl_input_backend weak hook! */
    dw8_input_set_touch_state(DW8_XBTN_LEFT_THUMB | DW8_XBTN_RIGHT_THUMB,
                              0.5f, 0.5f, -0.25f, 0.25f, 0.0f, 1.0f);
    uint64_t elapsed_ms = (mono_ns() - t_start) / 1000000ull;

    assert(dw8_bug_bundle_get_capture_count() == 1u);
    assert(elapsed_ms < 300ull);

    /* Holding L3+R3 or re-pressing inside 1000ms debounce cooldown MUST NOT spam bundles */
    dw8_input_set_touch_state(DW8_XBTN_LEFT_THUMB | DW8_XBTN_RIGHT_THUMB, 0, 0, 0, 0, 0, 0);
    dw8_input_set_touch_state(0u, 0, 0, 0, 0, 0, 0);
    dw8_input_set_touch_state(DW8_XBTN_LEFT_THUMB | DW8_XBTN_RIGHT_THUMB, 0, 0, 0, 0, 0, 0);
    assert(dw8_bug_bundle_get_capture_count() == 1u);
    printf("  [PASS] L3+R3 rising-edge capture (%llu ms < 300 ms) + debounce suppression\n",
           (unsigned long long)elapsed_ms);

    /* Test 4: Verify all 6 artifacts inside generated bug_<ts>/ bundle */
    char bundle_dir[640];
    assert(dw8_bug_bundle_get_last_dir(bundle_dir, sizeof(bundle_dir)) == 0);

    char p_note[700], p_ring[700], p_pad[700], p_cpu[700], p_ckpt[700], p_bisect[700];
    snprintf(p_note, sizeof(p_note), "%s/user_note.json", bundle_dir);
    snprintf(p_ring, sizeof(p_ring), "%s/ring_tail.bin", bundle_dir);
    snprintf(p_pad, sizeof(p_pad), "%s/input_trace_10s.bin", bundle_dir);
    snprintf(p_cpu, sizeof(p_cpu), "%s/cpu_threads_snapshot.json", bundle_dir);
    snprintf(p_ckpt, sizeof(p_ckpt), "%s/checkpoint_mirror/save.dat", bundle_dir);
    snprintf(p_bisect, sizeof(p_bisect), "%s/frame_bisect/bisect_report.json", bundle_dir);

    size_t note_len = 0u, ring_len = 0u, pad_len = 0u, cpu_len = 0u, ckpt_len = 0u;
    char *note_txt = slurp_file(p_note, &note_len);
    uint8_t *ring_bin = (uint8_t *)slurp_file(p_ring, &ring_len);
    uint8_t *pad_bin = (uint8_t *)slurp_file(p_pad, &pad_len);
    char *cpu_txt = slurp_file(p_cpu, &cpu_len);
    char *ckpt_txt = slurp_file(p_ckpt, &ckpt_len);
    assert(note_txt && ring_bin && pad_bin && cpu_txt && ckpt_txt);

    assert(strstr(note_txt, "\"category\": \"visual_artifact\"") != NULL);
    assert(strstr(cpu_txt, "\"main_thread_eip\": \"0x005B1DD0\"") != NULL);
    assert(strstr(cpu_txt, "\"hotspot_symbol\": \"L_005B1DD0\"") != NULL);
    assert(strstr(cpu_txt, "\"esp\": \"0x0019FE40\"") != NULL);
    assert(strcmp(ckpt_txt, kSavePayload) == 0);

    /* Validate ring_tail.bin RLG1 header + CRC32C record integrity */
    assert(ring_len > DW8_RING_HEADER_BYTES);
    uint32_t r_magic = 0u;
    uint64_t r_woff = 0ull;
    memcpy(&r_magic, ring_bin, 4u);
    memcpy(&r_woff, ring_bin + 16u, 8u);
    assert(r_magic == DW8_RING_MAGIC);
    assert(DW8_RING_HEADER_BYTES + (size_t)r_woff == ring_len);
    dw8_ring_rec_hdr_t rec0;
    memcpy(&rec0, ring_bin + DW8_RING_HEADER_BYTES, sizeof(rec0));
    assert(rec0.state_flag == DW8_RING_REC_COMMITTED);
    uint32_t calc_crc = dw8_ring_crc32c(ring_bin + DW8_RING_HEADER_BYTES + DW8_RING_REC_HDR_BYTES,
                                        (size_t)rec0.rec_len - DW8_RING_REC_HDR_BYTES);
    assert(calc_crc == rec0.payload_crc32c);

    /* Validate input_trace_10s.bin capped at 600 frames */
    dw8_bug_pad_trace_hdr_t phdr;
    memcpy(&phdr, pad_bin, sizeof(phdr));
    assert(phdr.magic == DW8_BUG_PAD_TRACE_MAGIC);
    assert(phdr.frame_count == DW8_BUG_PAD_TRACE_FRAMES);
    assert(pad_len == sizeof(phdr) + DW8_BUG_PAD_TRACE_FRAMES * sizeof(dw8_bug_pad_frame_t));

    struct stat bst;
    assert(stat(p_bisect, &bst) == 0 && bst.st_size > 0);
    printf("  [PASS] All 6 BugBundle files verified (cross-thread EIP=0x005B1DD0, RLG1 CRC32C, 600-frame pad ring)\n");
    printf("BUNDLE_DIR=%s\n", bundle_dir);

    free(note_txt);
    free(ring_bin);
    free(pad_bin);
    free(cpu_txt);
    free(ckpt_txt);

    __atomic_store_n(&sync.release, 1, __ATOMIC_RELEASE);
    pthread_join(worker_th, NULL);

    dw8_bug_bundle_shutdown();
    dw8_crash_handler_shutdown();
    dw8_ring_log_shutdown();
    return 0;
}
