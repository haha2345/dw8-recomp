/*
 * runtime/debug/dw8_ring_log.c
 *
 * 8 MiB mmap(MAP_SHARED) crash-surviving ring log + async hitches.jsonl flusher.
 */
#ifdef DW8_USE_FIXED_X28
#error "Must compile without -ffixed-x28"
#endif

#define _GNU_SOURCE
#include "dw8_ring_log.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DW8_HITCH_FLUSH_MS 250u

static int               g_ring_inited = 0;
static int               g_ring_disabled = 0;
static int               g_ring_fd = -1;
static uint8_t          *g_ring_map = NULL;
static dw8_ring_header_t *g_ring_hdr = NULL;
static uint8_t          *g_ring_payload = NULL;
static uint32_t          g_ring_seq = 1u;

static char              g_diag_dir[512];
static char              g_hitches_path[640];

/* Lock-free hitch producer-consumer ring */
static dw8_hitch_event_t g_hitch_ring[DW8_HITCH_RING_CAP];
static uint64_t          g_hitch_slot_seq[DW8_HITCH_RING_CAP];
static uint64_t          g_hitch_head = 0ull; /* next producer sequence */
static uint64_t          g_hitch_tail = 0ull; /* next consumer sequence */
static uint64_t          g_hitch_dropped = 0ull;

static pthread_t         g_flush_thread;
static int               g_flush_running = 0;
static int               g_flush_stop = 0;
static pthread_mutex_t   g_flush_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t   g_hitch_io_mtx = PTHREAD_MUTEX_INITIALIZER;

/* Castagnoli CRC32C table (polynomial 0x82F63B78u, reflected) */
static uint32_t          g_crc32c_tab[256];
static pthread_once_t    g_crc32c_once = PTHREAD_ONCE_INIT;

static void init_crc32c_table(void) {
    for (uint32_t i = 0u; i < 256u; ++i) {
        uint32_t crc = i;
        for (int b = 0; b < 8; ++b) {
            if (crc & 1u) {
                crc = (crc >> 1) ^ 0x82F63B78u;
            } else {
                crc >>= 1;
            }
        }
        g_crc32c_tab[i] = crc;
    }
}

uint32_t dw8_ring_crc32c(const void *data, size_t len) {
    pthread_once(&g_crc32c_once, init_crc32c_table);
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0u; i < len; ++i) {
        crc = g_crc32c_tab[(crc ^ p[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

static uint64_t ring_mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static const char *tel_src_name(uint8_t src) {
    switch (src) {
        case 0u:  return "SIM";
        case 1u:  return "SYSFS";
        case 2u:  return "ANDROID_API";
        case 3u:  return "DEGRADED";
        default:  return "DEGRADED";
    }
}

static int mkdir_p(const char *path) {
    if (!path || !path[0]) return -1;
    char tmp[512];
    size_t len = strlen(path);
    if (len >= sizeof(tmp)) return -1;
    memcpy(tmp, path, len + 1u);
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

static int flush_hitches_locked(void) {
    uint64_t head = __atomic_load_n(&g_hitch_head, __ATOMIC_ACQUIRE);
    uint64_t tail = __atomic_load_n(&g_hitch_tail, __ATOMIC_RELAXED);
    if (head <= tail) return 0;

    if (head - tail > DW8_HITCH_RING_CAP) {
        uint64_t skip = (head - tail) - DW8_HITCH_RING_CAP;
        __atomic_fetch_add(&g_hitch_dropped, skip, __ATOMIC_RELAXED);
        tail = head - DW8_HITCH_RING_CAP;
    }

    int fd = open(g_hitches_path, O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) return -1;

    int flushed = 0;
    while (tail < head) {
        uint32_t idx = (uint32_t)(tail % DW8_HITCH_RING_CAP);
        uint64_t sseq = __atomic_load_n(&g_hitch_slot_seq[idx], __ATOMIC_ACQUIRE);
        if (sseq != tail + 1ull) {
            /* Producer still writing or already wrapped past this slot */
            if (sseq > tail + 1ull) {
                __atomic_fetch_add(&g_hitch_dropped, 1ull, __ATOMIC_RELAXED);
                tail++;
                continue;
            }
            break;
        }
        dw8_hitch_event_t ev = g_hitch_ring[idx];
        uint64_t sseq_after = __atomic_load_n(&g_hitch_slot_seq[idx], __ATOMIC_ACQUIRE);
        if (sseq_after != sseq) {
            /* Overwritten mid-copy; drop this stale snapshot */
            __atomic_fetch_add(&g_hitch_dropped, 1ull, __ATOMIC_RELAXED);
            tail++;
            continue;
        }

        char line[512];
        int n = snprintf(
            line, sizeof(line),
            "{\"ts_ns\":%llu,\"frame\":%u,\"dt_ms\":%.3f,\"world_va\":\"0x%08x\","
            "\"col_va\":\"0x%08x\",\"fdraws\":%u,\"pso_misses_delta\":%u,"
            "\"vfs_bytes_delta\":%u,\"drs_level\":%d,\"gpu_temp_mc\":%d,"
            "\"bat_temp_mc\":%d,\"telemetry_source\":\"%s\"}\n",
            (unsigned long long)ev.ts_ns,
            ev.frame,
            (double)ev.dt_ms,
            ev.world_va,
            ev.col_va,
            ev.fdraws,
            ev.pso_misses_delta,
            ev.vfs_bytes_delta,
            ev.drs_level,
            ev.gpu_temp_mc,
            ev.bat_temp_mc,
            tel_src_name(ev.telemetry_source));
        if (n > 0) {
            size_t to_write = ((size_t)n < sizeof(line)) ? (size_t)n : (sizeof(line) - 1u);
            size_t off = 0u;
            while (off < to_write) {
                ssize_t w = write(fd, line + off, to_write - off);
                if (w < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                off += (size_t)w;
            }
            flushed++;
        }
        tail++;
    }
    __atomic_store_n(&g_hitch_tail, tail, __ATOMIC_RELEASE);
    close(fd);
    return flushed;
}

int dw8_hitch_flush_now(void) {
    if (__atomic_load_n(&g_ring_disabled, __ATOMIC_ACQUIRE)) return 0;
    if (!__atomic_load_n(&g_ring_inited, __ATOMIC_ACQUIRE)) return 0;
    pthread_mutex_lock(&g_hitch_io_mtx);
    int rc = flush_hitches_locked();
    pthread_mutex_unlock(&g_hitch_io_mtx);
    return rc;
}

static void *hitch_flusher_main(void *arg) {
    (void)arg;
#if defined(__linux__) || defined(__ANDROID__)
    (void)pthread_setname_np(pthread_self(), "DW8_LogPipe");
#endif
    while (!__atomic_load_n(&g_flush_stop, __ATOMIC_ACQUIRE)) {
        struct timespec ts = { 0, (long)DW8_HITCH_FLUSH_MS * 1000000L };
        nanosleep(&ts, NULL);
        if (__atomic_load_n(&g_ring_inited, __ATOMIC_ACQUIRE)) {
            pthread_mutex_lock(&g_hitch_io_mtx);
            (void)flush_hitches_locked();
            pthread_mutex_unlock(&g_hitch_io_mtx);
        }
    }
    pthread_mutex_lock(&g_hitch_io_mtx);
    (void)flush_hitches_locked();
    pthread_mutex_unlock(&g_hitch_io_mtx);
    return NULL;
}

int dw8_ring_log_init(const char *diag_dir) {
    const char *dis = getenv("DW8_RING_LOG_DISABLE");
    if (dis && dis[0] == '1') {
        __atomic_store_n(&g_ring_disabled, 1, __ATOMIC_RELEASE);
        return 0;
    }
    __atomic_store_n(&g_ring_disabled, 0, __ATOMIC_RELEASE);

    pthread_mutex_lock(&g_flush_mtx);
    if (__atomic_load_n(&g_ring_inited, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&g_flush_mtx);
        return 0;
    }
    if (!diag_dir || !diag_dir[0]) {
        pthread_mutex_unlock(&g_flush_mtx);
        return -1;
    }
    if (mkdir_p(diag_dir) != 0) {
        pthread_mutex_unlock(&g_flush_mtx);
        return -1;
    }

    size_t dlen = strlen(diag_dir);
    if (dlen >= sizeof(g_diag_dir)) {
        pthread_mutex_unlock(&g_flush_mtx);
        return -1;
    }
    memcpy(g_diag_dir, diag_dir, dlen + 1u);

    char ring_path[640];
    int rn = snprintf(ring_path, sizeof(ring_path), "%s/dw8_ring.log", g_diag_dir);
    int hn = snprintf(g_hitches_path, sizeof(g_hitches_path), "%s/hitches.jsonl", g_diag_dir);
    if (rn <= 0 || (size_t)rn >= sizeof(ring_path) ||
        hn <= 0 || (size_t)hn >= sizeof(g_hitches_path)) {
        pthread_mutex_unlock(&g_flush_mtx);
        return -1;
    }

    pthread_once(&g_crc32c_once, init_crc32c_table);

    int fd = open(ring_path, O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    if (fd < 0) {
        pthread_mutex_unlock(&g_flush_mtx);
        return -1;
    }
    if (ftruncate(fd, (off_t)DW8_RING_LOG_BYTES) != 0) {
        close(fd);
        pthread_mutex_unlock(&g_flush_mtx);
        return -1;
    }

    void *map = mmap(NULL, DW8_RING_LOG_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        close(fd);
        pthread_mutex_unlock(&g_flush_mtx);
        return -1;
    }

    g_ring_fd = fd;
    g_ring_map = (uint8_t *)map;
    g_ring_hdr = (dw8_ring_header_t *)map;
    g_ring_payload = g_ring_map + DW8_RING_HEADER_BYTES;

    /* Reset header for fresh run */
    uint32_t capacity = DW8_RING_LOG_BYTES - DW8_RING_HEADER_BYTES;
    memset(g_ring_hdr, 0, sizeof(*g_ring_hdr));
    g_ring_hdr->magic = DW8_RING_MAGIC;
    g_ring_hdr->version = DW8_RING_VERSION;
    g_ring_hdr->capacity = capacity;
    atomic_store_explicit(&g_ring_hdr->write_off, 0ull, memory_order_release);
    atomic_store_explicit(&g_ring_hdr->wrap_gen, 0u, memory_order_release);
    __atomic_store_n(&g_ring_seq, 1u, __ATOMIC_RELEASE);

    /* Reset hitch ring */
    for (uint32_t i = 0u; i < DW8_HITCH_RING_CAP; ++i) {
        __atomic_store_n(&g_hitch_slot_seq[i], 0ull, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&g_hitch_head, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_hitch_tail, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_hitch_dropped, 0ull, __ATOMIC_RELEASE);

    __atomic_store_n(&g_ring_inited, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_flush_stop, 0, __ATOMIC_RELEASE);
    if (pthread_create(&g_flush_thread, NULL, hitch_flusher_main, NULL) == 0) {
        g_flush_running = 1;
    }

    pthread_mutex_unlock(&g_flush_mtx);
    return 0;
}

void dw8_ring_log_shutdown(void) {
    pthread_mutex_lock(&g_flush_mtx);
    if (g_flush_running) {
        __atomic_store_n(&g_flush_stop, 1, __ATOMIC_RELEASE);
        pthread_t th = g_flush_thread;
        g_flush_running = 0;
        pthread_mutex_unlock(&g_flush_mtx);
        pthread_join(th, NULL);
        pthread_mutex_lock(&g_flush_mtx);
    }
    __atomic_store_n(&g_ring_inited, 0, __ATOMIC_RELEASE);
    if (g_ring_map) {
        (void)msync(g_ring_map, DW8_RING_LOG_BYTES, MS_SYNC);
        munmap(g_ring_map, DW8_RING_LOG_BYTES);
        g_ring_map = NULL;
        g_ring_hdr = NULL;
        g_ring_payload = NULL;
    }
    if (g_ring_fd >= 0) {
        close(g_ring_fd);
        g_ring_fd = -1;
    }
    pthread_mutex_unlock(&g_flush_mtx);
}

int dw8_ring_log_write(const char *tag, const void *payload, size_t len) {
    if (__atomic_load_n(&g_ring_disabled, __ATOMIC_ACQUIRE)) return 0;
    if (!__atomic_load_n(&g_ring_inited, __ATOMIC_ACQUIRE) || !g_ring_hdr || !g_ring_payload) {
        return -1;
    }

    size_t tag_len = (tag && tag[0]) ? strlen(tag) : 0u;
    size_t prefix_len = (tag_len > 0u) ? (tag_len + 1u) : 0u; /* "TAG:" */
    size_t max_body = DW8_RING_REC_MAX_BYTES - DW8_RING_REC_HDR_BYTES;
    if (prefix_len >= max_body) {
        prefix_len = max_body;
        tag_len = (prefix_len > 0u) ? (prefix_len - 1u) : 0u;
    }
    size_t copy_len = (payload && len > 0u) ? len : 0u;
    if (prefix_len + copy_len > max_body) {
        copy_len = max_body - prefix_len;
    }
    size_t body_len = prefix_len + copy_len;
    uint32_t rec_len = (uint32_t)((DW8_RING_REC_HDR_BYTES + body_len + 3u) & ~3u);
    if (rec_len > DW8_RING_REC_MAX_BYTES) rec_len = DW8_RING_REC_MAX_BYTES;
    uint32_t capacity = g_ring_hdr->capacity;
    if (rec_len > capacity) return -1;

    /* Lock-free CAS reservation (2-phase: RESERVED -> write -> CRC32C -> COMMITTED) */
    uint64_t off_in_ring = 0ull;
    uint64_t cur = atomic_load_explicit(&g_ring_hdr->write_off, memory_order_relaxed);
    for (;;) {
        uint64_t pos = cur % (uint64_t)capacity;
        uint64_t next;
        int wrapped = 0;
        if (pos + rec_len > capacity) {
            /* Skip tail padding and wrap to offset 0 */
            next = cur + ((uint64_t)capacity - pos) + rec_len;
            off_in_ring = 0ull;
            wrapped = 1;
        } else {
            next = cur + rec_len;
            off_in_ring = pos;
        }
        if (atomic_compare_exchange_weak_explicit(&g_ring_hdr->write_off, &cur, next,
                                                  memory_order_acq_rel, memory_order_relaxed)) {
            if (wrapped) {
                /* Zero out the skipped tail header so parser knows to resync cleanly */
                if (capacity - pos >= 4u) {
                    memset(g_ring_payload + pos, 0, (size_t)(capacity - pos));
                }
                atomic_fetch_add_explicit(&g_ring_hdr->wrap_gen, 1u, memory_order_release);
            }
            break;
        }
    }

    dw8_ring_rec_hdr_t *rec = (dw8_ring_rec_hdr_t *)(g_ring_payload + off_in_ring);
    uint8_t *dst = g_ring_payload + off_in_ring + DW8_RING_REC_HDR_BYTES;
    /* off_in_ring is 4 B aligned & offsetof(state_flag)==2 -> strictly 2 B aligned */
    uint16_t *flag_ptr = (uint16_t *)__builtin_assume_aligned(
        g_ring_payload + off_in_ring + offsetof(dw8_ring_rec_hdr_t, state_flag), 2u);

    /* Phase 1: mark RESERVED */
    __atomic_store_n(flag_ptr, (uint16_t)DW8_RING_REC_RESERVED, __ATOMIC_RELEASE);
    rec->rec_len = (uint16_t)rec_len;
    rec->seq_no = __atomic_fetch_add(&g_ring_seq, 1u, __ATOMIC_RELAXED);
    rec->ts_mono_ns = ring_mono_ns();

    if (tag_len > 0u) {
        memcpy(dst, tag, tag_len);
        dst[tag_len] = ':';
    }
    if (copy_len > 0u) {
        memcpy(dst + prefix_len, payload, copy_len);
    }
    size_t pad_bytes = (size_t)rec_len - DW8_RING_REC_HDR_BYTES - body_len;
    if (pad_bytes > 0u) {
        memset(dst + body_len, 0, pad_bytes);
    }

    uint32_t crc = dw8_ring_crc32c(dst, (size_t)rec_len - DW8_RING_REC_HDR_BYTES);
    rec->payload_crc32c = crc;

    /* Phase 2: atomic RELEASE commit */
    __atomic_store_n(flag_ptr, (uint16_t)DW8_RING_REC_COMMITTED, __ATOMIC_RELEASE);
    return 0;
}

void dw8_hitch_record(const dw8_hitch_event_t *ev) {
    if (!ev) return;
    if (__atomic_load_n(&g_ring_disabled, __ATOMIC_ACQUIRE)) return;
    if (!__atomic_load_n(&g_ring_inited, __ATOMIC_ACQUIRE)) return;

    /* Wait-free / lock-free single-instruction reserve; zero file syscalls! */
    uint64_t seq = __atomic_fetch_add(&g_hitch_head, 1ull, __ATOMIC_RELAXED);
    uint32_t idx = (uint32_t)(seq % DW8_HITCH_RING_CAP);
    g_hitch_ring[idx] = *ev;
    __atomic_store_n(&g_hitch_slot_seq[idx], seq + 1ull, __ATOMIC_RELEASE);
}

uint64_t dw8_hitch_get_dropped_count(void) {
    return __atomic_load_n(&g_hitch_dropped, __ATOMIC_RELAXED);
}

static int write_all_fd(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t rem = len;
    while (rem > 0u) {
        ssize_t nw = write(fd, p, rem);
        if (nw < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += (size_t)nw;
        rem -= (size_t)nw;
    }
    return 0;
}

static int is_valid_committed_rec_at(const uint8_t *buf, size_t off, size_t total) {
    if (off + DW8_RING_REC_HDR_BYTES > total) return 0;
    dw8_ring_rec_hdr_t hdr;
    memcpy(&hdr, buf + off, sizeof(hdr));
    if (hdr.state_flag != DW8_RING_REC_COMMITTED) return 0;
    if (hdr.rec_len < DW8_RING_REC_HDR_BYTES || hdr.rec_len > DW8_RING_REC_MAX_BYTES) return 0;
    if ((hdr.rec_len & 3u) != 0u) return 0;
    if (off + (size_t)hdr.rec_len > total) return 0;
    size_t plen = (size_t)hdr.rec_len - DW8_RING_REC_HDR_BYTES;
    uint32_t crc = dw8_ring_crc32c(buf + off + DW8_RING_REC_HDR_BYTES, plen);
    return (crc == hdr.payload_crc32c) ? 1 : 0;
}

int dw8_ring_log_export_tail(const char *dst_path, size_t max_payload_bytes) {
    if (!dst_path || !dst_path[0]) return -1;
    if (max_payload_bytes == 0u) max_payload_bytes = 256u * 1024u;
    if (max_payload_bytes < DW8_RING_REC_MAX_BYTES) max_payload_bytes = DW8_RING_REC_MAX_BYTES;
    max_payload_bytes = (max_payload_bytes + 3u) & ~(size_t)3u;

    (void)dw8_hitch_flush_now();

    uint8_t *packed = NULL;
    size_t packed_len = 0u;
    size_t tail_cap = max_payload_bytes;

    if (__atomic_load_n(&g_ring_inited, __ATOMIC_ACQUIRE) && g_ring_hdr && g_ring_payload) {
        uint32_t cap = g_ring_hdr->capacity;
        if (tail_cap > (size_t)cap) tail_cap = (size_t)cap;
        uint64_t cur = atomic_load_explicit(&g_ring_hdr->write_off, memory_order_acquire);
        uint32_t wrap_gen = atomic_load_explicit(&g_ring_hdr->wrap_gen, memory_order_acquire);

        if (cur > 0ull) {
            if (wrap_gen == 0u && cur <= (uint64_t)tail_cap) {
                size_t raw_len = (size_t)cur;
                uint8_t *raw = (uint8_t *)malloc(raw_len);
                packed = (uint8_t *)malloc(raw_len);
                if (!raw || !packed) {
                    free(raw);
                    free(packed);
                    return -1;
                }
                memcpy(raw, g_ring_payload, raw_len);
                size_t off = 0u;
                while (off + DW8_RING_REC_HDR_BYTES <= raw_len) {
                    if (!is_valid_committed_rec_at(raw, off, raw_len)) {
                        off += 4u;
                        continue;
                    }
                    uint16_t rlen = 0u;
                    memcpy(&rlen, raw + off, sizeof(rlen));
                    memcpy(packed + packed_len, raw + off, (size_t)rlen);
                    packed_len += (size_t)rlen;
                    off += (size_t)rlen;
                }
                free(raw);
            } else {
                size_t win_len = tail_cap;
                if (wrap_gen == 0u && cur < (uint64_t)win_len) win_len = (size_t)cur;
                uint8_t *raw = (uint8_t *)malloc(win_len);
                packed = (uint8_t *)malloc(win_len);
                if (!raw || !packed) {
                    free(raw);
                    free(packed);
                    return -1;
                }
                size_t end_pos = (size_t)(cur % (uint64_t)cap);
                if (end_pos >= win_len) {
                    memcpy(raw, g_ring_payload + (end_pos - win_len), win_len);
                } else {
                    size_t first_part = win_len - end_pos;
                    memcpy(raw, g_ring_payload + ((size_t)cap - first_part), first_part);
                    if (end_pos > 0u) {
                        memcpy(raw + first_part, g_ring_payload, end_pos);
                    }
                }
                size_t sync_off = 0u;
                int synced = 0;
                for (; sync_off + DW8_RING_REC_HDR_BYTES <= win_len; sync_off += 4u) {
                    if (is_valid_committed_rec_at(raw, sync_off, win_len)) {
                        synced = 1;
                        break;
                    }
                }
                if (synced) {
                    size_t off = sync_off;
                    while (off + DW8_RING_REC_HDR_BYTES <= win_len) {
                        if (!is_valid_committed_rec_at(raw, off, win_len)) {
                            off += 4u;
                            continue;
                        }
                        uint16_t rlen = 0u;
                        memcpy(&rlen, raw + off, sizeof(rlen));
                        memcpy(packed + packed_len, raw + off, (size_t)rlen);
                        packed_len += (size_t)rlen;
                        off += (size_t)rlen;
                    }
                }
                free(raw);
            }
        }
    }

    char tmp_path[640];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", dst_path);
    if (n <= 0 || (size_t)n >= sizeof(tmp_path)) {
        free(packed);
        return -1;
    }

    int fd = open(tmp_path, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
    if (fd < 0) {
        free(packed);
        return -1;
    }

    uint8_t hdr_bytes[DW8_RING_HEADER_BYTES];
    memset(hdr_bytes, 0, sizeof(hdr_bytes));
    uint32_t magic = DW8_RING_MAGIC;
    uint32_t ver = DW8_RING_VERSION;
    uint32_t cap32 = (uint32_t)tail_cap;
    uint32_t rsv = 0u;
    uint64_t woff = (uint64_t)packed_len;
    uint32_t wgen = 0u;
    memcpy(hdr_bytes + 0,  &magic, 4u);
    memcpy(hdr_bytes + 4,  &ver,   4u);
    memcpy(hdr_bytes + 8,  &cap32, 4u);
    memcpy(hdr_bytes + 12, &rsv,   4u);
    memcpy(hdr_bytes + 16, &woff,  8u);
    memcpy(hdr_bytes + 24, &wgen,  4u);

    int rc = write_all_fd(fd, hdr_bytes, sizeof(hdr_bytes));
    if (rc == 0 && packed_len > 0u && packed != NULL) {
        rc = write_all_fd(fd, packed, packed_len);
    }
    if (rc == 0) {
        (void)fsync(fd);
    }
    close(fd);
    free(packed);

    if (rc != 0) {
        (void)unlink(tmp_path);
        return -1;
    }
    if (rename(tmp_path, dst_path) != 0) {
        (void)unlink(tmp_path);
        return -1;
    }
    return 0;
}
