/*
 * tests/host_atomic_file_test.c
 *
 * Zero-device host unit test suite covering all 12 cases of Phase A §7.4:
 *   1. Step 1..5 fault injection (v1 byte-identical, 0 leftover .tmp)
 *   2. fork() + SIGKILL mid-write crash safety
 *   3. 8 threads x 250 writes concurrent storm
 *   4. INI / save / SPV validator recovery
 *   5. 10-slot backup time machine (15 writes -> 10 slots, 1-byte tamper rejected,
 *      valid rollback restores + creates pre_rollback, game_running=1 blocks)
 *   6. Composite SHA-256 zero-I/O deduplication
 *   7. 60 s in-game debounce & bypass_debounce
 *   8. 12 calendar days -> daily_snapshots == 7 & total unique slots <= 17
 *   9. Orphan cleanup (*.<pid>.<tid>.<seq>.tmp, *.tmp, .staging_*, keep *.bak)
 *  10. FUSE fsync_parent_dir tolerance (EINVAL/EROFS/EACCES/EBADF ok; EIO/ENOSPC fail)
 *  11. REGENERABLE_CACHE produces NO .bak and unlinks corrupt cache
 *  12. dw8_config_ini_write_atomic single-writer mutex & -EBUSY lock
 *
 * Build with:
 *   clang -std=c11 -O1 -g -Wall -Wextra -DDW8_ATOMIC_ENABLE_FAULTS=1 \
 *     -fsanitize=address,undefined -pthread \
 *     runtime/win32/atomic_file.c runtime/win32/save_backup.c tests/host_atomic_file_test.c \
 *     -o build/wave1_wpa4/host_atomic_file_test
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "../runtime/win32/atomic_file.h"
#include "../runtime/win32/save_backup.h"

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_mock_game_running = 0;
static int64_t g_mock_clock_s = 1798372800LL; /* 2026-12-27T12:00:00Z */

static int mock_is_game_running(void) {
    return g_mock_game_running;
}

static int64_t mock_clock_fn(void) {
    return g_mock_clock_s;
}

static void assert_true(int cond, const char *msg) {
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        exit(1);
    }
}

static void make_temp_dir(char out[256], const char *tag) {
    snprintf(out, 256u, "/tmp/dw8_wpa4_%s_XXXXXX", tag);
    assert_true(mkdtemp(out) != NULL, "mkdtemp failed");
}

static int count_tmp_files(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return -1;
    int count = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        size_t len = strlen(ent->d_name);
        if (len >= 4u && strcmp(ent->d_name + len - 4u, ".tmp") == 0) count++;
    }
    closedir(d);
    return count;
}

static int count_dirs_in(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return -1;
    int count = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char full[512];
        snprintf(full, sizeof(full), "%s/%s", dir, ent->d_name);
        struct stat st;
        if (lstat(full, &st) == 0 && S_ISDIR(st.st_mode)) count++;
    }
    closedir(d);
    return count;
}

static int file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

static uint8_t *slurp_file(const char *path, size_t *out_len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return NULL;
    }
    size_t sz = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(sz + 1u);
    assert_true(buf != NULL, "malloc failed");
    size_t off = 0u;
    while (off < sz) {
        ssize_t r = read(fd, buf + off, sz - off);
        if (r <= 0) break;
        off += (size_t)r;
    }
    close(fd);
    buf[off] = '\0';
    if (out_len) *out_len = off;
    return buf;
}

static void write_raw_file(const char *path, const void *buf, size_t len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    assert_true(fd >= 0, "open raw failed");
    ssize_t w = write(fd, buf, len);
    assert_true(w == (ssize_t)len, "write raw failed");
    close(fd);
}

static void remove_dir_simple(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (!S_ISDIR(st.st_mode)) {
        unlink(path);
        return;
    }
    DIR *d = opendir(path);
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
            char child[512];
            snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
            remove_dir_simple(child);
        }
        closedir(d);
    }
    rmdir(path);
}

/* ============================================================================
 * Case 1: 5-step fault injection
 * ============================================================================ */
static void test_01_fault_injection(void) {
    char dir[256];
    make_temp_dir(dir, "t1");
    char target[512];
    snprintf(target, sizeof(target), "%s/save.dat", dir);

    const char *v1 = "DW8_SAVE_V1_0123456789ABCDEF";
    const char *v2 = "DW8_SAVE_V2_FEDCBA9876543210_LONGER";

    dw8_atomic_clear_faults();
    assert_true(dw8_atomic_write_file(target, v1, strlen(v1), DW8_ATOMIC_CRITICAL_DATA) == 0,
                "t1 seed v1 failed");

    const dw8_atomic_fault_step_t steps[] = {
        DW8_ATOMIC_FAULT_STEP1_OPEN_TMP,
        DW8_ATOMIC_FAULT_STEP2_WRITE,
        DW8_ATOMIC_FAULT_STEP3_FSYNC,
        DW8_ATOMIC_FAULT_STEP4_BAK,
        DW8_ATOMIC_FAULT_STEP5_RENAME
    };

    for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); ++i) {
        dw8_atomic_set_fault(steps[i], EIO);
        int rc = dw8_atomic_write_file(target, v2, strlen(v2), DW8_ATOMIC_CRITICAL_DATA);
        assert_true(rc == -EIO, "t1 expected -EIO fault");
        dw8_atomic_clear_faults();

        size_t len = 0u;
        uint8_t *got = slurp_file(target, &len);
        assert_true(got != NULL && len == strlen(v1) && memcmp(got, v1, len) == 0,
                    "t1 v1 content corrupted after fault");
        free(got);
        assert_true(count_tmp_files(dir) == 0, "t1 leftover .tmp file after fault");
    }

    remove_dir_simple(dir);
    printf("[PASS] Case 01: 5-step fault injection (v1 byte-identical, 0 leftover .tmp)\n");
}

/* ============================================================================
 * Case 2: fork() + SIGKILL mid-write crash safety
 * ============================================================================ */
static int g_kill_after_step = 0;
static void sigkill_hook(int step, const char *tmp_path, const char *target_path, void *ctx) {
    (void)tmp_path;
    (void)target_path;
    (void)ctx;
    if (step == g_kill_after_step) {
        kill(getpid(), SIGKILL);
    }
}

static void test_02_fork_sigkill(void) {
    char dir[256];
    make_temp_dir(dir, "t2");
    char target[512];
    char bak[520];
    snprintf(target, sizeof(target), "%s/save.dat", dir);
    snprintf(bak, sizeof(bak), "%s/save.dat.bak", dir);

    char v1[4096], v2[4096];
    memset(v1, 'A', sizeof(v1));
    memset(v2, 'B', sizeof(v2));

    for (int kill_step = 1; kill_step <= 5; ++kill_step) {
        assert_true(dw8_atomic_write_file(target, v1, sizeof(v1), DW8_ATOMIC_CRITICAL_DATA) == 0,
                    "t2 seed v1 failed");

        pid_t pid = fork();
        assert_true(pid >= 0, "t2 fork failed");
        if (pid == 0) {
            g_kill_after_step = kill_step;
            dw8_atomic_set_post_step_hook(sigkill_hook, NULL);
            (void)dw8_atomic_write_file(target, v2, sizeof(v2), DW8_ATOMIC_CRITICAL_DATA);
            _exit(0);
        }
        int status = 0;
        assert_true(waitpid(pid, &status, 0) == pid, "t2 waitpid failed");
        assert_true(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "t2 child not SIGKILLed");

        size_t len = 0u;
        uint8_t *got = slurp_file(target, &len);
        assert_true(got != NULL && len == sizeof(v1), "t2 target length invalid");
        int is_v1 = (memcmp(got, v1, sizeof(v1)) == 0);
        int is_v2 = (memcmp(got, v2, sizeof(v2)) == 0);
        assert_true(is_v1 || is_v2, "t2 torn target after SIGKILL");
        free(got);

        if (file_exists(bak)) {
            uint8_t *bgot = slurp_file(bak, &len);
            assert_true(bgot != NULL && len == sizeof(v1) && memcmp(bgot, v1, sizeof(v1)) == 0,
                        "t2 bak corrupted after SIGKILL");
            free(bgot);
        }

        /* Cleanup orphan tmp left by SIGKILLed child */
        assert_true(dw8_atomic_cleanup_dir(dir) >= 0, "t2 cleanup failed");
        assert_true(count_tmp_files(dir) == 0, "t2 leftover .tmp after cleanup");
    }

    dw8_atomic_clear_faults();
    remove_dir_simple(dir);
    printf("[PASS] Case 02: fork()+SIGKILL mid-write crash safety (steps 1..5)\n");
}

/* ============================================================================
 * Case 3: 8 threads x 250 writes storm
 * ============================================================================ */
typedef struct {
    int id;
    const char *path;
} storm_arg_t;

static void *storm_worker(void *arg) {
    storm_arg_t *a = (storm_arg_t *)arg;
    char payload[256];
    for (int i = 0; i < 250; ++i) {
        char fill = (char)('a' + (a->id % 8));
        memset(payload, fill, sizeof(payload));
        int rc = dw8_atomic_write_file(a->path, payload, sizeof(payload), DW8_ATOMIC_CRITICAL_DATA);
        assert_true(rc == 0, "t3 storm write failed");
    }
    return NULL;
}

static void test_03_multithread_storm(void) {
    char dir[256];
    make_temp_dir(dir, "t3");
    char target[512];
    snprintf(target, sizeof(target), "%s/save.dat", dir);

    pthread_t threads[8];
    storm_arg_t args[8];
    for (int i = 0; i < 8; ++i) {
        args[i].id = i;
        args[i].path = target;
        assert_true(pthread_create(&threads[i], NULL, storm_worker, &args[i]) == 0,
                    "t3 pthread_create failed");
    }
    for (int i = 0; i < 8; ++i) {
        pthread_join(threads[i], NULL);
    }

    size_t len = 0u;
    uint8_t *got = slurp_file(target, &len);
    assert_true(got != NULL && len == 256u, "t3 final file size invalid");
    uint8_t first = got[0];
    assert_true(first >= 'a' && first <= 'h', "t3 invalid fill byte");
    for (size_t i = 0; i < len; ++i) {
        assert_true(got[i] == first, "t3 torn content after storm");
    }
    free(got);
    assert_true(count_tmp_files(dir) == 0, "t3 leftover .tmp after storm");

    remove_dir_simple(dir);
    printf("[PASS] Case 03: 8 threads x 250 writes storm (0 corruption, 0 .tmp)\n");
}

/* ============================================================================
 * Case 4: INI / save / SPV validator recovery
 * ============================================================================ */
static int validate_save_magic(const void *buf, size_t len, void *ctx) {
    (void)ctx;
    return (buf && len >= 8u && memcmp(buf, "DW8SAV01", 8u) == 0) ? 1 : 0;
}

static void test_04_validator_recovery(void) {
    char dir[256];
    make_temp_dir(dir, "t4");

    /* 4a: INI recovery */
    char ini[512];
    snprintf(ini, sizeof(ini), "%s/dw8_config.ini", dir);
    const char *ini_v1 = "[DW8]\nResolution=10\n";
    const char *ini_v2 = "[DW8]\nResolution=11\n";
    assert_true(dw8_atomic_write_file(ini, ini_v1, strlen(ini_v1), DW8_ATOMIC_CRITICAL_DATA) == 0, "t4 ini v1");
    assert_true(dw8_atomic_write_file(ini, ini_v2, strlen(ini_v2), DW8_ATOMIC_CRITICAL_DATA) == 0, "t4 ini v2");
    /* Corrupt primary INI with binary garbage */
    const uint8_t garbage[] = { 0x00, 0xFF, 0x01, 0x02 };
    write_raw_file(ini, garbage, sizeof(garbage));
    uint8_t *buf = NULL;
    size_t len = 0u;
    assert_true(dw8_atomic_read_or_recover(ini, &buf, &len, DW8_ATOMIC_CRITICAL_DATA,
                                           dw8_validate_ini, NULL) == 0, "t4 ini recover failed");
    assert_true(len == strlen(ini_v1) && memcmp(buf, ini_v1, len) == 0, "t4 ini recovered wrong data");
    free(buf);

    /* 4b: Save binary recovery */
    char sav[512];
    snprintf(sav, sizeof(sav), "%s/save.dat", dir);
    const char *sav_v1 = "DW8SAV01_GOOD_V1";
    const char *sav_v2 = "DW8SAV01_GOOD_V2";
    assert_true(dw8_atomic_write_file(sav, sav_v1, strlen(sav_v1), DW8_ATOMIC_CRITICAL_DATA) == 0, "t4 sav v1");
    assert_true(dw8_atomic_write_file(sav, sav_v2, strlen(sav_v2), DW8_ATOMIC_CRITICAL_DATA) == 0, "t4 sav v2");
    /* Truncate primary save to 0 bytes */
    write_raw_file(sav, "", 0u);
    assert_true(dw8_atomic_recover_from_bak(sav, validate_save_magic, NULL) == 1, "t4 sav recover rc!=1");
    buf = slurp_file(sav, &len);
    assert_true(buf != NULL && len == strlen(sav_v1) && memcmp(buf, sav_v1, len) == 0, "t4 sav mismatch");
    free(buf);
    /* Verify .bak itself was NOT overwritten by corrupt 0-byte primary */
    char sav_bak[520];
    snprintf(sav_bak, sizeof(sav_bak), "%s.bak", sav);
    buf = slurp_file(sav_bak, &len);
    assert_true(buf != NULL && len == strlen(sav_v1) && memcmp(buf, sav_v1, len) == 0, "t4 sav .bak clobbered");
    free(buf);

    /* 4c: SPV magic validator (REGENERABLE_CACHE unlinks on corrupt) */
    char spv[512];
    snprintf(spv, sizeof(spv), "%s/shaders_v1.dw8spv", dir);
    uint32_t spv_magic = 0x56505338u;
    uint8_t spv_ok[16] = { 0 };
    memcpy(spv_ok, &spv_magic, 4u);
    assert_true(dw8_atomic_write_file(spv, spv_ok, sizeof(spv_ok), DW8_ATOMIC_REGENERABLE_CACHE) == 0, "t4 spv write");
    assert_true(dw8_atomic_read_or_recover(spv, &buf, &len, DW8_ATOMIC_REGENERABLE_CACHE,
                                           dw8_validate_magic_u32, &spv_magic) == 0, "t4 spv read ok");
    free(buf);
    write_raw_file(spv, "BAD!", 4u);
    assert_true(dw8_atomic_read_or_recover(spv, &buf, &len, DW8_ATOMIC_REGENERABLE_CACHE,
                                           dw8_validate_magic_u32, &spv_magic) < 0, "t4 spv corrupt should fail");
    assert_true(!file_exists(spv), "t4 corrupt spv should be unlinked");

    remove_dir_simple(dir);
    printf("[PASS] Case 04: INI / save / SPV validator recovery\n");
}

/* Helper to extract count of slot_id entries inside an array key in manifest JSON */
static int count_json_array_objects(const char *json, const char *array_key) {
    char needle[64];
    snprintf(needle, sizeof(needle), "\"%s\":[", array_key);
    const char *p = strstr(json, needle);
    if (!p) return -1;
    p += strlen(needle);
    int depth = 1;
    int objs = 0;
    while (*p && depth > 0) {
        if (*p == '[') depth++;
        else if (*p == ']') depth--;
        else if (*p == '{' && depth == 1) objs++;
        p++;
    }
    return objs;
}

static int find_nth_slot_id(const char *json, const char *array_key, int idx, char out[64]) {
    char needle[64];
    snprintf(needle, sizeof(needle), "\"%s\":[", array_key);
    const char *p = strstr(json, needle);
    if (!p) return 0;
    p += strlen(needle);
    int depth = 1;
    int cur = -1;
    while (*p && depth > 0) {
        if (*p == '[') depth++;
        else if (*p == ']') depth--;
        else if (*p == '{' && depth == 1) {
            cur++;
            if (cur == idx) {
                const char *k = strstr(p, "\"slot_id\":\"");
                if (!k) return 0;
                k += strlen("\"slot_id\":\"");
                size_t n = 0u;
                while (*k && *k != '"' && n + 1u < 64u) out[n++] = *k++;
                out[n] = '\0';
                return 1;
            }
        }
        p++;
    }
    return 0;
}

/* ============================================================================
 * Case 5: 10-slot rolling backup, tamper rejection, rollback + pre_rollback, lock
 * ============================================================================ */
static void test_05_backup_time_machine(void) {
    /* Sanity-check FIPS 180-4 SHA-256 vectors */
    char hex[65];
    dw8_sha256_hex("", 0u, hex);
    assert_true(strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0,
                "SHA-256 empty vector failed");
    dw8_sha256_hex("abc", 3u, hex);
    assert_true(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0,
                "SHA-256 'abc' vector failed");

    char save_dir[256], bak_root[256];
    make_temp_dir(save_dir, "t5_save");
    make_temp_dir(bak_root, "t5_bak");

    dw8_save_backup_set_root(bak_root);
    dw8_save_backup_set_clock_fn(mock_clock_fn);
    dw8_save_backup_set_game_running_fn(mock_is_game_running);
    g_mock_game_running = 0;
    g_mock_clock_s = 1798372800LL;

    char save_file[512];
    snprintf(save_file, sizeof(save_file), "%s/save.dat", save_dir);

    /* Write 15 distinct backups */
    for (int i = 0; i < 15; ++i) {
        char payload[64];
        snprintf(payload, sizeof(payload), "SAVE_VERSION_%02d_PAYLOAD", i);
        assert_true(dw8_atomic_write_file(save_file, payload, strlen(payload), DW8_ATOMIC_CRITICAL_DATA) == 0,
                    "t5 write save failed");
        g_mock_clock_s += 120;
        assert_true(dw8_save_backup_trigger(save_dir, 0, "auto") == 0, "t5 trigger failed");
    }

    char json[32768];
    int jlen = dw8_save_backup_list_json(json, sizeof(json));
    assert_true(jlen > 0, "t5 list json failed");
    assert_true(count_json_array_objects(json, "slots") == 10, "t5 expected exactly 10 rolling slots");

    /* Pick oldest retained rolling slot (version 05) and tamper 1 byte */
    char slot_old[64] = "";
    assert_true(find_nth_slot_id(json, "slots", 0, slot_old), "t5 find oldest slot failed");
    char slot_save_path[512];
    snprintf(slot_save_path, sizeof(slot_save_path), "%s/%s/save.dat", bak_root, slot_old);
    size_t slen = 0u;
    uint8_t *sbytes = slurp_file(slot_save_path, &slen);
    assert_true(sbytes != NULL && slen > 0u, "t5 read slot save failed");
    sbytes[0] ^= 0x01u;
    write_raw_file(slot_save_path, sbytes, slen);
    assert_true(dw8_save_backup_rollback(save_dir, slot_old) == -EBADMSG, "t5 tamper must be rejected");
    /* Restore the byte */
    sbytes[0] ^= 0x01u;
    write_raw_file(slot_save_path, sbytes, slen);
    char expected_old_sha[65];
    dw8_sha256_hex(sbytes, slen, expected_old_sha);
    free(sbytes);

    /* game_running=1 must hard-lock rollback with -EBUSY */
    g_mock_game_running = 1;
    assert_true(dw8_save_backup_rollback(save_dir, slot_old) == -EBUSY, "t5 running lock failed");
    g_mock_game_running = 0;

    /* Valid rollback restores byte-for-byte SHA-256 and creates pre_rollback snapshot */
    g_mock_clock_s += 120;
    assert_true(dw8_save_backup_rollback(save_dir, slot_old) == 0, "t5 valid rollback failed");
    uint8_t *restored = slurp_file(save_file, &slen);
    assert_true(restored != NULL, "t5 read restored save failed");
    char restored_sha[65];
    dw8_sha256_hex(restored, slen, restored_sha);
    free(restored);
    assert_true(strcmp(expected_old_sha, restored_sha) == 0, "t5 restored sha256 mismatch");

    jlen = dw8_save_backup_list_json(json, sizeof(json));
    assert_true(jlen > 0 && strstr(json, "pre_rollback") != NULL, "t5 pre_rollback snapshot missing");

    /* Verify DW8_SAVE_BACKUP_DISABLE=1 is a no-op */
    setenv("DW8_SAVE_BACKUP_DISABLE", "1", 1);
    write_raw_file(save_file, "DISABLED_SAVE", 13u);
    g_mock_clock_s += 120;
    assert_true(dw8_save_backup_trigger(save_dir, 1, "manual") == 0, "t5 disable trigger failed");
    char json2[32768];
    assert_true(dw8_save_backup_list_json(json2, sizeof(json2)) == jlen && strcmp(json, json2) == 0,
                "t5 disable must not modify manifest");
    unsetenv("DW8_SAVE_BACKUP_DISABLE");

    remove_dir_simple(save_dir);
    remove_dir_simple(bak_root);
    printf("[PASS] Case 05: 10-slot backup time machine (FIFO, tamper, rollback+pre_rollback, running lock)\n");
}

/* ============================================================================
 * Case 6: Composite SHA-256 zero-I/O deduplication
 * ============================================================================ */
static void test_06_composite_dedup(void) {
    char save_dir[256], bak_root[256];
    make_temp_dir(save_dir, "t6_save");
    make_temp_dir(bak_root, "t6_bak");

    dw8_save_backup_set_root(bak_root);
    dw8_save_backup_set_clock_fn(mock_clock_fn);
    g_mock_clock_s = 1798372800LL;

    char save_file[512], manifest_path[512];
    snprintf(save_file, sizeof(save_file), "%s/save.dat", save_dir);
    snprintf(manifest_path, sizeof(manifest_path), "%s/manifest.json", bak_root);
    write_raw_file(save_file, "IDENTICAL_SAVE_DATA", 19u);

    assert_true(dw8_save_backup_trigger(save_dir, 1, "manual") == 0, "t6 first trigger failed");
    struct stat st1;
    assert_true(stat(manifest_path, &st1) == 0, "t6 manifest missing");

    /* Wait slightly so mtime would differ if rewritten */
    usleep(50000);
    g_mock_clock_s += 300;
    assert_true(dw8_save_backup_trigger(save_dir, 1, "manual") == 0, "t6 dup trigger failed");

    struct stat st2;
    assert_true(stat(manifest_path, &st2) == 0, "t6 manifest missing 2");
    assert_true(st1.st_mtim.tv_sec == st2.st_mtim.tv_sec && st1.st_mtim.tv_nsec == st2.st_mtim.tv_nsec,
                "t6 dedup should not rewrite manifest");

    char json[16384];
    assert_true(dw8_save_backup_list_json(json, sizeof(json)) > 0, "t6 list failed");
    assert_true(count_json_array_objects(json, "slots") == 1, "t6 expected 1 slot after dedup");

    remove_dir_simple(save_dir);
    remove_dir_simple(bak_root);
    printf("[PASS] Case 06: Composite SHA-256 zero-I/O deduplication\n");
}

/* ============================================================================
 * Case 7: 60 s debounce & bypass_debounce
 * ============================================================================ */
static void test_07_debounce(void) {
    char save_dir[256], bak_root[256];
    make_temp_dir(save_dir, "t7_save");
    make_temp_dir(bak_root, "t7_bak");

    dw8_save_backup_set_root(bak_root);
    dw8_save_backup_set_clock_fn(mock_clock_fn);
    g_mock_clock_s = 1798372800LL;

    char save_file[512];
    snprintf(save_file, sizeof(save_file), "%s/save.dat", save_dir);

    for (int i = 0; i < 5; ++i) {
        char buf[64];
        snprintf(buf, sizeof(buf), "AUTO_TRIGGER_%d", i);
        write_raw_file(save_file, buf, strlen(buf));
        assert_true(dw8_save_backup_trigger(save_dir, 0, "auto") == 0, "t7 auto trigger failed");
        g_mock_clock_s += 10; /* total span = 40s < 60s */
    }

    char json[16384];
    assert_true(dw8_save_backup_list_json(json, sizeof(json)) > 0, "t7 list 1 failed");
    assert_true(count_json_array_objects(json, "slots") == 1, "t7 expected 1 debounced slot");

    /* bypass_debounce=1 writes immediately */
    write_raw_file(save_file, "MANUAL_BYPASS", 13u);
    assert_true(dw8_save_backup_trigger(save_dir, 1, "onPause") == 0, "t7 bypass trigger failed");
    assert_true(dw8_save_backup_list_json(json, sizeof(json)) > 0, "t7 list 2 failed");
    assert_true(count_json_array_objects(json, "slots") == 2, "t7 expected 2 slots after bypass");

    remove_dir_simple(save_dir);
    remove_dir_simple(bak_root);
    printf("[PASS] Case 07: 60 s debounce & bypass_debounce\n");
}

/* ============================================================================
 * Case 8: 12 calendar days -> daily_snapshots == 7 & total <= 17
 * ============================================================================ */
static void test_08_daily_snapshots_cap(void) {
    char save_dir[256], bak_root[256];
    make_temp_dir(save_dir, "t8_save");
    make_temp_dir(bak_root, "t8_bak");

    dw8_save_backup_set_root(bak_root);
    dw8_save_backup_set_clock_fn(mock_clock_fn);
    g_mock_clock_s = 1798372800LL; /* 2026-12-27 */

    char save_file[512];
    snprintf(save_file, sizeof(save_file), "%s/save.dat", save_dir);

    for (int d = 0; d < 12; ++d) {
        char buf[64];
        snprintf(buf, sizeof(buf), "DAY_%02d_SAVE", d);
        write_raw_file(save_file, buf, strlen(buf));
        assert_true(dw8_save_backup_trigger(save_dir, 0, "auto") == 0, "t8 day trigger failed");
        g_mock_clock_s += 86400; /* +1 calendar day */
    }

    char json[65536];
    assert_true(dw8_save_backup_list_json(json, sizeof(json)) > 0, "t8 list failed");
    int slots_n = count_json_array_objects(json, "slots");
    int daily_n = count_json_array_objects(json, "daily_snapshots");
    int dir_n = count_dirs_in(bak_root);
    assert_true(daily_n == 7, "t8 expected daily_snapshots == 7");
    assert_true(slots_n == 10, "t8 expected slots == 10");
    assert_true(dir_n <= 17, "t8 expected total retained slot dirs <= 17");

    /* Push 10 more same-day saves -> rolling slots and daily_snapshots still capped, total dirs <= 17 */
    for (int k = 0; k < 10; ++k) {
        char buf[64];
        snprintf(buf, sizeof(buf), "EXTRA_%02d_SAVE", k);
        write_raw_file(save_file, buf, strlen(buf));
        g_mock_clock_s += 120;
        assert_true(dw8_save_backup_trigger(save_dir, 0, "auto") == 0, "t8 extra trigger failed");
    }
    dir_n = count_dirs_in(bak_root);
    assert_true(dir_n <= 17, "t8 expected total retained slot dirs <= 17 after extra writes");

    remove_dir_simple(save_dir);
    remove_dir_simple(bak_root);
    printf("[PASS] Case 08: 12 calendar days -> daily_snapshots=7, slots=10, dirs=%d (<=17)\n", dir_n);
}

/* ============================================================================
 * Case 9: Orphan cleanup
 * ============================================================================ */
static void test_09_orphan_cleanup(void) {
    char dir[256];
    make_temp_dir(dir, "t9");

    char p_new[512], p_old[512], p_stage[512], p_stage_file[560], p_bak[512];
    snprintf(p_new, sizeof(p_new), "%s/save.dat.1234.5678.9.tmp", dir);
    snprintf(p_old, sizeof(p_old), "%s/save.dat.tmp", dir);
    snprintf(p_stage, sizeof(p_stage), "%s/.staging_20261227", dir);
    snprintf(p_stage_file, sizeof(p_stage_file), "%s/partial.dat", p_stage);
    snprintf(p_bak, sizeof(p_bak), "%s/save.dat.bak", dir);

    write_raw_file(p_new, "orphan1", 7u);
    write_raw_file(p_old, "orphan2", 7u);
    assert_true(mkdir(p_stage, 0755) == 0, "t9 mkdir staging failed");
    write_raw_file(p_stage_file, "partial", 7u);
    write_raw_file(p_bak, "VALID_BAK", 9u);

    int removed = dw8_atomic_cleanup_dir(dir);
    assert_true(removed == 3, "t9 expected 3 orphan items removed");
    assert_true(!file_exists(p_new), "t9 new tmp not removed");
    assert_true(!file_exists(p_old), "t9 legacy tmp not removed");
    assert_true(!file_exists(p_stage), "t9 staging dir not removed");
    assert_true(file_exists(p_bak), "t9 valid .bak MUST be preserved");

    remove_dir_simple(dir);
    printf("[PASS] Case 09: Orphan cleanup removed 3 artifacts & preserved valid .bak\n");
}

/* ============================================================================
 * Case 10: FUSE fsync_parent_dir tolerance
 * ============================================================================ */
static void test_10_fuse_tolerance(void) {
    char dir[256];
    make_temp_dir(dir, "t10");
    char target[512];
    snprintf(target, sizeof(target), "%s/fuse_test.dat", dir);

    const int tolerated[] = { EINVAL, EROFS, EACCES, EBADF };
    for (size_t i = 0; i < sizeof(tolerated) / sizeof(tolerated[0]); ++i) {
        char payload[64];
        snprintf(payload, sizeof(payload), "FUSE_TOLERATED_%zu", i);
        dw8_atomic_set_fault(DW8_ATOMIC_FAULT_STEP5_FSYNC_DIR, tolerated[i]);
        int rc = dw8_atomic_write_file(target, payload, strlen(payload), DW8_ATOMIC_CRITICAL_DATA);
        dw8_atomic_clear_faults();
        assert_true(rc == 0, "t10 expected FUSE errno to be tolerated");

        size_t len = 0u;
        uint8_t *got = slurp_file(target, &len);
        assert_true(got != NULL && len == strlen(payload) && memcmp(got, payload, len) == 0,
                    "t10 rename should have completed");
        free(got);
    }

    const int fatal[] = { EIO, ENOSPC };
    for (size_t i = 0; i < sizeof(fatal) / sizeof(fatal[0]); ++i) {
        dw8_atomic_set_fault(DW8_ATOMIC_FAULT_STEP5_FSYNC_DIR, fatal[i]);
        int rc = dw8_atomic_write_file(target, "FATAL", 5u, DW8_ATOMIC_CRITICAL_DATA);
        dw8_atomic_clear_faults();
        assert_true(rc == -fatal[i], "t10 expected EIO/ENOSPC to fail");
    }

    remove_dir_simple(dir);
    printf("[PASS] Case 10: FUSE tolerance (EINVAL/EROFS/EACCES/EBADF ok; EIO/ENOSPC fail)\n");
}

/* ============================================================================
 * Case 11: REGENERABLE_CACHE produces NO .bak
 * ============================================================================ */
static void test_11_regenerable_cache_no_bak(void) {
    char dir[256];
    make_temp_dir(dir, "t11");
    char cache[512], bak[520];
    snprintf(cache, sizeof(cache), "%s/pipeline_cache_0x1234.cache", dir);
    snprintf(bak, sizeof(bak), "%s.bak", cache);

    assert_true(dw8_atomic_write_file(cache, "CACHE_V1", 8u, DW8_ATOMIC_REGENERABLE_CACHE) == 0, "t11 v1");
    assert_true(dw8_atomic_write_file(cache, "CACHE_V2_NEW", 12u, DW8_ATOMIC_REGENERABLE_CACHE) == 0, "t11 v2");
    assert_true(!file_exists(bak), "t11 REGENERABLE_CACHE MUST NOT create .bak");

    size_t len = 0u;
    uint8_t *got = slurp_file(cache, &len);
    assert_true(got != NULL && len == 12u && memcmp(got, "CACHE_V2_NEW", 12u) == 0, "t11 content mismatch");
    free(got);

    remove_dir_simple(dir);
    printf("[PASS] Case 11: REGENERABLE_CACHE produces NO .bak\n");
}

/* ============================================================================
 * Case 12: dw8_config_ini_write_atomic single-writer mutex & -EBUSY
 * ============================================================================ */
typedef struct {
    int id;
    const char *path;
} ini_storm_arg_t;

static void *ini_storm_worker(void *arg) {
    ini_storm_arg_t *a = (ini_storm_arg_t *)arg;
    char buf[128];
    for (int i = 0; i < 100; ++i) {
        int n = snprintf(buf, sizeof(buf), "[DW8]\nResolution=%d\nThread=%d\n", 10 + (a->id % 4), a->id);
        int rc = dw8_config_ini_write_atomic(a->path, buf, (size_t)n, 0);
        assert_true(rc == 0, "t12 concurrent runtime write failed");
    }
    return NULL;
}

static void test_12_config_ini_mutex(void) {
    char dir[256];
    make_temp_dir(dir, "t12");
    char ini[512];
    snprintf(ini, sizeof(ini), "%s/dw8_config.ini", dir);

    dw8_config_set_game_running_fn(mock_is_game_running);
    g_mock_game_running = 0;

    const char *init_cfg = "[DW8]\nResolution=10\n";
    assert_true(dw8_config_ini_write_atomic(ini, init_cfg, strlen(init_cfg), 1) == 0,
                "t12 launcher write when stopped should succeed");

    g_mock_game_running = 1;
    const char *stale_cfg = "[DW8]\nResolution=99\n";
    assert_true(dw8_config_ini_write_atomic(ini, stale_cfg, strlen(stale_cfg), 1) == -EBUSY,
                "t12 launcher write while running must return -EBUSY");

    size_t len = 0u;
    uint8_t *got = slurp_file(ini, &len);
    assert_true(got != NULL && len == strlen(init_cfg) && memcmp(got, init_cfg, len) == 0,
                "t12 running config must not be overwritten");
    free(got);

    /* Concurrent runtime writes must not tear */
    pthread_t th[4];
    ini_storm_arg_t args[4];
    for (int i = 0; i < 4; ++i) {
        args[i].id = i;
        args[i].path = ini;
        assert_true(pthread_create(&th[i], NULL, ini_storm_worker, &args[i]) == 0, "t12 create");
    }
    for (int i = 0; i < 4; ++i) pthread_join(th[i], NULL);

    got = slurp_file(ini, &len);
    assert_true(got != NULL && dw8_validate_ini(got, len, NULL) == 1, "t12 final ini invalid");
    free(got);
    g_mock_game_running = 0;

    remove_dir_simple(dir);
    printf("[PASS] Case 12: dw8_config_ini_write_atomic (-EBUSY lock + multithread safety)\n");
}

int main(void) {
    printf("=== DW8 WP-A4 Host Atomic File & Save Backup Test Suite (12 cases) ===\n");
    test_01_fault_injection();
    test_02_fork_sigkill();
    test_03_multithread_storm();
    test_04_validator_recovery();
    test_05_backup_time_machine();
    test_06_composite_dedup();
    test_07_debounce();
    test_08_daily_snapshots_cap();
    test_09_orphan_cleanup();
    test_10_fuse_tolerance();
    test_11_regenerable_cache_no_bak();
    test_12_config_ini_mutex();
    printf("=== ALL 12/12 TESTS PASSED ===\n");
    return 0;
}
