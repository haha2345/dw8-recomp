/*
 * runtime/win32/archive_vfs.c
 *
 * Multi-volume RAR5 (Store -m0) and ZIP/ZIP64 (.zip / .zip.001..NNN)
 * virtual filesystem & background extractor for dw8-recomp.
 */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#define _LARGEFILE64_SOURCE

#include "archive_vfs.h"
#include "../core/mem.h"
#include "../sim/y700_sim.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif

#define DW8_ARC_PATH_CAP     1024u
#define DW8_ARC_REL_CAP      256u
#define DW8_ARC_COPY_BUFSZ   (1024u * 1024u)
#define DW8_ARC_EOCD_WINDOW  66000u
#define DW8_ARC_MMAP_LIMIT   (256ULL * 1024ULL * 1024ULL)

static const uint8_t kRar5Magic[8] = { 0x52, 0x61, 0x72, 0x21, 0x1A, 0x07, 0x01, 0x00 };
static const uint8_t kRar4Magic[7] = { 0x52, 0x61, 0x72, 0x21, 0x1A, 0x07, 0x00 };

typedef struct {
    int            fd;
    uint64_t       size;
    uint64_t       cum_start;
    const uint8_t *mapped_ptr;
    size_t         mapped_len;
    char           path[DW8_ARC_PATH_CAP];
} dw8_arc_volume_t;

typedef struct {
    uint32_t vol_idx;
    uint64_t logical_off;
    uint64_t phys_off;
    uint64_t length;
} dw8_arc_extent_t;

typedef struct {
    char     rel_lower[DW8_ARC_REL_CAP];
    char     orig_rel[DW8_ARC_REL_CAP];
    uint64_t unpacked_size;
    uint64_t packed_size;
    uint32_t crc32;
    uint32_t mtime;
    uint16_t comp_method; /* 0 = Store, 8 = ZIP Deflate, 0x80|m = RAR5 compressed */
    uint8_t  has_crc;
    uint8_t  is_game_file;
    uint32_t ext_first;
    uint32_t ext_count;
} dw8_arc_entry_t;

typedef struct {
    int               format;
    dw8_arc_volume_t *vols;
    uint32_t          num_vols;
    uint32_t          cap_vols;
    uint64_t          total_vol_bytes;

    dw8_arc_extent_t *extents;
    uint32_t          num_extents;
    uint32_t          cap_extents;

    dw8_arc_entry_t  *entries;
    uint32_t          num_entries;
    uint32_t          cap_entries;

    int               direct_play_supported;
    int               has_launch_exe;
    char              first_vol_path[DW8_ARC_PATH_CAP];
    char              parent_dir[DW8_ARC_PATH_CAP];
} dw8_archive_t;

/* Global mounted VFS */
static pthread_rwlock_t g_arc_rwlock = PTHREAD_RWLOCK_INITIALIZER;
static dw8_archive_t   *g_mounted_arc = NULL;
static int              g_arc_open_fds = 0;

/* Lazy 32,768-slot normalized path lookup cache (zero static 16 MiB BSS) */
#define DW8_PATH_CACHE_SLOTS 32768u
typedef struct {
    uint64_t hash;
    uint64_t size;
    uint32_t entry_idx;
    uint32_t mtime;
    uint8_t  valid;
    uint8_t  hit_found;
    uint8_t  pad[6];
    char     key[DW8_ARC_REL_CAP];
} dw8_path_cache_slot_t;

static pthread_mutex_t        g_path_cache_mtx = PTHREAD_MUTEX_INITIALIZER;
static dw8_path_cache_slot_t *g_path_cache = NULL; /* lazily calloc()'d on first lookup */
static uint64_t               g_path_cache_hits = 0u;
static uint64_t               g_path_cache_misses = 0u;
static uint64_t               g_path_cache_evictions = 0u;

static inline uint64_t path_cache_fnv1a64(const char *s) {
    uint64_t h = 14695981039346656037ULL;
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        h ^= (uint64_t)*p;
        h *= 1099511628211ULL;
    }
    return h ? h : 1ULL;
}

static void path_cache_clear_locked(int free_mem) {
    if (free_mem) {
        free(g_path_cache);
        g_path_cache = NULL;
    } else if (g_path_cache) {
        memset(g_path_cache, 0, (size_t)DW8_PATH_CACHE_SLOTS * sizeof(*g_path_cache));
    }
    g_path_cache_hits = 0u;
    g_path_cache_misses = 0u;
    g_path_cache_evictions = 0u;
}

/* Background extraction state */
static pthread_mutex_t g_ext_lock = PTHREAD_MUTEX_INITIALIZER;
static int             g_ext_thread_started = 0;
static pthread_t       g_ext_thread;
static int             g_ext_state = DW8_EXTRACT_IDLE;
static int             g_ext_cancel = 0;
static uint32_t        g_ext_files_done = 0u;
static uint32_t        g_ext_files_total = 0u;
static uint64_t        g_ext_bytes_done = 0ull;
static uint64_t        g_ext_bytes_total = 0ull;
static char            g_ext_current_file[DW8_ARC_REL_CAP] = "";
static char            g_ext_message[512] = "";
static char            g_ext_src_path[DW8_ARC_PATH_CAP] = "";
static char            g_ext_dst_dir[DW8_ARC_PATH_CAP] = "";

/* ============================================================================
 * Little-endian & POSIX I/O helpers
 * ============================================================================ */

static inline uint16_t rd16_le(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t rd32_le(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline uint64_t rd64_le(const uint8_t *p) {
    return (uint64_t)rd32_le(p) | ((uint64_t)rd32_le(p + 4) << 32);
}

static inline ssize_t dw8_pread64(int fd, void *buf, size_t nbytes, uint64_t offset) {
#if defined(__linux__) || defined(__ANDROID__)
    return pread64(fd, buf, nbytes, (off64_t)offset);
#else
    return pread(fd, buf, nbytes, (off_t)offset);
#endif
}

static int pread_full(int fd, void *buf, size_t nbytes, uint64_t offset) {
    uint8_t *dst = (uint8_t *)buf;
    size_t done = 0u;
    while (done < nbytes) {
        ssize_t r = dw8_pread64(fd, dst + done, nbytes - done, offset + done);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        done += (size_t)r;
    }
    return 0;
}

static void neon_copy_bytes(void *dst, const void *src, size_t nbytes) {
#if defined(__aarch64__) && defined(__ARM_NEON)
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (nbytes >= 64u) {
        uint8x16x4_t v = vld1q_u8_x4(s);
        vst1q_u8_x4(d, v);
        s += 64u;
        d += 64u;
        nbytes -= 64u;
    }
    while (nbytes >= 16u) {
        vst1q_u8(d, vld1q_u8(s));
        s += 16u;
        d += 16u;
        nbytes -= 16u;
    }
    if (nbytes > 0u) {
        memcpy(d, s, nbytes);
    }
#else
    memcpy(dst, src, nbytes);
#endif
}

uint32_t dw8_vfs_crc32_fast(uint32_t seed, const void *data, size_t len) {
    if (!data || len == 0u) return seed;
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
    uint32_t crc = ~seed;
    const uint8_t *p = (const uint8_t *)data;
    while (len >= 8u && (((uintptr_t)p) & 7u) != 0u) {
        crc = __crc32b(crc, *p++);
        len--;
    }
    while (len >= 8u) {
        uint64_t v;
        memcpy(&v, p, 8u);
        crc = __crc32d(crc, v);
        p += 8u;
        len -= 8u;
    }
    while (len > 0u) {
        crc = __crc32b(crc, *p++);
        len--;
    }
    return ~crc;
#else
    return (uint32_t)crc32((uLong)seed, (const Bytef *)data, (uInt)len);
#endif
}

int dw8_vfs_decompress_zlib(const void *src, size_t src_len,
                            void *dst, size_t dst_cap, size_t *out_len) {
    if (!src || !dst || src_len == 0u || dst_cap == 0u) return -1;
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    zs.next_in  = (Bytef *)src;
    zs.avail_in = (uInt)src_len;
    zs.next_out = (Bytef *)dst;
    zs.avail_out = (uInt)dst_cap;

    int rc = inflateInit2(&zs, 15 + 32); /* auto-detect zlib or gzip; fallback raw deflate */
    if (rc != Z_OK) return -1;
    rc = inflate(&zs, Z_FINISH);
    if (rc != Z_STREAM_END) {
        inflateEnd(&zs);
        memset(&zs, 0, sizeof(zs));
        zs.next_in   = (Bytef *)src;
        zs.avail_in  = (uInt)src_len;
        zs.next_out  = (Bytef *)dst;
        zs.avail_out = (uInt)dst_cap;
        if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) return -1;
        rc = inflate(&zs, Z_FINISH);
        if (rc != Z_STREAM_END) {
            inflateEnd(&zs);
            return -1;
        }
    }
    if (out_len) *out_len = zs.total_out;
    inflateEnd(&zs);
    return 0;
}

uint32_t dw8_vfs_inflate_to_stream_pool(const void *src, size_t src_len,
                                        size_t expected_out_len, size_t *out_len) {
    if (!src || src_len == 0u || expected_out_len == 0u || expected_out_len > 0x20000000u) {
        return 0u;
    }
    uint32_t va = dw8_stream_pool_alloc((uint32_t)expected_out_len, 0);
    if (!va) return 0u;
    size_t got = 0u;
    if (dw8_vfs_decompress_zlib(src, src_len, DW8_PTR(va), expected_out_len, &got) != 0) {
        dw8_stream_pool_free(va);
        return 0u;
    }
    if (out_len) *out_len = got;
    return va;
}

static int write_full(int fd, const void *buf, size_t nbytes) {
    const uint8_t *src = (const uint8_t *)buf;
    size_t done = 0u;
    while (done < nbytes) {
        ssize_t w = write(fd, src + done, nbytes - done);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (w == 0) return -1;
        done += (size_t)w;
    }
    return 0;
}

static void mkdir_p_path(const char *path) {
    if (!path || !path[0]) return;
    char tmp[DW8_ARC_PATH_CAP];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static int cmp_unsigned_str(const char *a, const char *b) {
    const unsigned char *ua = (const unsigned char *)a;
    const unsigned char *ub = (const unsigned char *)b;
    while (*ua && *ua == *ub) {
        ua++;
        ub++;
    }
    return (int)*ua - (int)*ub;
}

static int ends_with_ci(const char *s, const char *suffix) {
    if (!s || !suffix) return 0;
    size_t sl = strlen(s);
    size_t fl = strlen(suffix);
    if (sl < fl) return 0;
    return strcasecmp(s + sl - fl, suffix) == 0;
}

static const char *path_basename_c(const char *p) {
    const char *s1 = strrchr(p, '/');
    const char *s2 = strrchr(p, '\\');
    const char *s = (s1 && s2) ? ((s1 > s2) ? s1 : s2) : (s1 ? s1 : s2);
    return s ? (s + 1) : p;
}

static uint32_t dos_datetime_to_unix(uint16_t dtime, uint16_t ddate) {
    if (ddate == 0u) return 0u;
    struct tm t;
    memset(&t, 0, sizeof(t));
    t.tm_year = ((ddate >> 9) & 0x7Fu) + 80;
    t.tm_mon  = ((ddate >> 5) & 0x0Fu) - 1;
    t.tm_mday = (ddate & 0x1Fu);
    t.tm_hour = (dtime >> 11) & 0x1Fu;
    t.tm_min  = (dtime >> 5) & 0x3Fu;
    t.tm_sec  = (dtime & 0x1Fu) * 2;
    t.tm_isdst = -1;
    time_t sec = mktime(&t);
    return (sec > 0) ? (uint32_t)sec : 0u;
}

/* ============================================================================
 * Path detection & volume pattern helpers
 * ============================================================================ */

static int parse_rar_part_pattern(const char *path, size_t *out_prefix_len, int *out_width) {
    if (!path) return 0;
    size_t len = strlen(path);
    if (len < 10u || strcasecmp(path + len - 4u, ".rar") != 0) return 0;
    size_t pos = len - 4u;
    size_t digits_end = pos;
    while (pos > 0u && isdigit((unsigned char)path[pos - 1u])) {
        pos--;
    }
    if (pos == digits_end) return 0;
    if (pos < 5u || strncasecmp(path + pos - 5u, ".part", 5u) != 0) return 0;
    *out_prefix_len = pos;
    *out_width = (int)(digits_end - pos);
    return 1;
}

static int parse_split_zip_pattern(const char *path, size_t *out_prefix_len, int *out_width) {
    if (!path) return 0;
    size_t len = strlen(path);
    if (len < 8u) return 0;
    size_t pos = len;
    while (pos > 0u && isdigit((unsigned char)path[pos - 1u])) {
        pos--;
    }
    size_t dlen = len - pos;
    if (dlen != 3u) return 0;
    if (pos < 5u || strncasecmp(path + pos - 5u, ".zip.", 5u) != 0) return 0;
    *out_prefix_len = pos;
    *out_width = (int)dlen;
    return 1;
}

int dw8_archive_is_archive_path(const char *path) {
    if (!path || !path[0]) return 0;
    size_t plen = 0u;
    int width = 0;
    if (ends_with_ci(path, ".rar") || ends_with_ci(path, ".zip")) return 1;
    if (parse_split_zip_pattern(path, &plen, &width)) return 1;
    return 0;
}

int dw8_archive_normalize_first_volume(const char *selected_path, char *out_first, size_t cap) {
    if (!selected_path || !selected_path[0] || !out_first || cap == 0u) return -1;

    size_t pref_len = 0u;
    int width = 0;
    if (parse_rar_part_pattern(selected_path, &pref_len, &width)) {
        int has_leading_zero = (width >= 2 && selected_path[pref_len] == '0');
        if (has_leading_zero) {
            if (snprintf(out_first, cap, "%.*s%0*d.rar",
                         (int)pref_len, selected_path, width, 1) >= (int)cap) {
                return -1;
            }
            if (access(out_first, F_OK) == 0) return 0;
        }
        if (snprintf(out_first, cap, "%.*s1.rar",
                     (int)pref_len, selected_path) >= (int)cap) {
            return -1;
        }
        return 0;
    }

    if (parse_split_zip_pattern(selected_path, &pref_len, &width)) {
        if (snprintf(out_first, cap, "%.*s%0*d",
                     (int)pref_len, selected_path, width, 1) >= (int)cap) {
            return -1;
        }
        return 0;
    }

    if (snprintf(out_first, cap, "%s", selected_path) >= (int)cap) return -1;
    return 0;
}

/* ============================================================================
 * Dynamic archive structure helpers
 * ============================================================================ */

static void archive_free(dw8_archive_t *arc) {
    if (!arc) return;
    for (uint32_t i = 0u; i < arc->num_vols; ++i) {
        if (arc->vols[i].mapped_ptr && arc->vols[i].mapped_len > 0u) {
            munmap((void *)(uintptr_t)arc->vols[i].mapped_ptr, arc->vols[i].mapped_len);
            arc->vols[i].mapped_ptr = NULL;
            arc->vols[i].mapped_len = 0u;
        }
        if (arc->vols[i].fd >= 0) {
            close(arc->vols[i].fd);
            arc->vols[i].fd = -1;
            __atomic_fetch_sub(&g_arc_open_fds, 1, __ATOMIC_RELAXED);
        }
    }
    free(arc->vols);
    free(arc->extents);
    free(arc->entries);
    free(arc);
}

static int archive_add_volume(dw8_archive_t *arc, const char *path, int *out_enoent) {
    if (out_enoent) *out_enoent = 0;
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        if (out_enoent && errno == ENOENT) *out_enoent = 1;
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return -1;
    }
#if defined(POSIX_FADV_RANDOM)
    if (st.st_size >= (off_t)(64LL * 1024LL * 1024LL)) {
        (void)posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM);
    }
#endif
    if (arc->num_vols >= arc->cap_vols) {
        uint32_t ncap = arc->cap_vols ? (arc->cap_vols * 2u) : 8u;
        dw8_arc_volume_t *nv = (dw8_arc_volume_t *)realloc(
            arc->vols, (size_t)ncap * sizeof(dw8_arc_volume_t));
        if (!nv) {
            close(fd);
            return -1;
        }
        arc->vols = nv;
        arc->cap_vols = ncap;
    }
    dw8_arc_volume_t *v = &arc->vols[arc->num_vols++];
    v->fd = fd;
    __atomic_fetch_add(&g_arc_open_fds, 1, __ATOMIC_RELAXED);
    v->size = (uint64_t)st.st_size;
    v->cum_start = arc->total_vol_bytes;
    v->mapped_ptr = NULL;
    v->mapped_len = 0u;
    if (v->size > 0ull && v->size <= DW8_ARC_MMAP_LIMIT) {
        void *mp = mmap(NULL, (size_t)v->size, PROT_READ, MAP_SHARED, fd, 0);
        if (mp != MAP_FAILED) {
            v->mapped_ptr = (const uint8_t *)mp;
            v->mapped_len = (size_t)v->size;
        }
    }
    snprintf(v->path, sizeof(v->path), "%s", path);
    arc->total_vol_bytes += v->size;
    return 0;
}

static int archive_add_extent(dw8_archive_t *arc, uint32_t vol_idx,
                              uint64_t logical_off, uint64_t phys_off, uint64_t length) {
    if (arc->num_extents >= arc->cap_extents) {
        uint32_t ncap = arc->cap_extents ? (arc->cap_extents * 2u) : 512u;
        dw8_arc_extent_t *ne = (dw8_arc_extent_t *)realloc(
            arc->extents, (size_t)ncap * sizeof(dw8_arc_extent_t));
        if (!ne) return -1;
        arc->extents = ne;
        arc->cap_extents = ncap;
    }
    dw8_arc_extent_t *ex = &arc->extents[arc->num_extents++];
    ex->vol_idx = vol_idx;
    ex->logical_off = logical_off;
    ex->phys_off = phys_off;
    ex->length = length;
    return 0;
}

static int archive_add_entry(dw8_archive_t *arc, const dw8_arc_entry_t *src, uint32_t *out_idx) {
    if (arc->num_entries >= arc->cap_entries) {
        uint32_t ncap = arc->cap_entries ? (arc->cap_entries * 2u) : 256u;
        dw8_arc_entry_t *ne = (dw8_arc_entry_t *)realloc(
            arc->entries, (size_t)ncap * sizeof(dw8_arc_entry_t));
        if (!ne) return -1;
        arc->entries = ne;
        arc->cap_entries = ncap;
    }
    uint32_t idx = arc->num_entries++;
    arc->entries[idx] = *src;
    if (out_idx) *out_idx = idx;
    return 0;
}

/* Normalize an internal archive member path (slashes -> '/', preserve orig, compute lower) */
static int normalize_member_raw(const char *raw, char *out_orig, size_t orig_cap,
                                char *out_lower, size_t lower_cap) {
    if (!raw || !out_orig || !out_lower) return 0;
    const char *p = raw;
    while (*p == '/' || *p == '\\' || (p[0] == '.' && (p[1] == '/' || p[1] == '\\'))) {
        if (p[0] == '.') p += 2;
        else p++;
    }
    size_t k = 0u;
    int prev_slash = 0;
    for (; *p; ++p) {
        unsigned char ch = (unsigned char)*p;
        if (ch == '\\') ch = '/';
        if (ch == '/') {
            if (prev_slash) continue;
            prev_slash = 1;
        } else {
            prev_slash = 0;
        }
        if (k + 1u >= orig_cap || k + 1u >= lower_cap) return 0;
        out_orig[k] = (char)ch;
        out_lower[k] = (ch >= 'A' && ch <= 'Z') ? (char)(ch + ('a' - 'A')) : (char)ch;
        k++;
    }
    while (k > 0u && out_orig[k - 1u] == '/') k--;
    out_orig[k] = '\0';
    out_lower[k] = '\0';
    return (k > 0u);
}

/* ============================================================================
 * RAR5 Multi-Volume Indexer
 * ============================================================================ */

static int rar5_read_vint(const uint8_t *buf, size_t len, size_t *pos, uint64_t *out) {
    uint64_t val = 0ull;
    unsigned shift = 0u;
    while (*pos < len) {
        uint8_t b = buf[(*pos)++];
        if (shift < 64u) {
            val |= (uint64_t)(b & 0x7Fu) << shift;
        }
        if ((b & 0x80u) == 0u) {
            *out = val;
            return 0;
        }
        shift += 7u;
        if (shift > 63u) return -1;
    }
    return -1;
}

static int rar5_extra_has_crypt(const uint8_t *extra, size_t extra_sz) {
    size_t pos = 0u;
    while (pos < extra_sz) {
        uint64_t rec_sz = 0ull;
        if (rar5_read_vint(extra, extra_sz, &pos, &rec_sz) != 0) break;
        if (rec_sz > extra_sz - pos) break;
        size_t rec_end = pos + (size_t)rec_sz;
        uint64_t rec_type = 0ull;
        if (rar5_read_vint(extra, rec_end, &pos, &rec_type) == 0) {
            if (rec_type == 0x01ull) return 1; /* FHEXTRA_CRYPT */
        }
        pos = rec_end;
    }
    return 0;
}

static void build_rar_next_vol_name(const char *first_vol, uint32_t next_1based,
                                    char *out, size_t cap) {
    size_t plen = 0u;
    int width = 0;
    if (parse_rar_part_pattern(first_vol, &plen, &width)) {
        if (width >= 2 && first_vol[plen] == '0') {
            snprintf(out, cap, "%.*s%0*u.rar", (int)plen, first_vol, width, next_1based);
        } else {
            snprintf(out, cap, "%.*s%u.rar", (int)plen, first_vol, next_1based);
        }
    } else {
        snprintf(out, cap, "%s", first_vol);
    }
}

static int index_rar5_archive(dw8_archive_t *arc, char *err_buf, size_t err_cap) {
    int enoent = 0;
    if (archive_add_volume(arc, arc->first_vol_path, &enoent) != 0) {
        snprintf(err_buf, err_cap, "无法打开压缩包: %s (%s)",
                 arc->first_vol_path, strerror(errno));
        return -1;
    }

    /* Check magic of volume 1 */
    uint8_t sig[8] = {0};
    if (arc->vols[0].size < 8ull || pread_full(arc->vols[0].fd, sig, 8u, 0ull) != 0) {
        snprintf(err_buf, err_cap, "读取 RAR 文件头失败");
        return -1;
    }
    if (memcmp(sig, kRar4Magic, sizeof(kRar4Magic)) == 0) {
        snprintf(err_buf, err_cap, "不支持旧版 RAR4 格式，请使用 RAR5 (-m0) 或 ZIP 格式");
        return -1;
    }
    if (memcmp(sig, kRar5Magic, sizeof(kRar5Magic)) != 0) {
        snprintf(err_buf, err_cap, "不是有效的 RAR5 压缩包");
        return -1;
    }

    /* If .partN.rar naming, open all consecutive parts (.part2.rar, .part3.rar, ...) */
    size_t plen = 0u;
    int width = 0;
    int is_part_series = parse_rar_part_pattern(arc->first_vol_path, &plen, &width);
    if (is_part_series) {
        for (uint32_t idx = 2u; idx <= 256u; ++idx) {
            char next_path[DW8_ARC_PATH_CAP];
            build_rar_next_vol_name(arc->first_vol_path, idx, next_path, sizeof(next_path));
            int next_enoent = 0;
            if (archive_add_volume(arc, next_path, &next_enoent) != 0) {
                if (next_enoent) break;
                snprintf(err_buf, err_cap, "无法打开分卷: %s (%s)",
                         next_path, strerror(errno));
                return -1;
            }
            uint8_t vsig[8] = {0};
            dw8_arc_volume_t *v = &arc->vols[arc->num_vols - 1u];
            if (v->size < 8ull || pread_full(v->fd, vsig, 8u, 0ull) != 0 ||
                memcmp(vsig, kRar5Magic, sizeof(kRar5Magic)) != 0) {
                snprintf(err_buf, err_cap, "分卷文件头损坏或非 RAR5: %s",
                         path_basename_c(next_path));
                return -1;
            }
        }
    }

    int32_t active_split_idx = -1;
    uint64_t active_logical_pos = 0ull;

    for (uint32_t vi = 0u; vi < arc->num_vols; ++vi) {
        const dw8_arc_volume_t *vol = &arc->vols[vi];
        uint64_t off = 8ull;
        int saw_next_vol = 0;

        while (off + 7ull <= vol->size) {
            uint8_t probe[16];
            size_t probe_len = (vol->size - off < sizeof(probe))
                                   ? (size_t)(vol->size - off)
                                   : sizeof(probe);
            if (pread_full(vol->fd, probe, probe_len, off) != 0) {
                snprintf(err_buf, err_cap, "读取 RAR5 块头失败: %s",
                         path_basename_c(vol->path));
                return -1;
            }

            uint32_t expected_crc = rd32_le(probe);
            size_t p0 = 4u;
            uint64_t hsize_u64 = 0ull;
            if (rar5_read_vint(probe, probe_len, &p0, &hsize_u64) != 0 ||
                hsize_u64 == 0ull || hsize_u64 > (16ull << 20)) {
                snprintf(err_buf, err_cap, "RAR5 块大小异常: %s",
                         path_basename_c(vol->path));
                return -1;
            }
            size_t size_vint_len = p0 - 4u;
            size_t hsize = (size_t)hsize_u64;
            if (off + (uint64_t)p0 + (uint64_t)hsize > vol->size) {
                snprintf(err_buf, err_cap, "RAR5 分卷截断: %s",
                         path_basename_c(vol->path));
                return -1;
            }

            size_t raw_len = size_vint_len + hsize;
            uint8_t stack_buf[2048];
            uint8_t *raw_hdr = (raw_len <= sizeof(stack_buf))
                                   ? stack_buf
                                   : (uint8_t *)malloc(raw_len);
            if (!raw_hdr) {
                snprintf(err_buf, err_cap, "内存不足");
                return -1;
            }
            if (pread_full(vol->fd, raw_hdr, raw_len, off + 4ull) != 0) {
                if (raw_hdr != stack_buf) free(raw_hdr);
                snprintf(err_buf, err_cap, "读取 RAR5 块内容失败");
                return -1;
            }

            uint32_t calc_crc = dw8_vfs_crc32_fast(0u, raw_hdr, raw_len);
            if (calc_crc != expected_crc) {
                if (raw_hdr != stack_buf) free(raw_hdr);
                snprintf(err_buf, err_cap, "RAR5 头部 CRC 校验失败: %s (请确认分卷下载完整)",
                         path_basename_c(vol->path));
                return -1;
            }

            const uint8_t *hdr = raw_hdr + size_vint_len;
            size_t hp = 0u;
            uint64_t htype = 0ull, hflags = 0ull, extra_sz = 0ull, data_sz = 0ull;
            if (rar5_read_vint(hdr, hsize, &hp, &htype) != 0 ||
                rar5_read_vint(hdr, hsize, &hp, &hflags) != 0) {
                if (raw_hdr != stack_buf) free(raw_hdr);
                snprintf(err_buf, err_cap, "解析 RAR5 块类型失败");
                return -1;
            }
            if ((hflags & 0x01ull) && rar5_read_vint(hdr, hsize, &hp, &extra_sz) != 0) {
                if (raw_hdr != stack_buf) free(raw_hdr);
                return -1;
            }
            if ((hflags & 0x02ull) && rar5_read_vint(hdr, hsize, &hp, &data_sz) != 0) {
                if (raw_hdr != stack_buf) free(raw_hdr);
                return -1;
            }
            if (extra_sz > hsize - hp) {
                if (raw_hdr != stack_buf) free(raw_hdr);
                snprintf(err_buf, err_cap, "RAR5 extra 区域越界");
                return -1;
            }
            uint64_t data_off = off + (uint64_t)p0 + (uint64_t)hsize;
            if (data_sz > vol->size - data_off) {
                if (raw_hdr != stack_buf) free(raw_hdr);
                snprintf(err_buf, err_cap, "RAR5 数据区越界或分卷未下载完整: %s",
                         path_basename_c(vol->path));
                return -1;
            }

            if (htype == 4ull) {
                if (raw_hdr != stack_buf) free(raw_hdr);
                snprintf(err_buf, err_cap, "不支持带密码的加密压缩包");
                return -1;
            }

            if (htype == 2ull) {
                uint64_t fflags = 0ull, unp_sz = 0ull, attrs = 0ull;
                uint64_t comp_info = 0ull, host_os = 0ull, nlen = 0ull;
                uint32_t fmtime = 0u, fcrc = 0u;
                int has_crc = 0;

                if (rar5_read_vint(hdr, hsize, &hp, &fflags) != 0 ||
                    rar5_read_vint(hdr, hsize, &hp, &unp_sz) != 0 ||
                    rar5_read_vint(hdr, hsize, &hp, &attrs) != 0) {
                    if (raw_hdr != stack_buf) free(raw_hdr);
                    return -1;
                }
                (void)attrs;
                if (fflags & 0x02ull) {
                    if (hp + 4u > hsize) {
                        if (raw_hdr != stack_buf) free(raw_hdr);
                        return -1;
                    }
                    fmtime = rd32_le(hdr + hp);
                    hp += 4u;
                }
                if (fflags & 0x04ull) {
                    if (hp + 4u > hsize) {
                        if (raw_hdr != stack_buf) free(raw_hdr);
                        return -1;
                    }
                    fcrc = rd32_le(hdr + hp);
                    has_crc = 1;
                    hp += 4u;
                }
                if (rar5_read_vint(hdr, hsize, &hp, &comp_info) != 0 ||
                    rar5_read_vint(hdr, hsize, &hp, &host_os) != 0 ||
                    rar5_read_vint(hdr, hsize, &hp, &nlen) != 0 ||
                    nlen > hsize - hp) {
                    if (raw_hdr != stack_buf) free(raw_hdr);
                    return -1;
                }
                (void)host_os;

                if (extra_sz > 0ull && rar5_extra_has_crypt(hdr + (hsize - (size_t)extra_sz), (size_t)extra_sz)) {
                    if (raw_hdr != stack_buf) free(raw_hdr);
                    snprintf(err_buf, err_cap, "不支持带密码的加密压缩包");
                    return -1;
                }

                int is_dir = (fflags & 0x01ull) != 0ull;
                if (!is_dir) {
                    char raw_name[512];
                    size_t copy_n = ((size_t)nlen < sizeof(raw_name) - 1u)
                                        ? (size_t)nlen
                                        : (sizeof(raw_name) - 1u);
                    memcpy(raw_name, hdr + hp, copy_n);
                    raw_name[copy_n] = '\0';

                    char norm_orig[DW8_ARC_REL_CAP];
                    char norm_lower[DW8_ARC_REL_CAP];
                    if (!normalize_member_raw(raw_name, norm_orig, sizeof(norm_orig),
                                              norm_lower, sizeof(norm_lower))) {
                        if (raw_hdr != stack_buf) free(raw_hdr);
                        snprintf(err_buf, err_cap, "压缩包内文件名过长或无效");
                        return -1;
                    }

                    int split_before = (hflags & 0x08ull) != 0ull;
                    int split_after  = (hflags & 0x10ull) != 0ull;
                    uint16_t rar_method = (uint16_t)((comp_info >> 7) & 0x07ull);
                    uint16_t enc_method = (rar_method == 0u) ? 0u : (uint16_t)(0x80u | rar_method);
                    int is_solid = (comp_info & 0x40ull) != 0ull;
                    if (is_solid && rar_method != 0u) enc_method = (uint16_t)(0x80u | rar_method);

                    if (split_before) {
                        if (active_split_idx < 0) {
                            if (raw_hdr != stack_buf) free(raw_hdr);
                            snprintf(err_buf, err_cap,
                                     (vi == 0u) ? "所选文件不是第一分卷，请确保 part1.rar 存在"
                                                : "分卷续接异常: %s",
                                     path_basename_c(vol->path));
                            return -1;
                        }
                        dw8_arc_entry_t *cur = &arc->entries[active_split_idx];
                        if (strcmp(cur->rel_lower, norm_lower) != 0) {
                            if (raw_hdr != stack_buf) free(raw_hdr);
                            snprintf(err_buf, err_cap, "跨卷文件名不一致: %s vs %s",
                                     cur->orig_rel, norm_orig);
                            return -1;
                        }
                        if (data_sz > 0ull) {
                            if (archive_add_extent(arc, vi, active_logical_pos, data_off, data_sz) != 0) {
                                if (raw_hdr != stack_buf) free(raw_hdr);
                                return -1;
                            }
                            cur->ext_count++;
                            cur->packed_size += data_sz;
                            active_logical_pos += data_sz;
                        }
                        if (has_crc) {
                            cur->has_crc = 1u;
                            cur->crc32 = fcrc;
                        }
                        if (!split_after) {
                            if (cur->comp_method == 0u && cur->packed_size != cur->unpacked_size) {
                                if (raw_hdr != stack_buf) free(raw_hdr);
                                snprintf(err_buf, err_cap, "文件大小与分卷总和不匹配: %s", cur->orig_rel);
                                return -1;
                            }
                            active_split_idx = -1;
                            active_logical_pos = 0ull;
                        }
                    } else {
                        if (active_split_idx >= 0) {
                            if (raw_hdr != stack_buf) free(raw_hdr);
                            snprintf(err_buf, err_cap, "前一跨卷文件未正确结束: %s",
                                     arc->entries[active_split_idx].orig_rel);
                            return -1;
                        }
                        dw8_arc_entry_t ent;
                        memset(&ent, 0, sizeof(ent));
                        snprintf(ent.rel_lower, sizeof(ent.rel_lower), "%s", norm_lower);
                        snprintf(ent.orig_rel, sizeof(ent.orig_rel), "%s", norm_orig);
                        ent.unpacked_size = unp_sz;
                        ent.packed_size   = data_sz;
                        ent.crc32         = fcrc;
                        ent.mtime         = fmtime;
                        ent.comp_method   = enc_method;
                        ent.has_crc       = (uint8_t)has_crc;
                        ent.is_game_file  = 1u;
                        ent.ext_first     = arc->num_extents;
                        ent.ext_count     = 0u;

                        if (data_sz > 0ull) {
                            if (archive_add_extent(arc, vi, 0ull, data_off, data_sz) != 0) {
                                if (raw_hdr != stack_buf) free(raw_hdr);
                                return -1;
                            }
                            ent.ext_count = 1u;
                        }
                        uint32_t new_idx = 0u;
                        if (archive_add_entry(arc, &ent, &new_idx) != 0) {
                            if (raw_hdr != stack_buf) free(raw_hdr);
                            return -1;
                        }
                        if (split_after) {
                            active_split_idx = (int32_t)new_idx;
                            active_logical_pos = data_sz;
                        } else if (ent.comp_method == 0u && ent.packed_size != ent.unpacked_size) {
                            if (raw_hdr != stack_buf) free(raw_hdr);
                            snprintf(err_buf, err_cap, "文件大小异常: %s", ent.orig_rel);
                            return -1;
                        }
                    }

                    if (split_after && (vi + 1u >= arc->num_vols)) {
                        char miss_name[DW8_ARC_PATH_CAP];
                        build_rar_next_vol_name(arc->first_vol_path, vi + 2u,
                                                miss_name, sizeof(miss_name));
                        if (raw_hdr != stack_buf) free(raw_hdr);
                        snprintf(err_buf, err_cap, "缺少分卷: %s", path_basename_c(miss_name));
                        return -1;
                    }
                }
            } else if (htype == 5ull) {
                uint64_t end_flags = 0ull;
                if (rar5_read_vint(hdr, hsize, &hp, &end_flags) == 0 && (end_flags & 0x01ull)) {
                    saw_next_vol = 1;
                }
                if (raw_hdr != stack_buf) free(raw_hdr);
                off = data_off + data_sz;
                break;
            }

            if (raw_hdr != stack_buf) free(raw_hdr);
            off = data_off + data_sz;
        }

        if (saw_next_vol && (vi + 1u >= arc->num_vols)) {
            char miss_name[DW8_ARC_PATH_CAP];
            build_rar_next_vol_name(arc->first_vol_path, vi + 2u, miss_name, sizeof(miss_name));
            snprintf(err_buf, err_cap, "缺少分卷: %s", path_basename_c(miss_name));
            return -1;
        }
        if (!saw_next_vol && active_split_idx < 0 && vi + 1u < arc->num_vols) {
            break;
        }
    }

    if (active_split_idx >= 0) {
        char miss_name[DW8_ARC_PATH_CAP];
        build_rar_next_vol_name(arc->first_vol_path, arc->num_vols + 1u,
                                miss_name, sizeof(miss_name));
        snprintf(err_buf, err_cap, "缺少后续分卷: %s", path_basename_c(miss_name));
        return -1;
    }
    return 0;
}

/* ============================================================================
 * ZIP / ZIP64 / Split .zip.001..NNN Indexer
 * ============================================================================ */

static int zip_concat_pread(const dw8_archive_t *arc, void *buf, size_t nbytes, uint64_t global_off) {
    if (global_off > arc->total_vol_bytes || nbytes > arc->total_vol_bytes - global_off) {
        return -1;
    }
    uint8_t *dst = (uint8_t *)buf;
    size_t done = 0u;
    uint32_t v = 0u;
    while (done < nbytes && v < arc->num_vols) {
        const dw8_arc_volume_t *vol = &arc->vols[v];
        uint64_t cur = global_off + done;
        if (cur >= vol->cum_start && cur < vol->cum_start + vol->size) {
            uint64_t in_vol = cur - vol->cum_start;
            size_t avail = (size_t)((vol->size - in_vol < (uint64_t)(nbytes - done))
                                        ? (vol->size - in_vol)
                                        : (uint64_t)(nbytes - done));
            if (pread_full(vol->fd, dst + done, avail, in_vol) != 0) return -1;
            done += avail;
        }
        v++;
    }
    return (done == nbytes) ? 0 : -1;
}

static int zip_add_sliced_extents(dw8_archive_t *arc, uint64_t data_global_off,
                                  uint64_t comp_sz, uint32_t *out_ext_first, uint32_t *out_ext_count) {
    *out_ext_first = arc->num_extents;
    *out_ext_count = 0u;
    if (comp_sz == 0ull) return 0;
    if (data_global_off > arc->total_vol_bytes || comp_sz > arc->total_vol_bytes - data_global_off) {
        return -1;
    }

    uint64_t done = 0ull;
    for (uint32_t v = 0u; v < arc->num_vols && done < comp_sz; ++v) {
        const dw8_arc_volume_t *vol = &arc->vols[v];
        uint64_t cur = data_global_off + done;
        if (cur >= vol->cum_start && cur < vol->cum_start + vol->size) {
            uint64_t in_vol = cur - vol->cum_start;
            uint64_t take = vol->size - in_vol;
            if (take > comp_sz - done) take = comp_sz - done;
            if (archive_add_extent(arc, v, done, in_vol, take) != 0) return -1;
            (*out_ext_count)++;
            done += take;
        }
    }
    return (done == comp_sz) ? 0 : -1;
}

static int index_zip_archive(dw8_archive_t *arc, char *err_buf, size_t err_cap) {
    int enoent = 0;
    if (archive_add_volume(arc, arc->first_vol_path, &enoent) != 0) {
        snprintf(err_buf, err_cap, "无法打开 ZIP 压缩包: %s (%s)",
                 arc->first_vol_path, strerror(errno));
        return -1;
    }

    size_t plen = 0u;
    int width = 0;
    if (parse_split_zip_pattern(arc->first_vol_path, &plen, &width)) {
        for (uint32_t idx = 2u; idx <= 999u; ++idx) {
            char next_path[DW8_ARC_PATH_CAP];
            snprintf(next_path, sizeof(next_path), "%.*s%0*u",
                     (int)plen, arc->first_vol_path, width, idx);
            int next_enoent = 0;
            if (archive_add_volume(arc, next_path, &next_enoent) != 0) {
                if (next_enoent) break;
                snprintf(err_buf, err_cap, "无法打开 ZIP 分卷: %s (%s)",
                         next_path, strerror(errno));
                return -1;
            }
        }
    }

    if (arc->total_vol_bytes < 22ull) {
        snprintf(err_buf, err_cap, "ZIP 文件过小或分卷缺失");
        return -1;
    }

    uint64_t win_sz = (arc->total_vol_bytes < DW8_ARC_EOCD_WINDOW)
                          ? arc->total_vol_bytes
                          : DW8_ARC_EOCD_WINDOW;
    uint64_t win_off = arc->total_vol_bytes - win_sz;
    uint8_t *tail = (uint8_t *)malloc((size_t)win_sz);
    if (!tail) {
        snprintf(err_buf, err_cap, "内存不足");
        return -1;
    }
    if (zip_concat_pread(arc, tail, (size_t)win_sz, win_off) != 0) {
        free(tail);
        snprintf(err_buf, err_cap, "读取 ZIP 末尾目录失败");
        return -1;
    }

    int64_t eocd_rel = -1;
    for (int64_t i = (int64_t)win_sz - 22; i >= 0; --i) {
        if (rd32_le(tail + i) == 0x06054B50u) {
            uint16_t clen = rd16_le(tail + i + 20);
            if ((uint64_t)i + 22ull + (uint64_t)clen == win_sz) {
                eocd_rel = i;
                break;
            }
        }
    }
    if (eocd_rel < 0) {
        free(tail);
        snprintf(err_buf, err_cap, "未找到 ZIP 结束目录 (可能分卷缺失或文件损坏)");
        return -1;
    }

    const uint8_t *eocd = tail + eocd_rel;
    uint16_t disk_no = rd16_le(eocd + 4);
    uint16_t cd_disk = rd16_le(eocd + 6);
    uint64_t cd_entries = rd16_le(eocd + 10);
    uint64_t cd_size    = rd32_le(eocd + 12);
    uint64_t cd_offset  = rd32_le(eocd + 16);
    uint64_t eocd_global_off = win_off + (uint64_t)eocd_rel;
    free(tail);

    /* Reject PKWare-style multi-disk ZIP spanning unless ZIP64 or single concatenated .zip.001 */
    if (disk_no != cd_disk && disk_no != 0xFFFFu) {
        snprintf(err_buf, err_cap, "不支持旧式多盘 PKZIP 分卷，请使用 ZIP64 或 .zip.001 切分卷");
        return -1;
    }

    /* Check ZIP64 End of Central Directory Locator (20 bytes before EOCD) */
    if (eocd_global_off >= 20ull) {
        uint8_t loc[20];
        if (zip_concat_pread(arc, loc, 20u, eocd_global_off - 20ull) == 0 &&
            rd32_le(loc) == 0x07064B50u) {
            uint64_t z64_off = rd64_le(loc + 8);
            uint8_t z64[56];
            if (zip_concat_pread(arc, z64, 56u, z64_off) != 0 ||
                rd32_le(z64) != 0x06064B50u) {
                snprintf(err_buf, err_cap, "ZIP64 目录头读取失败");
                return -1;
            }
            cd_entries = rd64_le(z64 + 32);
            cd_size    = rd64_le(z64 + 40);
            cd_offset  = rd64_le(z64 + 48);
        }
    }

    if (cd_size == 0ull || cd_size > (128ull << 20) ||
        cd_offset > arc->total_vol_bytes || cd_size > arc->total_vol_bytes - cd_offset) {
        snprintf(err_buf, err_cap, "ZIP 中央目录偏移或大小无效");
        return -1;
    }

    uint8_t *cd = (uint8_t *)malloc((size_t)cd_size);
    if (!cd) {
        snprintf(err_buf, err_cap, "内存不足");
        return -1;
    }
    if (zip_concat_pread(arc, cd, (size_t)cd_size, cd_offset) != 0) {
        free(cd);
        snprintf(err_buf, err_cap, "读取 ZIP 中央目录失败");
        return -1;
    }

    size_t pos = 0u;
    for (uint64_t ei = 0ull; ei < cd_entries && pos + 46u <= cd_size; ++ei) {
        const uint8_t *rec = cd + pos;
        if (rd32_le(rec) != 0x02014B50u) {
            free(cd);
            snprintf(err_buf, err_cap, "ZIP 中央目录记录签名无效");
            return -1;
        }
        uint16_t gp_flags   = rd16_le(rec + 8);
        uint16_t method     = rd16_le(rec + 10);
        uint16_t dtime      = rd16_le(rec + 12);
        uint16_t ddate      = rd16_le(rec + 14);
        uint32_t fcrc       = rd32_le(rec + 16);
        uint64_t comp_sz    = rd32_le(rec + 20);
        uint64_t uncomp_sz  = rd32_le(rec + 24);
        uint16_t nlen       = rd16_le(rec + 28);
        uint16_t xlen       = rd16_le(rec + 30);
        uint16_t clen       = rd16_le(rec + 32);
        uint64_t lhf_off    = rd32_le(rec + 42);
        pos += 46u;

        if ((size_t)nlen + xlen + clen > cd_size - pos) {
            free(cd);
            snprintf(err_buf, err_cap, "ZIP 中央目录记录越界");
            return -1;
        }

        if (gp_flags & 0x0001u) {
            free(cd);
            snprintf(err_buf, err_cap, "不支持带密码的加密压缩包");
            return -1;
        }

        const char *fname = (const char *)(cd + pos);
        const uint8_t *extra = cd + pos + nlen;
        pos += (size_t)nlen + xlen + clen;

        /* Resolve ZIP64 Extra Information Field (0x0001) if needed */
        size_t ep = 0u;
        while (ep + 4u <= xlen) {
            uint16_t tag = rd16_le(extra + ep);
            uint16_t sz  = rd16_le(extra + ep + 2);
            ep += 4u;
            if (sz > xlen - ep) break;
            if (tag == 0x0001u) {
                size_t zp = 0u;
                if (uncomp_sz == 0xFFFFFFFFull && zp + 8u <= sz) {
                    uncomp_sz = rd64_le(extra + ep + zp);
                    zp += 8u;
                }
                if (comp_sz == 0xFFFFFFFFull && zp + 8u <= sz) {
                    comp_sz = rd64_le(extra + ep + zp);
                    zp += 8u;
                }
                if (lhf_off == 0xFFFFFFFFull && zp + 8u <= sz) {
                    lhf_off = rd64_le(extra + ep + zp);
                    zp += 8u;
                }
                break;
            }
            ep += sz;
        }

        int is_dir = (nlen > 0u && (fname[nlen - 1u] == '/' || fname[nlen - 1u] == '\\'));
        if (is_dir) continue;

        char raw_name[512];
        size_t copy_n = (nlen < sizeof(raw_name) - 1u) ? nlen : (sizeof(raw_name) - 1u);
        memcpy(raw_name, fname, copy_n);
        raw_name[copy_n] = '\0';

        char norm_orig[DW8_ARC_REL_CAP];
        char norm_lower[DW8_ARC_REL_CAP];
        if (!normalize_member_raw(raw_name, norm_orig, sizeof(norm_orig),
                                  norm_lower, sizeof(norm_lower))) {
            continue;
        }

        uint8_t lfh[30];
        if (zip_concat_pread(arc, lfh, 30u, lhf_off) != 0 || rd32_le(lfh) != 0x04034B50u) {
            free(cd);
            snprintf(err_buf, err_cap, "读取 ZIP 本地文件头失败: %s", norm_orig);
            return -1;
        }
        uint16_t lfh_nlen = rd16_le(lfh + 26);
        uint16_t lfh_xlen = rd16_le(lfh + 28);
        uint64_t data_global_off = lhf_off + 30ull + lfh_nlen + lfh_xlen;

        dw8_arc_entry_t ent;
        memset(&ent, 0, sizeof(ent));
        snprintf(ent.rel_lower, sizeof(ent.rel_lower), "%s", norm_lower);
        snprintf(ent.orig_rel, sizeof(ent.orig_rel), "%s", norm_orig);
        ent.unpacked_size = uncomp_sz;
        ent.packed_size   = comp_sz;
        ent.crc32         = fcrc;
        ent.mtime         = dos_datetime_to_unix(dtime, ddate);
        ent.comp_method   = method;
        ent.has_crc       = 1u;
        ent.is_game_file  = 1u;

        if (zip_add_sliced_extents(arc, data_global_off, comp_sz,
                                   &ent.ext_first, &ent.ext_count) != 0) {
            free(cd);
            snprintf(err_buf, err_cap, "ZIP 数据区越界或分卷缺失: %s", ent.orig_rel);
            return -1;
        }
        if (archive_add_entry(arc, &ent, NULL) != 0) {
            free(cd);
            return -1;
        }
    }

    free(cd);
    return 0;
}

/* ============================================================================
 * Game-Root Auto-Prefix Stripping & Sorting
 * ============================================================================ */

static int entry_cmp_lower(const void *pa, const void *pb) {
    const dw8_arc_entry_t *a = (const dw8_arc_entry_t *)pa;
    const dw8_arc_entry_t *b = (const dw8_arc_entry_t *)pb;
    return cmp_unsigned_str(a->rel_lower, b->rel_lower);
}

static int archive_has_rel_raw(const dw8_archive_t *arc, const char *target_lower) {
    for (uint32_t i = 0u; i < arc->num_entries; ++i) {
        if (strcmp(arc->entries[i].rel_lower, target_lower) == 0) return 1;
    }
    return 0;
}

static void archive_finalize_game_tree(dw8_archive_t *arc) {
    char root_prefix[DW8_ARC_REL_CAP] = "";
    int found_launch = 0;
    int best_has_idx = 0;
    size_t best_plen = SIZE_MAX;

    for (uint32_t i = 0u; i < arc->num_entries; ++i) {
        const char *rl = arc->entries[i].rel_lower;
        size_t len = strlen(rl);
        size_t plen = 0u;
        int match = 0;
        if (strcmp(rl, "launch.exe") == 0) {
            match = 1;
            plen = 0u;
        } else if (len > 11u && strcmp(rl + len - 11u, "/launch.exe") == 0) {
            match = 1;
            plen = len - 10u; /* includes trailing '/' */
        }
        if (!match) continue;

        char idx_probe[DW8_ARC_REL_CAP];
        if (plen == 0u) {
            snprintf(idx_probe, sizeof(idx_probe), "linkdata.idx");
        } else {
            snprintf(idx_probe, sizeof(idx_probe), "%.*slinkdata.idx", (int)plen, rl);
        }
        int has_idx = archive_has_rel_raw(arc, idx_probe);
        if (!found_launch || (has_idx && !best_has_idx) ||
            (has_idx == best_has_idx && plen < best_plen)) {
            found_launch = 1;
            best_has_idx = has_idx;
            best_plen = plen;
            if (plen == 0u) root_prefix[0] = '\0';
            else snprintf(root_prefix, sizeof(root_prefix), "%.*s", (int)plen, rl);
        }
    }

    arc->has_launch_exe = found_launch;
    if (!found_launch && arc->num_entries > 0u) {
        int all_dw8 = 1;
        uint32_t non_apk = 0u;
        for (uint32_t i = 0u; i < arc->num_entries; ++i) {
            if (ends_with_ci(arc->entries[i].rel_lower, ".apk")) continue;
            non_apk++;
            if (strncmp(arc->entries[i].rel_lower, "dw8/", 4) != 0) {
                all_dw8 = 0;
                break;
            }
        }
        if (all_dw8 && non_apk > 0u) {
            snprintf(root_prefix, sizeof(root_prefix), "dw8/");
        }
    }
    size_t rplen = strlen(root_prefix);

    /* Compact down to game files (excluding outer launcher APKs/docs if root_prefix was detected) */
    uint32_t out_n = 0u;
    int all_store = 1;
    for (uint32_t i = 0u; i < arc->num_entries; ++i) {
        dw8_arc_entry_t e = arc->entries[i];
        if (rplen > 0u) {
            if (strncmp(e.rel_lower, root_prefix, rplen) != 0) continue;
            memmove(e.rel_lower, e.rel_lower + rplen, strlen(e.rel_lower + rplen) + 1u);
            memmove(e.orig_rel, e.orig_rel + rplen, strlen(e.orig_rel + rplen) + 1u);
        }
        if (e.rel_lower[0] == '\0' || ends_with_ci(e.rel_lower, ".apk")) continue;
        e.is_game_file = 1u;
        if (e.comp_method != 0u) all_store = 0;
        arc->entries[out_n++] = e;
    }
    arc->num_entries = out_n;
    arc->direct_play_supported = (out_n > 0u && all_store) ? 1 : 0;

    if (arc->num_entries > 1u) {
        qsort(arc->entries, arc->num_entries, sizeof(dw8_arc_entry_t), entry_cmp_lower);
    }
}

/* ============================================================================
 * Open / Index Dispatcher
 * ============================================================================ */

static dw8_archive_t *archive_open_and_index(const char *selected_path, char *err_buf, size_t err_cap) {
    char first_vol[DW8_ARC_PATH_CAP];
    if (dw8_archive_normalize_first_volume(selected_path, first_vol, sizeof(first_vol)) != 0) {
        snprintf(err_buf, err_cap, "压缩包路径无效");
        return NULL;
    }

    dw8_archive_t *arc = (dw8_archive_t *)calloc(1, sizeof(dw8_archive_t));
    if (!arc) {
        snprintf(err_buf, err_cap, "内存不足");
        return NULL;
    }
    snprintf(arc->first_vol_path, sizeof(arc->first_vol_path), "%s", first_vol);
    snprintf(arc->parent_dir, sizeof(arc->parent_dir), "%s", first_vol);
    char *slash = strrchr(arc->parent_dir, '/');
    if (slash && slash != arc->parent_dir) *slash = '\0';
    else if (slash == arc->parent_dir) arc->parent_dir[1] = '\0';
    else snprintf(arc->parent_dir, sizeof(arc->parent_dir), ".");

    int rc = -1;
    if (ends_with_ci(first_vol, ".rar")) {
        arc->format = DW8_ARC_FMT_RAR5;
        rc = index_rar5_archive(arc, err_buf, err_cap);
    } else if (dw8_archive_is_archive_path(first_vol)) {
        arc->format = DW8_ARC_FMT_ZIP;
        rc = index_zip_archive(arc, err_buf, err_cap);
    } else {
        snprintf(err_buf, err_cap, "不支持的压缩包后缀 (仅支持 RAR5 .rar/.part1.rar 与 .zip/.zip.001)");
    }

    if (rc != 0) {
        archive_free(arc);
        return NULL;
    }

    archive_finalize_game_tree(arc);
    return arc;
}

/* ============================================================================
 * Path Normalization & Archive Read Primitives
 * ============================================================================ */

static int archive_normalize_query(const dw8_archive_t *arc, const char *in_path,
                                   char *out, size_t cap, int allow_empty) {
    if (!in_path || !out || cap == 0u) return 0;
    const char *p = in_path;
    if (strncmp(p, "\\\\?\\", 4) == 0) p += 4;
    if (isalpha((unsigned char)p[0]) && p[1] == ':') {
        p += 2;
        if (*p == '\\' || *p == '/') p++;
        if (strncasecmp(p, "DW8\\", 4) == 0 || strncasecmp(p, "DW8/", 4) == 0) {
            p += 4;
        } else if (strncasecmp(p, "DW8", 3) == 0 && p[3] == '\0') {
            p += 3;
        }
    } else if (arc) {
        size_t fl = strlen(arc->first_vol_path);
        size_t dl = strlen(arc->parent_dir);
        if (fl > 0u && strncmp(p, arc->first_vol_path, fl) == 0 &&
            (p[fl] == '/' || p[fl] == '\\' || p[fl] == '\0')) {
            p += fl;
            if (*p == '/' || *p == '\\') p++;
        } else if (dl > 0u && strncmp(p, arc->parent_dir, dl) == 0 &&
                   (p[dl] == '/' || p[dl] == '\\' || p[dl] == '\0')) {
            p += dl;
            if (*p == '/' || *p == '\\') p++;
        }
    }

    while (*p == '/' || *p == '\\' || (p[0] == '.' && (p[1] == '/' || p[1] == '\\'))) {
        if (p[0] == '.') p += 2;
        else p++;
    }

    size_t k = 0u;
    int prev_slash = 0;
    for (; *p; ++p) {
        unsigned char ch = (unsigned char)*p;
        if (ch == '\\') ch = '/';
        if (ch == '/') {
            if (prev_slash) continue;
            prev_slash = 1;
        } else {
            prev_slash = 0;
            if (ch >= 'A' && ch <= 'Z') ch = (unsigned char)(ch + ('a' - 'A'));
        }
        if (k + 1u >= cap) return 0;
        out[k++] = (char)ch;
    }
    while (k > 0u && out[k - 1u] == '/') k--;
    if (k == 1u && out[0] == '.') k = 0u;
    out[k] = '\0';
    if (!allow_empty && k == 0u) return 0;
    return 1;
}

static int archive_bsearch_exact(const dw8_archive_t *arc, const char *key_lower, uint32_t *out_idx) {
    uint32_t lo = 0u;
    uint32_t hi = arc->num_entries;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        int cmp = cmp_unsigned_str(arc->entries[mid].rel_lower, key_lower);
        if (cmp == 0) {
            if (out_idx) *out_idx = mid;
            return 1;
        }
        if (cmp < 0) lo = mid + 1u;
        else hi = mid;
    }
    return 0;
}

static uint32_t archive_lower_bound(const dw8_archive_t *arc, const char *prefix_lower) {
    uint32_t lo = 0u;
    uint32_t hi = arc->num_entries;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (cmp_unsigned_str(arc->entries[mid].rel_lower, prefix_lower) < 0) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static ssize_t archive_pread_entry_direct(const dw8_archive_t *arc, uint32_t entry_idx,
                                          void *buf, size_t nbytes, uint64_t offset) {
    if (!arc || entry_idx >= arc->num_entries || !buf) return -1;
    const dw8_arc_entry_t *e = &arc->entries[entry_idx];
    if (e->comp_method != 0u) return -1;
    if (offset >= e->unpacked_size) return 0;

    uint64_t rem64 = e->unpacked_size - offset;
    size_t want = (rem64 < (uint64_t)nbytes) ? (size_t)rem64 : nbytes;
    if (want == 0u) return 0;

    uint8_t *dst = (uint8_t *)buf;
    size_t done = 0u;
    for (uint32_t k = 0u; k < e->ext_count && done < want; ++k) {
        const dw8_arc_extent_t *ex = &arc->extents[e->ext_first + k];
        uint64_t cur = offset + done;
        if (cur >= ex->logical_off && cur < ex->logical_off + ex->length) {
            uint64_t in_ex = cur - ex->logical_off;
            size_t chunk = (size_t)((ex->length - in_ex < (uint64_t)(want - done))
                                        ? (ex->length - in_ex)
                                        : (uint64_t)(want - done));
            const dw8_arc_volume_t *vol = &arc->vols[ex->vol_idx];
            uint64_t phys = ex->phys_off + in_ex;
            if (vol->mapped_ptr && phys + chunk <= vol->mapped_len) {
                neon_copy_bytes(dst + done, vol->mapped_ptr + phys, chunk);
            } else if (pread_full(vol->fd, dst + done, chunk, phys) != 0) {
                return -1;
            }
            done += chunk;
        }
    }
    return (ssize_t)done;
}

/* ============================================================================
 * Public Global Mounted VFS API
 * ============================================================================ */

int dw8_archive_mount(const char *archive_path, char *err_buf, size_t err_cap) {
    /* Verify Y700 policy: zero io_uring usage; handle EACCES fault-injection cleanly */
    if (dw8_y700_sim_fault_io_uring() == -1 && errno == EACCES) {
        fprintf(stderr, "[archive_vfs] io_uring DENIED (EACCES); using lock-free pread64 + mmap\n");
    }
    char local_err[512] = "";
    dw8_archive_t *arc = archive_open_and_index(archive_path, local_err, sizeof(local_err));
    if (!arc) {
        if (err_buf && err_cap > 0u) snprintf(err_buf, err_cap, "%s", local_err);
        return -1;
    }
    if (!arc->direct_play_supported) {
        archive_free(arc);
        if (err_buf && err_cap > 0u) {
            snprintf(err_buf, err_cap,
                     "该压缩包采用了压缩算法，不支持零解压随机直读，请使用【解压数据包】功能");
        }
        return -2;
    }

    pthread_rwlock_wrlock(&g_arc_rwlock);
    dw8_archive_t *old = g_mounted_arc;
    g_mounted_arc = arc;
    pthread_mutex_lock(&g_path_cache_mtx);
    path_cache_clear_locked(0);
    pthread_mutex_unlock(&g_path_cache_mtx);
    pthread_rwlock_unlock(&g_arc_rwlock);

    if (old) archive_free(old);
    fprintf(stderr, "[archive_vfs] Mounted %s (%u vol(s), %u game entries, %s)\n",
            arc->first_vol_path, arc->num_vols, arc->num_entries,
            (arc->format == DW8_ARC_FMT_RAR5) ? "RAR5-Store" : "ZIP-Store");
    return 0;
}

void dw8_archive_unmount(void) {
    pthread_rwlock_wrlock(&g_arc_rwlock);
    dw8_archive_t *old = g_mounted_arc;
    g_mounted_arc = NULL;
    pthread_mutex_lock(&g_path_cache_mtx);
    path_cache_clear_locked(1);
    pthread_mutex_unlock(&g_path_cache_mtx);
    pthread_rwlock_unlock(&g_arc_rwlock);
    if (old) archive_free(old);
}

int dw8_archive_is_mounted(void) {
    pthread_rwlock_rdlock(&g_arc_rwlock);
    int mounted = (g_mounted_arc != NULL) ? 1 : 0;
    pthread_rwlock_unlock(&g_arc_rwlock);
    return mounted;
}

int dw8_archive_lookup(const char *win_or_rel_path, uint32_t *out_entry_idx,
                       uint64_t *out_size, uint32_t *out_mtime) {
    pthread_rwlock_rdlock(&g_arc_rwlock);
    if (!g_mounted_arc) {
        pthread_rwlock_unlock(&g_arc_rwlock);
        return 0;
    }
    char key[DW8_ARC_REL_CAP];
    if (!archive_normalize_query(g_mounted_arc, win_or_rel_path, key, sizeof(key), 0)) {
        pthread_rwlock_unlock(&g_arc_rwlock);
        return 0;
    }

    const uint64_t h = path_cache_fnv1a64(key);
    const uint32_t slot_idx = (uint32_t)(h & (DW8_PATH_CACHE_SLOTS - 1u));
    pthread_mutex_lock(&g_path_cache_mtx);
    if (g_path_cache) {
        const dw8_path_cache_slot_t *s = &g_path_cache[slot_idx];
        if (s->valid && s->hash == h && strcmp(s->key, key) == 0) {
            g_path_cache_hits++;
            int hit = (int)s->hit_found;
            uint32_t eidx = s->entry_idx;
            uint64_t esz = s->size;
            uint32_t emt = s->mtime;
            pthread_mutex_unlock(&g_path_cache_mtx);
            pthread_rwlock_unlock(&g_arc_rwlock);
            if (hit) {
                if (out_entry_idx) *out_entry_idx = eidx;
                if (out_size)      *out_size = esz;
                if (out_mtime)     *out_mtime = emt;
            }
            return hit;
        }
    }
    pthread_mutex_unlock(&g_path_cache_mtx);

    uint32_t idx = 0u;
    int hit = archive_bsearch_exact(g_mounted_arc, key, &idx);
    uint64_t esz = hit ? g_mounted_arc->entries[idx].unpacked_size : 0u;
    uint32_t emt = hit ? g_mounted_arc->entries[idx].mtime : 0u;

    pthread_mutex_lock(&g_path_cache_mtx);
    if (!g_path_cache) {
        g_path_cache = (dw8_path_cache_slot_t *)calloc(
            DW8_PATH_CACHE_SLOTS, sizeof(*g_path_cache));
    }
    g_path_cache_misses++;
    if (g_path_cache) {
        dw8_path_cache_slot_t *s = &g_path_cache[slot_idx];
        if (s->valid) {
            g_path_cache_evictions++;
        }
        s->hash = h;
        s->size = esz;
        s->entry_idx = idx;
        s->mtime = emt;
        s->valid = 1u;
        s->hit_found = hit ? 1u : 0u;
        snprintf(s->key, sizeof(s->key), "%s", key);
    }
    pthread_mutex_unlock(&g_path_cache_mtx);

    if (hit) {
        if (out_entry_idx) *out_entry_idx = idx;
        if (out_size)      *out_size = esz;
        if (out_mtime)     *out_mtime = emt;
    }
    pthread_rwlock_unlock(&g_arc_rwlock);
    return hit;
}

int dw8_archive_is_dir_prefix(const char *win_or_rel_path) {
    pthread_rwlock_rdlock(&g_arc_rwlock);
    if (!g_mounted_arc || g_mounted_arc->num_entries == 0u) {
        pthread_rwlock_unlock(&g_arc_rwlock);
        return 0;
    }
    char key[DW8_ARC_REL_CAP];
    if (!archive_normalize_query(g_mounted_arc, win_or_rel_path, key, sizeof(key), 1)) {
        pthread_rwlock_unlock(&g_arc_rwlock);
        return 0;
    }
    if (key[0] == '\0') {
        pthread_rwlock_unlock(&g_arc_rwlock);
        return 1;
    }
    char prefix[DW8_ARC_REL_CAP + 2u];
    int n = snprintf(prefix, sizeof(prefix), "%s/", key);
    if (n <= 0 || (size_t)n >= sizeof(prefix)) {
        pthread_rwlock_unlock(&g_arc_rwlock);
        return 0;
    }
    uint32_t idx = archive_lower_bound(g_mounted_arc, prefix);
    int hit = (idx < g_mounted_arc->num_entries &&
               strncmp(g_mounted_arc->entries[idx].rel_lower, prefix, (size_t)n) == 0);
    pthread_rwlock_unlock(&g_arc_rwlock);
    return hit;
}

ssize_t dw8_archive_pread_entry(uint32_t entry_idx, void *buf, size_t nbytes, uint64_t offset) {
    pthread_rwlock_rdlock(&g_arc_rwlock);
    ssize_t r = archive_pread_entry_direct(g_mounted_arc, entry_idx, buf, nbytes, offset);
    pthread_rwlock_unlock(&g_arc_rwlock);
    return r;
}

int dw8_archive_read_entire_file(const char *rel_path, uint8_t **out_buf, size_t *out_size) {
    if (!rel_path || !out_buf || !out_size) return -1;
    *out_buf = NULL;
    *out_size = 0u;

    pthread_rwlock_rdlock(&g_arc_rwlock);
    if (!g_mounted_arc) {
        pthread_rwlock_unlock(&g_arc_rwlock);
        return -1;
    }
    char key[DW8_ARC_REL_CAP];
    uint32_t idx = 0u;
    if (!archive_normalize_query(g_mounted_arc, rel_path, key, sizeof(key), 0) ||
        !archive_bsearch_exact(g_mounted_arc, key, &idx)) {
        pthread_rwlock_unlock(&g_arc_rwlock);
        return -1;
    }
    uint64_t fsz = g_mounted_arc->entries[idx].unpacked_size;
    if (fsz > (512ull << 20)) {
        pthread_rwlock_unlock(&g_arc_rwlock);
        return -1;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)(fsz ? fsz : 1ull));
    if (!buf) {
        pthread_rwlock_unlock(&g_arc_rwlock);
        return -1;
    }
    ssize_t got = (fsz > 0ull) ? archive_pread_entry_direct(g_mounted_arc, idx, buf, (size_t)fsz, 0ull) : 0;
    pthread_rwlock_unlock(&g_arc_rwlock);
    if (got < 0 || (uint64_t)got != fsz) {
        free(buf);
        return -1;
    }
    *out_buf = buf;
    *out_size = (size_t)fsz;
    return 0;
}

int dw8_archive_enum_dir(const char *dir_rel, dw8_arc_enum_cb_t cb, void *userdata) {
    if (!cb) return 0;
    pthread_rwlock_rdlock(&g_arc_rwlock);
    if (!g_mounted_arc) {
        pthread_rwlock_unlock(&g_arc_rwlock);
        return 0;
    }
    char key[DW8_ARC_REL_CAP];
    if (!archive_normalize_query(g_mounted_arc, dir_rel, key, sizeof(key), 1)) {
        pthread_rwlock_unlock(&g_arc_rwlock);
        return 0;
    }
    char prefix[DW8_ARC_REL_CAP + 2u];
    size_t plen = 0u;
    if (key[0] == '\0') {
        prefix[0] = '\0';
        plen = 0u;
    } else {
        int n = snprintf(prefix, sizeof(prefix), "%s/", key);
        if (n <= 0 || (size_t)n >= sizeof(prefix)) {
            pthread_rwlock_unlock(&g_arc_rwlock);
            return 0;
        }
        plen = (size_t)n;
    }

    int any = 0;
    uint32_t idx = (plen > 0u) ? archive_lower_bound(g_mounted_arc, prefix) : 0u;
    for (; idx < g_mounted_arc->num_entries; ++idx) {
        const dw8_arc_entry_t *e = &g_mounted_arc->entries[idx];
        if (plen > 0u && strncmp(e->rel_lower, prefix, plen) != 0) break;
        any = 1;
        const char *sub = e->orig_rel + plen;
        const char *slash = strchr(sub, '/');
        if (slash) {
            size_t slen = (size_t)(slash - sub);
            if (slen > 0u && slen < DW8_ARC_REL_CAP) {
                char sdir[DW8_ARC_REL_CAP];
                memcpy(sdir, sub, slen);
                sdir[slen] = '\0';
                cb(sdir, 1, 0ull, 0u, userdata);
            }
        } else if (sub[0] != '\0') {
            cb(sub, 0, e->unpacked_size, e->mtime, userdata);
        }
    }
    pthread_rwlock_unlock(&g_arc_rwlock);
    return any;
}

/* ============================================================================
 * Standalone Non-Destructive Inspector
 * ============================================================================ */

int dw8_archive_inspect(const char *archive_path, dw8_archive_summary_t *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    if (!archive_path || !archive_path[0]) {
        snprintf(out->message, sizeof(out->message), "路径为空");
        return -1;
    }

    dw8_archive_t *arc = archive_open_and_index(archive_path, out->message, sizeof(out->message));
    if (!arc) {
        return -1;
    }

    out->format = arc->format;
    out->volume_count = (int)arc->num_vols;
    out->direct_play_supported = arc->direct_play_supported;
    out->game_file_count = arc->num_entries;
    snprintf(out->normalized_first_vol, sizeof(out->normalized_first_vol), "%s", arc->first_vol_path);

    int has_exe = 0, has_idx = 0, has_b0 = 0, has_b1 = 0, has_b2 = 0, has_b3 = 0, has_res = 0;
    for (uint32_t i = 0u; i < arc->num_entries; ++i) {
        const dw8_arc_entry_t *e = &arc->entries[i];
        out->total_unpacked_bytes += e->unpacked_size;

        if (strcmp(e->rel_lower, "launch.exe") == 0) has_exe = 1;
        else if (strcmp(e->rel_lower, "linkdata.idx") == 0) has_idx = 1;
        else if (strcmp(e->rel_lower, "linkdata0.bin") == 0) has_b0 = 1;
        else if (strcmp(e->rel_lower, "linkdata1.bin") == 0) has_b1 = 1;
        else if (strcmp(e->rel_lower, "linkdata2.bin") == 0) has_b2 = 1;
        else if (strcmp(e->rel_lower, "linkdata3.bin") == 0) has_b3 = 1;
        else if (strncmp(e->rel_lower, "res/", 4) == 0) {
            has_res = 1;
            const char *fn = e->rel_lower + 4;
            if (ends_with_ci(fn, ".bin")) {
                if (fn[0] == 'm') out->sd_movies++;
                else if (fn[0] == 'h') out->hd_movies++;
                else if (fn[0] == 'b') out->bgm_files++;
            }
        } else if (strncmp(e->rel_lower, "dw8_dlc_", 8) == 0 && ends_with_ci(e->rel_lower, ".dpk")) {
            if (e->comp_method == 0u && e->unpacked_size >= 32ull) {
                uint8_t dpk_hdr[16];
                if (archive_pread_entry_direct(arc, i, dpk_hdr, 16u, 0ull) == 16 &&
                    memcmp(dpk_hdr, "DW8DPK01", 8) == 0 && rd32_le(dpk_hdr + 8) == 1u) {
                    out->dpk_parts++;
                    out->dpk_entries += rd32_le(dpk_hdr + 12);
                }
            } else {
                out->dpk_parts++;
            }
        }
    }

    out->has_core_files = (has_exe && has_idx && has_b0 && has_b1 && has_b2 && has_b3 && has_res) ? 1 : 0;
    out->ok = 1;
    snprintf(out->message, sizeof(out->message),
             out->has_core_files
                 ? (out->direct_play_supported ? "OK: 支持零解压直读与解压" : "OK: 压缩包需解压后运行")
                 : "缺少部分 DW8 核心文件");
    archive_free(arc);
    return 0;
}

/* ============================================================================
 * Background Cancellable Extractor
 * ============================================================================ */

static int extract_one_entry_store(const dw8_archive_t *arc, const dw8_arc_entry_t *e,
                                   int out_fd, uint8_t *buf, uint32_t *out_crc) {
    uint32_t running_crc = (uint32_t)crc32(0L, Z_NULL, 0);
    for (uint32_t k = 0u; k < e->ext_count; ++k) {
        const dw8_arc_extent_t *ex = &arc->extents[e->ext_first + k];
        uint64_t rem = ex->length;
        uint64_t off = ex->phys_off;
        while (rem > 0ull) {
            pthread_mutex_lock(&g_ext_lock);
            int cancelled = g_ext_cancel;
            pthread_mutex_unlock(&g_ext_lock);
            if (cancelled) return -2;

            size_t chunk = (rem < (uint64_t)DW8_ARC_COPY_BUFSZ) ? (size_t)rem : DW8_ARC_COPY_BUFSZ;
            if (pread_full(arc->vols[ex->vol_idx].fd, buf, chunk, off) != 0) return -1;
            if (write_full(out_fd, buf, chunk) != 0) return -1;
            if (e->has_crc) {
                running_crc = dw8_vfs_crc32_fast(running_crc, buf, chunk);
            }
            off += chunk;
            rem -= chunk;

            pthread_mutex_lock(&g_ext_lock);
            g_ext_bytes_done += chunk;
            pthread_mutex_unlock(&g_ext_lock);
        }
    }
    if (out_crc) *out_crc = running_crc;
    return 0;
}

static int extract_one_entry_deflate(const dw8_archive_t *arc, const dw8_arc_entry_t *e,
                                     int out_fd, uint8_t *in_buf, uint8_t *out_buf, uint32_t *out_crc) {
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) return -1;

    uint32_t running_crc = (uint32_t)crc32(0L, Z_NULL, 0);
    int rc = 0;

    for (uint32_t k = 0u; k < e->ext_count && rc == 0; ++k) {
        const dw8_arc_extent_t *ex = &arc->extents[e->ext_first + k];
        uint64_t rem = ex->length;
        uint64_t off = ex->phys_off;
        while (rem > 0ull && rc == 0) {
            pthread_mutex_lock(&g_ext_lock);
            int cancelled = g_ext_cancel;
            pthread_mutex_unlock(&g_ext_lock);
            if (cancelled) {
                rc = -2;
                break;
            }

            size_t chunk = (rem < (uint64_t)DW8_ARC_COPY_BUFSZ) ? (size_t)rem : DW8_ARC_COPY_BUFSZ;
            if (pread_full(arc->vols[ex->vol_idx].fd, in_buf, chunk, off) != 0) {
                rc = -1;
                break;
            }
            off += chunk;
            rem -= chunk;

            zs.next_in = in_buf;
            zs.avail_in = (uInt)chunk;
            while (zs.avail_in > 0u) {
                zs.next_out = out_buf;
                zs.avail_out = (uInt)DW8_ARC_COPY_BUFSZ;
                int zret = inflate(&zs, Z_NO_FLUSH);
                size_t produced = (size_t)DW8_ARC_COPY_BUFSZ - zs.avail_out;
                if (produced > 0u) {
                    if (write_full(out_fd, out_buf, produced) != 0) {
                        rc = -1;
                        break;
                    }
                    if (e->has_crc) {
                        running_crc = dw8_vfs_crc32_fast(running_crc, out_buf, produced);
                    }
                    pthread_mutex_lock(&g_ext_lock);
                    g_ext_bytes_done += produced;
                    pthread_mutex_unlock(&g_ext_lock);
                }
                if (zret == Z_STREAM_END) break;
                if (zret != Z_OK && zret != Z_BUF_ERROR) {
                    rc = -1;
                    break;
                }
            }
        }
    }

    inflateEnd(&zs);
    if (out_crc) *out_crc = running_crc;
    return rc;
}

static void *extract_worker_thread(void *arg) {
    (void)arg;
    char src_path[DW8_ARC_PATH_CAP];
    char dst_dir[DW8_ARC_PATH_CAP];
    pthread_mutex_lock(&g_ext_lock);
    snprintf(src_path, sizeof(src_path), "%s", g_ext_src_path);
    snprintf(dst_dir, sizeof(dst_dir), "%s", g_ext_dst_dir);
    pthread_mutex_unlock(&g_ext_lock);

    char err_msg[512] = "";
    dw8_archive_t *arc = archive_open_and_index(src_path, err_msg, sizeof(err_msg));
    if (!arc) {
        pthread_mutex_lock(&g_ext_lock);
        g_ext_state = DW8_EXTRACT_FAILED;
        snprintf(g_ext_message, sizeof(g_ext_message), "%s", err_msg);
        pthread_mutex_unlock(&g_ext_lock);
        return NULL;
    }

    mkdir_p_path(dst_dir);

    /* Compute total bytes & additional space needed (handling existing destination overwrites) */
    uint64_t total_bytes = 0ull;
    uint64_t existing_bytes = 0ull;
    for (uint32_t i = 0u; i < arc->num_entries; ++i) {
        const dw8_arc_entry_t *e = &arc->entries[i];
        total_bytes += e->unpacked_size;
        char full[DW8_ARC_PATH_CAP + DW8_ARC_REL_CAP + 4u];
        snprintf(full, sizeof(full), "%s/%s", dst_dir, e->orig_rel);
        struct stat st;
        if (stat(full, &st) == 0 && S_ISREG(st.st_mode)) {
            uint64_t esz = (uint64_t)st.st_size;
            existing_bytes += (esz < e->unpacked_size) ? esz : e->unpacked_size;
        }
    }

    struct statvfs vfs;
    if (statvfs(dst_dir, &vfs) == 0) {
        uint64_t avail = (uint64_t)vfs.f_bavail * (uint64_t)vfs.f_frsize;
        uint64_t need = (total_bytes > existing_bytes) ? (total_bytes - existing_bytes) : 0ull;
        uint64_t headroom = 64ull << 20;
        if (avail < need + headroom) {
            double avail_gb = (double)avail / (1024.0 * 1024.0 * 1024.0);
            double need_gb  = (double)(need + headroom) / (1024.0 * 1024.0 * 1024.0);
            archive_free(arc);
            pthread_mutex_lock(&g_ext_lock);
            g_ext_state = DW8_EXTRACT_FAILED;
            snprintf(g_ext_message, sizeof(g_ext_message),
                     "目标磁盘剩余空间不足 (可用 %.2f GiB，需要 %.2f GiB)。请清理空间或直接使用【压缩包零解压直读】运行！",
                     avail_gb, need_gb);
            pthread_mutex_unlock(&g_ext_lock);
            return NULL;
        }
    }

    pthread_mutex_lock(&g_ext_lock);
    g_ext_files_total = arc->num_entries;
    g_ext_bytes_total = total_bytes;
    g_ext_files_done = 0u;
    g_ext_bytes_done = 0ull;
    snprintf(g_ext_message, sizeof(g_ext_message), "正在准备解压 %u 个游戏文件...", arc->num_entries);
    pthread_mutex_unlock(&g_ext_lock);

    uint8_t *buf_a = (uint8_t *)malloc(DW8_ARC_COPY_BUFSZ);
    uint8_t *buf_b = (uint8_t *)malloc(DW8_ARC_COPY_BUFSZ);
    if (!buf_a || !buf_b) {
        free(buf_a);
        free(buf_b);
        archive_free(arc);
        pthread_mutex_lock(&g_ext_lock);
        g_ext_state = DW8_EXTRACT_FAILED;
        snprintf(g_ext_message, sizeof(g_ext_message), "分配解压缓冲区失败");
        pthread_mutex_unlock(&g_ext_lock);
        return NULL;
    }

    int final_state = DW8_EXTRACT_DONE;
    char final_msg[512] = "";

    for (uint32_t i = 0u; i < arc->num_entries; ++i) {
        const dw8_arc_entry_t *e = &arc->entries[i];

        pthread_mutex_lock(&g_ext_lock);
        int cancelled = g_ext_cancel;
        snprintf(g_ext_current_file, sizeof(g_ext_current_file), "%s", e->orig_rel);
        pthread_mutex_unlock(&g_ext_lock);
        if (cancelled) {
            final_state = DW8_EXTRACT_CANCELLED;
            snprintf(final_msg, sizeof(final_msg), "已取消解压");
            break;
        }

        if (e->comp_method != 0u && e->comp_method != 8u) {
            final_state = DW8_EXTRACT_FAILED;
            snprintf(final_msg, sizeof(final_msg),
                     "文件 %s 使用了 RAR5 内部 LZ 压缩 (method=%u)，请使用 Store (-m0) 分卷或 ZIP 格式，或用 ZArchiver 解压",
                     e->orig_rel, (unsigned)(e->comp_method & 0x0Fu));
            break;
        }

        char dst_file[DW8_ARC_PATH_CAP + DW8_ARC_REL_CAP + 4u];
        char tmp_file[DW8_ARC_PATH_CAP + DW8_ARC_REL_CAP + 16u];
        snprintf(dst_file, sizeof(dst_file), "%s/%s", dst_dir, e->orig_rel);
        snprintf(tmp_file, sizeof(tmp_file), "%s.part_tmp", dst_file);

        char parent[DW8_ARC_PATH_CAP + DW8_ARC_REL_CAP + 4u];
        snprintf(parent, sizeof(parent), "%s", dst_file);
        char *ps = strrchr(parent, '/');
        if (ps && ps != parent) {
            *ps = '\0';
            mkdir_p_path(parent);
        }

        int out_fd = open(tmp_file, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (out_fd < 0) {
            final_state = DW8_EXTRACT_FAILED;
            snprintf(final_msg, sizeof(final_msg), "无法创建文件 %s (%s)", dst_file, strerror(errno));
            break;
        }

        uint32_t calc_crc = 0u;
        int rc = (e->comp_method == 0u)
                     ? extract_one_entry_store(arc, e, out_fd, buf_a, &calc_crc)
                     : extract_one_entry_deflate(arc, e, out_fd, buf_a, buf_b, &calc_crc);
        if (close(out_fd) != 0 && rc == 0) rc = -1;

        if (rc == -2) {
            unlink(tmp_file);
            final_state = DW8_EXTRACT_CANCELLED;
            snprintf(final_msg, sizeof(final_msg), "已取消解压");
            break;
        }
        if (rc != 0) {
            unlink(tmp_file);
            final_state = DW8_EXTRACT_FAILED;
            snprintf(final_msg, sizeof(final_msg), "解压失败: %s", e->orig_rel);
            break;
        }
        if (e->has_crc && calc_crc != e->crc32) {
            unlink(tmp_file);
            final_state = DW8_EXTRACT_FAILED;
            snprintf(final_msg, sizeof(final_msg),
                     "CRC32 校验失败: %s (expected 0x%08X, got 0x%08X)",
                     e->orig_rel, e->crc32, calc_crc);
            break;
        }
        if (rename(tmp_file, dst_file) != 0) {
            unlink(tmp_file);
            final_state = DW8_EXTRACT_FAILED;
            snprintf(final_msg, sizeof(final_msg), "重命名临时文件失败: %s (%s)",
                     dst_file, strerror(errno));
            break;
        }

        pthread_mutex_lock(&g_ext_lock);
        g_ext_files_done = i + 1u;
        pthread_mutex_unlock(&g_ext_lock);
    }

    if (final_state == DW8_EXTRACT_DONE) {
        snprintf(final_msg, sizeof(final_msg),
                 "解压完成：共 %u 个文件已就绪 (%s)", arc->num_entries, dst_dir);
    }

    free(buf_a);
    free(buf_b);
    archive_free(arc);

    pthread_mutex_lock(&g_ext_lock);
    g_ext_state = final_state;
    snprintf(g_ext_message, sizeof(g_ext_message), "%s", final_msg);
    pthread_mutex_unlock(&g_ext_lock);
    return NULL;
}

int dw8_archive_extract_start(const char *archive_path, const char *dest_dir,
                              char *err_buf, size_t err_cap) {
    if (!archive_path || !archive_path[0] || !dest_dir || !dest_dir[0]) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "压缩包或目标路径为空");
        return -1;
    }

    pthread_mutex_lock(&g_ext_lock);
    if (g_ext_state == DW8_EXTRACT_RUNNING) {
        pthread_mutex_unlock(&g_ext_lock);
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "已有解压任务正在进行");
        return -1;
    }
    int join_old = g_ext_thread_started;
    pthread_t old_th = g_ext_thread;
    g_ext_thread_started = 0;
    pthread_mutex_unlock(&g_ext_lock);

    if (join_old) {
        pthread_join(old_th, NULL);
    }

    pthread_mutex_lock(&g_ext_lock);
    g_ext_state = DW8_EXTRACT_RUNNING;
    g_ext_cancel = 0;
    g_ext_files_done = 0u;
    g_ext_files_total = 0u;
    g_ext_bytes_done = 0ull;
    g_ext_bytes_total = 0ull;
    g_ext_current_file[0] = '\0';
    snprintf(g_ext_message, sizeof(g_ext_message), "正在扫描压缩包索引...");
    snprintf(g_ext_src_path, sizeof(g_ext_src_path), "%s", archive_path);
    snprintf(g_ext_dst_dir, sizeof(g_ext_dst_dir), "%s", dest_dir);

    if (pthread_create(&g_ext_thread, NULL, extract_worker_thread, NULL) != 0) {
        g_ext_state = DW8_EXTRACT_FAILED;
        snprintf(g_ext_message, sizeof(g_ext_message), "创建解压线程失败");
        pthread_mutex_unlock(&g_ext_lock);
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "创建解压线程失败");
        return -1;
    }
    g_ext_thread_started = 1;
    pthread_mutex_unlock(&g_ext_lock);
    return 0;
}

void dw8_archive_extract_get_progress(
    int      *out_state,
    uint32_t *out_files_done,
    uint32_t *out_files_total,
    uint64_t *out_bytes_done,
    uint64_t *out_bytes_total,
    char     *out_current_file,
    size_t    current_file_cap,
    char     *out_message,
    size_t    message_cap
) {
    pthread_mutex_lock(&g_ext_lock);
    if (out_state)       *out_state       = g_ext_state;
    if (out_files_done)  *out_files_done  = g_ext_files_done;
    if (out_files_total) *out_files_total = g_ext_files_total;
    if (out_bytes_done)  *out_bytes_done  = g_ext_bytes_done;
    if (out_bytes_total) *out_bytes_total = g_ext_bytes_total;
    if (out_current_file && current_file_cap > 0u) {
        snprintf(out_current_file, current_file_cap, "%s", g_ext_current_file);
    }
    if (out_message && message_cap > 0u) {
        snprintf(out_message, message_cap, "%s", g_ext_message);
    }
    pthread_mutex_unlock(&g_ext_lock);
}

void dw8_archive_extract_cancel(void) {
    pthread_mutex_lock(&g_ext_lock);
    g_ext_cancel = 1;
    pthread_mutex_unlock(&g_ext_lock);
}

void dw8_archive_extract_shutdown(void) {
    pthread_mutex_lock(&g_ext_lock);
    g_ext_cancel = 1;
    int started = g_ext_thread_started;
    pthread_t th = g_ext_thread;
    g_ext_thread_started = 0;
    pthread_mutex_unlock(&g_ext_lock);

    if (started) {
        pthread_join(th, NULL);
    }

    pthread_mutex_lock(&g_ext_lock);
    if (g_ext_state == DW8_EXTRACT_RUNNING) {
        g_ext_state = DW8_EXTRACT_CANCELLED;
    }
    g_ext_cancel = 0;
    pthread_mutex_unlock(&g_ext_lock);
}

void dw8_archive_path_cache_reset(void) {
    pthread_mutex_lock(&g_path_cache_mtx);
    path_cache_clear_locked(1);
    pthread_mutex_unlock(&g_path_cache_mtx);
}

void dw8_archive_path_cache_get_stats(uint64_t *out_hits, uint64_t *out_misses,
                                      uint64_t *out_evictions, uint32_t *out_allocated) {
    pthread_mutex_lock(&g_path_cache_mtx);
    if (out_hits)      *out_hits = g_path_cache_hits;
    if (out_misses)    *out_misses = g_path_cache_misses;
    if (out_evictions) *out_evictions = g_path_cache_evictions;
    if (out_allocated) *out_allocated = (g_path_cache != NULL) ? 1u : 0u;
    pthread_mutex_unlock(&g_path_cache_mtx);
}

int dw8_archive_get_open_fd_count(void) {
    return __atomic_load_n(&g_arc_open_fds, __ATOMIC_ACQUIRE);
}

int dw8_archive_is_extract_thread_alive(void) {
    pthread_mutex_lock(&g_ext_lock);
    int alive = (g_ext_thread_started && g_ext_state == DW8_EXTRACT_RUNNING) ? 1 : 0;
    pthread_mutex_unlock(&g_ext_lock);
    return alive;
}
