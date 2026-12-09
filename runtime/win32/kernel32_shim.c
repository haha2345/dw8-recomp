/*
 * runtime/win32/kernel32_shim.c
 *
 * Stage-1 Win32 KERNEL32.dll shim covering all 122 imports of Launch.exe.
 * Portable across Linux x86_64 and Android ARM64 (POSIX + pthreads + 64-bit off_t).
 */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64

#include "win32_common.h"
#include "../core/dispatch.h"
#include "../core/mem.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

/* ============================================================================
 * Global process/path state & helpers
 * ============================================================================ */
static char g_game_dir[1024] = ".";
static char g_cwd_win[1024]  = "C:\\DW8";
static char g_exe_win[1024]  = "C:\\DW8\\Launch.exe";

static uint32_t g_cmdline_a_va = 0;
static uint32_t g_env_w_va     = 0;
static uint32_t g_process_heap = 0x00100000u;
static uint32_t g_unhandled_filter = 0;
static uint32_t g_std_handles[3] = { 0xFFFFFF01u, 0xFFFFFF02u, 0xFFFFFF03u }; /* stdin, stdout, stderr */

static _Thread_local uint32_t g_tls_last_error = 0;
static _Thread_local uint32_t g_tls_tid = 0;
static _Thread_local int      g_tls_thread_priority = 0;
static _Thread_local uint32_t g_tls_tib_va = 0;
static _Thread_local uint32_t g_tls_stack_bottom = 0;
static _Thread_local uint32_t g_tls_stack_size = 0;
static uint32_t g_next_tid = 1000u;

/* ============================================================================
 * Thread-safe 2-way set-associative case-insensitive path resolution cache
 * (1,024 sets x 2 ways x 512 B = 1.00 MiB; avoids repeated FUSE opendir/readdir)
 * ============================================================================ */
#define DW8_PATH_CACHE_SETS  1024u
#define DW8_PATH_CACHE_WAYS  2u
#define DW8_PATH_KEY_CAP     192u
#define DW8_PATH_VAL_CAP     308u

typedef struct {
    uint32_t gen;
    uint32_t hash;
    uint8_t  is_abs;
    uint8_t  pad[3];
    char     key_lower[DW8_PATH_KEY_CAP];
    char     host_path[DW8_PATH_VAL_CAP];
} path_cache_slot_t;

_Static_assert(sizeof(path_cache_slot_t) == 512, "path_cache_slot_t must be 512 bytes");

static pthread_mutex_t   g_path_cache_lock = PTHREAD_MUTEX_INITIALIZER;
static path_cache_slot_t g_path_cache[DW8_PATH_CACHE_SETS][DW8_PATH_CACHE_WAYS];
static uint8_t           g_path_cache_victim[DW8_PATH_CACHE_SETS];
static uint32_t          g_path_cache_gen = 1u;
static uint64_t          g_path_cache_lookups = 0ull;
static uint64_t          g_path_cache_hits = 0ull;
static uint32_t          g_fadvise_random_count = 0u;

void dw8_win32_invalidate_path_cache(void) {
    pthread_mutex_lock(&g_path_cache_lock);
    g_path_cache_gen++;
    if (g_path_cache_gen == 0u) {
        memset(g_path_cache, 0, sizeof(g_path_cache));
        g_path_cache_gen = 1u;
    }
    pthread_mutex_unlock(&g_path_cache_lock);
}

void dw8_win32_get_path_cache_stats(uint64_t *out_lookups, uint64_t *out_hits, uint32_t *out_fadv_random) {
    pthread_mutex_lock(&g_path_cache_lock);
    if (out_lookups) *out_lookups = g_path_cache_lookups;
    if (out_hits)    *out_hits    = g_path_cache_hits;
    pthread_mutex_unlock(&g_path_cache_lock);
    if (out_fadv_random) {
        *out_fadv_random = __atomic_load_n(&g_fadvise_random_count, __ATOMIC_RELAXED);
    }
}

static int path_cache_make_key(const char *rel_path, uint8_t is_abs,
                               char out_key[DW8_PATH_KEY_CAP], uint32_t *out_hash) {
    const char *p = rel_path;
    while (*p == '/') p++;
    uint32_t h = 2166136261u ^ (is_abs ? 0x9E3779B9u : 0u);
    size_t k = 0;
    int prev_slash = 0;
    for (; *p; ++p) {
        unsigned char ch = (unsigned char)*p;
        if (ch == '/') {
            if (prev_slash) continue;
            prev_slash = 1;
        } else {
            prev_slash = 0;
            if (ch >= 'A' && ch <= 'Z') ch = (unsigned char)(ch + ('a' - 'A'));
        }
        if (k + 1 >= DW8_PATH_KEY_CAP) return 0; /* too long for cache */
        out_key[k++] = (char)ch;
        h ^= (uint32_t)ch;
        h *= 16777619u;
    }
    while (k > 0 && out_key[k - 1] == '/') k--;
    out_key[k] = '\0';
    if (h == 0u) h = 1u;
    *out_hash = h;
    return 1;
}

static int path_cache_lookup(uint8_t is_abs, uint32_t hash, const char *key_lower,
                             char *out, size_t cap) {
    uint32_t set_idx = hash & (DW8_PATH_CACHE_SETS - 1u);
    pthread_mutex_lock(&g_path_cache_lock);
    g_path_cache_lookups++;
    for (uint32_t w = 0; w < DW8_PATH_CACHE_WAYS; ++w) {
        const path_cache_slot_t *s = &g_path_cache[set_idx][w];
        if (s->gen == g_path_cache_gen && s->hash == hash && s->is_abs == is_abs &&
            strcmp(s->key_lower, key_lower) == 0) {
            g_path_cache_victim[set_idx] = (uint8_t)(1u - w);
            snprintf(out, cap, "%s", s->host_path);
            g_path_cache_hits++;
            pthread_mutex_unlock(&g_path_cache_lock);
            return 1;
        }
    }
    pthread_mutex_unlock(&g_path_cache_lock);
    return 0;
}

static void path_cache_store(uint8_t is_abs, uint32_t hash, const char *key_lower,
                             const char *resolved_host) {
    size_t hlen = strlen(resolved_host);
    if (hlen == 0 || hlen >= DW8_PATH_VAL_CAP) return;

    uint32_t set_idx = hash & (DW8_PATH_CACHE_SETS - 1u);
    pthread_mutex_lock(&g_path_cache_lock);
    uint32_t target_way = g_path_cache_victim[set_idx] & 1u;
    for (uint32_t w = 0; w < DW8_PATH_CACHE_WAYS; ++w) {
        const path_cache_slot_t *s = &g_path_cache[set_idx][w];
        if (s->gen != g_path_cache_gen) {
            target_way = w;
            break;
        }
        if (s->hash == hash && s->is_abs == is_abs && strcmp(s->key_lower, key_lower) == 0) {
            target_way = w;
            break;
        }
    }
    path_cache_slot_t *dst = &g_path_cache[set_idx][target_way];
    dst->gen    = g_path_cache_gen;
    dst->hash   = hash;
    dst->is_abs = is_abs;
    snprintf(dst->key_lower, DW8_PATH_KEY_CAP, "%s", key_lower);
    memcpy(dst->host_path, resolved_host, hlen + 1);
    g_path_cache_victim[set_idx] = (uint8_t)(1u - target_way);
    pthread_mutex_unlock(&g_path_cache_lock);
}

void dw8_win32_set_game_dir(const char *dir) {
    if (dir && dir[0]) {
        snprintf(g_game_dir, sizeof(g_game_dir), "%s", dir);
        size_t n = strlen(g_game_dir);
        while (n > 1 && g_game_dir[n - 1] == '/') g_game_dir[--n] = '\0';
        if (chdir(g_game_dir) != 0) {
            /* best-effort host CWD sync */
        }
        dw8_win32_invalidate_path_cache();
    }
}

const char *dw8_win32_get_game_dir(void) {
    return g_game_dir;
}

void dw8_win32_set_exe_path(const char *win_path) {
    if (win_path && win_path[0]) {
        snprintf(g_exe_win, sizeof(g_exe_win), "%s", win_path);
    }
}

void dw8_set_last_error(CPU *c, uint32_t err) {
    g_tls_last_error = err;
    if (c && c->fs_base >= DW8_TIB_BASE && c->fs_base < DW8_TIB_END) {
        FS_WR32(c, 0x34u, err);
    }
}

uint32_t dw8_get_last_error(CPU *c) {
    if (c && c->fs_base >= DW8_TIB_BASE && c->fs_base < DW8_TIB_END) {
        return FS_RD32(c, 0x34u);
    }
    return g_tls_last_error;
}

void dw8_read_guid(uint32_t va, dw8_guid_t *out) {
    out->data1 = rd32(va + 0);
    out->data2 = rd16(va + 4);
    out->data3 = rd16(va + 6);
    for (int i = 0; i < 8; ++i) out->data4[i] = rd8(va + 8u + (uint32_t)i);
}

int dw8_guid_eq(const dw8_guid_t *a, const dw8_guid_t *b) {
    return a->data1 == b->data1 && a->data2 == b->data2 &&
           a->data3 == b->data3 && memcmp(a->data4, b->data4, 8) == 0;
}

void dw8_guid_format(const dw8_guid_t *g, char *buf, size_t cap) {
    snprintf(buf, cap, "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             g->data1, g->data2, g->data3,
             g->data4[0], g->data4[1], g->data4[2], g->data4[3],
             g->data4[4], g->data4[5], g->data4[6], g->data4[7]);
}

uint64_t dw8_monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static uint64_t unix_to_filetime(time_t sec, long nsec) {
    /* Windows FILETIME epoch: Jan 1, 1601; Unix epoch: Jan 1, 1970 */
    const uint64_t EPOCH_DIFF = 11644473600ull;
    return ((uint64_t)sec + EPOCH_DIFF) * 10000000ull + (uint64_t)(nsec / 100);
}

/* Case-insensitive component-by-component path resolution on POSIX (with 2048-slot cache) */
static void resolve_case_insensitive(const char *base_dir, const char *rel_path,
                                     char *out, size_t cap, int for_write) {
    uint8_t is_abs = (rel_path[0] == '/') ? 1u : 0u;
    int has_dot_nav = (strstr(rel_path, "..") != NULL) || (strncmp(rel_path, "./", 2) == 0) ||
                      (strstr(rel_path, "/.") != NULL);
    char cache_key[DW8_PATH_KEY_CAP];
    uint32_t cache_hash = 0u;
    int cacheable = (!has_dot_nav) && path_cache_make_key(rel_path, is_abs, cache_key, &cache_hash);
    if (cacheable && path_cache_lookup(is_abs, cache_hash, cache_key, out, cap)) {
        return;
    }

    char cur[1024];
    if (rel_path[0] == '/') {
        snprintf(cur, sizeof(cur), "/");
        rel_path++;
    } else {
        snprintf(cur, sizeof(cur), "%s", base_dir);
    }

    int all_existed = 1;
    char copy[1024];
    snprintf(copy, sizeof(copy), "%s", rel_path);
    char *saveptr = NULL;
    char *tok = strtok_r(copy, "/", &saveptr);
    while (tok) {
        if (strcmp(tok, ".") == 0) {
            tok = strtok_r(NULL, "/", &saveptr);
            continue;
        }
        if (strcmp(tok, "..") == 0) {
            char *slash = strrchr(cur, '/');
            if (slash && slash != cur) *slash = '\0';
            tok = strtok_r(NULL, "/", &saveptr);
            continue;
        }

        char cand[1024];
        if (strcmp(cur, "/") == 0) {
            snprintf(cand, sizeof(cand), "/%s", tok);
        } else {
            snprintf(cand, sizeof(cand), "%s/%s", cur, tok);
        }

        struct stat st;
        if (stat(cand, &st) == 0) {
            snprintf(cur, sizeof(cur), "%s", cand);
        } else {
            /* Scan parent directory for case-insensitive match */
            int matched = 0;
            DIR *d = opendir(cur);
            if (d) {
                struct dirent *ent;
                while ((ent = readdir(d)) != NULL) {
                    if (strcasecmp(ent->d_name, tok) == 0) {
                        if (strcmp(cur, "/") == 0) {
                            snprintf(cur, sizeof(cur), "/%s", ent->d_name);
                        } else {
                            size_t clen = strlen(cur);
                            if (clen + 1 < sizeof(cur)) {
                                snprintf(cur + clen, sizeof(cur) - clen, "/%s", ent->d_name);
                            }
                        }
                        matched = 1;
                        break;
                    }
                }
                closedir(d);
            }
            if (!matched) {
                all_existed = 0;
                snprintf(cur, sizeof(cur), "%s", cand);
                if (for_write) {
                    /* Keep remaining components verbatim */
                    char *rest = strtok_r(NULL, "", &saveptr);
                    if (rest) {
                        size_t len = strlen(cur);
                        snprintf(cur + len, sizeof(cur) - len, "/%s", rest);
                    }
                    break;
                }
            }
        }
        tok = strtok_r(NULL, "/", &saveptr);
    }
    if (cacheable && all_existed) {
        path_cache_store(is_abs, cache_hash, cache_key, cur);
    }
    snprintf(out, cap, "%s", cur);
}

int dw8_win32_resolve_path(const char *win_path, char *out_host, size_t cap, int for_write) {
    if (!win_path || !out_host || cap == 0) return -1;
    char norm[1024];
    size_t j = 0;
    const char *p = win_path;

    /* Strip \\?\ prefix if present */
    if (strncmp(p, "\\\\?\\", 4) == 0) p += 4;

    /* Map "C:\DW8\..." or "C:\Users\...\Documents\..." cleanly */
    if (isalpha((unsigned char)p[0]) && p[1] == ':') {
        const char *after = p + 2;
        if (*after == '\\' || *after == '/') after++;
        if (strncasecmp(after, "DW8\\", 4) == 0 || strncasecmp(after, "DW8/", 4) == 0) {
            p = after + 4;
        } else if (strncasecmp(after, "DW8", 3) == 0 && after[3] == '\0') {
            snprintf(out_host, cap, "%s", g_game_dir);
            return 0;
        } else if (strncasecmp(after, "save", 4) == 0 || strncasecmp(after, "Users", 5) == 0) {
            /* Redirect Documents/save paths into <game_dir>/dw8_save */
            char save_base[1024];
            snprintf(save_base, sizeof(save_base), "%s/dw8_save", g_game_dir);
            mkdir(save_base, 0755);
            const char *sub = strrchr(after, '\\');
            if (!sub) sub = strrchr(after, '/');
            snprintf(out_host, cap, "%s/%s", save_base, sub ? sub + 1 : after);
            return 0;
        } else {
            p = after;
        }
    }

    for (; *p && j + 1 < sizeof(norm); ++p) {
        norm[j++] = (*p == '\\') ? '/' : *p;
    }
    norm[j] = '\0';

    if (norm[0] == '\0' || strcmp(norm, ".") == 0) {
        snprintf(out_host, cap, "%s", g_game_dir);
        return 0;
    }

    /* If already a real absolute POSIX path that exists (e.g. from SHGetSpecialFolderPathA) */
    if (norm[0] == '/') {
        resolve_case_insensitive("/", norm, out_host, cap, for_write);
    } else {
        resolve_case_insensitive(g_game_dir, norm, out_host, cap, for_write);
    }
    return 0;
}

/* ============================================================================
 * Kernel object handle table (files, events, mutexes, semaphores, threads, find)
 * ============================================================================ */
typedef enum {
    HOBJ_NONE = 0,
    HOBJ_FILE,
    HOBJ_EVENT,
    HOBJ_MUTEX,
    HOBJ_SEMAPHORE,
    HOBJ_THREAD,
    HOBJ_FIND
} hobj_kind_t;

typedef struct {
    hobj_kind_t kind;
    int         in_use;
    union {
        struct {
            int  fd;
            int  is_std;
        } file;
        struct {
            pthread_mutex_t mtx;
            pthread_cond_t  cv;
            int             manual_reset;
            int             signaled;
            uint32_t        pulse_gen;
            uint32_t        pulse_credits;
            uint32_t        waiters;
        } event;
        struct {
            pthread_mutex_t mtx;
            pthread_cond_t  cv;
            uint32_t        owner_tid;
            int             lock_count;
        } mutex;
        struct {
            pthread_mutex_t mtx;
            pthread_cond_t  cv;
            int32_t         count;
            int32_t         max_count;
        } sem;
        struct {
            pthread_t       pt;
            pthread_mutex_t mtx;
            pthread_cond_t  cv;
            uint32_t        tid;
            uint32_t        start_va;
            uint32_t        param;
            uint32_t        exit_code;
            int             suspended;
            int             exited;
            int             priority;
            pid_t           ktid;
        } thread;
        struct {
            DIR *dir;
            char dir_path[1024];
            char pattern[256];
        } find;
    } u;
} kobj_t;

#define DW8_MAX_HANDLES 8192
#define DW8_HANDLE_BASE 0x00010000u

static pthread_mutex_t g_htbl_lock = PTHREAD_MUTEX_INITIALIZER;
static kobj_t g_htbl[DW8_MAX_HANDLES];
static _Thread_local kobj_t *g_tls_thread_obj = NULL;

static uint32_t htbl_alloc(hobj_kind_t kind, kobj_t **out_obj) {
    pthread_mutex_lock(&g_htbl_lock);
    for (uint32_t i = 1; i < DW8_MAX_HANDLES; ++i) {
        if (!g_htbl[i].in_use) {
            memset(&g_htbl[i], 0, sizeof(g_htbl[i]));
            g_htbl[i].in_use = 1;
            g_htbl[i].kind = kind;
            if (out_obj) *out_obj = &g_htbl[i];
            pthread_mutex_unlock(&g_htbl_lock);
            return DW8_HANDLE_BASE + i;
        }
    }
    pthread_mutex_unlock(&g_htbl_lock);
    return 0;
}

static kobj_t *htbl_get(uint32_t h) {
    if (h < DW8_HANDLE_BASE) return NULL;
    uint32_t idx = h - DW8_HANDLE_BASE;
    if (idx == 0 || idx >= DW8_MAX_HANDLES) return NULL;
    if (!g_htbl[idx].in_use) return NULL;
    return &g_htbl[idx];
}

/* ============================================================================
 * CriticalSection registry (O(1) lock-free fast path via tag at CS+0x10 LockSemaphore)
 * Tag format: 0xC5000000 | ((gen & 0xFFF) << 12) | (idx & 0xFFF)
 * ============================================================================ */
#define DW8_MAX_CS         4096u
#define DW8_CS_MAGIC_MASK  0xFF000000u
#define DW8_CS_MAGIC_VAL   0xC5000000u
typedef struct {
    uint32_t        guest_va;
    uint32_t        gen;
    int             in_use;
    int             mtx_inited;
    pthread_mutex_t mtx;
} cs_entry_t;

static pthread_mutex_t g_cs_lock = PTHREAD_MUTEX_INITIALIZER;
static cs_entry_t      g_cs_tbl[DW8_MAX_CS];

static inline uint32_t cs_load_tag(uint32_t guest_va) {
    if (DW8_LIKELY(((guest_va + 0x10u) & 3u) == 0u)) {
        return __atomic_load_n((uint32_t *)DW8_PTR(guest_va + 0x10u), __ATOMIC_ACQUIRE);
    }
    return rd32(guest_va + 0x10u);
}

static inline void cs_store_tag(uint32_t guest_va, uint32_t tag) {
    if (DW8_LIKELY(((guest_va + 0x10u) & 3u) == 0u)) {
        __atomic_store_n((uint32_t *)DW8_PTR(guest_va + 0x10u), tag, __ATOMIC_RELEASE);
    } else {
        wr32(guest_va + 0x10u, tag);
    }
}

static pthread_mutex_t *cs_get_or_create_slow(uint32_t guest_va) {
    if (DW8_UNLIKELY(guest_va < 0x10000u)) return NULL;
    pthread_mutex_lock(&g_cs_lock);
    for (uint32_t i = 0; i < DW8_MAX_CS; ++i) {
        if (g_cs_tbl[i].in_use && g_cs_tbl[i].guest_va == guest_va) {
            uint32_t tag = DW8_CS_MAGIC_VAL | ((g_cs_tbl[i].gen & 0xFFFu) << 12) | i;
            cs_store_tag(guest_va, tag);
            pthread_mutex_unlock(&g_cs_lock);
            return &g_cs_tbl[i].mtx;
        }
    }
    for (uint32_t i = 0; i < DW8_MAX_CS; ++i) {
        if (!g_cs_tbl[i].in_use) {
            if (!g_cs_tbl[i].mtx_inited) {
                pthread_mutexattr_t attr;
                pthread_mutexattr_init(&attr);
                pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
                pthread_mutex_init(&g_cs_tbl[i].mtx, &attr);
                pthread_mutexattr_destroy(&attr);
                g_cs_tbl[i].mtx_inited = 1;
            }
            uint32_t next_gen = (g_cs_tbl[i].gen & 0xFFFu) + 1u;
            if (next_gen == 0u || next_gen > 0xFFFu) next_gen = 1u;
            __atomic_store_n(&g_cs_tbl[i].gen, next_gen, __ATOMIC_RELAXED);
            g_cs_tbl[i].in_use = 1;
            __atomic_store_n(&g_cs_tbl[i].guest_va, guest_va, __ATOMIC_RELEASE);
            uint32_t tag = DW8_CS_MAGIC_VAL | (next_gen << 12) | i;
            cs_store_tag(guest_va, tag);
            pthread_mutex_unlock(&g_cs_lock);
            return &g_cs_tbl[i].mtx;
        }
    }
    pthread_mutex_unlock(&g_cs_lock);
    fprintf(stderr, "[kernel32] FATAL: DW8_MAX_CS exceeded\n");
    return NULL;
}

static inline pthread_mutex_t *cs_get_or_create(uint32_t guest_va) {
    if (DW8_UNLIKELY(guest_va < 0x10000u)) return NULL;
    uint32_t tag = cs_load_tag(guest_va);
    if (DW8_LIKELY((tag & DW8_CS_MAGIC_MASK) == DW8_CS_MAGIC_VAL)) {
        uint32_t idx = tag & 0xFFFu;
        uint32_t gen = (tag >> 12) & 0xFFFu;
        if (DW8_LIKELY(__atomic_load_n(&g_cs_tbl[idx].guest_va, __ATOMIC_ACQUIRE) == guest_va &&
                       __atomic_load_n(&g_cs_tbl[idx].gen, __ATOMIC_RELAXED) == gen)) {
            return &g_cs_tbl[idx].mtx;
        }
    }
    return cs_get_or_create_slow(guest_va);
}

static void cs_delete(uint32_t guest_va) {
    if (DW8_UNLIKELY(guest_va < 0x10000u)) return;
    pthread_mutex_lock(&g_cs_lock);
    uint32_t tag = cs_load_tag(guest_va);
    if ((tag & DW8_CS_MAGIC_MASK) == DW8_CS_MAGIC_VAL) {
        uint32_t idx = tag & 0xFFFu;
        if (g_cs_tbl[idx].in_use && g_cs_tbl[idx].guest_va == guest_va) {
            __atomic_store_n(&g_cs_tbl[idx].guest_va, 0u, __ATOMIC_RELEASE);
            g_cs_tbl[idx].in_use = 0;
            cs_store_tag(guest_va, 0u);
            pthread_mutex_unlock(&g_cs_lock);
            return;
        }
    }
    for (uint32_t i = 0; i < DW8_MAX_CS; ++i) {
        if (g_cs_tbl[i].in_use && g_cs_tbl[i].guest_va == guest_va) {
            __atomic_store_n(&g_cs_tbl[i].guest_va, 0u, __ATOMIC_RELEASE);
            g_cs_tbl[i].in_use = 0;
            cs_store_tag(guest_va, 0u);
            break;
        }
    }
    pthread_mutex_unlock(&g_cs_lock);
}

/* ============================================================================
 * TLS slot allocator (up to 256 slots, stored per-thread in TIB+0x100)
 * ============================================================================ */
#define DW8_MAX_TLS 256
static pthread_mutex_t g_tls_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t         g_tls_used[DW8_MAX_TLS];

/* ============================================================================
 * Guest thread bootstrap
 * ============================================================================ */
static uint32_t current_tid(CPU *c) {
    if (c && c->fs_base >= DW8_TIB_BASE && c->fs_base < DW8_TIB_END) {
        uint32_t t = FS_RD32(c, 0x24u);
        if (t != 0) return t;
    }
    if (g_tls_tid == 0) {
        g_tls_tid = __atomic_fetch_add(&g_next_tid, 1u, __ATOMIC_SEQ_CST);
    }
    return g_tls_tid;
}

typedef struct {
    kobj_t  *obj;
    uint32_t stack_size;
} thread_boot_t;

static int win32_prio_to_nice(int prio) {
    if (prio <= -15) return 15; /* THREAD_PRIORITY_IDLE */
    if (prio <= -2)  return 10; /* THREAD_PRIORITY_LOWEST */
    if (prio == -1)  return 5;  /* THREAD_PRIORITY_BELOW_NORMAL */
    if (prio == 0)   return 0;  /* THREAD_PRIORITY_NORMAL */
    if (prio == 1)   return -4; /* THREAD_PRIORITY_ABOVE_NORMAL */
    if (prio == 2)   return -8; /* THREAD_PRIORITY_HIGHEST */
    return -12;                 /* THREAD_PRIORITY_TIME_CRITICAL */
}

static void apply_win32_thread_priority(pid_t ktid, int prio) {
    /* Best-effort: lowering priority (positive nice) lets background streaming
     * threads (KtglFsThread_*) yield cleanly; raising priority ignores EPERM
     * safely on non-root Linux/Android. */
    int nice_val = win32_prio_to_nice(prio);
    (void)setpriority(PRIO_PROCESS, (id_t)ktid, nice_val);
}

static void guest_thread_release_resources(void) {
    if (g_tls_tib_va) {
        dw8_tib_free(g_tls_tib_va);
        g_tls_tib_va = 0;
    }
    if (g_tls_stack_bottom) {
        dw8_stack_free(g_tls_stack_bottom, g_tls_stack_size);
        g_tls_stack_bottom = 0;
        g_tls_stack_size = 0;
    }
}

static void *guest_thread_trampoline(void *arg) {
    thread_boot_t *tb = (thread_boot_t *)arg;
    kobj_t *obj = tb->obj;
    uint32_t stack_size = tb->stack_size;
    free(tb);

    pthread_mutex_lock(&obj->u.thread.mtx);
#ifdef SYS_gettid
    obj->u.thread.ktid = (pid_t)syscall(SYS_gettid);
#endif
    while (obj->u.thread.suspended) {
        pthread_cond_wait(&obj->u.thread.cv, &obj->u.thread.mtx);
    }
    int init_prio = obj->u.thread.priority;
    pthread_mutex_unlock(&obj->u.thread.mtx);

    g_tls_tid = obj->u.thread.tid;
    g_tls_thread_obj = obj;
    g_tls_thread_priority = init_prio;
    if (init_prio != 0) {
        apply_win32_thread_priority(0, init_prio);
    }

    uint32_t alloc_stack_size = stack_size ? stack_size : (2u * 1024u * 1024u);
    uint32_t stack_bottom = 0;
    uint32_t stack_top = dw8_stack_alloc(alloc_stack_size, &stack_bottom);
    uint32_t tib_va = dw8_tib_alloc(obj->u.thread.tid, stack_top, stack_bottom);
    g_tls_tib_va       = tib_va;
    g_tls_stack_bottom = stack_bottom;
    g_tls_stack_size   = alloc_stack_size;

    CPU cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.esp = stack_top;
    cpu.fs_base = tib_va;

    /* __stdcall DWORD ThreadProc(LPVOID lpParameter) */
    push32(&cpu, obj->u.thread.param);
    push32(&cpu, 0x0EFFFFF0u); /* sentinel return address */
    dispatch(&cpu, obj->u.thread.start_va);

    guest_thread_release_resources();

    pthread_mutex_lock(&obj->u.thread.mtx);
    obj->u.thread.exit_code = cpu.eax;
    obj->u.thread.exited = 1;
    pthread_cond_broadcast(&obj->u.thread.cv);
    pthread_mutex_unlock(&obj->u.thread.mtx);
    return NULL;
}

/* ============================================================================
 * Synchronization wait helpers
 * ============================================================================ */
static void make_abs_timeout(struct timespec *ts, uint32_t ms) {
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += ms / 1000u;
    ts->tv_nsec += (long)(ms % 1000u) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

uint32_t dw8_wait_handle(uint32_t handle, uint32_t timeout_ms) {
    kobj_t *obj = htbl_get(handle);
    if (!obj) return DW8_WAIT_FAILED;

    if (obj->kind == HOBJ_EVENT) {
        pthread_mutex_lock(&obj->u.event.mtx);
        if (obj->u.event.signaled) {
            if (!obj->u.event.manual_reset) {
                obj->u.event.signaled = 0;
            }
            pthread_mutex_unlock(&obj->u.event.mtx);
            return DW8_WAIT_OBJECT_0;
        }
        if (timeout_ms == 0) {
            pthread_mutex_unlock(&obj->u.event.mtx);
            return DW8_WAIT_TIMEOUT;
        }
        uint32_t gen = obj->u.event.pulse_gen;
        obj->u.event.waiters++;
        if (timeout_ms == 0xFFFFFFFFu) {
            while (!obj->u.event.signaled &&
                   obj->u.event.pulse_gen == gen &&
                   obj->u.event.pulse_credits == 0) {
                pthread_cond_wait(&obj->u.event.cv, &obj->u.event.mtx);
            }
        } else {
            struct timespec ts;
            make_abs_timeout(&ts, timeout_ms);
            while (!obj->u.event.signaled &&
                   obj->u.event.pulse_gen == gen &&
                   obj->u.event.pulse_credits == 0) {
                if (pthread_cond_timedwait(&obj->u.event.cv, &obj->u.event.mtx, &ts) == ETIMEDOUT) {
                    obj->u.event.waiters--;
                    pthread_mutex_unlock(&obj->u.event.mtx);
                    return DW8_WAIT_TIMEOUT;
                }
            }
        }
        obj->u.event.waiters--;
        if (obj->u.event.signaled) {
            if (!obj->u.event.manual_reset) {
                obj->u.event.signaled = 0;
            }
        } else if (obj->u.event.pulse_credits > 0) {
            obj->u.event.pulse_credits--;
        }
        pthread_mutex_unlock(&obj->u.event.mtx);
        return DW8_WAIT_OBJECT_0;
    }

    if (obj->kind == HOBJ_MUTEX) {
        uint32_t me = current_tid(NULL);
        pthread_mutex_lock(&obj->u.mutex.mtx);
        while (obj->u.mutex.lock_count > 0 && obj->u.mutex.owner_tid != me) {
            if (timeout_ms == 0) {
                pthread_mutex_unlock(&obj->u.mutex.mtx);
                return DW8_WAIT_TIMEOUT;
            }
            if (timeout_ms == 0xFFFFFFFFu) {
                pthread_cond_wait(&obj->u.mutex.cv, &obj->u.mutex.mtx);
            } else {
                struct timespec ts;
                make_abs_timeout(&ts, timeout_ms);
                if (pthread_cond_timedwait(&obj->u.mutex.cv, &obj->u.mutex.mtx, &ts) == ETIMEDOUT) {
                    pthread_mutex_unlock(&obj->u.mutex.mtx);
                    return DW8_WAIT_TIMEOUT;
                }
            }
        }
        obj->u.mutex.owner_tid = me;
        obj->u.mutex.lock_count++;
        pthread_mutex_unlock(&obj->u.mutex.mtx);
        return DW8_WAIT_OBJECT_0;
    }

    if (obj->kind == HOBJ_SEMAPHORE) {
        pthread_mutex_lock(&obj->u.sem.mtx);
        while (obj->u.sem.count <= 0) {
            if (timeout_ms == 0) {
                pthread_mutex_unlock(&obj->u.sem.mtx);
                return DW8_WAIT_TIMEOUT;
            }
            if (timeout_ms == 0xFFFFFFFFu) {
                pthread_cond_wait(&obj->u.sem.cv, &obj->u.sem.mtx);
            } else {
                struct timespec ts;
                make_abs_timeout(&ts, timeout_ms);
                if (pthread_cond_timedwait(&obj->u.sem.cv, &obj->u.sem.mtx, &ts) == ETIMEDOUT) {
                    pthread_mutex_unlock(&obj->u.sem.mtx);
                    return DW8_WAIT_TIMEOUT;
                }
            }
        }
        obj->u.sem.count--;
        pthread_mutex_unlock(&obj->u.sem.mtx);
        return DW8_WAIT_OBJECT_0;
    }

    if (obj->kind == HOBJ_THREAD) {
        pthread_mutex_lock(&obj->u.thread.mtx);
        while (!obj->u.thread.exited) {
            if (timeout_ms == 0) {
                pthread_mutex_unlock(&obj->u.thread.mtx);
                return DW8_WAIT_TIMEOUT;
            }
            if (timeout_ms == 0xFFFFFFFFu) {
                pthread_cond_wait(&obj->u.thread.cv, &obj->u.thread.mtx);
            } else {
                struct timespec ts;
                make_abs_timeout(&ts, timeout_ms);
                if (pthread_cond_timedwait(&obj->u.thread.cv, &obj->u.thread.mtx, &ts) == ETIMEDOUT) {
                    pthread_mutex_unlock(&obj->u.thread.mtx);
                    return DW8_WAIT_TIMEOUT;
                }
            }
        }
        pthread_mutex_unlock(&obj->u.thread.mtx);
        return DW8_WAIT_OBJECT_0;
    }

    return DW8_WAIT_OBJECT_0;
}

uint32_t dw8_wait_multiple(uint32_t count, const uint32_t *handles, int wait_all, uint32_t timeout_ms) {
    if (count == 0 || !handles) return DW8_WAIT_FAILED;
    if (count == 1) return dw8_wait_handle(handles[0], timeout_ms);

    if (wait_all) {
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t r = dw8_wait_handle(handles[i], timeout_ms);
            if (r != DW8_WAIT_OBJECT_0) return r;
        }
        return DW8_WAIT_OBJECT_0;
    }

    uint64_t start = dw8_monotonic_ms();
    uint32_t saved_gen[64];
    kobj_t  *ev_objs[64];
    uint32_t cap = count < 64u ? count : 64u;
    for (uint32_t i = 0; i < cap; ++i) {
        kobj_t *o = htbl_get(handles[i]);
        if (o && o->kind == HOBJ_EVENT) {
            ev_objs[i] = o;
            pthread_mutex_lock(&o->u.event.mtx);
            saved_gen[i] = o->u.event.pulse_gen;
            o->u.event.waiters++;
            pthread_mutex_unlock(&o->u.event.mtx);
        } else {
            ev_objs[i] = NULL;
            saved_gen[i] = 0;
        }
    }

    uint32_t result = DW8_WAIT_TIMEOUT;
    for (;;) {
        int found = 0;
        for (uint32_t i = 0; i < count; ++i) {
            if (i < cap && ev_objs[i]) {
                kobj_t *o = ev_objs[i];
                pthread_mutex_lock(&o->u.event.mtx);
                if (o->u.event.signaled) {
                    if (!o->u.event.manual_reset) o->u.event.signaled = 0;
                    pthread_mutex_unlock(&o->u.event.mtx);
                    result = DW8_WAIT_OBJECT_0 + i;
                    found = 1;
                    break;
                } else if (o->u.event.pulse_gen != saved_gen[i]) {
                    pthread_mutex_unlock(&o->u.event.mtx);
                    result = DW8_WAIT_OBJECT_0 + i;
                    found = 1;
                    break;
                } else if (o->u.event.pulse_credits > 0) {
                    o->u.event.pulse_credits--;
                    pthread_mutex_unlock(&o->u.event.mtx);
                    result = DW8_WAIT_OBJECT_0 + i;
                    found = 1;
                    break;
                }
                pthread_mutex_unlock(&o->u.event.mtx);
            } else if (dw8_wait_handle(handles[i], 0) == DW8_WAIT_OBJECT_0) {
                result = DW8_WAIT_OBJECT_0 + i;
                found = 1;
                break;
            }
        }
        if (found) break;
        if (timeout_ms == 0) { result = DW8_WAIT_TIMEOUT; break; }
        if (timeout_ms != 0xFFFFFFFFu && (dw8_monotonic_ms() - start) >= timeout_ms) {
            result = DW8_WAIT_TIMEOUT;
            break;
        }
        usleep(100);
    }

    for (uint32_t i = 0; i < cap; ++i) {
        if (ev_objs[i]) {
            pthread_mutex_lock(&ev_objs[i]->u.event.mtx);
            if (ev_objs[i]->u.event.waiters > 0) ev_objs[i]->u.event.waiters--;
            pthread_mutex_unlock(&ev_objs[i]->u.event.mtx);
        }
    }
    return result;
}

/* ============================================================================
 * Dynamic module table (LoadLibrary / GetModuleHandle / GetProcAddress)
 * ============================================================================ */
typedef struct {
    uint32_t hmod;
    char     name[128];
} mod_entry_t;

static mod_entry_t g_mods[64] = {
    { DW8_IMAGE_BASE, "Launch.exe" },
    { 0x70000000u,    "KERNEL32.dll" },
    { 0x70010000u,    "USER32.dll" },
    { 0x70020000u,    "GDI32.dll" },
    { 0x70030000u,    "ADVAPI32.dll" },
    { 0x70040000u,    "SHELL32.dll" },
    { 0x70050000u,    "WINMM.dll" },
    { 0x70060000u,    "ole32.dll" },
    { 0x70070000u,    "d3d9.dll" },
    { 0x70080000u,    "d3dx9_43.dll" },
    { 0x70090000u,    "DINPUT8.dll" },
    { 0x700A0000u,    "VCOMP100.DLL" },
    { 0x700B0000u,    "steam_api.dll" },
};
static uint32_t g_mod_count = 13;

static uint32_t mod_find_or_add(const char *name, int create) {
    if (!name || !name[0]) return DW8_IMAGE_BASE;
    const char *base = strrchr(name, '\\');
    if (!base) base = strrchr(name, '/');
    const char *short_name = base ? base + 1 : name;

    for (uint32_t i = 0; i < g_mod_count; ++i) {
        if (strcasecmp(g_mods[i].name, short_name) == 0) return g_mods[i].hmod;
        /* Match without .dll suffix */
        char tmp[128];
        snprintf(tmp, sizeof(tmp), "%s.dll", short_name);
        if (strcasecmp(g_mods[i].name, tmp) == 0) return g_mods[i].hmod;
    }
    if (!create || g_mod_count >= 64) return 0;
    uint32_t h = 0x70100000u + g_mod_count * 0x10000u;
    g_mods[g_mod_count].hmod = h;
    snprintf(g_mods[g_mod_count].name, sizeof(g_mods[g_mod_count].name), "%s", short_name);
    g_mod_count++;
    return h;
}

static const char *mod_name_from_handle(uint32_t hmod) {
    for (uint32_t i = 0; i < g_mod_count; ++i) {
        if (g_mods[i].hmod == hmod) return g_mods[i].name;
    }
    return NULL;
}

/* ============================================================================
 * Helper for CreateFileA/W and FindFirst/NextFileA
 * ============================================================================ */
static uint32_t open_win32_file(CPU *c, const char *win_path, uint32_t access, uint32_t disp) {
    char host_path[1024];
    int want_write = (access & 0x40000000u) || (disp == 1) || (disp == 2) || (disp == 4) || (disp == 5);
    dw8_win32_resolve_path(win_path, host_path, sizeof(host_path), want_write);

    int flags = 0;
    if ((access & 0xC0000000u) == 0xC0000000u) flags = O_RDWR;
    else if (access & 0x40000000u)             flags = O_WRONLY;
    else                                       flags = O_RDONLY;

    switch (disp) {
        case 1: /* CREATE_NEW */        flags |= O_CREAT | O_EXCL; break;
        case 2: /* CREATE_ALWAYS */     flags |= O_CREAT | O_TRUNC; break;
        case 3: /* OPEN_EXISTING */     break;
        case 4: /* OPEN_ALWAYS */       flags |= O_CREAT; break;
        case 5: /* TRUNCATE_EXISTING */ flags |= O_TRUNC; break;
        default: break;
    }

    if (flags & O_CREAT) {
        char parent[1024];
        snprintf(parent, sizeof(parent), "%s", host_path);
        char *slash = strrchr(parent, '/');
        if (slash && slash != parent) {
            *slash = '\0';
            for (char *p = parent + 1; *p; ++p) {
                if (*p == '/') {
                    *p = '\0';
                    mkdir(parent, 0755);
                    *p = '/';
                }
            }
            mkdir(parent, 0755);
        }
    }

    int fd = open(host_path, flags, 0644);
    if (fd < 0) {
        fprintf(stderr, "[file] CreateFile(\"%s\" -> \"%s\") FAILED (%s)\n",
                win_path, host_path, strerror(errno));
        dw8_set_last_error(c, (errno == ENOENT) ? DW8_ERROR_FILE_NOT_FOUND : DW8_ERROR_ACCESS_DENIED);
        return 0xFFFFFFFFu; /* INVALID_HANDLE_VALUE */
    }

    /* When a new file is created on disk, prime the path cache via a read-mode lookup */
    if (flags & O_CREAT) {
        char dummy_cached[1024];
        (void)dw8_win32_resolve_path(win_path, dummy_cached, sizeof(dummy_cached), 0);
    }

#if defined(POSIX_FADV_RANDOM)
    /* Disable wasteful sequential readahead on large read-only archives (LINKDATA0..3.BIN) */
    if ((flags & O_ACCMODE) == O_RDONLY) {
        struct stat st_adv;
        if (fstat(fd, &st_adv) == 0 && S_ISREG(st_adv.st_mode) &&
            st_adv.st_size >= (off_t)(64LL * 1024LL * 1024LL)) {
            if (posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM) == 0) {
                __atomic_fetch_add(&g_fadvise_random_count, 1u, __ATOMIC_RELAXED);
            }
        }
    }
#endif

    kobj_t *obj = NULL;
    uint32_t h = htbl_alloc(HOBJ_FILE, &obj);
    if (!h) {
        close(fd);
        dw8_set_last_error(c, DW8_ERROR_NOT_ENOUGH_MEMORY);
        return 0xFFFFFFFFu;
    }
    obj->u.file.fd = fd;
    obj->u.file.is_std = 0;
    fprintf(stderr, "[file] CreateFile(\"%s\" -> \"%s\") -> 0x%X\n", win_path, host_path, h);
    dw8_set_last_error(c, DW8_ERROR_SUCCESS);
    return h;
}

static void fill_find_data_a(uint32_t dst_va, const char *full_path, const char *name) {
    /* WIN32_FIND_DATAA is 320 bytes */
    memset(DW8_PTR(dst_va), 0, 320);
    struct stat st;
    uint32_t attrs = 0x80u; /* FILE_ATTRIBUTE_NORMAL */
    uint64_t fsize = 0;
    uint64_t ft = 0;
    if (stat(full_path, &st) == 0) {
        if (S_ISDIR(st.st_mode)) attrs = 0x10u; /* FILE_ATTRIBUTE_DIRECTORY */
        fsize = (uint64_t)st.st_size;
        ft = unix_to_filetime(st.st_mtime, 0);
    }
    wr32(dst_va + 0, attrs);
    wr64(dst_va + 4, ft);   /* ftCreationTime */
    wr64(dst_va + 12, ft);  /* ftLastAccessTime */
    wr64(dst_va + 20, ft);  /* ftLastWriteTime */
    wr32(dst_va + 28, (uint32_t)(fsize >> 32));
    wr32(dst_va + 32, (uint32_t)(fsize & 0xFFFFFFFFu));
    char *fname = (char *)DW8_PTR(dst_va + 44);
    snprintf(fname, 260, "%s", name);
}

static int find_next_match(kobj_t *obj, uint32_t dst_va) {
    struct dirent *ent;
    while ((ent = readdir(obj->u.find.dir)) != NULL) {
        if (fnmatch(obj->u.find.pattern, ent->d_name, FNM_CASEFOLD) == 0) {
            char full[1280];
            snprintf(full, sizeof(full), "%s/%s", obj->u.find.dir_path, ent->d_name);
            fill_find_data_a(dst_va, full, ent->d_name);
            return 1;
        }
    }
    return 0;
}

/* ============================================================================
 * KERNEL32.dll shims (122 functions)
 * ============================================================================ */

/* --- Process / Module / Startup / Environment --- */
static void k32_GetVersionExA(CPU *c) {
    uint32_t va = DW8_ARG(c, 0);
    if (va) {
        uint32_t sz = rd32(va);
        if (sz >= 148) {
            wr32(va + 4, 6u);      /* dwMajorVersion = 6 (Windows 7) */
            wr32(va + 8, 1u);      /* dwMinorVersion = 1 */
            wr32(va + 12, 7601u);  /* dwBuildNumber */
            wr32(va + 16, 2u);     /* VER_PLATFORM_WIN32_NT */
            wr8(va + 20, 0);       /* szCSDVersion = "" */
        }
    }
    DW8_RET_STDCALL(c, 1, 1);
}

static void k32_GetSystemInfo(CPU *c) {
    uint32_t va = DW8_ARG(c, 0);
    if (va) {
        long nproc = sysconf(_SC_NPROCESSORS_ONLN);
        uint32_t num_cpus = (nproc > 0) ? (uint32_t)nproc : 4u;
        if (num_cpus < 2u) num_cpus = 2u;
        if (num_cpus > 8u) num_cpus = 8u;
        uint32_t proc_mask = (1u << num_cpus) - 1u;

        memset(DW8_PTR(va), 0, 36);
        wr16(va + 0, 0u);          /* PROCESSOR_ARCHITECTURE_INTEL */
        wr32(va + 4, 4096u);       /* dwPageSize */
        wr32(va + 8, 0x00010000u); /* lpMinimumApplicationAddress */
        wr32(va + 12, 0x7FFEFFFFu);/* lpMaximumApplicationAddress */
        wr32(va + 16, proc_mask);  /* dwActiveProcessorMask */
        wr32(va + 20, num_cpus);   /* dwNumberOfProcessors */
        wr32(va + 24, 586u);       /* PROCESSOR_INTEL_PENTIUM */
        wr32(va + 28, 65536u);     /* dwAllocationGranularity */
        wr16(va + 32, 6u);         /* wProcessorLevel */
        wr16(va + 34, 0u);         /* wProcessorRevision */
    }
    DW8_RET_STDCALL_VOID(c, 1);
}

static void k32_GetCommandLineA(CPU *c) {
    if (!g_cmdline_a_va) {
        char cmd[1200];
        snprintf(cmd, sizeof(cmd), "\"%s\"", g_exe_win);
        g_cmdline_a_va = dw8_guest_strdup(cmd);
    }
    DW8_RET_STDCALL(c, 0, g_cmdline_a_va);
}

static void k32_GetStartupInfoW(CPU *c) {
    uint32_t va = DW8_ARG(c, 0);
    if (va) {
        memset(DW8_PTR(va), 0, 68);
        wr32(va + 0, 68u); /* cb */
    }
    DW8_RET_STDCALL_VOID(c, 1);
}

static void k32_GetEnvironmentStringsW(CPU *c) {
    if (!g_env_w_va) {
        const char *env_str = "PATH=C:\\Windows\\System32";
        size_t len = strlen(env_str);
        g_env_w_va = dw8_heap_alloc((uint32_t)((len + 3) * 2), 1);
        if (g_env_w_va) {
            dw8_write_wstr_from_utf8(g_env_w_va, len + 1, env_str);
            wr16(g_env_w_va + (uint32_t)((len + 1) * 2), 0); /* double NUL */
        }
    }
    DW8_RET_STDCALL(c, 0, g_env_w_va);
}

static void k32_FreeEnvironmentStringsW(CPU *c) {
    (void)DW8_ARG(c, 0);
    DW8_RET_STDCALL(c, 1, 1);
}

static void k32_SetEnvironmentVariableA(CPU *c) {
    char name[256], val[512];
    dw8_read_cstr(DW8_ARG(c, 0), name, sizeof(name));
    uint32_t val_va = DW8_ARG(c, 1);
    if (name[0]) {
        if (val_va) {
            dw8_read_cstr(val_va, val, sizeof(val));
            setenv(name, val, 1);
        } else {
            unsetenv(name);
        }
    }
    DW8_RET_STDCALL(c, 2, 1);
}

static void k32_GetModuleHandleW(CPU *c) {
    uint32_t name_va = DW8_ARG(c, 0);
    if (!name_va) {
        DW8_RET_STDCALL(c, 1, DW8_IMAGE_BASE);
        return;
    }
    char name[256];
    dw8_read_wstr_utf8(name_va, name, sizeof(name));
    uint32_t h = mod_find_or_add(name, 0);
    if (!h) dw8_set_last_error(c, DW8_ERROR_MOD_NOT_FOUND);
    DW8_RET_STDCALL(c, 1, h);
}

static void k32_GetModuleFileNameA(CPU *c) {
    uint32_t hmod = DW8_ARG(c, 0);
    uint32_t buf  = DW8_ARG(c, 1);
    uint32_t sz   = DW8_ARG(c, 2);
    const char *src = (!hmod || hmod == DW8_IMAGE_BASE) ? g_exe_win : (mod_name_from_handle(hmod) ? mod_name_from_handle(hmod) : g_exe_win);
    size_t len = strlen(src);
    if (buf && sz > 0) {
        size_t n = len < (sz - 1) ? len : (sz - 1);
        memcpy(DW8_PTR(buf), src, n);
        wr8(buf + (uint32_t)n, 0);
        DW8_RET_STDCALL(c, 3, (uint32_t)n);
        return;
    }
    DW8_RET_STDCALL(c, 3, 0);
}

static void k32_GetModuleFileNameW(CPU *c) {
    uint32_t hmod = DW8_ARG(c, 0);
    uint32_t buf  = DW8_ARG(c, 1);
    uint32_t sz   = DW8_ARG(c, 2);
    const char *src = (!hmod || hmod == DW8_IMAGE_BASE) ? g_exe_win : (mod_name_from_handle(hmod) ? mod_name_from_handle(hmod) : g_exe_win);
    size_t n = dw8_write_wstr_from_utf8(buf, sz, src);
    DW8_RET_STDCALL(c, 3, (uint32_t)n);
}

static void k32_LoadLibraryA(CPU *c) {
    char name[256];
    dw8_read_cstr(DW8_ARG(c, 0), name, sizeof(name));
    uint32_t h = mod_find_or_add(name, 1);
    fprintf(stderr, "[kernel32] LoadLibraryA(\"%s\") -> 0x%08X\n", name, h);
    DW8_RET_STDCALL(c, 1, h);
}

static void k32_LoadLibraryW(CPU *c) {
    char name[256];
    dw8_read_wstr_utf8(DW8_ARG(c, 0), name, sizeof(name));
    uint32_t h = mod_find_or_add(name, 1);
    fprintf(stderr, "[kernel32] LoadLibraryW(\"%s\") -> 0x%08X\n", name, h);
    DW8_RET_STDCALL(c, 1, h);
}

static void k32_FreeLibrary(CPU *c) {
    (void)DW8_ARG(c, 0);
    DW8_RET_STDCALL(c, 1, 1);
}

static void k32_GetProcAddress(CPU *c) {
    uint32_t hmod    = DW8_ARG(c, 0);
    uint32_t name_va = DW8_ARG(c, 1);
    if (name_va < 0x10000u) {
        dw8_set_last_error(c, DW8_ERROR_PROC_NOT_FOUND);
        DW8_RET_STDCALL(c, 2, 0);
        return;
    }
    char name[192];
    dw8_read_cstr(name_va, name, sizeof(name));
    const char *dll = mod_name_from_handle(hmod);
    uint32_t va = dw8_lookup_proc_address(dll, name);
    if (!va) {
        /* Fallback search across all registered DLLs */
        va = dw8_lookup_proc_address(NULL, name);
    }
    if (!va) dw8_set_last_error(c, DW8_ERROR_PROC_NOT_FOUND);
    DW8_RET_STDCALL(c, 2, va);
}

static void k32_ExitProcess(CPU *c) {
    uint32_t code = DW8_ARG(c, 0);
    fprintf(stderr, "[kernel32] ExitProcess(%u)\n", code);
    exit((int)code);
}

static void k32_TerminateProcess(CPU *c) {
    uint32_t code = DW8_ARG(c, 1);
    fprintf(stderr, "[kernel32] TerminateProcess(code=%u)\n", code);
    exit((int)code);
}

static void k32_GetCurrentProcess(CPU *c)   { DW8_RET_STDCALL(c, 0, 0xFFFFFFFFu); }
static void k32_GetCurrentProcessId(CPU *c) { DW8_RET_STDCALL(c, 0, (uint32_t)getpid()); }
static void k32_GetCurrentThread(CPU *c)    { DW8_RET_STDCALL(c, 0, 0xFFFFFFFEu); }
static void k32_GetCurrentThreadId(CPU *c)  { DW8_RET_STDCALL(c, 0, current_tid(c)); }
static void k32_GetLastError(CPU *c)        { DW8_RET_STDCALL(c, 0, dw8_get_last_error(c)); }
static void k32_SetLastError(CPU *c)        { dw8_set_last_error(c, DW8_ARG(c, 0)); DW8_RET_STDCALL_VOID(c, 1); }
static void k32_IsDebuggerPresent(CPU *c)   { DW8_RET_STDCALL(c, 0, 0); }

static void k32_IsProcessorFeaturePresent(CPU *c) {
    uint32_t feat = DW8_ARG(c, 0);
    /* Report SSE (6), SSE2 (10), SSE3 (13), RDTSC (8), CMPXCHG8B (4), MMX (3) */
    uint32_t ok = (feat == 3 || feat == 4 || feat == 6 || feat == 8 || feat == 10 || feat == 13) ? 1u : 0u;
    DW8_RET_STDCALL(c, 1, ok);
}

static void k32_EncodePointer(CPU *c) {
    uint32_t ptr = DW8_ARG(c, 0);
    DW8_RET_STDCALL(c, 1, ptr ^ 0x5A3C96A5u);
}

static void k32_DecodePointer(CPU *c) {
    uint32_t ptr = DW8_ARG(c, 0);
    DW8_RET_STDCALL(c, 1, ptr ^ 0x5A3C96A5u);
}

static void k32_SetUnhandledExceptionFilter(CPU *c) {
    uint32_t prev = g_unhandled_filter;
    g_unhandled_filter = DW8_ARG(c, 0);
    DW8_RET_STDCALL(c, 1, prev);
}

static void k32_UnhandledExceptionFilter(CPU *c) {
    DW8_RET_STDCALL(c, 1, 0u); /* EXCEPTION_CONTINUE_SEARCH */
}

static void k32_RaiseException(CPU *c) {
    uint32_t code = DW8_ARG(c, 0);
    fprintf(stderr, "[kernel32] RaiseException(code=0x%08X, flags=0x%X, nargs=%u)\n",
            code, DW8_ARG(c, 1), DW8_ARG(c, 2));
    /* Ignore MS_VC_EXCEPTION (0x406D1388 = SetThreadName) safely */
    if (code == 0x406D1388u) {
        DW8_RET_STDCALL_VOID(c, 4);
        return;
    }
    DW8_RET_STDCALL_VOID(c, 4);
}

static void k32_RtlUnwind(CPU *c) {
    DW8_RET_STDCALL_VOID(c, 4);
}

static void k32_SetHandleCount(CPU *c) {
    DW8_RET_STDCALL(c, 1, DW8_ARG(c, 0));
}

static void k32_OutputDebugStringA(CPU *c) {
    char msg[512];
    dw8_read_cstr(DW8_ARG(c, 0), msg, sizeof(msg));
    fprintf(stderr, "[OutputDebugStringA] %s\n", msg);
    DW8_RET_STDCALL_VOID(c, 1);
}

static void k32_MulDiv(CPU *c) {
    int64_t num = (int32_t)DW8_ARG(c, 0);
    int64_t mul = (int32_t)DW8_ARG(c, 1);
    int64_t div = (int32_t)DW8_ARG(c, 2);
    if (div == 0) {
        DW8_RET_STDCALL(c, 3, 0xFFFFFFFFu);
        return;
    }
    int64_t prod = num * mul;
    int64_t r = (prod >= 0) ? ((prod + div / 2) / div) : ((prod - div / 2) / div);
    DW8_RET_STDCALL(c, 3, (uint32_t)(int32_t)r);
}

/* --- Heap & Global Memory --- */
static void k32_GetProcessHeap(CPU *c) {
    DW8_RET_STDCALL(c, 0, g_process_heap);
}

static void k32_HeapCreate(CPU *c) {
    static uint32_t s_heap_id = 0x00100010u;
    uint32_t h = __atomic_fetch_add(&s_heap_id, 0x10u, __ATOMIC_SEQ_CST);
    DW8_RET_STDCALL(c, 3, h);
}

static void k32_HeapSetInformation(CPU *c) {
    DW8_RET_STDCALL(c, 4, 1);
}

static void k32_HeapAlloc(CPU *c) {
    uint32_t flags = DW8_ARG(c, 1);
    uint32_t bytes = DW8_ARG(c, 2);
    uint32_t ptr = dw8_heap_alloc(bytes, (flags & 0x08u) != 0); /* HEAP_ZERO_MEMORY */
    DW8_RET_STDCALL(c, 3, ptr);
}

static void k32_HeapReAlloc(CPU *c) {
    uint32_t flags = DW8_ARG(c, 1);
    uint32_t mem   = DW8_ARG(c, 2);
    uint32_t bytes = DW8_ARG(c, 3);
    uint32_t ptr = dw8_heap_realloc(mem, bytes, (flags & 0x08u) != 0);
    DW8_RET_STDCALL(c, 4, ptr);
}

static void k32_HeapFree(CPU *c) {
    uint32_t mem = DW8_ARG(c, 2);
    int ok = dw8_heap_free(mem);
    DW8_RET_STDCALL(c, 3, (uint32_t)ok);
}

static void k32_HeapSize(CPU *c) {
    uint32_t mem = DW8_ARG(c, 2);
    DW8_RET_STDCALL(c, 3, dw8_heap_size(mem));
}

static void k32_GlobalAlloc(CPU *c) {
    uint32_t flags = DW8_ARG(c, 0);
    uint32_t bytes = DW8_ARG(c, 1);
    uint32_t ptr = dw8_heap_alloc(bytes, (flags & 0x40u) != 0); /* GMEM_ZEROINIT */
    DW8_RET_STDCALL(c, 2, ptr);
}

static void k32_GlobalFree(CPU *c) {
    dw8_heap_free(DW8_ARG(c, 0));
    DW8_RET_STDCALL(c, 1, 0); /* NULL on success */
}

/* --- TLS --- */
static void k32_TlsAlloc(CPU *c) {
    pthread_mutex_lock(&g_tls_lock);
    uint32_t res = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < DW8_MAX_TLS; ++i) {
        if (!g_tls_used[i]) {
            g_tls_used[i] = 1;
            res = i;
            break;
        }
    }
    pthread_mutex_unlock(&g_tls_lock);
    DW8_RET_STDCALL(c, 0, res);
}

static void k32_TlsFree(CPU *c) {
    uint32_t idx = DW8_ARG(c, 0);
    uint32_t ok = 0;
    if (idx < DW8_MAX_TLS) {
        pthread_mutex_lock(&g_tls_lock);
        if (g_tls_used[idx]) { g_tls_used[idx] = 0; ok = 1; }
        pthread_mutex_unlock(&g_tls_lock);
    }
    DW8_RET_STDCALL(c, 1, ok);
}

static void k32_TlsGetValue(CPU *c) {
    uint32_t idx = DW8_ARG(c, 0);
    dw8_set_last_error(c, DW8_ERROR_SUCCESS);
    uint32_t val = 0;
    if (idx < DW8_MAX_TLS && c->fs_base >= DW8_TIB_BASE && c->fs_base < DW8_TIB_END) {
        val = rd32(c->fs_base + 0x100u + idx * 4u);
    }
    DW8_RET_STDCALL(c, 1, val);
}

static void k32_TlsSetValue(CPU *c) {
    uint32_t idx = DW8_ARG(c, 0);
    uint32_t val = DW8_ARG(c, 1);
    uint32_t ok = 0;
    if (idx < DW8_MAX_TLS && c->fs_base >= DW8_TIB_BASE && c->fs_base < DW8_TIB_END) {
        wr32(c->fs_base + 0x100u + idx * 4u, val);
        ok = 1;
    }
    DW8_RET_STDCALL(c, 2, ok);
}

/* --- FLS (dynamically resolved via GetProcAddress by MSVC 2010 CRT __mtinit) --- */
static void k32_FlsAlloc(CPU *c) {
    pthread_mutex_lock(&g_tls_lock);
    uint32_t res = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < DW8_MAX_TLS; ++i) {
        if (!g_tls_used[i]) {
            g_tls_used[i] = 1;
            res = i;
            break;
        }
    }
    pthread_mutex_unlock(&g_tls_lock);
    DW8_RET_STDCALL(c, 1, res);
}
static void k32_FlsFree(CPU *c)     { k32_TlsFree(c); }
static void k32_FlsGetValue(CPU *c) { k32_TlsGetValue(c); }
static void k32_FlsSetValue(CPU *c) { k32_TlsSetValue(c); }

/* --- Critical Sections & Interlocked --- */
static void k32_InitializeCriticalSection(CPU *c) {
    (void)cs_get_or_create(DW8_ARG(c, 0));
    DW8_RET_STDCALL_VOID(c, 1);
}

static void k32_InitializeCriticalSectionAndSpinCount(CPU *c) {
    pthread_mutex_t *m = cs_get_or_create(DW8_ARG(c, 0));
    DW8_RET_STDCALL(c, 2, m != NULL ? 1u : 0u);
}

static void k32_EnterCriticalSection(CPU *c) {
    pthread_mutex_t *m = cs_get_or_create(DW8_ARG(c, 0));
    if (m) pthread_mutex_lock(m);
    DW8_RET_STDCALL_VOID(c, 1);
}

static void k32_LeaveCriticalSection(CPU *c) {
    pthread_mutex_t *m = cs_get_or_create(DW8_ARG(c, 0));
    if (m) pthread_mutex_unlock(m);
    DW8_RET_STDCALL_VOID(c, 1);
}

static void k32_DeleteCriticalSection(CPU *c) {
    cs_delete(DW8_ARG(c, 0));
    DW8_RET_STDCALL_VOID(c, 1);
}

static void k32_InterlockedIncrement(CPU *c) {
    uint32_t va = DW8_ARG(c, 0);
    uint32_t r = atomic_xadd32(va, 1u) + 1u;
    DW8_RET_STDCALL(c, 1, r);
}

static void k32_InterlockedDecrement(CPU *c) {
    uint32_t va = DW8_ARG(c, 0);
    uint32_t r = atomic_xadd32(va, 0xFFFFFFFFu) - 1u;
    DW8_RET_STDCALL(c, 1, r);
}

static void k32_InterlockedExchange(CPU *c) {
    uint32_t va  = DW8_ARG(c, 0);
    uint32_t val = DW8_ARG(c, 1);
    DW8_RET_STDCALL(c, 2, atomic_xchg32(va, val));
}

static void k32_InterlockedExchangeAdd(CPU *c) {
    uint32_t va  = DW8_ARG(c, 0);
    uint32_t val = DW8_ARG(c, 1);
    DW8_RET_STDCALL(c, 2, atomic_xadd32(va, val));
}

static void k32_InterlockedCompareExchange(CPU *c) {
    uint32_t va   = DW8_ARG(c, 0);
    uint32_t exch = DW8_ARG(c, 1);
    uint32_t cmp  = DW8_ARG(c, 2);
    DW8_RET_STDCALL(c, 3, atomic_cmpxchg32(va, cmp, exch));
}

/* --- Events, Mutexes, Semaphores, Threads, Waits --- */
static void k32_CreateEventA(CPU *c) {
    uint32_t manual  = DW8_ARG(c, 1);
    uint32_t initial = DW8_ARG(c, 2);
    kobj_t *obj = NULL;
    uint32_t h = htbl_alloc(HOBJ_EVENT, &obj);
    if (obj) {
        pthread_mutex_init(&obj->u.event.mtx, NULL);
        pthread_cond_init(&obj->u.event.cv, NULL);
        obj->u.event.manual_reset = manual ? 1 : 0;
        obj->u.event.signaled = initial ? 1 : 0;
    }
    DW8_RET_STDCALL(c, 4, h);
}

static void k32_SetEvent(CPU *c) {
    kobj_t *obj = htbl_get(DW8_ARG(c, 0));
    if (obj && obj->kind == HOBJ_EVENT) {
        pthread_mutex_lock(&obj->u.event.mtx);
        obj->u.event.signaled = 1;
        obj->u.event.pulse_credits = 0;
        pthread_cond_broadcast(&obj->u.event.cv);
        pthread_mutex_unlock(&obj->u.event.mtx);
        DW8_RET_STDCALL(c, 1, 1);
        return;
    }
    DW8_RET_STDCALL(c, 1, 0);
}

static void k32_ResetEvent(CPU *c) {
    kobj_t *obj = htbl_get(DW8_ARG(c, 0));
    if (obj && obj->kind == HOBJ_EVENT) {
        pthread_mutex_lock(&obj->u.event.mtx);
        obj->u.event.signaled = 0;
        obj->u.event.pulse_credits = 0;
        pthread_mutex_unlock(&obj->u.event.mtx);
        DW8_RET_STDCALL(c, 1, 1);
        return;
    }
    DW8_RET_STDCALL(c, 1, 0);
}

static void k32_PulseEvent(CPU *c) {
    static uint32_t s_pulse_count = 0;
    uint32_t h = DW8_ARG(c, 0);
    kobj_t *obj = htbl_get(h);
    if (obj && obj->kind == HOBJ_EVENT) {
        pthread_mutex_lock(&obj->u.event.mtx);
        uint32_t n = ++s_pulse_count;
        if (n <= 5u) {
            fprintf(stderr, "[kernel32] PulseEvent #%u h=0x%X manual=%d waiters=%u\n",
                    n, h, obj->u.event.manual_reset, obj->u.event.waiters);
        }
        obj->u.event.signaled = 0;
        if (obj->u.event.manual_reset) {
            obj->u.event.pulse_gen++;
            pthread_cond_broadcast(&obj->u.event.cv);
        } else if (obj->u.event.waiters > 0) {
            obj->u.event.pulse_credits++;
            pthread_cond_signal(&obj->u.event.cv);
        }
        pthread_mutex_unlock(&obj->u.event.mtx);
        DW8_RET_STDCALL(c, 1, 1);
        return;
    }
    DW8_RET_STDCALL(c, 1, 0);
}

static void k32_CreateMutexA(CPU *c) {
    uint32_t init_owner = DW8_ARG(c, 1);
    kobj_t *obj = NULL;
    uint32_t h = htbl_alloc(HOBJ_MUTEX, &obj);
    if (obj) {
        pthread_mutex_init(&obj->u.mutex.mtx, NULL);
        pthread_cond_init(&obj->u.mutex.cv, NULL);
        if (init_owner) {
            obj->u.mutex.owner_tid = current_tid(c);
            obj->u.mutex.lock_count = 1;
        }
    }
    dw8_set_last_error(c, DW8_ERROR_SUCCESS);
    DW8_RET_STDCALL(c, 3, h);
}

static void k32_ReleaseMutex(CPU *c) {
    kobj_t *obj = htbl_get(DW8_ARG(c, 0));
    if (obj && obj->kind == HOBJ_MUTEX) {
        pthread_mutex_lock(&obj->u.mutex.mtx);
        if (obj->u.mutex.lock_count > 0) {
            obj->u.mutex.lock_count--;
            if (obj->u.mutex.lock_count == 0) {
                obj->u.mutex.owner_tid = 0;
                pthread_cond_signal(&obj->u.mutex.cv);
            }
        }
        pthread_mutex_unlock(&obj->u.mutex.mtx);
        DW8_RET_STDCALL(c, 1, 1);
        return;
    }
    DW8_RET_STDCALL(c, 1, 0);
}

static void k32_CreateSemaphoreA(CPU *c) {
    int32_t init_cnt = (int32_t)DW8_ARG(c, 1);
    int32_t max_cnt  = (int32_t)DW8_ARG(c, 2);
    kobj_t *obj = NULL;
    uint32_t h = htbl_alloc(HOBJ_SEMAPHORE, &obj);
    if (obj) {
        pthread_mutex_init(&obj->u.sem.mtx, NULL);
        pthread_cond_init(&obj->u.sem.cv, NULL);
        obj->u.sem.count = init_cnt;
        obj->u.sem.max_count = max_cnt;
    }
    DW8_RET_STDCALL(c, 4, h);
}

static void k32_ReleaseSemaphore(CPU *c) {
    kobj_t *obj = htbl_get(DW8_ARG(c, 0));
    int32_t rel = (int32_t)DW8_ARG(c, 1);
    uint32_t prev_va = DW8_ARG(c, 2);
    if (obj && obj->kind == HOBJ_SEMAPHORE && rel > 0) {
        pthread_mutex_lock(&obj->u.sem.mtx);
        if (prev_va) wr32(prev_va, (uint32_t)obj->u.sem.count);
        obj->u.sem.count += rel;
        if (obj->u.sem.count > obj->u.sem.max_count) obj->u.sem.count = obj->u.sem.max_count;
        pthread_cond_broadcast(&obj->u.sem.cv);
        pthread_mutex_unlock(&obj->u.sem.mtx);
        DW8_RET_STDCALL(c, 3, 1);
        return;
    }
    DW8_RET_STDCALL(c, 3, 0);
}

static void k32_CreateThread(CPU *c) {
    uint32_t stack_sz   = DW8_ARG(c, 1);
    uint32_t start_va   = DW8_ARG(c, 2);
    uint32_t param      = DW8_ARG(c, 3);
    uint32_t flags      = DW8_ARG(c, 4);
    uint32_t tid_out_va = DW8_ARG(c, 5);

    kobj_t *obj = NULL;
    uint32_t h = htbl_alloc(HOBJ_THREAD, &obj);
    if (!obj) {
        DW8_RET_STDCALL(c, 6, 0);
        return;
    }
    pthread_mutex_init(&obj->u.thread.mtx, NULL);
    pthread_cond_init(&obj->u.thread.cv, NULL);
    obj->u.thread.tid = __atomic_fetch_add(&g_next_tid, 1u, __ATOMIC_SEQ_CST);
    obj->u.thread.start_va = start_va;
    obj->u.thread.param = param;
    obj->u.thread.suspended = (flags & 0x04u) ? 1 : 0; /* CREATE_SUSPENDED */
    obj->u.thread.exited = 0;
    obj->u.thread.exit_code = 259u; /* STILL_ACTIVE */

    if (tid_out_va) wr32(tid_out_va, obj->u.thread.tid);

    thread_boot_t *tb = (thread_boot_t *)malloc(sizeof(thread_boot_t));
    tb->obj = obj;
    tb->stack_size = stack_sz;
    if (pthread_create(&obj->u.thread.pt, NULL, guest_thread_trampoline, tb) != 0) {
        free(tb);
        DW8_RET_STDCALL(c, 6, 0);
        return;
    }
    pthread_detach(obj->u.thread.pt);
    DW8_RET_STDCALL(c, 6, h);
}

static void k32_ResumeThread(CPU *c) {
    kobj_t *obj = htbl_get(DW8_ARG(c, 0));
    uint32_t prev = 0;
    if (obj && obj->kind == HOBJ_THREAD) {
        pthread_mutex_lock(&obj->u.thread.mtx);
        prev = (uint32_t)obj->u.thread.suspended;
        if (obj->u.thread.suspended > 0) {
            obj->u.thread.suspended--;
            if (obj->u.thread.suspended == 0) {
                pthread_cond_broadcast(&obj->u.thread.cv);
            }
        }
        pthread_mutex_unlock(&obj->u.thread.mtx);
    }
    DW8_RET_STDCALL(c, 1, prev);
}

static void k32_SuspendThread(CPU *c) {
    kobj_t *obj = htbl_get(DW8_ARG(c, 0));
    uint32_t prev = 0;
    if (obj && obj->kind == HOBJ_THREAD) {
        pthread_mutex_lock(&obj->u.thread.mtx);
        prev = (uint32_t)obj->u.thread.suspended;
        obj->u.thread.suspended++;
        pthread_mutex_unlock(&obj->u.thread.mtx);
    }
    DW8_RET_STDCALL(c, 1, prev);
}

static void k32_ExitThread(CPU *c) {
    uint32_t code = DW8_ARG(c, 0);
    guest_thread_release_resources();
    if (g_tls_thread_obj && g_tls_thread_obj->kind == HOBJ_THREAD) {
        pthread_mutex_lock(&g_tls_thread_obj->u.thread.mtx);
        g_tls_thread_obj->u.thread.exit_code = code;
        g_tls_thread_obj->u.thread.exited = 1;
        pthread_cond_broadcast(&g_tls_thread_obj->u.thread.cv);
        pthread_mutex_unlock(&g_tls_thread_obj->u.thread.mtx);
    }
    pthread_exit(NULL);
}

static void k32_OpenThread(CPU *c) {
    uint32_t tid = DW8_ARG(c, 2);
    pthread_mutex_lock(&g_htbl_lock);
    for (uint32_t i = 1; i < DW8_MAX_HANDLES; ++i) {
        if (g_htbl[i].in_use && g_htbl[i].kind == HOBJ_THREAD && g_htbl[i].u.thread.tid == tid) {
            pthread_mutex_unlock(&g_htbl_lock);
            DW8_RET_STDCALL(c, 3, DW8_HANDLE_BASE + i);
            return;
        }
    }
    pthread_mutex_unlock(&g_htbl_lock);
    DW8_RET_STDCALL(c, 3, 0);
}

static void k32_SetThreadPriority(CPU *c) {
    uint32_t h = DW8_ARG(c, 0);
    int prio = (int)(int32_t)DW8_ARG(c, 1);
    if (h == 0xFFFFFFFEu) { /* GetCurrentThread() pseudo-handle */
        g_tls_thread_priority = prio;
        if (g_tls_thread_obj && g_tls_thread_obj->kind == HOBJ_THREAD) {
            pthread_mutex_lock(&g_tls_thread_obj->u.thread.mtx);
            g_tls_thread_obj->u.thread.priority = prio;
            pthread_mutex_unlock(&g_tls_thread_obj->u.thread.mtx);
        }
        apply_win32_thread_priority(0, prio);
        DW8_RET_STDCALL(c, 2, 1);
        return;
    }
    kobj_t *obj = htbl_get(h);
    if (obj && obj->kind == HOBJ_THREAD) {
        pthread_mutex_lock(&obj->u.thread.mtx);
        obj->u.thread.priority = prio;
        pid_t ktid = obj->u.thread.ktid;
        int exited = obj->u.thread.exited;
        pthread_mutex_unlock(&obj->u.thread.mtx);
        if (obj == g_tls_thread_obj) {
            g_tls_thread_priority = prio;
            apply_win32_thread_priority(0, prio);
        } else if (!exited && ktid > 0) {
            apply_win32_thread_priority(ktid, prio);
        }
    }
    DW8_RET_STDCALL(c, 2, 1);
}

static void k32_GetThreadPriority(CPU *c) {
    uint32_t h = DW8_ARG(c, 0);
    if (h == 0xFFFFFFFEu) {
        DW8_RET_STDCALL(c, 1, (uint32_t)g_tls_thread_priority);
        return;
    }
    kobj_t *obj = htbl_get(h);
    int p = (obj && obj->kind == HOBJ_THREAD) ? obj->u.thread.priority : 0;
    DW8_RET_STDCALL(c, 1, (uint32_t)p);
}

static void k32_GetExitCodeThread(CPU *c) {
    kobj_t *obj = htbl_get(DW8_ARG(c, 0));
    uint32_t out_va = DW8_ARG(c, 1);
    if (obj && obj->kind == HOBJ_THREAD) {
        pthread_mutex_lock(&obj->u.thread.mtx);
        uint32_t code = obj->u.thread.exited ? obj->u.thread.exit_code : 259u;
        pthread_mutex_unlock(&obj->u.thread.mtx);
        if (out_va) wr32(out_va, code);
        DW8_RET_STDCALL(c, 2, 1);
        return;
    }
    if (out_va) wr32(out_va, 0);
    DW8_RET_STDCALL(c, 2, 0);
}

static void k32_WaitForSingleObject(CPU *c) {
    uint32_t r = dw8_wait_handle(DW8_ARG(c, 0), DW8_ARG(c, 1));
    DW8_RET_STDCALL(c, 2, r);
}

static void k32_WaitForMultipleObjects(CPU *c) {
    uint32_t count    = DW8_ARG(c, 0);
    uint32_t arr_va   = DW8_ARG(c, 1);
    uint32_t wait_all = DW8_ARG(c, 2);
    uint32_t timeout  = DW8_ARG(c, 3);
    if (count == 0 || count > 64 || !arr_va) {
        DW8_RET_STDCALL(c, 4, DW8_WAIT_FAILED);
        return;
    }
    uint32_t handles[64];
    for (uint32_t i = 0; i < count; ++i) handles[i] = rd32(arr_va + i * 4u);
    uint32_t r = dw8_wait_multiple(count, handles, wait_all != 0, timeout);
    DW8_RET_STDCALL(c, 4, r);
}

static void k32_CloseHandle(CPU *c) {
    uint32_t h = DW8_ARG(c, 0);
    if (h == 0 || h == 0xFFFFFFFFu || h >= 0xFFFFFF00u) {
        DW8_RET_STDCALL(c, 1, 1);
        return;
    }
    kobj_t *obj = htbl_get(h);
    if (!obj) {
        DW8_RET_STDCALL(c, 1, 0);
        return;
    }
    pthread_mutex_lock(&g_htbl_lock);
    if (obj->kind == HOBJ_FILE && !obj->u.file.is_std && obj->u.file.fd >= 0) {
        close(obj->u.file.fd);
    } else if (obj->kind == HOBJ_FIND && obj->u.find.dir) {
        closedir(obj->u.find.dir);
    } else if (obj->kind == HOBJ_EVENT) {
        pthread_mutex_destroy(&obj->u.event.mtx);
        pthread_cond_destroy(&obj->u.event.cv);
    } else if (obj->kind == HOBJ_MUTEX) {
        pthread_mutex_destroy(&obj->u.mutex.mtx);
        pthread_cond_destroy(&obj->u.mutex.cv);
    } else if (obj->kind == HOBJ_SEMAPHORE) {
        pthread_mutex_destroy(&obj->u.sem.mtx);
        pthread_cond_destroy(&obj->u.sem.cv);
    }
    /* For thread handles, keep slot alive if still running; simple cleanup otherwise */
    if (obj->kind != HOBJ_THREAD || obj->u.thread.exited) {
        obj->in_use = 0;
        obj->kind = HOBJ_NONE;
    }
    pthread_mutex_unlock(&g_htbl_lock);
    DW8_RET_STDCALL(c, 1, 1);
}

/* --- Time & Sleep --- */
static void k32_QueryPerformanceFrequency(CPU *c) {
    uint32_t va = DW8_ARG(c, 0);
    if (va) wr64(va, 1000000000ull); /* 1 GHz (nanosecond resolution) */
    DW8_RET_STDCALL(c, 1, 1);
}

static void k32_QueryPerformanceCounter(CPU *c) {
    uint32_t va = DW8_ARG(c, 0);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    if (va) wr64(va, ns);
    DW8_RET_STDCALL(c, 1, 1);
}

static void k32_GetTickCount(CPU *c) {
    DW8_RET_STDCALL(c, 0, (uint32_t)dw8_monotonic_ms());
}

static void k32_GetSystemTimeAsFileTime(CPU *c) {
    uint32_t va = DW8_ARG(c, 0);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    if (va) wr64(va, unix_to_filetime(ts.tv_sec, ts.tv_nsec));
    DW8_RET_STDCALL_VOID(c, 1);
}

static void k32_GetLocalTime(CPU *c) {
    uint32_t va = DW8_ARG(c, 0);
    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm tm_now;
    localtime_r(&tv.tv_sec, &tm_now);
    if (va) {
        wr16(va + 0,  (uint16_t)(tm_now.tm_year + 1900));
        wr16(va + 2,  (uint16_t)(tm_now.tm_mon + 1));
        wr16(va + 4,  (uint16_t)tm_now.tm_wday);
        wr16(va + 6,  (uint16_t)tm_now.tm_mday);
        wr16(va + 8,  (uint16_t)tm_now.tm_hour);
        wr16(va + 10, (uint16_t)tm_now.tm_min);
        wr16(va + 12, (uint16_t)tm_now.tm_sec);
        wr16(va + 14, (uint16_t)(tv.tv_usec / 1000));
    }
    DW8_RET_STDCALL_VOID(c, 1);
}

static void k32_FileTimeToLocalFileTime(CPU *c) {
    uint32_t in_va  = DW8_ARG(c, 0);
    uint32_t out_va = DW8_ARG(c, 1);
    if (in_va && out_va) wr64(out_va, rd64(in_va));
    DW8_RET_STDCALL(c, 2, 1);
}

static void k32_FileTimeToSystemTime(CPU *c) {
    uint32_t ft_va = DW8_ARG(c, 0);
    uint32_t st_va = DW8_ARG(c, 1);
    if (ft_va && st_va) {
        uint64_t ft = rd64(ft_va);
        uint64_t secs = ft / 10000000ull;
        uint32_t ms = (uint32_t)((ft % 10000000ull) / 10000ull);
        time_t unix_sec = (secs > 11644473600ull) ? (time_t)(secs - 11644473600ull) : 0;
        struct tm t;
        gmtime_r(&unix_sec, &t);
        wr16(st_va + 0,  (uint16_t)(t.tm_year + 1900));
        wr16(st_va + 2,  (uint16_t)(t.tm_mon + 1));
        wr16(st_va + 4,  (uint16_t)t.tm_wday);
        wr16(st_va + 6,  (uint16_t)t.tm_mday);
        wr16(st_va + 8,  (uint16_t)t.tm_hour);
        wr16(st_va + 10, (uint16_t)t.tm_min);
        wr16(st_va + 12, (uint16_t)t.tm_sec);
        wr16(st_va + 14, (uint16_t)ms);
    }
    DW8_RET_STDCALL(c, 2, 1);
}

static void k32_SystemTimeToFileTime(CPU *c) {
    uint32_t st_va = DW8_ARG(c, 0);
    uint32_t ft_va = DW8_ARG(c, 1);
    if (st_va && ft_va) {
        struct tm t;
        memset(&t, 0, sizeof(t));
        t.tm_year = (int)rd16(st_va + 0) - 1900;
        t.tm_mon  = (int)rd16(st_va + 2) - 1;
        t.tm_mday = (int)rd16(st_va + 6);
        t.tm_hour = (int)rd16(st_va + 8);
        t.tm_min  = (int)rd16(st_va + 10);
        t.tm_sec  = (int)rd16(st_va + 12);
        time_t sec = timegm(&t);
        long ns = (long)rd16(st_va + 14) * 1000000L;
        wr64(ft_va, unix_to_filetime(sec, ns));
    }
    DW8_RET_STDCALL(c, 2, 1);
}

static void k32_Sleep(CPU *c) {
    uint32_t ms = DW8_ARG(c, 0);
    if (ms == 0) sched_yield();
    else usleep((useconds_t)ms * 1000u);
    DW8_RET_STDCALL_VOID(c, 1);
}

/* --- Console & Std Handles --- */
static void k32_GetStdHandle(CPU *c) {
    uint32_t which = DW8_ARG(c, 0);
    uint32_t h = 0xFFFFFFFFu;
    if (which == (uint32_t)-10) h = g_std_handles[0];
    else if (which == (uint32_t)-11) h = g_std_handles[1];
    else if (which == (uint32_t)-12) h = g_std_handles[2];
    DW8_RET_STDCALL(c, 1, h);
}

static void k32_SetStdHandle(CPU *c) {
    uint32_t which = DW8_ARG(c, 0);
    uint32_t h     = DW8_ARG(c, 1);
    if (which == (uint32_t)-10) g_std_handles[0] = h;
    else if (which == (uint32_t)-11) g_std_handles[1] = h;
    else if (which == (uint32_t)-12) g_std_handles[2] = h;
    DW8_RET_STDCALL(c, 2, 1);
}

static void k32_GetFileType(CPU *c) {
    uint32_t h = DW8_ARG(c, 0);
    if (h >= 0xFFFFFF01u && h <= 0xFFFFFF03u) {
        DW8_RET_STDCALL(c, 1, 2u); /* FILE_TYPE_CHAR */
        return;
    }
    kobj_t *obj = htbl_get(h);
    DW8_RET_STDCALL(c, 1, (obj && obj->kind == HOBJ_FILE) ? 1u : 0u); /* FILE_TYPE_DISK */
}

static void k32_GetConsoleMode(CPU *c) {
    uint32_t mode_va = DW8_ARG(c, 1);
    if (mode_va) wr32(mode_va, 0x0007u);
    DW8_RET_STDCALL(c, 2, 1);
}

static void k32_GetConsoleCP(CPU *c) {
    DW8_RET_STDCALL(c, 0, 65001u); /* UTF-8 */
}

static void k32_WriteConsoleW(CPU *c) {
    uint32_t buf_va   = DW8_ARG(c, 1);
    uint32_t nchars   = DW8_ARG(c, 2);
    uint32_t writ_va  = DW8_ARG(c, 3);
    for (uint32_t i = 0; i < nchars; ++i) {
        uint16_t ch = rd16(buf_va + i * 2u);
        if (ch < 0x80) fputc((int)ch, stderr);
        else fputc('?', stderr);
    }
    fflush(stderr);
    if (writ_va) wr32(writ_va, nchars);
    DW8_RET_STDCALL(c, 5, 1);
}

/* --- File & Directory I/O (64-bit offsets, case-insensitive) --- */
static void k32_CreateFileA(CPU *c) {
    char path[1024];
    dw8_read_cstr(DW8_ARG(c, 0), path, sizeof(path));
    uint32_t h = open_win32_file(c, path, DW8_ARG(c, 1), DW8_ARG(c, 4));
    DW8_RET_STDCALL(c, 7, h);
}

static void k32_CreateFileW(CPU *c) {
    char path[1024];
    dw8_read_wstr_utf8(DW8_ARG(c, 0), path, sizeof(path));
    uint32_t h = open_win32_file(c, path, DW8_ARG(c, 1), DW8_ARG(c, 4));
    DW8_RET_STDCALL(c, 7, h);
}

static void signal_overlapped_event(uint32_t ovl_va) {
    uint32_t hev = rd32(ovl_va + 16u);
    if (hev) {
        kobj_t *ev = htbl_get(hev);
        if (ev && ev->kind == HOBJ_EVENT) {
            pthread_mutex_lock(&ev->u.event.mtx);
            ev->u.event.signaled = 1;
            pthread_cond_broadcast(&ev->u.event.cv);
            pthread_mutex_unlock(&ev->u.event.mtx);
        }
    }
}

static void k32_ReadFile(CPU *c) {
    uint32_t h        = DW8_ARG(c, 0);
    uint32_t buf_va   = DW8_ARG(c, 1);
    uint32_t nbytes   = DW8_ARG(c, 2);
    uint32_t read_va  = DW8_ARG(c, 3);
    uint32_t ovl_va   = DW8_ARG(c, 4);
    kobj_t *obj = htbl_get(h);
    if (!obj || obj->kind != HOBJ_FILE) {
        dw8_set_last_error(c, DW8_ERROR_INVALID_HANDLE);
        DW8_RET_STDCALL(c, 5, 0);
        return;
    }
    ssize_t r;
    if (ovl_va) {
        uint64_t off = ((uint64_t)rd32(ovl_va + 12u) << 32) | (uint64_t)rd32(ovl_va + 8u);
        r = pread(obj->u.file.fd, DW8_PTR(buf_va), (size_t)nbytes, (off_t)off);
        if (r >= 0) {
            wr32(ovl_va + 0u, 0u);
            wr32(ovl_va + 4u, (uint32_t)r);
            signal_overlapped_event(ovl_va);
        }
    } else {
        r = read(obj->u.file.fd, DW8_PTR(buf_va), (size_t)nbytes);
    }
    if (r < 0) {
        if (read_va) wr32(read_va, 0);
        dw8_set_last_error(c, DW8_ERROR_ACCESS_DENIED);
        DW8_RET_STDCALL(c, 5, 0);
        return;
    }
    if (read_va) wr32(read_va, (uint32_t)r);
    dw8_set_last_error(c, DW8_ERROR_SUCCESS);
    DW8_RET_STDCALL(c, 5, 1);
}

static void k32_WriteFile(CPU *c) {
    uint32_t h        = DW8_ARG(c, 0);
    uint32_t buf_va   = DW8_ARG(c, 1);
    uint32_t nbytes   = DW8_ARG(c, 2);
    uint32_t writ_va  = DW8_ARG(c, 3);
    uint32_t ovl_va   = DW8_ARG(c, 4);
    int fd = -1;
    int is_disk = 0;
    if (h == g_std_handles[1]) fd = STDOUT_FILENO;
    else if (h == g_std_handles[2]) fd = STDERR_FILENO;
    else {
        kobj_t *obj = htbl_get(h);
        if (obj && obj->kind == HOBJ_FILE) { fd = obj->u.file.fd; is_disk = 1; }
    }
    if (fd < 0) {
        dw8_set_last_error(c, DW8_ERROR_INVALID_HANDLE);
        DW8_RET_STDCALL(c, 5, 0);
        return;
    }
    ssize_t w;
    if (ovl_va && is_disk) {
        uint64_t off = ((uint64_t)rd32(ovl_va + 12u) << 32) | (uint64_t)rd32(ovl_va + 8u);
        w = pwrite(fd, DW8_PTR(buf_va), (size_t)nbytes, (off_t)off);
        if (w >= 0) {
            wr32(ovl_va + 0u, 0u);
            wr32(ovl_va + 4u, (uint32_t)w);
            signal_overlapped_event(ovl_va);
        }
    } else {
        w = write(fd, DW8_PTR(buf_va), (size_t)nbytes);
    }
    if (w < 0) {
        if (writ_va) wr32(writ_va, 0);
        DW8_RET_STDCALL(c, 5, 0);
        return;
    }
    if (writ_va) wr32(writ_va, (uint32_t)w);
    dw8_set_last_error(c, DW8_ERROR_SUCCESS);
    DW8_RET_STDCALL(c, 5, 1);
}

static void k32_SetFilePointer(CPU *c) {
    uint32_t h       = DW8_ARG(c, 0);
    int32_t  lo      = (int32_t)DW8_ARG(c, 1);
    uint32_t hi_va   = DW8_ARG(c, 2);
    uint32_t method  = DW8_ARG(c, 3);
    kobj_t *obj = htbl_get(h);
    if (!obj || obj->kind != HOBJ_FILE) {
        dw8_set_last_error(c, DW8_ERROR_INVALID_HANDLE);
        DW8_RET_STDCALL(c, 4, 0xFFFFFFFFu);
        return;
    }
    int64_t offset;
    if (hi_va) {
        int32_t hi = (int32_t)rd32(hi_va);
        offset = ((int64_t)hi << 32) | (uint32_t)lo;
    } else {
        offset = (int64_t)lo;
    }
    int whence = (method == 1) ? SEEK_CUR : (method == 2) ? SEEK_END : SEEK_SET;
    off_t pos = lseek(obj->u.file.fd, (off_t)offset, whence);
    if (pos == (off_t)-1) {
        dw8_set_last_error(c, DW8_ERROR_INVALID_PARAMETER);
        DW8_RET_STDCALL(c, 4, 0xFFFFFFFFu);
        return;
    }
    if (hi_va) wr32(hi_va, (uint32_t)((uint64_t)pos >> 32));
    dw8_set_last_error(c, DW8_ERROR_SUCCESS);
    DW8_RET_STDCALL(c, 4, (uint32_t)((uint64_t)pos & 0xFFFFFFFFu));
}

static void k32_SetEndOfFile(CPU *c) {
    kobj_t *obj = htbl_get(DW8_ARG(c, 0));
    if (!obj || obj->kind != HOBJ_FILE) {
        DW8_RET_STDCALL(c, 1, 0);
        return;
    }
    off_t cur = lseek(obj->u.file.fd, 0, SEEK_CUR);
    int ok = (cur >= 0 && ftruncate(obj->u.file.fd, cur) == 0);
    DW8_RET_STDCALL(c, 1, (uint32_t)ok);
}

static void k32_FlushFileBuffers(CPU *c) {
    kobj_t *obj = htbl_get(DW8_ARG(c, 0));
    if (obj && obj->kind == HOBJ_FILE) fsync(obj->u.file.fd);
    DW8_RET_STDCALL(c, 1, 1);
}

static void k32_GetFileSize(CPU *c) {
    kobj_t *obj = htbl_get(DW8_ARG(c, 0));
    uint32_t hi_va = DW8_ARG(c, 1);
    if (!obj || obj->kind != HOBJ_FILE) {
        dw8_set_last_error(c, DW8_ERROR_INVALID_HANDLE);
        DW8_RET_STDCALL(c, 2, 0xFFFFFFFFu);
        return;
    }
    struct stat st;
    if (fstat(obj->u.file.fd, &st) != 0) {
        DW8_RET_STDCALL(c, 2, 0xFFFFFFFFu);
        return;
    }
    uint64_t sz = (uint64_t)st.st_size;
    if (hi_va) wr32(hi_va, (uint32_t)(sz >> 32));
    dw8_set_last_error(c, DW8_ERROR_SUCCESS);
    DW8_RET_STDCALL(c, 2, (uint32_t)(sz & 0xFFFFFFFFu));
}

static void k32_GetFileSizeEx(CPU *c) {
    kobj_t *obj = htbl_get(DW8_ARG(c, 0));
    uint32_t out_va = DW8_ARG(c, 1);
    if (!obj || obj->kind != HOBJ_FILE) {
        DW8_RET_STDCALL(c, 2, 0);
        return;
    }
    struct stat st;
    if (fstat(obj->u.file.fd, &st) != 0) {
        DW8_RET_STDCALL(c, 2, 0);
        return;
    }
    if (out_va) wr64(out_va, (uint64_t)st.st_size);
    DW8_RET_STDCALL(c, 2, 1);
}

static void k32_GetFileTime(CPU *c) {
    kobj_t *obj = htbl_get(DW8_ARG(c, 0));
    uint32_t c_va = DW8_ARG(c, 1);
    uint32_t a_va = DW8_ARG(c, 2);
    uint32_t w_va = DW8_ARG(c, 3);
    if (!obj || obj->kind != HOBJ_FILE) {
        DW8_RET_STDCALL(c, 4, 0);
        return;
    }
    struct stat st;
    if (fstat(obj->u.file.fd, &st) != 0) {
        DW8_RET_STDCALL(c, 4, 0);
        return;
    }
    if (c_va) wr64(c_va, unix_to_filetime(st.st_ctime, 0));
    if (a_va) wr64(a_va, unix_to_filetime(st.st_atime, 0));
    if (w_va) wr64(w_va, unix_to_filetime(st.st_mtime, 0));
    DW8_RET_STDCALL(c, 4, 1);
}

static void k32_DeleteFileA(CPU *c) {
    char wp[1024], hp[1024];
    dw8_read_cstr(DW8_ARG(c, 0), wp, sizeof(wp));
    dw8_win32_resolve_path(wp, hp, sizeof(hp), 0);
    int ok = (unlink(hp) == 0);
    if (ok) {
        dw8_win32_invalidate_path_cache();
    } else {
        dw8_set_last_error(c, DW8_ERROR_FILE_NOT_FOUND);
    }
    DW8_RET_STDCALL(c, 1, (uint32_t)ok);
}

static void k32_GetFileAttributesA(CPU *c) {
    char wp[1024], hp[1024];
    dw8_read_cstr(DW8_ARG(c, 0), wp, sizeof(wp));
    dw8_win32_resolve_path(wp, hp, sizeof(hp), 0);
    struct stat st;
    if (stat(hp, &st) != 0) {
        dw8_set_last_error(c, DW8_ERROR_FILE_NOT_FOUND);
        DW8_RET_STDCALL(c, 1, 0xFFFFFFFFu); /* INVALID_FILE_ATTRIBUTES */
        return;
    }
    uint32_t attrs = S_ISDIR(st.st_mode) ? 0x10u : 0x80u;
    DW8_RET_STDCALL(c, 1, attrs);
}

static void k32_SetFileAttributesA(CPU *c) {
    DW8_RET_STDCALL(c, 2, 1);
}

static void k32_FindFirstFileA(CPU *c) {
    char wp[1024], hp[1024];
    dw8_read_cstr(DW8_ARG(c, 0), wp, sizeof(wp));
    uint32_t data_va = DW8_ARG(c, 1);

    /* Split directory & wildcard pattern */
    char dir_part[1024], pat_part[256];
    char *sep = strrchr(wp, '\\');
    char *sep2 = strrchr(wp, '/');
    if (sep2 && (!sep || sep2 > sep)) sep = sep2;
    if (sep) {
        size_t dlen = (size_t)(sep - wp);
        if (dlen >= sizeof(dir_part)) dlen = sizeof(dir_part) - 1;
        memcpy(dir_part, wp, dlen);
        dir_part[dlen] = '\0';
        snprintf(pat_part, sizeof(pat_part), "%s", sep + 1);
    } else {
        snprintf(dir_part, sizeof(dir_part), ".");
        snprintf(pat_part, sizeof(pat_part), "%s", wp);
    }
    /* Windows *.* matches everything */
    if (strcmp(pat_part, "*.*") == 0) snprintf(pat_part, sizeof(pat_part), "*");

    dw8_win32_resolve_path(dir_part, hp, sizeof(hp), 0);
    DIR *d = opendir(hp);
    if (!d) {
        dw8_set_last_error(c, DW8_ERROR_PATH_NOT_FOUND);
        DW8_RET_STDCALL(c, 2, 0xFFFFFFFFu);
        return;
    }

    kobj_t *obj = NULL;
    uint32_t h = htbl_alloc(HOBJ_FIND, &obj);
    if (!obj) {
        closedir(d);
        DW8_RET_STDCALL(c, 2, 0xFFFFFFFFu);
        return;
    }
    obj->u.find.dir = d;
    snprintf(obj->u.find.dir_path, sizeof(obj->u.find.dir_path), "%s", hp);
    snprintf(obj->u.find.pattern, sizeof(obj->u.find.pattern), "%s", pat_part);

    if (!find_next_match(obj, data_va)) {
        closedir(d);
        obj->in_use = 0;
        dw8_set_last_error(c, DW8_ERROR_FILE_NOT_FOUND);
        DW8_RET_STDCALL(c, 2, 0xFFFFFFFFu);
        return;
    }
    DW8_RET_STDCALL(c, 2, h);
}

static void k32_FindNextFileA(CPU *c) {
    kobj_t *obj = htbl_get(DW8_ARG(c, 0));
    uint32_t data_va = DW8_ARG(c, 1);
    if (!obj || obj->kind != HOBJ_FIND || !obj->u.find.dir) {
        dw8_set_last_error(c, DW8_ERROR_INVALID_HANDLE);
        DW8_RET_STDCALL(c, 2, 0);
        return;
    }
    if (!find_next_match(obj, data_va)) {
        dw8_set_last_error(c, DW8_ERROR_NO_MORE_FILES);
        DW8_RET_STDCALL(c, 2, 0);
        return;
    }
    DW8_RET_STDCALL(c, 2, 1);
}

static void k32_FindClose(CPU *c) {
    k32_CloseHandle(c);
}

static void k32_GetCurrentDirectoryA(CPU *c) {
    uint32_t len    = DW8_ARG(c, 0);
    uint32_t buf_va = DW8_ARG(c, 1);
    size_t slen = strlen(g_cwd_win);
    if (buf_va && len > slen) {
        memcpy(DW8_PTR(buf_va), g_cwd_win, slen + 1);
        DW8_RET_STDCALL(c, 2, (uint32_t)slen);
        return;
    }
    DW8_RET_STDCALL(c, 2, (uint32_t)(slen + 1));
}

static void k32_GetCurrentDirectoryW(CPU *c) {
    uint32_t len    = DW8_ARG(c, 0);
    uint32_t buf_va = DW8_ARG(c, 1);
    size_t slen = strlen(g_cwd_win);
    if (buf_va && len > slen) {
        size_t n = dw8_write_wstr_from_utf8(buf_va, len, g_cwd_win);
        DW8_RET_STDCALL(c, 2, (uint32_t)n);
        return;
    }
    DW8_RET_STDCALL(c, 2, (uint32_t)(slen + 1));
}

static void k32_SetCurrentDirectoryA(CPU *c) {
    char wp[1024], hp[1024];
    dw8_read_cstr(DW8_ARG(c, 0), wp, sizeof(wp));
    dw8_win32_resolve_path(wp, hp, sizeof(hp), 0);
    if (chdir(hp) == 0) {
        snprintf(g_cwd_win, sizeof(g_cwd_win), "%s", wp);
        DW8_RET_STDCALL(c, 1, 1);
        return;
    }
    dw8_set_last_error(c, DW8_ERROR_PATH_NOT_FOUND);
    DW8_RET_STDCALL(c, 1, 0);
}

static void k32_GetFullPathNameA(CPU *c) {
    char wp[1024];
    dw8_read_cstr(DW8_ARG(c, 0), wp, sizeof(wp));
    uint32_t buflen = DW8_ARG(c, 1);
    uint32_t buf_va = DW8_ARG(c, 2);
    uint32_t fp_va  = DW8_ARG(c, 3);

    char full[1024];
    if (isalpha((unsigned char)wp[0]) && wp[1] == ':') {
        snprintf(full, sizeof(full), "%s", wp);
    } else {
        snprintf(full, sizeof(full), "%s\\%s", g_cwd_win, wp);
    }
    size_t len = strlen(full);
    if (buf_va && buflen > len) {
        memcpy(DW8_PTR(buf_va), full, len + 1);
        if (fp_va) {
            char *last = strrchr(full, '\\');
            wr32(fp_va, last ? (buf_va + (uint32_t)(last - full + 1)) : buf_va);
        }
        DW8_RET_STDCALL(c, 4, (uint32_t)len);
        return;
    }
    DW8_RET_STDCALL(c, 4, (uint32_t)(len + 1));
}

static void k32_GetDriveTypeA(CPU *c) { DW8_RET_STDCALL(c, 1, 3u); } /* DRIVE_FIXED */
static void k32_GetDriveTypeW(CPU *c) { DW8_RET_STDCALL(c, 1, 3u); }

/* --- Codepage / NLS / String Conversion --- */
static void k32_GetACP(CPU *c)               { DW8_RET_STDCALL(c, 0, 1252u); }
static void k32_GetOEMCP(CPU *c)             { DW8_RET_STDCALL(c, 0, 437u); }
static void k32_GetUserDefaultLangID(CPU *c) { DW8_RET_STDCALL(c, 0, 0x0409u); } /* en-US */
static void k32_IsValidCodePage(CPU *c)      { DW8_RET_STDCALL(c, 1, 1u); }

static void k32_GetCPInfo(CPU *c) {
    uint32_t info_va = DW8_ARG(c, 1);
    if (info_va) {
        memset(DW8_PTR(info_va), 0, 20);
        wr32(info_va + 0, 1u);   /* MaxCharSize = 1 */
        wr8(info_va + 4, '?');   /* DefaultChar */
    }
    DW8_RET_STDCALL(c, 2, 1u);
}

static void k32_MultiByteToWideChar(CPU *c) {
    /* uint32_t cp    = DW8_ARG(c, 0); */
    /* uint32_t flags = DW8_ARG(c, 1); */
    uint32_t src_va = DW8_ARG(c, 2);
    int32_t  cb_mb  = (int32_t)DW8_ARG(c, 3);
    uint32_t dst_va = DW8_ARG(c, 4);
    int32_t  cch_wc = (int32_t)DW8_ARG(c, 5);

    if (!src_va) { DW8_RET_STDCALL(c, 6, 0); return; }
    const uint8_t *src = (const uint8_t *)DW8_PTR(src_va);
    size_t slen = (cb_mb < 0) ? (strlen((const char *)src) + 1) : (size_t)cb_mb;

    if (cch_wc == 0 || !dst_va) {
        DW8_RET_STDCALL(c, 6, (uint32_t)slen);
        return;
    }
    size_t n = slen < (size_t)cch_wc ? slen : (size_t)cch_wc;
    for (size_t i = 0; i < n; ++i) {
        wr16(dst_va + (uint32_t)(i * 2), (uint16_t)src[i]);
    }
    DW8_RET_STDCALL(c, 6, (uint32_t)n);
}

static void k32_WideCharToMultiByte(CPU *c) {
    uint32_t src_va   = DW8_ARG(c, 2);
    int32_t  cch_wc   = (int32_t)DW8_ARG(c, 3);
    uint32_t dst_va   = DW8_ARG(c, 4);
    int32_t  cb_mb    = (int32_t)DW8_ARG(c, 5);
    uint32_t used_va  = DW8_ARG(c, 7);

    if (used_va) wr32(used_va, 0);
    if (!src_va) { DW8_RET_STDCALL(c, 8, 0); return; }

    size_t wlen = 0;
    if (cch_wc < 0) {
        while (rd16(src_va + (uint32_t)(wlen * 2)) != 0) wlen++;
        wlen++; /* include NUL */
    } else {
        wlen = (size_t)cch_wc;
    }

    if (cb_mb == 0 || !dst_va) {
        DW8_RET_STDCALL(c, 8, (uint32_t)wlen);
        return;
    }
    size_t n = wlen < (size_t)cb_mb ? wlen : (size_t)cb_mb;
    for (size_t i = 0; i < n; ++i) {
        uint16_t ch = rd16(src_va + (uint32_t)(i * 2));
        wr8(dst_va + (uint32_t)i, (ch < 0x100) ? (uint8_t)ch : (uint8_t)'?');
    }
    DW8_RET_STDCALL(c, 8, (uint32_t)n);
}

static void k32_GetStringTypeW(CPU *c) {
    uint32_t info_type = DW8_ARG(c, 0);
    uint32_t src_va    = DW8_ARG(c, 1);
    int32_t  cch       = (int32_t)DW8_ARG(c, 2);
    uint32_t out_va    = DW8_ARG(c, 3);
    if (!src_va || !out_va) { DW8_RET_STDCALL(c, 4, 0); return; }

    size_t len = 0;
    if (cch < 0) {
        while (rd16(src_va + (uint32_t)(len * 2)) != 0) len++;
        len++;
    } else {
        len = (size_t)cch;
    }
    for (size_t i = 0; i < len; ++i) {
        uint16_t ch = rd16(src_va + (uint32_t)(i * 2));
        uint16_t ct = 0;
        if (info_type == 1u) { /* CT_CTYPE1 */
            if (ch < 128) {
                int ic = (int)ch;
                if (isupper(ic)) ct |= 0x0001u;
                if (islower(ic)) ct |= 0x0002u;
                if (isdigit(ic)) ct |= 0x0004u;
                if (isspace(ic)) ct |= 0x0008u;
                if (ispunct(ic)) ct |= 0x0010u;
                if (iscntrl(ic)) ct |= 0x0020u;
                if (ic == ' ' || ic == '\t') ct |= 0x0040u;
                if (isxdigit(ic)) ct |= 0x0080u;
                if (isalpha(ic)) ct |= 0x0100u;
            } else {
                ct |= 0x0100u; /* C1_ALPHA */
            }
        }
        wr16(out_va + (uint32_t)(i * 2), ct);
    }
    DW8_RET_STDCALL(c, 4, 1);
}

static void k32_LCMapStringW(CPU *c) {
    /* uint32_t locale = DW8_ARG(c, 0); */
    uint32_t flags   = DW8_ARG(c, 1);
    uint32_t src_va  = DW8_ARG(c, 2);
    int32_t  cch_src = (int32_t)DW8_ARG(c, 3);
    uint32_t dst_va  = DW8_ARG(c, 4);
    int32_t  cch_dst = (int32_t)DW8_ARG(c, 5);

    if (!src_va) { DW8_RET_STDCALL(c, 6, 0); return; }
    size_t len = 0;
    if (cch_src < 0) {
        while (rd16(src_va + (uint32_t)(len * 2)) != 0) len++;
        len++;
    } else {
        len = (size_t)cch_src;
    }

    if (cch_dst == 0 || !dst_va) {
        DW8_RET_STDCALL(c, 6, (uint32_t)len);
        return;
    }
    size_t n = len < (size_t)cch_dst ? len : (size_t)cch_dst;
    for (size_t i = 0; i < n; ++i) {
        uint16_t ch = rd16(src_va + (uint32_t)(i * 2));
        if (ch < 128) {
            if (flags & 0x00000100u) ch = (uint16_t)tolower((int)ch); /* LCMAP_LOWERCASE */
            if (flags & 0x00000200u) ch = (uint16_t)toupper((int)ch); /* LCMAP_UPPERCASE */
        }
        wr16(dst_va + (uint32_t)(i * 2), ch);
    }
    DW8_RET_STDCALL(c, 6, (uint32_t)n);
}

static void k32_lstrcmpW(CPU *c) {
    uint32_t s1 = DW8_ARG(c, 0);
    uint32_t s2 = DW8_ARG(c, 1);
    for (uint32_t i = 0; ; ++i) {
        uint16_t a = rd16(s1 + i * 2u);
        uint16_t b = rd16(s2 + i * 2u);
        if (a != b) {
            DW8_RET_STDCALL(c, 2, (uint32_t)((int32_t)a - (int32_t)b));
            return;
        }
        if (a == 0) break;
    }
    DW8_RET_STDCALL(c, 2, 0);
}

/* ============================================================================
 * Registration of all 122 KERNEL32.dll imports
 * ============================================================================ */
void dw8_register_kernel32_shims(void) {
#define REG_K32(fn) dw8_register_import("KERNEL32.dll", #fn, k32_##fn)
    REG_K32(CloseHandle);
    REG_K32(CreateEventA);
    REG_K32(CreateFileA);
    REG_K32(CreateFileW);
    REG_K32(CreateMutexA);
    REG_K32(CreateSemaphoreA);
    REG_K32(CreateThread);
    REG_K32(DecodePointer);
    REG_K32(DeleteCriticalSection);
    REG_K32(DeleteFileA);
    REG_K32(EncodePointer);
    REG_K32(EnterCriticalSection);
    REG_K32(ExitProcess);
    REG_K32(ExitThread);
    REG_K32(FileTimeToLocalFileTime);
    REG_K32(FileTimeToSystemTime);
    REG_K32(FindClose);
    REG_K32(FindFirstFileA);
    REG_K32(FindNextFileA);
    REG_K32(FlushFileBuffers);
    REG_K32(FreeEnvironmentStringsW);
    REG_K32(FreeLibrary);
    REG_K32(GetACP);
    REG_K32(GetCPInfo);
    REG_K32(GetCommandLineA);
    REG_K32(GetConsoleCP);
    REG_K32(GetConsoleMode);
    REG_K32(GetCurrentDirectoryA);
    REG_K32(GetCurrentDirectoryW);
    REG_K32(GetCurrentProcess);
    REG_K32(GetCurrentProcessId);
    REG_K32(GetCurrentThread);
    REG_K32(GetCurrentThreadId);
    REG_K32(GetDriveTypeA);
    REG_K32(GetDriveTypeW);
    REG_K32(GetEnvironmentStringsW);
    REG_K32(GetExitCodeThread);
    REG_K32(GetFileAttributesA);
    REG_K32(GetFileSize);
    REG_K32(GetFileSizeEx);
    REG_K32(GetFileTime);
    REG_K32(GetFileType);
    REG_K32(GetFullPathNameA);
    REG_K32(GetLastError);
    REG_K32(GetLocalTime);
    REG_K32(GetModuleFileNameA);
    REG_K32(GetModuleFileNameW);
    REG_K32(GetModuleHandleW);
    REG_K32(GetOEMCP);
    REG_K32(GetProcAddress);
    REG_K32(GetProcessHeap);
    REG_K32(GetStartupInfoW);
    REG_K32(GetStdHandle);
    REG_K32(GetStringTypeW);
    REG_K32(GetSystemInfo);
    REG_K32(GetSystemTimeAsFileTime);
    REG_K32(GetThreadPriority);
    REG_K32(GetTickCount);
    REG_K32(GetUserDefaultLangID);
    REG_K32(GetVersionExA);
    REG_K32(GlobalAlloc);
    REG_K32(GlobalFree);
    REG_K32(HeapAlloc);
    REG_K32(HeapCreate);
    REG_K32(HeapFree);
    REG_K32(HeapReAlloc);
    REG_K32(HeapSetInformation);
    REG_K32(HeapSize);
    REG_K32(InitializeCriticalSection);
    REG_K32(InitializeCriticalSectionAndSpinCount);
    REG_K32(InterlockedCompareExchange);
    REG_K32(InterlockedDecrement);
    REG_K32(InterlockedExchange);
    REG_K32(InterlockedExchangeAdd);
    REG_K32(InterlockedIncrement);
    REG_K32(IsDebuggerPresent);
    REG_K32(IsProcessorFeaturePresent);
    REG_K32(IsValidCodePage);
    REG_K32(LCMapStringW);
    REG_K32(LeaveCriticalSection);
    REG_K32(LoadLibraryA);
    REG_K32(LoadLibraryW);
    REG_K32(MulDiv);
    REG_K32(MultiByteToWideChar);
    REG_K32(OpenThread);
    REG_K32(OutputDebugStringA);
    REG_K32(PulseEvent);
    REG_K32(QueryPerformanceCounter);
    REG_K32(QueryPerformanceFrequency);
    REG_K32(RaiseException);
    REG_K32(ReadFile);
    REG_K32(ReleaseMutex);
    REG_K32(ReleaseSemaphore);
    REG_K32(ResetEvent);
    REG_K32(ResumeThread);
    REG_K32(RtlUnwind);
    REG_K32(SetCurrentDirectoryA);
    REG_K32(SetEndOfFile);
    REG_K32(SetEnvironmentVariableA);
    REG_K32(SetEvent);
    REG_K32(SetFileAttributesA);
    REG_K32(SetFilePointer);
    REG_K32(SetHandleCount);
    REG_K32(SetLastError);
    REG_K32(SetStdHandle);
    REG_K32(SetThreadPriority);
    REG_K32(SetUnhandledExceptionFilter);
    REG_K32(Sleep);
    REG_K32(SuspendThread);
    REG_K32(SystemTimeToFileTime);
    REG_K32(TerminateProcess);
    REG_K32(TlsAlloc);
    REG_K32(TlsFree);
    REG_K32(TlsGetValue);
    REG_K32(TlsSetValue);
    REG_K32(FlsAlloc);
    REG_K32(FlsFree);
    REG_K32(FlsGetValue);
    REG_K32(FlsSetValue);
    REG_K32(UnhandledExceptionFilter);
    REG_K32(WaitForMultipleObjects);
    REG_K32(WaitForSingleObject);
    REG_K32(WideCharToMultiByte);
    REG_K32(WriteConsoleW);
    REG_K32(WriteFile);
    REG_K32(lstrcmpW);
#undef REG_K32
}
