/*
 * tests/host_crash_observability_test.c
 *
 * Host verification suite for WP-A6 (M1.6):
 *  - segv / abrt / abort / hang / x28_poison crash handler dumps
 *  - Watchdog SIGRTMIN+2 + all 7 exemption flags + timeout expiry
 *  - SIGKILL ring log survival + state_flag=0 & bad-CRC32C skipping
 *  - Async hitches.jsonl (<=350 ms background flush, -1 temps, DEGRADED)
 *  - Telemetry EACCES honest degradation (warn once, -1.0f sentinel, ANDROID_API push)
 *  - End-to-end symbolize_crash.py on real crash_<ts>.txt & dw8_ring.log
 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>

#include "../runtime/core/cpu.h"
#include "../runtime/debug/dw8_crash_handler.h"
#include "../runtime/debug/dw8_ring_log.h"
#include "../runtime/sched/dw8_telemetry.h"

/* Verify CPU 160-byte prefix offsets match dw8_crash_handler.c's dw8_cpu_view_t */
typedef struct {
    union { uint64_t eax_slot; uint32_t eax; };
    union { uint64_t ecx_slot; uint32_t ecx; };
    union { uint64_t edx_slot; uint32_t edx; };
    union { uint64_t ebx_slot; uint32_t ebx; };
    union { uint64_t esp_slot; uint32_t esp; };
    union { uint64_t ebp_slot; uint32_t ebp; };
    union { uint64_t esi_slot; uint32_t esi; };
    union { uint64_t edi_slot; uint32_t edi; };
    uint32_t eip;
    uint32_t df;
    uint32_t eflags_cache;
    int32_t  fpu_top;
    uint32_t fpu_sw;
    uint32_t fs_base;
    uint16_t fpu_cw_xor;
    uint16_t fpu_tw;
    uint32_t mxcsr_xor;
    union {
        double st[8];
        double fpu_st[8];
    };
} test_cpu_view_t;

_Static_assert(offsetof(CPU, ecx) - offsetof(CPU, eax) == 8u, "8B GPR isolation");
_Static_assert(offsetof(CPU, eax) == offsetof(test_cpu_view_t, eax), "eax offset");
_Static_assert(offsetof(CPU, ecx) == offsetof(test_cpu_view_t, ecx), "ecx offset");
_Static_assert(offsetof(CPU, edx) == offsetof(test_cpu_view_t, edx), "edx offset");
_Static_assert(offsetof(CPU, ebx) == offsetof(test_cpu_view_t, ebx), "ebx offset");
_Static_assert(offsetof(CPU, esp) == offsetof(test_cpu_view_t, esp), "esp offset");
_Static_assert(offsetof(CPU, ebp) == offsetof(test_cpu_view_t, ebp), "ebp offset");
_Static_assert(offsetof(CPU, esi) == offsetof(test_cpu_view_t, esi), "esi offset");
_Static_assert(offsetof(CPU, edi) == offsetof(test_cpu_view_t, edi), "edi offset");
_Static_assert(offsetof(CPU, eip) == offsetof(test_cpu_view_t, eip), "eip offset");
_Static_assert(offsetof(CPU, df) == offsetof(test_cpu_view_t, df), "df offset");
_Static_assert(offsetof(CPU, eflags_cache) == offsetof(test_cpu_view_t, eflags_cache), "eflags_cache offset");
_Static_assert(offsetof(CPU, fpu_top) == offsetof(test_cpu_view_t, fpu_top), "fpu_top offset");
_Static_assert(offsetof(CPU, fpu_sw) == offsetof(test_cpu_view_t, fpu_sw), "fpu_sw offset");
_Static_assert(offsetof(CPU, fs_base) == offsetof(test_cpu_view_t, fs_base), "fs_base offset");
_Static_assert(offsetof(CPU, fpu_cw_xor) == offsetof(test_cpu_view_t, fpu_cw_xor), "fpu_cw_xor offset");
_Static_assert(offsetof(CPU, fpu_tw) == offsetof(test_cpu_view_t, fpu_tw), "fpu_tw offset");
_Static_assert(offsetof(CPU, mxcsr_xor) == offsetof(test_cpu_view_t, mxcsr_xor), "mxcsr_xor offset");
_Static_assert(offsetof(CPU, st) == offsetof(test_cpu_view_t, st), "st offset");
_Static_assert(sizeof(test_cpu_view_t) == 160u, "test_cpu_view_t 160 B");
_Static_assert(offsetof(CPU, xmm) == sizeof(test_cpu_view_t), "xmm follows 160 B prefix");
_Static_assert(sizeof(CPU) <= 512u, "CPU <= 512 B");
_Static_assert(sizeof(dw8_ring_header_t) == 64u, "ring header 64 B");
_Static_assert(sizeof(dw8_ring_rec_hdr_t) == 20u, "ring rec header 20 B");

static char *read_file_all(const char *path, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz < 0) {
        fclose(fp);
        return NULL;
    }
    char *buf = (char *)malloc((size_t)sz + 1u);
    assert(buf != NULL);
    size_t nr = fread(buf, 1u, (size_t)sz, fp);
    fclose(fp);
    buf[nr] = '\0';
    if (out_len) *out_len = nr;
    return buf;
}

static char *find_first_file_with_prefix(const char *dir, const char *prefix) {
    DIR *d = opendir(dir);
    if (!d) return NULL;
    struct dirent *ent;
    size_t plen = strlen(prefix);
    while ((ent = readdir(d)) != NULL) {
        if (strncmp(ent->d_name, prefix, plen) == 0) {
            size_t n = strlen(dir) + 1u + strlen(ent->d_name) + 1u;
            char *p = (char *)malloc(n);
            snprintf(p, n, "%s/%s", dir, ent->d_name);
            closedir(d);
            return p;
        }
    }
    closedir(d);
    return NULL;
}

static void sleep_ms(uint32_t ms) {
    struct timespec ts = { (time_t)(ms / 1000u), (long)((ms % 1000u) * 1000000u) };
    nanosleep(&ts, NULL);
}

static void make_subdir(char *out, size_t cap, const char *base, const char *name) {
    snprintf(out, cap, "%s/%s", base, name);
    mkdir(out, 0755);
}

static void test_crash_inject_mode(const char *base_dir, const char *mode, int expect_sig, const char *expect_prefix) {
    char dir[512];
    make_subdir(dir, sizeof(dir), base_dir, mode);

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        static uint8_t fake_guest[4096];
        CPU cpu;
        memset(&cpu, 0, sizeof(cpu));
        cpu.eax = 0x11223344u;
        cpu.edi = 0x55667788u;
        cpu.eip = 0x00746530u;
        cpu.eflags_cache = (1u << 0) | (1u << 7); /* CF=1, ZF=0, SF=1, OF=0 */
        cpu.fpu_top = 3;

        struct { uint32_t a, b, c, d; } bc[2] = {
            { 0x00010201u, 0x80000001u, 0x12345678u, 0x9abcdef0u },
            { 0x00010202u, 0x40000002u, 0x11112222u, 0x33334444u }
        };

        assert(dw8_crash_handler_init(dir, "0123456789abcdef0123456789abcdef01234567") == 0);
        dw8_crash_register_own_thread("DW8_TestMain");
        dw8_crash_set_guest_mem_base(fake_guest);
        dw8_crash_set_telemetry_source_str("DEGRADED");
        dw8_crash_set_active_cpu(&cpu);
        dw8_crash_update_game_snapshot(42u, 0x10002000u, 0x10003000u);
        dw8_crash_record_vfs_open(0x00000123u);
        dw8_crash_record_gfx_op(0x10u, 0x20u, 0x30u);
        dw8_crash_register_vk_breadcrumbs(bc, 2u, NULL, 0u);

        (void)dw8_crash_inject(mode);
        dw8_crash_handler_shutdown();
        _exit(0);
    }

    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    if (expect_sig > 0) {
        assert(WIFSIGNALED(status));
        assert(WTERMSIG(status) == expect_sig);
    } else {
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }

    char *dump_path = find_first_file_with_prefix(dir, expect_prefix);
    assert(dump_path != NULL);
    char *content = read_file_all(dump_path, NULL);
    assert(content != NULL);

    assert(strstr(content, "build_id=0123456789abcdef0123456789abcdef01234567") != NULL);
    assert(strstr(content, "thread_name=DW8_TestMain") != NULL);
    assert(strstr(content, "telemetry_source=DEGRADED") != NULL);
    assert(strstr(content, "x28_is_guest_base=0") != NULL);
    assert(strstr(content, "eax=0x11223344") != NULL);
    assert(strstr(content, "edi=0x55667788") != NULL);
    assert(strstr(content, "eip=0x00746530") != NULL);
    assert(strstr(content, "flags=1010") != NULL);
    assert(strstr(content, "game_snapshot: frame=42 world_va=0x10002000 col_va=0x10003000") != NULL);
    assert(strstr(content, "vfs_recent(1): 0x00000123") != NULL);
    assert(strstr(content, "op=0x00000010 a0=0x00000020 a1=0x00000030") != NULL);
    assert(strstr(content, "vk_breadcrumbs:") != NULL);
    assert(strstr(content, "backtrace:") != NULL);

    if (strcmp(mode, "segv") == 0) {
        assert(strstr(content, "si_addr=0x00000000dead0010") != NULL);
    }

    /* Run symbolize_crash.py end-to-end on real segv dump */
    if (strcmp(mode, "segv") == 0) {
        char cmd[1024];
        snprintf(cmd, sizeof(cmd),
                 "python3 tools/debug/symbolize_crash.py \"%s\" --json > \"%s/sym.json\"",
                 dump_path, dir);
        int rc = system(cmd);
        assert(rc == 0);
        char jpath[600];
        snprintf(jpath, sizeof(jpath), "%s/sym.json", dir);
        char *jbuf = read_file_all(jpath, NULL);
        assert(jbuf != NULL);
        assert(strstr(jbuf, "\"x28_is_guest_base\": 0") != NULL);
        assert(strstr(jbuf, "\"signal\": 11") != NULL);
        free(jbuf);
    }

    free(content);
    free(dump_path);
    printf("  [PASS] crash inject mode=%s (sig=%d)\n", mode, expect_sig);
}

static void test_watchdog_exemptions_and_expiry(const char *base_dir) {
    char dir[512];
    make_subdir(dir, sizeof(dir), base_dir, "watchdog");

    int sig = dw8_watchdog_signum();
    assert(sig == SIGRTMIN + 2);
    assert(sig <= SIGRTMAX);

    assert(dw8_crash_handler_init(dir, "wdbuild0001") == 0);
    dw8_crash_register_own_thread("DW8_WDMain");

    /* Check all 7 flags individually */
    const uint32_t all7[7] = {
        DW8_WD_EXEMPT_PAUSED,
        DW8_WD_EXEMPT_SURFACE_LOST,
        DW8_WD_EXEMPT_VFS_EXTRACT,
        DW8_WD_EXEMPT_PSO_PREWARM,
        DW8_WD_EXEMPT_FMV_PLAYING,
        DW8_WD_EXEMPT_SAVE_IO,
        DW8_WD_EXEMPT_DRS_RESIZE
    };
    for (int i = 0; i < 7; ++i) {
        dw8_watchdog_set_exempt(all7[i], 1);
        assert(dw8_watchdog_get_effective_exempt() == all7[i]);
        dw8_watchdog_set_exempt(all7[i], 0);
        assert(dw8_watchdog_get_effective_exempt() == 0u);
    }

    /* Shorten the 3 capped exemptions to 60 ms */
    dw8_watchdog_set_exempt_cap_ms_for_test(DW8_WD_EXEMPT_PSO_PREWARM, 60ull);
    dw8_watchdog_set_exempt_cap_ms_for_test(DW8_WD_EXEMPT_SAVE_IO, 60ull);
    dw8_watchdog_set_exempt_cap_ms_for_test(DW8_WD_EXEMPT_DRS_RESIZE, 60ull);

    uint32_t capped = DW8_WD_EXEMPT_PSO_PREWARM | DW8_WD_EXEMPT_SAVE_IO | DW8_WD_EXEMPT_DRS_RESIZE;
    uint32_t uncapped = DW8_WD_EXEMPT_PAUSED | DW8_WD_EXEMPT_SURFACE_LOST |
                        DW8_WD_EXEMPT_VFS_EXTRACT | DW8_WD_EXEMPT_FMV_PLAYING;
    dw8_watchdog_set_exempt(capped | uncapped, 1);
    assert(dw8_watchdog_get_effective_exempt() == (capped | uncapped));
    sleep_ms(100);
    /* Only uncapped flags remain effective */
    assert(dw8_watchdog_get_effective_exempt() == uncapped);
    dw8_watchdog_set_exempt(uncapped | capped, 0);
    assert(dw8_watchdog_get_effective_exempt() == 0u);

    /* Real watchdog thread triggers hang_<ts>.txt after SAVE_IO cap expires */
    dw8_watchdog_heartbeat(DW8_WD_SLOT_MAIN);
    dw8_watchdog_set_exempt(DW8_WD_EXEMPT_SAVE_IO, 1);
    assert(dw8_watchdog_start(30u, 80u) == 0);
    sleep_ms(40);
    /* Still exempt right now -> no hang dump yet */
    assert(find_first_file_with_prefix(dir, "hang_") == NULL);

    /* Wait past cap (60ms) + stall (80ms) + poll (30ms) */
    sleep_ms(220);
    char *hang_path = find_first_file_with_prefix(dir, "hang_");
    assert(hang_path != NULL);
    free(hang_path);

    dw8_watchdog_set_exempt(DW8_WD_EXEMPT_SAVE_IO, 0);
    dw8_watchdog_set_exempt_cap_ms_for_test(DW8_WD_EXEMPT_PSO_PREWARM, 0ull);
    dw8_watchdog_set_exempt_cap_ms_for_test(DW8_WD_EXEMPT_SAVE_IO, 0ull);
    dw8_watchdog_set_exempt_cap_ms_for_test(DW8_WD_EXEMPT_DRS_RESIZE, 0ull);
    dw8_crash_handler_shutdown();
    printf("  [PASS] watchdog SIGRTMIN+2 (%d), 7 exemptions, cap expiry & live hang dump\n", sig);
}

static void test_ring_log_sigkill_and_truncation(const char *base_dir) {
    char dir[512];
    make_subdir(dir, sizeof(dir), base_dir, "ring");
    char ring_path[640];
    snprintf(ring_path, sizeof(ring_path), "%s/dw8_ring.log", dir);

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        assert(dw8_ring_log_init(dir) == 0);
        assert(dw8_ring_log_write("BOOT", "MARKER_1_OK", 11) == 0);
        assert(dw8_ring_log_write("FRAME", "HALF_RESERVED", 13) == 0);
        assert(dw8_ring_log_write("FRAME", "CORRUPT_CRC", 11) == 0);
        assert(dw8_ring_log_write("END", "MARKER_2_SURVIVED", 17) == 0);

        /* Deliberately corrupt record 2 (state_flag=0) and record 3 (bad CRC) */
        int fd = open(ring_path, O_RDWR);
        assert(fd >= 0);
        uint8_t *m = (uint8_t *)mmap(NULL, DW8_RING_LOG_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        assert(m != MAP_FAILED);

        size_t pos = DW8_RING_HEADER_BYTES;
        dw8_ring_rec_hdr_t *r1 = (dw8_ring_rec_hdr_t *)(m + pos);
        pos += r1->rec_len;
        dw8_ring_rec_hdr_t *r2 = (dw8_ring_rec_hdr_t *)(m + pos);
        r2->state_flag = DW8_RING_REC_RESERVED;
        pos += r2->rec_len;
        dw8_ring_rec_hdr_t *r3 = (dw8_ring_rec_hdr_t *)(m + pos);
        r3->payload_crc32c ^= 0xA5A55A5Au;

        /* Sudden SIGKILL (no msync, no clean shutdown) */
        kill(getpid(), SIGKILL);
        _exit(99);
    }

    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);

    struct stat st;
    assert(stat(ring_path, &st) == 0);
    assert((uint64_t)st.st_size == DW8_RING_LOG_BYTES);

    char cmd[1024];
    snprintf(cmd, sizeof(cmd),
             "python3 tools/debug/symbolize_crash.py --ring-log \"%s\" --json > \"%s/ring.json\"",
             ring_path, dir);
    assert(system(cmd) == 0);

    char jpath[600];
    snprintf(jpath, sizeof(jpath), "%s/ring.json", dir);
    char *jbuf = read_file_all(jpath, NULL);
    assert(jbuf != NULL);
    assert(strstr(jbuf, "BOOT:MARKER_1_OK") != NULL);
    assert(strstr(jbuf, "END:MARKER_2_SURVIVED") != NULL);
    assert(strstr(jbuf, "[truncated_record seq=2 ") != NULL);
    assert(strstr(jbuf, "[truncated_record seq=3 ") != NULL);
    assert(strstr(jbuf, "\"truncated_count\": 2") != NULL);
    free(jbuf);
    printf("  [PASS] SIGKILL ring log survival + state_flag=0 & bad-CRC32C skipping\n");
}

static void test_async_hitches_jsonl(const char *base_dir) {
    char dir[512];
    make_subdir(dir, sizeof(dir), base_dir, "hitches");
    char hpath[640];
    snprintf(hpath, sizeof(hpath), "%s/hitches.jsonl", dir);

    assert(dw8_ring_log_init(dir) == 0);

    dw8_hitch_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.ts_ns = 987654321ull;
    ev.frame = 123u;
    ev.dt_ms = 75.0f;
    ev.world_va = 0x10100000u;
    ev.col_va = 0x10200000u;
    ev.fdraws = 55u;
    ev.pso_misses_delta = 2u;
    ev.vfs_bytes_delta = 4096u;
    ev.drs_level = 1;
    ev.gpu_temp_mc = -1;
    ev.bat_temp_mc = -1;
    ev.telemetry_source = (uint8_t)DW8_TEL_SRC_DEGRADED;

    dw8_hitch_record(&ev);

    /* Confirm render thread did NOT synchronously create hitches.jsonl */
    struct stat st;
    assert(stat(hpath, &st) != 0);

    /* Wait <= 350 ms for background flusher (250 ms cadence) */
    sleep_ms(350);
    char *content = read_file_all(hpath, NULL);
    assert(content != NULL);
    assert(strstr(content, "\"frame\":123") != NULL);
    assert(strstr(content, "\"dt_ms\":75.000") != NULL);
    assert(strstr(content, "\"gpu_temp_mc\":-1") != NULL);
    assert(strstr(content, "\"bat_temp_mc\":-1") != NULL);
    assert(strstr(content, "\"telemetry_source\":\"DEGRADED\"") != NULL);
    free(content);

    dw8_ring_log_shutdown();
    printf("  [PASS] async hitches.jsonl (zero render syscall, <=350ms, -1 temps, DEGRADED)\n");
}

static int count_substr(const char *hay, const char *needle) {
    int cnt = 0;
    size_t nlen = strlen(needle);
    const char *p = hay;
    while ((p = strstr(p, needle)) != NULL) {
        cnt++;
        p += nlen;
    }
    return cnt;
}

static void test_telemetry_eacces_degradation(const char *base_dir) {
    char err_path[512];
    snprintf(err_path, sizeof(err_path), "%s/tel_stderr.txt", base_dir);

    int saved_err = dup(STDERR_FILENO);
    int efd = open(err_path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    assert(saved_err >= 0 && efd >= 0);
    fflush(stderr);
    dup2(efd, STDERR_FILENO);
    close(efd);

    dw8_telemetry_shutdown();
    dw8_telemetry_reset_eacces_warn_for_test();
    dw8_telemetry_set_force_eacces_for_test(1);

    dw8_telemetry_snapshot_t s1, s2;
    assert(dw8_telemetry_poll_once(&s1) == 0);
    assert(dw8_telemetry_poll_once(&s2) == 0);

    fflush(stderr);
    dup2(saved_err, STDERR_FILENO);
    close(saved_err);

    assert(s1.telemetry_valid == 0);
    assert(s1.telemetry_source == DW8_TEL_SRC_DEGRADED);
    assert(s1.battery_temp_c == -1.0f);
    assert(s1.skin_max_c == -1.0f);
    assert(s1.soc_ap_c == -1.0f);

    char summary[256];
    dw8_telemetry_format_summary(&s1, summary, sizeof(summary));
    assert(strstr(summary, "Src=DEGRADED") != NULL);
    assert(strstr(summary, "DEGRADED/UNKNOWN") != NULL);
    assert(strstr(summary, "NORMAL") == NULL);

    char *err_log = read_file_all(err_path, NULL);
    assert(err_log != NULL);
    int warn_cnt = count_substr(err_log, "WARN: sysfs EACCES/EPERM");
    assert(warn_cnt == 1);
    free(err_log);

    /* Now push Android BatteryManager fallback -> transitions to ANDROID_API */
    dw8_telemetry_push_android_battery(335, 1, 1);
    dw8_telemetry_snapshot_t s3;
    assert(dw8_telemetry_poll_once(&s3) == 0);
    assert(s3.telemetry_valid == 1);
    assert(s3.telemetry_source == DW8_TEL_SRC_ANDROID_API);
    assert(s3.battery_temp_c > 33.4f && s3.battery_temp_c < 33.6f);
    assert(s3.bypass_charging == 1);

    dw8_telemetry_set_force_eacces_for_test(0);
    dw8_telemetry_shutdown();
    printf("  [PASS] telemetry EACCES degradation (warn once=%d, DEGRADED, -1.0f, ANDROID_API)\n", warn_cnt);
}

static void test_disable_env_flags(const char *base_dir) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        setenv("DW8_CRASH_HANDLER_DISABLE", "1", 1);
        setenv("DW8_WATCHDOG_DISABLE", "1", 1);
        setenv("DW8_RING_LOG_DISABLE", "1", 1);
        char dir[512];
        make_subdir(dir, sizeof(dir), base_dir, "disabled");
        assert(dw8_crash_handler_init(dir, "x") == 0);
        assert(dw8_watchdog_start(50u, 100u) == 0);
        assert(dw8_ring_log_init(dir) == 0);
        assert(dw8_ring_log_write("TAG", "NOOP", 4) == 0);
        dw8_ring_log_shutdown();
        dw8_crash_handler_shutdown();
        char rp[640];
        snprintf(rp, sizeof(rp), "%s/dw8_ring.log", dir);
        struct stat st;
        assert(stat(rp, &st) != 0);
        _exit(0);
    }
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    printf("  [PASS] disable env vars respected\n");
}

int main(void) {
    char tmpl[] = "/tmp/dw8_wpa6_test_XXXXXX";
    char *base = mkdtemp(tmpl);
    assert(base != NULL);
    printf("Running WP-A6 host crash/observability tests in %s\n", base);

    test_crash_inject_mode(base, "segv", SIGSEGV, "crash_");
    test_crash_inject_mode(base, "abrt", SIGABRT, "crash_");
    test_crash_inject_mode(base, "abort", SIGABRT, "crash_");
    test_crash_inject_mode(base, "hang", 0, "hang_");
    test_crash_inject_mode(base, "x28_poison", SIGSEGV, "crash_");
    test_watchdog_exemptions_and_expiry(base);
    test_ring_log_sigkill_and_truncation(base);
    test_async_hitches_jsonl(base);
    test_telemetry_eacces_degradation(base);
    test_disable_env_flags(base);

    printf("ALL WP-A6 HOST OBSERVABILITY TESTS PASSED!\n");
    return 0;
}
