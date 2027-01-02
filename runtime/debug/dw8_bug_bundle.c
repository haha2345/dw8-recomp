/*
 * runtime/debug/dw8_bug_bundle.c
 *
 * Pure-C11, non-x28 Layer-0 BugBundle snapshot packer + single-ODR definition
 * site for host-side AArch64 x28 boundary trampolines (P-01 / B-01 / M-01).
 */
#ifdef DW8_USE_FIXED_X28
#error "Must compile dw8_bug_bundle.c without -ffixed-x28"
#endif

#define _GNU_SOURCE
#define DW8_DEFINE_HOST_X28_TRAMPOLINES 1

#include "dw8_bug_bundle.h"
#include "dw8_crash_handler.h"
#include "dw8_ring_log.h"
#include "x28_boundary.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifndef DW8_TEST_AUTOMATION
#define DW8_TEST_AUTOMATION 0
#endif

#define DW8_BUG_RING_TAIL_MAX_BYTES   (256u * 1024u)
#define DW8_BUG_CHECKPOINT_MAX_BYTES  (4u * 1024u * 1024u)
#define DW8_BUG_DEFAULT_COOLDOWN_MS   1000u

static int                             g_bb_inited = 0;
static char                            g_bb_diag_dir[512];
static char                            g_bb_save_dir[512];
static char                            g_bb_last_dir[640];
static uint32_t                        g_bb_capture_count = 0u;
static uint32_t                        g_bb_bundle_seq = 0u;
static int                             g_bb_capture_busy = 0;
static uint64_t                        g_bb_cooldown_ns = (uint64_t)DW8_BUG_DEFAULT_COOLDOWN_MS * 1000000ull;
static uint64_t                        g_bb_last_chord_ns = 0ull;
static uint32_t                        g_bb_prev_xbtns = 0u;

static pthread_mutex_t                 g_bb_cfg_mtx = PTHREAD_MUTEX_INITIALIZER;

/* Lock-free 600-frame pad ring */
static dw8_bug_pad_frame_t             g_pad_ring[DW8_BUG_PAD_TRACE_FRAMES];
static uint64_t                        g_pad_slot_seq[DW8_BUG_PAD_TRACE_FRAMES];
static uint64_t                        g_pad_write_seq = 0ull;

/* Optional pure-C callback slots (B-01) */
static dw8_bug_bundle_frame_bisect_fn  g_frame_bisect_cb = NULL;
static int                             g_frame_bisect_x28 = 0;
static dw8_bug_bundle_stub_summary_fn  g_stub_summary_cb = NULL;
static int                             g_stub_summary_x28 = 0;

static uint64_t bb_mono_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0ull;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint64_t bb_realtime_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return bb_mono_ns() / 1000000ull;
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000L);
}

static int bb_mkdir_p(const char *path) {
    if (!path || !path[0]) return -1;
    char tmp[640];
    size_t len = strlen(path);
    if (len >= sizeof(tmp)) return -1;
    memcpy(tmp, path, len + 1u);
    for (size_t i = 1u; i < len; ++i) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            (void)mkdir(tmp, 0755);
            tmp[i] = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
    return 0;
}

static int bb_write_file_atomic(const char *dst_path, const void *data, size_t len) {
    char tmp_path[700];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", dst_path);
    if (n <= 0 || (size_t)n >= sizeof(tmp_path)) return -1;
    int fd = open(tmp_path, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    const uint8_t *p = (const uint8_t *)data;
    size_t rem = len;
    while (rem > 0u) {
        ssize_t nw = write(fd, p, rem);
        if (nw < 0) {
            if (errno == EINTR) continue;
            close(fd);
            (void)unlink(tmp_path);
            return -1;
        }
        p += (size_t)nw;
        rem -= (size_t)nw;
    }
    (void)fsync(fd);
    close(fd);
    if (rename(tmp_path, dst_path) != 0) {
        (void)unlink(tmp_path);
        return -1;
    }
    return 0;
}

static void bb_json_escape(const char *src, char *dst, size_t dst_cap) {
    if (!dst || dst_cap == 0u) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t w = 0u;
    for (size_t i = 0u; src[i] != '\0' && w + 2u < dst_cap; ++i) {
        unsigned char ch = (unsigned char)src[i];
        if (ch == '"' || ch == '\\') {
            if (w + 3u >= dst_cap) break;
            dst[w++] = '\\';
            dst[w++] = (char)ch;
        } else if (ch == '\n') {
            if (w + 3u >= dst_cap) break;
            dst[w++] = '\\';
            dst[w++] = 'n';
        } else if (ch == '\r') {
            if (w + 3u >= dst_cap) break;
            dst[w++] = '\\';
            dst[w++] = 'r';
        } else if (ch == '\t') {
            if (w + 3u >= dst_cap) break;
            dst[w++] = '\\';
            dst[w++] = 't';
        } else if (ch >= 0x20u) {
            dst[w++] = (char)ch;
        }
    }
    dst[w] = '\0';
}

int dw8_bug_bundle_init(const char *diag_dir) {
    if (!diag_dir || !diag_dir[0]) return -1;
    if (bb_mkdir_p(diag_dir) != 0) return -1;

    pthread_mutex_lock(&g_bb_cfg_mtx);
    size_t dlen = strlen(diag_dir);
    if (dlen >= sizeof(g_bb_diag_dir)) {
        pthread_mutex_unlock(&g_bb_cfg_mtx);
        return -1;
    }
    memcpy(g_bb_diag_dir, diag_dir, dlen + 1u);
    while (dlen > 1u && g_bb_diag_dir[dlen - 1u] == '/') {
        g_bb_diag_dir[--dlen] = '\0';
    }

    for (uint32_t i = 0u; i < DW8_BUG_PAD_TRACE_FRAMES; ++i) {
        __atomic_store_n(&g_pad_slot_seq[i], 0ull, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&g_pad_write_seq, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_bb_prev_xbtns, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_bb_last_chord_ns, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_bb_capture_count, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_bb_capture_busy, 0, __ATOMIC_RELEASE);
    g_bb_last_dir[0] = '\0';

    const char *save_env = getenv("DW8_BUG_SAVE_DIR");
    if (save_env && save_env[0] && strlen(save_env) < sizeof(g_bb_save_dir)) {
        strcpy(g_bb_save_dir, save_env);
    }

    __atomic_store_n(&g_bb_inited, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_bb_cfg_mtx);
    return 0;
}

void dw8_bug_bundle_shutdown(void) {
    pthread_mutex_lock(&g_bb_cfg_mtx);
    __atomic_store_n(&g_bb_inited, 0, __ATOMIC_RELEASE);
    g_frame_bisect_cb = NULL;
    g_stub_summary_cb = NULL;
    pthread_mutex_unlock(&g_bb_cfg_mtx);
}

void dw8_bug_bundle_set_save_dir(const char *save_dir) {
    pthread_mutex_lock(&g_bb_cfg_mtx);
    if (save_dir && save_dir[0] && strlen(save_dir) < sizeof(g_bb_save_dir)) {
        strcpy(g_bb_save_dir, save_dir);
    } else {
        g_bb_save_dir[0] = '\0';
    }
    pthread_mutex_unlock(&g_bb_cfg_mtx);
}

void dw8_bug_bundle_set_cooldown_ms(uint32_t cooldown_ms) {
    __atomic_store_n(&g_bb_cooldown_ns, (uint64_t)cooldown_ms * 1000000ull, __ATOMIC_RELEASE);
}

void dw8_bug_bundle_register_frame_bisect_cb(dw8_bug_bundle_frame_bisect_fn cb,
                                             int callee_uses_fixed_x28) {
    pthread_mutex_lock(&g_bb_cfg_mtx);
    g_frame_bisect_x28 = callee_uses_fixed_x28 ? 1 : 0;
    __atomic_store_n(&g_frame_bisect_cb, cb, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_bb_cfg_mtx);
}

void dw8_bug_bundle_register_stub_summary_cb(dw8_bug_bundle_stub_summary_fn cb,
                                             int callee_uses_fixed_x28) {
    pthread_mutex_lock(&g_bb_cfg_mtx);
    g_stub_summary_x28 = callee_uses_fixed_x28 ? 1 : 0;
    __atomic_store_n(&g_stub_summary_cb, cb, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_bb_cfg_mtx);
}

void dw8_bug_bundle_record_pad_frame(uint32_t xbtns,
                                     int16_t lx, int16_t ly,
                                     int16_t rx, int16_t ry,
                                     int16_t lt, int16_t rt,
                                     uint32_t pov) {
    if (!__atomic_load_n(&g_bb_inited, __ATOMIC_ACQUIRE)) return;

    uint64_t now_ns = bb_mono_ns();
    uint64_t seq = __atomic_fetch_add(&g_pad_write_seq, 1ull, __ATOMIC_RELAXED);
    uint32_t slot = (uint32_t)(seq % DW8_BUG_PAD_TRACE_FRAMES);

    dw8_bug_pad_frame_t ev;
    ev.ts_mono_ns = now_ns;
    ev.seq = (uint32_t)(seq + 1ull);
    ev.xbtns = xbtns;
    ev.lx = lx;
    ev.ly = ly;
    ev.rx = rx;
    ev.ry = ry;
    ev.lt = lt;
    ev.rt = rt;
    ev.pov = pov;

    g_pad_ring[slot] = ev;
    __atomic_store_n(&g_pad_slot_seq[slot], seq + 1ull, __ATOMIC_RELEASE);

    /* Rising-edge detection on L3 + R3 chord */
    uint32_t prev = __atomic_exchange_n(&g_bb_prev_xbtns, xbtns, __ATOMIC_ACQ_REL);
    int was_chord = ((prev & DW8_BUG_XBTN_L3_R3) == DW8_BUG_XBTN_L3_R3);
    int is_chord = ((xbtns & DW8_BUG_XBTN_L3_R3) == DW8_BUG_XBTN_L3_R3);
    if (is_chord && !was_chord) {
        uint64_t cd = __atomic_load_n(&g_bb_cooldown_ns, __ATOMIC_ACQUIRE);
        uint64_t last = __atomic_load_n(&g_bb_last_chord_ns, __ATOMIC_ACQUIRE);
        if (last == 0ull || now_ns <= last || (now_ns - last) >= cd) {
            if (__atomic_compare_exchange_n(&g_bb_last_chord_ns, &last, now_ns, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                (void)dw8_bug_bundle_capture("visual_artifact",
                                             "In-game L3+R3 human blackbox snapshot",
                                             NULL, 0u);
            }
        }
    }
}

static uint32_t write_input_trace_file(const char *dst_path) {
    uint64_t head = __atomic_load_n(&g_pad_write_seq, __ATOMIC_ACQUIRE);
    uint64_t count64 = (head < DW8_BUG_PAD_TRACE_FRAMES) ? head : DW8_BUG_PAD_TRACE_FRAMES;
    uint64_t start_seq = head - count64;

    size_t total_bytes = sizeof(dw8_bug_pad_trace_hdr_t) +
                         (size_t)count64 * sizeof(dw8_bug_pad_frame_t);
    uint8_t *buf = (uint8_t *)malloc(total_bytes);
    if (!buf) return 0u;

    dw8_bug_pad_frame_t *out_frames = (dw8_bug_pad_frame_t *)(buf + sizeof(dw8_bug_pad_trace_hdr_t));
    uint32_t actual = 0u;
    for (uint64_t s = start_seq; s < head; ++s) {
        uint32_t slot = (uint32_t)(s % DW8_BUG_PAD_TRACE_FRAMES);
        uint64_t committed = __atomic_load_n(&g_pad_slot_seq[slot], __ATOMIC_ACQUIRE);
        if (committed == s + 1ull) {
            out_frames[actual++] = g_pad_ring[slot];
        }
    }

    dw8_bug_pad_trace_hdr_t hdr;
    hdr.magic = DW8_BUG_PAD_TRACE_MAGIC;
    hdr.version = DW8_BUG_PAD_TRACE_VERSION;
    hdr.frame_count = actual;
    hdr.frame_bytes = (uint32_t)sizeof(dw8_bug_pad_frame_t);
    memcpy(buf, &hdr, sizeof(hdr));

    size_t write_bytes = sizeof(hdr) + (size_t)actual * sizeof(dw8_bug_pad_frame_t);
    (void)bb_write_file_atomic(dst_path, buf, write_bytes);
    free(buf);
    return actual;
}

static int is_main_thread_name(const char *name) {
    if (!name || !name[0]) return 0;
    if (strstr(name, "Main") != NULL || strstr(name, "main") != NULL ||
        strstr(name, "Game") != NULL || strstr(name, "SDLMain") != NULL) {
        return 1;
    }
    return 0;
}

static int write_cpu_threads_snapshot(const char *dst_path, uint64_t ts_ns) {
    dw8_thread_cpu_snap_t snaps[64];
    uint32_t n = dw8_crash_snapshot_threads(snaps, 64u);
    uint32_t frame = 0u, world_va = 0u, col_va = 0u;
    dw8_crash_get_game_snapshot(&frame, &world_va, &col_va);

    uint32_t main_eip = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        if (snaps[i].has_active_cpu && is_main_thread_name(snaps[i].name)) {
            main_eip = snaps[i].guest_eip;
            break;
        }
    }
    if (main_eip == 0u) {
        for (uint32_t i = 0u; i < n; ++i) {
            if (snaps[i].has_active_cpu) {
                main_eip = snaps[i].guest_eip;
                break;
            }
        }
    }

    char *json = (char *)malloc(16384u);
    if (!json) return -1;
    size_t pos = 0u;
    char hotspot_line[96];
    if (main_eip != 0u) {
        snprintf(hotspot_line, sizeof(hotspot_line),
                 "  \"hotspot_symbol\": \"L_%08X\",\n", main_eip);
    } else {
        hotspot_line[0] = '\0';
    }

    pos += (size_t)snprintf(
        json + pos, 16384u - pos,
        "{\n"
        "  \"schema_version\": \"dw8-cpu-snap-v1\",\n"
        "  \"capture_ts_mono_ns\": %llu,\n"
        "  \"frame\": %u,\n"
        "  \"world_va\": \"0x%08X\",\n"
        "  \"col_va\": \"0x%08X\",\n"
        "  \"main_thread_eip\": \"0x%08X\",\n"
        "%s"
        "  \"suspected_x87_or_tso_race\": false,\n"
        "  \"thread_count\": %u,\n"
        "  \"threads\": [\n",
        (unsigned long long)ts_ns,
        frame, world_va, col_va, main_eip,
        hotspot_line, n);

    for (uint32_t i = 0u; i < n && pos + 256u < 16384u; ++i) {
        char esc_name[96];
        bb_json_escape(snaps[i].name, esc_name, sizeof(esc_name));
        pos += (size_t)snprintf(
            json + pos, 16384u - pos,
            "    {\"tid\": %ld, \"name\": \"%s\", \"has_active_cpu\": %s, "
            "\"eip\": \"0x%08X\", \"esp\": \"0x%08X\"}%s\n",
            snaps[i].tid,
            esc_name,
            snaps[i].has_active_cpu ? "true" : "false",
            snaps[i].guest_eip,
            snaps[i].guest_esp,
            (i + 1u < n) ? "," : "");
    }
    pos += (size_t)snprintf(json + pos, 16384u - pos, "  ]\n}\n");

    int rc = bb_write_file_atomic(dst_path, json, pos);
    free(json);
    return rc;
}

static void mirror_checkpoint_readonly(const char *mirror_dir) {
    (void)bb_mkdir_p(mirror_dir);

    char src_dir[512];
    pthread_mutex_lock(&g_bb_cfg_mtx);
    memcpy(src_dir, g_bb_save_dir, sizeof(src_dir));
    pthread_mutex_unlock(&g_bb_cfg_mtx);

    uint32_t files_copied = 0u;
    size_t bytes_copied = 0u;

    if (src_dir[0] != '\0') {
        DIR *d = opendir(src_dir);
        if (d != NULL) {
            struct dirent *ent;
            while ((ent = readdir(d)) != NULL) {
                if (ent->d_name[0] == '.') continue;
                char sp[896], dp[896];
                int ns = snprintf(sp, sizeof(sp), "%s/%s", src_dir, ent->d_name);
                int nd = snprintf(dp, sizeof(dp), "%s/%s", mirror_dir, ent->d_name);
                if (ns <= 0 || (size_t)ns >= sizeof(sp) || nd <= 0 || (size_t)nd >= sizeof(dp)) {
                    continue;
                }
                struct stat st;
                if (stat(sp, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) continue;
                if (bytes_copied + (size_t)st.st_size > DW8_BUG_CHECKPOINT_MAX_BYTES) continue;

                int sfd = open(sp, O_RDONLY | O_CLOEXEC);
                if (sfd < 0) continue;
                uint8_t *fbuf = (uint8_t *)malloc((size_t)st.st_size + 1u);
                if (fbuf) {
                    ssize_t nr = read(sfd, fbuf, (size_t)st.st_size);
                    if (nr >= 0 && bb_write_file_atomic(dp, fbuf, (size_t)nr) == 0) {
                        files_copied++;
                        bytes_copied += (size_t)nr;
                    }
                    free(fbuf);
                }
                close(sfd);
            }
            closedir(d);
        }
    }

    char esc_src[600];
    bb_json_escape(src_dir, esc_src, sizeof(esc_src));
    char manifest[896];
    char mpath[768];
    int mp_n = snprintf(mpath, sizeof(mpath), "%s/manifest.json", mirror_dir);
    if (mp_n <= 0 || (size_t)mp_n >= sizeof(mpath)) return;
    int mlen = snprintf(
        manifest, sizeof(manifest),
        "{\n"
        "  \"read_only_mirror\": true,\n"
        "  \"source_dir\": \"%s\",\n"
        "  \"files_mirrored\": %u,\n"
        "  \"bytes_mirrored\": %zu\n"
        "}\n",
        esc_src, files_copied, bytes_copied);
    if (mlen > 0 && (size_t)mlen < sizeof(manifest)) {
        (void)bb_write_file_atomic(mpath, manifest, (size_t)mlen);
    }
}

int dw8_bug_bundle_capture(const char *category,
                           const char *note,
                           char *out_bundle_dir,
                           size_t out_cap) {
    if (!__atomic_load_n(&g_bb_inited, __ATOMIC_ACQUIRE)) return -1;
    int expected = 0;
    if (!__atomic_compare_exchange_n(&g_bb_capture_busy, &expected, 1, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        return -EBUSY;
    }

    uint64_t t0_ns = bb_mono_ns();
    dw8_watchdog_set_exempt(DW8_WD_EXEMPT_BUG_BUNDLE, 1);

    char base_dir[512];
    pthread_mutex_lock(&g_bb_cfg_mtx);
    memcpy(base_dir, g_bb_diag_dir, sizeof(base_dir));
    pthread_mutex_unlock(&g_bb_cfg_mtx);

    uint64_t epoch_ms = bb_realtime_ms();
    uint32_t bseq = __atomic_fetch_add(&g_bb_bundle_seq, 1u, __ATOMIC_RELAXED) + 1u;

    char bundle_id[96];
    snprintf(bundle_id, sizeof(bundle_id), "bug_%llu_%02u",
             (unsigned long long)epoch_ms, bseq);

    char stage_dir[640], final_dir[640];
    snprintf(stage_dir, sizeof(stage_dir), "%s/.tmp_%s", base_dir, bundle_id);
    snprintf(final_dir, sizeof(final_dir), "%s/%s", base_dir, bundle_id);

    if (bb_mkdir_p(stage_dir) != 0) {
        dw8_watchdog_set_exempt(DW8_WD_EXEMPT_BUG_BUNDLE, 0);
        __atomic_store_n(&g_bb_capture_busy, 0, __ATOMIC_RELEASE);
        return -1;
    }

    /* 1. Marker in live ring log + export valid RLG1 ring_tail.bin */
    const char *cat_safe = (category && category[0]) ? category : "visual_artifact";
    const char *note_safe = (note && note[0]) ? note : "In-game L3+R3 blackbox snapshot";
    char ring_msg[256];
    int rmlen = snprintf(ring_msg, sizeof(ring_msg), "bundle=%s cat=%s note=%.140s",
                         bundle_id, cat_safe, note_safe);
    if (rmlen > 0) {
        (void)dw8_ring_log_write("BUGBUNDLE", ring_msg, (size_t)rmlen);
    }

    char path_buf[700];
    snprintf(path_buf, sizeof(path_buf), "%s/ring_tail.bin", stage_dir);
    (void)dw8_ring_log_export_tail(path_buf, DW8_BUG_RING_TAIL_MAX_BYTES);

    /* 2. 10-second 600-frame gamepad input trace */
    snprintf(path_buf, sizeof(path_buf), "%s/input_trace_10s.bin", stage_dir);
    uint32_t pad_frames = write_input_trace_file(path_buf);

    /* 3. Cross-thread CPU EIP/ESP snapshot via Layer-0 g_tracked[].active_cpu */
    snprintf(path_buf, sizeof(path_buf), "%s/cpu_threads_snapshot.json", stage_dir);
    (void)write_cpu_threads_snapshot(path_buf, t0_ns);

    /* 4. Read-only checkpoint mirror */
    snprintf(path_buf, sizeof(path_buf), "%s/checkpoint_mirror", stage_dir);
    mirror_checkpoint_readonly(path_buf);

    /* 5. Optional pure-C frame bisector callback (B-01: x28-safe boundary) */
    dw8_bug_bundle_frame_bisect_fn bisect_cb =
        __atomic_load_n(&g_frame_bisect_cb, __ATOMIC_ACQUIRE);
    int bisect_written = 0;
    if (bisect_cb != NULL) {
        char bisect_dir[700];
        snprintf(bisect_dir, sizeof(bisect_dir), "%s/frame_bisect", stage_dir);
        if (bb_mkdir_p(bisect_dir) == 0) {
            void *mem_base = g_frame_bisect_x28 ? dw8_crash_get_guest_mem_base() : NULL;
            int cb_rc = (int)dw8_x28_host_call1((void *)bisect_cb, bisect_dir, mem_base);
            char rep_check[740];
            snprintf(rep_check, sizeof(rep_check), "%s/bisect_report.json", bisect_dir);
            struct stat rst;
            if (cb_rc == 0 && stat(rep_check, &rst) == 0 && rst.st_size > 0) {
                bisect_written = 1;
            } else {
                (void)rmdir(bisect_dir);
            }
        }
    }

    /* 6. Optional pure-C stub summary callback */
    dw8_bug_bundle_stub_summary_fn stub_cb =
        __atomic_load_n(&g_stub_summary_cb, __ATOMIC_ACQUIRE);
    if (stub_cb != NULL) {
        char stub_buf[2048];
        stub_buf[0] = '\0';
        void *mem_base = g_stub_summary_x28 ? dw8_crash_get_guest_mem_base() : NULL;
        int src = (int)dw8_x28_host_call2((void *)stub_cb, stub_buf, sizeof(stub_buf), mem_base);
        if (src == 0 && stub_buf[0] != '\0') {
            snprintf(path_buf, sizeof(path_buf), "%s/stub_summary.json", stage_dir);
            (void)bb_write_file_atomic(path_buf, stub_buf, strlen(stub_buf));
        }
    }

    /* 7. user_note.json (final metadata entry ingested by aot_harness.py --ingest-bug) */
    uint64_t dur_us = (bb_mono_ns() - t0_ns) / 1000ull;
    char esc_cat[96], esc_note[384];
    bb_json_escape(cat_safe, esc_cat, sizeof(esc_cat));
    bb_json_escape(note_safe, esc_note, sizeof(esc_note));

    char note_json[1024];
    int nlen = snprintf(
        note_json, sizeof(note_json),
        "{\n"
        "  \"schema_version\": \"dw8-bug-bundle-v1\",\n"
        "  \"bundle_id\": \"%s\",\n"
        "  \"category\": \"%s\",\n"
        "  \"note\": \"%s\",\n"
        "  \"capture_duration_us\": %llu,\n"
        "  \"pad_frames_captured\": %u,\n"
        "  \"frame_bisect_present\": %s\n"
        "}\n",
        bundle_id, esc_cat, esc_note,
        (unsigned long long)dur_us,
        pad_frames,
        bisect_written ? "true" : "false");

    snprintf(path_buf, sizeof(path_buf), "%s/user_note.json", stage_dir);
    int rc = (nlen > 0 && (size_t)nlen < sizeof(note_json))
                 ? bb_write_file_atomic(path_buf, note_json, (size_t)nlen)
                 : -1;

    if (rc == 0 && rename(stage_dir, final_dir) == 0) {
        pthread_mutex_lock(&g_bb_cfg_mtx);
        strncpy(g_bb_last_dir, final_dir, sizeof(g_bb_last_dir) - 1u);
        g_bb_last_dir[sizeof(g_bb_last_dir) - 1u] = '\0';
        pthread_mutex_unlock(&g_bb_cfg_mtx);

        __atomic_fetch_add(&g_bb_capture_count, 1u, __ATOMIC_RELEASE);
        if (out_bundle_dir && out_cap > 0u) {
            strncpy(out_bundle_dir, final_dir, out_cap - 1u);
            out_bundle_dir[out_cap - 1u] = '\0';
        }
    } else {
        rc = -1;
    }

    dw8_watchdog_set_exempt(DW8_WD_EXEMPT_BUG_BUNDLE, 0);
    __atomic_store_n(&g_bb_capture_busy, 0, __ATOMIC_RELEASE);
    return rc;
}

uint32_t dw8_bug_bundle_get_capture_count(void) {
    return __atomic_load_n(&g_bb_capture_count, __ATOMIC_ACQUIRE);
}

int dw8_bug_bundle_get_last_dir(char *out_buf, size_t out_cap) {
    if (!out_buf || out_cap == 0u) return -1;
    pthread_mutex_lock(&g_bb_cfg_mtx);
    if (g_bb_last_dir[0] == '\0') {
        pthread_mutex_unlock(&g_bb_cfg_mtx);
        out_buf[0] = '\0';
        return -1;
    }
    strncpy(out_buf, g_bb_last_dir, out_cap - 1u);
    out_buf[out_cap - 1u] = '\0';
    pthread_mutex_unlock(&g_bb_cfg_mtx);
    return 0;
}

int dw8_bug_bundle_trigger_for_test(const char *category,
                                    const char *note,
                                    char *out_bundle_dir,
                                    size_t out_cap) {
#if defined(DW8_TEST_AUTOMATION) && (DW8_TEST_AUTOMATION != 0)
    return dw8_bug_bundle_capture(category, note, out_bundle_dir, out_cap);
#else
    (void)category;
    (void)note;
    if (out_bundle_dir && out_cap > 0u) out_bundle_dir[0] = '\0';
    return -EPERM;
#endif
}
