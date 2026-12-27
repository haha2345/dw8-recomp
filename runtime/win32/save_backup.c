/*
 * runtime/win32/save_backup.c
 *
 * 10-slot FIFO rolling + 7-day calendar daily_snapshots SHA-256 save backup
 * time machine (Phase A M1.4 / WP-A4 §7.3, D-05).
 * Pure C stdlib implementation including FIPS 180-4 SHA-256.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif

#include "save_backup.h"
#include "atomic_file.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DW8_BACKUP_DEFAULT_ROOT      "/sdcard/DW8_Backups/saves"
#define DW8_BACKUP_MAX_SLOTS         10
#define DW8_BACKUP_MAX_DAILY         7
#define DW8_BACKUP_MAX_POOL          (DW8_BACKUP_MAX_SLOTS + DW8_BACKUP_MAX_DAILY + 4)
#define DW8_BACKUP_MAX_FILES         32
#define DW8_BACKUP_DEFAULT_DEBOUNCE  60

/* ============================================================================
 * Pure C FIPS 180-4 SHA-256
 * ============================================================================ */
typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t  data[64];
    size_t   datalen;
} dw8_sha256_ctx_t;

static const uint32_t kSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static inline uint32_t sha_rotr(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}

static void sha256_transform(dw8_sha256_ctx_t *ctx, const uint8_t data[64]) {
    uint32_t m[64];
    for (int i = 0, j = 0; i < 16; ++i, j += 4) {
        m[i] = ((uint32_t)data[j] << 24) |
               ((uint32_t)data[j + 1] << 16) |
               ((uint32_t)data[j + 2] << 8) |
               ((uint32_t)data[j + 3]);
    }
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = sha_rotr(m[i - 15], 7u) ^ sha_rotr(m[i - 15], 18u) ^ (m[i - 15] >> 3);
        uint32_t s1 = sha_rotr(m[i - 2], 17u) ^ sha_rotr(m[i - 2], 19u) ^ (m[i - 2] >> 10);
        m[i] = m[i - 16] + s0 + m[i - 7] + s1;
    }

    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];

    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = sha_rotr(e, 6u) ^ sha_rotr(e, 11u) ^ sha_rotr(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + kSha256K[i] + m[i];
        uint32_t S0 = sha_rotr(a, 2u) ^ sha_rotr(a, 13u) ^ sha_rotr(a, 22u);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;

        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static void sha256_init(dw8_sha256_ctx_t *ctx) {
    ctx->datalen = 0u;
    ctx->bitlen = 0ull;
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
}

static void sha256_update(dw8_sha256_ctx_t *ctx, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0u; i < len; ++i) {
        ctx->data[ctx->datalen++] = p[i];
        if (ctx->datalen == 64u) {
            sha256_transform(ctx, ctx->data);
            ctx->bitlen += 512ull;
            ctx->datalen = 0u;
        }
    }
}

static void sha256_final(dw8_sha256_ctx_t *ctx, uint8_t out[32]) {
    size_t i = ctx->datalen;
    if (ctx->datalen < 56u) {
        ctx->data[i++] = 0x80u;
        while (i < 56u) ctx->data[i++] = 0x00u;
    } else {
        ctx->data[i++] = 0x80u;
        while (i < 64u) ctx->data[i++] = 0x00u;
        sha256_transform(ctx, ctx->data);
        memset(ctx->data, 0, 56u);
    }

    ctx->bitlen += (uint64_t)ctx->datalen * 8ull;
    ctx->data[63] = (uint8_t)(ctx->bitlen);
    ctx->data[62] = (uint8_t)(ctx->bitlen >> 8);
    ctx->data[61] = (uint8_t)(ctx->bitlen >> 16);
    ctx->data[60] = (uint8_t)(ctx->bitlen >> 24);
    ctx->data[59] = (uint8_t)(ctx->bitlen >> 32);
    ctx->data[58] = (uint8_t)(ctx->bitlen >> 40);
    ctx->data[57] = (uint8_t)(ctx->bitlen >> 48);
    ctx->data[56] = (uint8_t)(ctx->bitlen >> 56);
    sha256_transform(ctx, ctx->data);

    for (i = 0u; i < 4u; ++i) {
        out[i]      = (uint8_t)((ctx->state[0] >> (24u - i * 8u)) & 0xffu);
        out[i + 4]  = (uint8_t)((ctx->state[1] >> (24u - i * 8u)) & 0xffu);
        out[i + 8]  = (uint8_t)((ctx->state[2] >> (24u - i * 8u)) & 0xffu);
        out[i + 12] = (uint8_t)((ctx->state[3] >> (24u - i * 8u)) & 0xffu);
        out[i + 16] = (uint8_t)((ctx->state[4] >> (24u - i * 8u)) & 0xffu);
        out[i + 20] = (uint8_t)((ctx->state[5] >> (24u - i * 8u)) & 0xffu);
        out[i + 24] = (uint8_t)((ctx->state[6] >> (24u - i * 8u)) & 0xffu);
        out[i + 28] = (uint8_t)((ctx->state[7] >> (24u - i * 8u)) & 0xffu);
    }
}

static void digest_to_hex(const uint8_t digest[32], char out_hex[65]) {
    static const char kHex[] = "0123456789abcdef";
    for (int i = 0; i < 32; ++i) {
        out_hex[i * 2]     = kHex[(digest[i] >> 4) & 0xfu];
        out_hex[i * 2 + 1] = kHex[digest[i] & 0xfu];
    }
    out_hex[64] = '\0';
}

void dw8_sha256_hex(const void *data, size_t len, char out_hex[65]) {
    dw8_sha256_ctx_t ctx;
    uint8_t digest[32];
    sha256_init(&ctx);
    if (len > 0u && data) sha256_update(&ctx, data, len);
    sha256_final(&ctx, digest);
    digest_to_hex(digest, out_hex);
}

/* ============================================================================
 * State & Data Structures
 * ============================================================================ */
typedef struct {
    char     name[128];
    uint64_t size;
    char     sha256[65];
} backup_file_meta_t;

typedef struct {
    char               slot_id[64];
    char               day[16];      /* YYYYMMDD */
    char               reason[48];
    int64_t            timestamp;
    char               composite_sha256[65];
    int                file_count;
    backup_file_meta_t files[DW8_BACKUP_MAX_FILES];
} backup_slot_t;

typedef struct {
    int64_t       last_auto_backup_s;
    int           has_last_auto;
    uint32_t      seq;
    int           slot_count;
    backup_slot_t slots[DW8_BACKUP_MAX_SLOTS + 1];
    int           daily_count;
    backup_slot_t daily[DW8_BACKUP_MAX_DAILY + 1];
} backup_manifest_t;

static pthread_mutex_t g_backup_mtx = PTHREAD_MUTEX_INITIALIZER;
static char            g_backup_root_override[PATH_MAX] = "";
static int           (*g_backup_is_running_fn)(void) = NULL;
static int64_t       (*g_backup_clock_fn)(void) = NULL;

void dw8_save_backup_set_root(const char *backup_root_dir) {
    pthread_mutex_lock(&g_backup_mtx);
    if (backup_root_dir && backup_root_dir[0]) {
        snprintf(g_backup_root_override, sizeof(g_backup_root_override), "%s", backup_root_dir);
    } else {
        g_backup_root_override[0] = '\0';
    }
    pthread_mutex_unlock(&g_backup_mtx);
}

void dw8_save_backup_set_game_running_fn(int (*is_running_fn)(void)) {
    pthread_mutex_lock(&g_backup_mtx);
    g_backup_is_running_fn = is_running_fn;
    pthread_mutex_unlock(&g_backup_mtx);
}

void dw8_save_backup_set_clock_fn(int64_t (*now_sec_fn)(void)) {
    pthread_mutex_lock(&g_backup_mtx);
    g_backup_clock_fn = now_sec_fn;
    pthread_mutex_unlock(&g_backup_mtx);
}

static int64_t get_now_sec_locked(void) {
    if (g_backup_clock_fn) return g_backup_clock_fn();
    return (int64_t)time(NULL);
}

static void get_backup_root_locked(char *out, size_t cap) {
    if (g_backup_root_override[0]) {
        snprintf(out, cap, "%s", g_backup_root_override);
        return;
    }
    const char *env = getenv("DW8_BACKUP_ROOT");
    if (env && env[0]) {
        snprintf(out, cap, "%s", env);
        return;
    }
    snprintf(out, cap, "%s", DW8_BACKUP_DEFAULT_ROOT);
}

static int get_debounce_seconds(void) {
    const char *env = getenv("DW8_SAVE_BACKUP_DEBOUNCE_S");
    if (!env || !env[0]) return DW8_BACKUP_DEFAULT_DEBOUNCE;
    char *end = NULL;
    long v = strtol(env, &end, 10);
    if (end == env || v < 0 || v > 86400) return DW8_BACKUP_DEFAULT_DEBOUNCE;
    return (int)v;
}

static int mkdir_p(const char *path) {
    if (!path || !path[0]) return -EINVAL;
    char tmp[PATH_MAX];
    int n = snprintf(tmp, sizeof(tmp), "%s", path);
    if (n < 0 || (size_t)n >= sizeof(tmp)) return -ENAMETOOLONG;
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -errno;
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -errno;
    return 0;
}

static int remove_dir_recursive(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return (errno == ENOENT) ? 0 : -errno;
    if (!S_ISDIR(st.st_mode)) return (unlink(path) == 0) ? 0 : -errno;

    DIR *d = opendir(path);
    if (!d) return -errno;
    struct dirent *ent;
    int rc = 0;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char child[PATH_MAX];
        int n = snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        if (n < 0 || (size_t)n >= sizeof(child)) continue;
        int r = remove_dir_recursive(child);
        if (r != 0 && rc == 0) rc = r;
    }
    closedir(d);
    if (rmdir(path) != 0 && rc == 0) rc = -errno;
    return rc;
}

static int is_safe_name(const char *s) {
    if (!s || !s[0]) return 0;
    if (strcmp(s, ".") == 0 || strcmp(s, "..") == 0) return 0;
    for (const char *p = s; *p; ++p) {
        if (*p == '/' || *p == '\\') return 0;
    }
    return 1;
}

static int is_backup_eligible_name(const char *name) {
    if (!is_safe_name(name)) return 0;
    if (strcasecmp(name, "save.dat") == 0 ||
        strcasecmp(name, "inputmap1.dat") == 0 ||
        strcasecmp(name, "inputmap2.dat") == 0 ||
        strcasecmp(name, "inputmapm.dat") == 0 ||
        strcasecmp(name, "dw8_achievements.ini") == 0) {
        return 1;
    }
    size_t len = strlen(name);
    if (len >= 4u) {
        if (strcasestr(name, ".tmp") != NULL || strcasestr(name, ".bak") != NULL) return 0;
        if (strcasecmp(name + len - 4u, ".dat") == 0 ||
            strcasecmp(name + len - 4u, ".sav") == 0) {
            return 1;
        }
    }
    return 0;
}

static int cmp_str_ptr(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static int read_file_bytes(const char *path, uint8_t **out_buf, size_t *out_len) {
    *out_buf = NULL;
    *out_len = 0u;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -errno;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        int e = (errno != 0) ? errno : EINVAL;
        close(fd);
        return -e;
    }
    size_t sz = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(sz + 1u);
    if (!buf) {
        close(fd);
        return -ENOMEM;
    }
    size_t off = 0u;
    while (off < sz) {
        ssize_t r = read(fd, buf + off, sz - off);
        if (r < 0) {
            if (errno == EINTR) continue;
            int e = errno;
            free(buf);
            close(fd);
            return -e;
        }
        if (r == 0) break;
        off += (size_t)r;
    }
    close(fd);
    buf[off] = '\0';
    *out_buf = buf;
    *out_len = off;
    return 0;
}

/* ============================================================================
 * Minimal Manifest JSON Serializer & Parser (zero external deps)
 * ============================================================================ */
static void json_skip_ws(const char **p) {
    while (**p && (**p == ' ' || **p == '\t' || **p == '\r' || **p == '\n')) (*p)++;
}

static int json_parse_string(const char **p, char *out, size_t cap) {
    json_skip_ws(p);
    if (**p != '"') return 0;
    (*p)++;
    size_t n = 0u;
    while (**p && **p != '"') {
        char ch = **p;
        if (ch == '\\') {
            (*p)++;
            ch = **p;
            if (!ch) return 0;
        }
        if (n + 1u < cap) out[n++] = ch;
        (*p)++;
    }
    if (**p != '"') return 0;
    (*p)++;
    if (cap > 0u) out[n] = '\0';
    return 1;
}

static int json_parse_int64(const char **p, int64_t *out) {
    json_skip_ws(p);
    char *end = NULL;
    long long v = strtoll(*p, &end, 10);
    if (end == *p) return 0;
    *out = (int64_t)v;
    *p = end;
    return 1;
}

static int json_skip_value(const char **p) {
    json_skip_ws(p);
    if (**p == '"') {
        char tmp[16];
        return json_parse_string(p, tmp, sizeof(tmp));
    }
    if (**p == '{' || **p == '[') {
        char open_c = **p;
        char close_c = (open_c == '{') ? '}' : ']';
        (*p)++;
        int depth = 1;
        while (**p && depth > 0) {
            if (**p == '"') {
                (*p)++;
                while (**p && **p != '"') {
                    if (**p == '\\' && (*p)[1]) (*p)++;
                    (*p)++;
                }
                if (**p == '"') (*p)++;
                continue;
            }
            if (**p == open_c) depth++;
            else if (**p == close_c) depth--;
            (*p)++;
        }
        return (depth == 0);
    }
    const char *start = *p;
    while (**p && **p != ',' && **p != '}' && **p != ']' && !isspace((unsigned char)**p)) (*p)++;
    return (*p != start);
}

static int json_parse_file_obj(const char **p, backup_file_meta_t *f) {
    memset(f, 0, sizeof(*f));
    json_skip_ws(p);
    if (**p != '{') return 0;
    (*p)++;
    for (;;) {
        json_skip_ws(p);
        if (**p == '}') { (*p)++; return 1; }
        if (**p == ',') { (*p)++; continue; }
        char key[32];
        if (!json_parse_string(p, key, sizeof(key))) return 0;
        json_skip_ws(p);
        if (**p != ':') return 0;
        (*p)++;
        if (strcmp(key, "name") == 0) {
            if (!json_parse_string(p, f->name, sizeof(f->name))) return 0;
        } else if (strcmp(key, "size") == 0) {
            int64_t sz = 0;
            if (!json_parse_int64(p, &sz)) return 0;
            f->size = (sz > 0) ? (uint64_t)sz : 0ull;
        } else if (strcmp(key, "sha256") == 0) {
            if (!json_parse_string(p, f->sha256, sizeof(f->sha256))) return 0;
        } else {
            if (!json_skip_value(p)) return 0;
        }
    }
}

static int json_parse_slot_obj(const char **p, backup_slot_t *s) {
    memset(s, 0, sizeof(*s));
    json_skip_ws(p);
    if (**p != '{') return 0;
    (*p)++;
    for (;;) {
        json_skip_ws(p);
        if (**p == '}') { (*p)++; return 1; }
        if (**p == ',') { (*p)++; continue; }
        char key[48];
        if (!json_parse_string(p, key, sizeof(key))) return 0;
        json_skip_ws(p);
        if (**p != ':') return 0;
        (*p)++;
        if (strcmp(key, "slot_id") == 0) {
            if (!json_parse_string(p, s->slot_id, sizeof(s->slot_id))) return 0;
        } else if (strcmp(key, "day") == 0) {
            if (!json_parse_string(p, s->day, sizeof(s->day))) return 0;
        } else if (strcmp(key, "reason") == 0) {
            if (!json_parse_string(p, s->reason, sizeof(s->reason))) return 0;
        } else if (strcmp(key, "timestamp") == 0) {
            if (!json_parse_int64(p, &s->timestamp)) return 0;
        } else if (strcmp(key, "composite_sha256") == 0) {
            if (!json_parse_string(p, s->composite_sha256, sizeof(s->composite_sha256))) return 0;
        } else if (strcmp(key, "files") == 0) {
            json_skip_ws(p);
            if (**p != '[') return 0;
            (*p)++;
            for (;;) {
                json_skip_ws(p);
                if (**p == ']') { (*p)++; break; }
                if (**p == ',') { (*p)++; continue; }
                backup_file_meta_t fm;
                if (!json_parse_file_obj(p, &fm)) return 0;
                if (s->file_count < DW8_BACKUP_MAX_FILES) {
                    s->files[s->file_count++] = fm;
                }
            }
        } else {
            if (!json_skip_value(p)) return 0;
        }
    }
}

static int manifest_parse_json(const char *json, backup_manifest_t *m) {
    memset(m, 0, sizeof(*m));
    const char *p = json;
    json_skip_ws(&p);
    if (*p != '{') return 0;
    p++;
    for (;;) {
        json_skip_ws(&p);
        if (*p == '}') return 1;
        if (*p == ',') { p++; continue; }
        char key[48];
        if (!json_parse_string(&p, key, sizeof(key))) return 0;
        json_skip_ws(&p);
        if (*p != ':') return 0;
        p++;
        if (strcmp(key, "last_auto_backup_s") == 0) {
            if (!json_parse_int64(&p, &m->last_auto_backup_s)) return 0;
            if (m->last_auto_backup_s > 0) m->has_last_auto = 1;
        } else if (strcmp(key, "seq") == 0) {
            int64_t sq = 0;
            if (!json_parse_int64(&p, &sq)) return 0;
            m->seq = (sq >= 0) ? (uint32_t)sq : 0u;
        } else if (strcmp(key, "slots") == 0) {
            json_skip_ws(&p);
            if (*p != '[') return 0;
            p++;
            for (;;) {
                json_skip_ws(&p);
                if (*p == ']') { p++; break; }
                if (*p == ',') { p++; continue; }
                backup_slot_t s;
                if (!json_parse_slot_obj(&p, &s)) return 0;
                if (m->slot_count < DW8_BACKUP_MAX_SLOTS) {
                    m->slots[m->slot_count++] = s;
                }
            }
        } else if (strcmp(key, "daily_snapshots") == 0) {
            json_skip_ws(&p);
            if (*p != '[') return 0;
            p++;
            for (;;) {
                json_skip_ws(&p);
                if (*p == ']') { p++; break; }
                if (*p == ',') { p++; continue; }
                backup_slot_t s;
                if (!json_parse_slot_obj(&p, &s)) return 0;
                if (m->daily_count < DW8_BACKUP_MAX_DAILY) {
                    m->daily[m->daily_count++] = s;
                }
            }
        } else {
            if (!json_skip_value(&p)) return 0;
        }
    }
}

static int sb_append(char **buf, size_t *len, size_t *cap, const char *s) {
    size_t slen = strlen(s);
    if (*len + slen + 1u > *cap) {
        size_t ncap = (*cap == 0u) ? 4096u : (*cap * 2u);
        while (ncap < *len + slen + 1u) ncap *= 2u;
        char *nb = (char *)realloc(*buf, ncap);
        if (!nb) return -ENOMEM;
        *buf = nb;
        *cap = ncap;
    }
    memcpy(*buf + *len, s, slen);
    *len += slen;
    (*buf)[*len] = '\0';
    return 0;
}

static int sb_append_json_escaped(char **buf, size_t *len, size_t *cap, const char *s) {
    if (sb_append(buf, len, cap, "\"") != 0) return -ENOMEM;
    for (const char *p = s; *p; ++p) {
        char tmp[4];
        if (*p == '"' || *p == '\\') {
            tmp[0] = '\\'; tmp[1] = *p; tmp[2] = '\0';
        } else if ((unsigned char)*p < 0x20u) {
            continue;
        } else {
            tmp[0] = *p; tmp[1] = '\0';
        }
        if (sb_append(buf, len, cap, tmp) != 0) return -ENOMEM;
    }
    return sb_append(buf, len, cap, "\"");
}

static int serialize_slot(char **buf, size_t *len, size_t *cap, const backup_slot_t *s) {
    char tmp[256];
    if (sb_append(buf, len, cap, "{\"slot_id\":") != 0) return -ENOMEM;
    if (sb_append_json_escaped(buf, len, cap, s->slot_id) != 0) return -ENOMEM;
    if (sb_append(buf, len, cap, ",\"day\":") != 0) return -ENOMEM;
    if (sb_append_json_escaped(buf, len, cap, s->day) != 0) return -ENOMEM;
    if (sb_append(buf, len, cap, ",\"reason\":") != 0) return -ENOMEM;
    if (sb_append_json_escaped(buf, len, cap, s->reason) != 0) return -ENOMEM;
    snprintf(tmp, sizeof(tmp), ",\"timestamp\":%lld,\"composite_sha256\":", (long long)s->timestamp);
    if (sb_append(buf, len, cap, tmp) != 0) return -ENOMEM;
    if (sb_append_json_escaped(buf, len, cap, s->composite_sha256) != 0) return -ENOMEM;
    if (sb_append(buf, len, cap, ",\"files\":[") != 0) return -ENOMEM;
    for (int i = 0; i < s->file_count; ++i) {
        if (i > 0 && sb_append(buf, len, cap, ",") != 0) return -ENOMEM;
        if (sb_append(buf, len, cap, "{\"name\":") != 0) return -ENOMEM;
        if (sb_append_json_escaped(buf, len, cap, s->files[i].name) != 0) return -ENOMEM;
        snprintf(tmp, sizeof(tmp), ",\"size\":%llu,\"sha256\":", (unsigned long long)s->files[i].size);
        if (sb_append(buf, len, cap, tmp) != 0) return -ENOMEM;
        if (sb_append_json_escaped(buf, len, cap, s->files[i].sha256) != 0) return -ENOMEM;
        if (sb_append(buf, len, cap, "}") != 0) return -ENOMEM;
    }
    return sb_append(buf, len, cap, "]}");
}

static char *manifest_serialize_json(const backup_manifest_t *m, size_t *out_len) {
    char *buf = NULL;
    size_t len = 0u, cap = 0u;
    char hdr[192];
    snprintf(hdr, sizeof(hdr),
             "{\"schema\":1,\"seq\":%u,\"last_auto_backup_s\":%lld,\"slots\":[",
             m->seq, (long long)m->last_auto_backup_s);
    if (sb_append(&buf, &len, &cap, hdr) != 0) { free(buf); return NULL; }
    for (int i = 0; i < m->slot_count; ++i) {
        if (i > 0 && sb_append(&buf, &len, &cap, ",") != 0) { free(buf); return NULL; }
        if (serialize_slot(&buf, &len, &cap, &m->slots[i]) != 0) { free(buf); return NULL; }
    }
    if (sb_append(&buf, &len, &cap, "],\"daily_snapshots\":[") != 0) { free(buf); return NULL; }
    for (int i = 0; i < m->daily_count; ++i) {
        if (i > 0 && sb_append(&buf, &len, &cap, ",") != 0) { free(buf); return NULL; }
        if (serialize_slot(&buf, &len, &cap, &m->daily[i]) != 0) { free(buf); return NULL; }
    }
    if (sb_append(&buf, &len, &cap, "]}\n") != 0) { free(buf); return NULL; }
    if (out_len) *out_len = len;
    return buf;
}

static int manifest_validate_json(const void *buf, size_t len, void *ctx) {
    (void)ctx;
    if (!buf || len < 2u) return 0;
    const char *s = (const char *)buf;
    if (s[0] != '{') return 0;
    backup_manifest_t *tmp = (backup_manifest_t *)calloc(1u, sizeof(*tmp));
    if (!tmp) return 0;
    int ok = manifest_parse_json(s, tmp);
    free(tmp);
    return ok;
}

static int manifest_load(const char *root, backup_manifest_t *m) {
    memset(m, 0, sizeof(*m));
    char path[PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/manifest.json", root);
    if (n < 0 || (size_t)n >= sizeof(path)) return -ENAMETOOLONG;

    uint8_t *buf = NULL;
    size_t len = 0u;
    int rc = dw8_atomic_read_or_recover(path, &buf, &len, DW8_ATOMIC_CRITICAL_DATA,
                                        manifest_validate_json, NULL);
    if (rc != 0) {
        /* Fresh empty manifest is normal on first run */
        memset(m, 0, sizeof(*m));
        return 0;
    }
    int ok = manifest_parse_json((const char *)buf, m);
    free(buf);
    if (!ok) {
        memset(m, 0, sizeof(*m));
        return 0;
    }
    return 0;
}

static int manifest_save(const char *root, const backup_manifest_t *m) {
    char path[PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/manifest.json", root);
    if (n < 0 || (size_t)n >= sizeof(path)) return -ENAMETOOLONG;

    size_t len = 0u;
    char *json = manifest_serialize_json(m, &len);
    if (!json) return -ENOMEM;
    int rc = dw8_atomic_write_file(path, json, len, DW8_ATOMIC_CRITICAL_DATA);
    free(json);
    return rc;
}

static int slot_is_referenced(const backup_manifest_t *m, const char *slot_id) {
    for (int i = 0; i < m->slot_count; ++i) {
        if (strcmp(m->slots[i].slot_id, slot_id) == 0) return 1;
    }
    for (int i = 0; i < m->daily_count; ++i) {
        if (strcmp(m->daily[i].slot_id, slot_id) == 0) return 1;
    }
    return 0;
}

static const backup_slot_t *manifest_find_slot(const backup_manifest_t *m, const char *slot_id) {
    for (int i = 0; i < m->slot_count; ++i) {
        if (strcmp(m->slots[i].slot_id, slot_id) == 0) return &m->slots[i];
    }
    for (int i = 0; i < m->daily_count; ++i) {
        if (strcmp(m->daily[i].slot_id, slot_id) == 0) return &m->daily[i];
    }
    return NULL;
}

static int format_timestamp_id(int64_t now_s, uint32_t seq, const char *reason,
                               char out_slot_id[64], char out_day[16]) {
    time_t t = (time_t)now_s;
    struct tm tmb;
    memset(&tmb, 0, sizeof(tmb));
    gmtime_r(&t, &tmb);
    snprintf(out_day, 16u, "%04d%02d%02d", tmb.tm_year + 1900, tmb.tm_mon + 1, tmb.tm_mday);
    if (reason && strcmp(reason, "pre_rollback") == 0) {
        snprintf(out_slot_id, 64u, "%04d%02d%02d_%02d%02d%02d_%03u_pre_rollback",
                 tmb.tm_year + 1900, tmb.tm_mon + 1, tmb.tm_mday,
                 tmb.tm_hour, tmb.tm_min, tmb.tm_sec, (unsigned)(seq % 1000u));
    } else {
        snprintf(out_slot_id, 64u, "%04d%02d%02d_%02d%02d%02d_%03u",
                 tmb.tm_year + 1900, tmb.tm_mon + 1, tmb.tm_mday,
                 tmb.tm_hour, tmb.tm_min, tmb.tm_sec, (unsigned)(seq % 1000u));
    }
    return 0;
}

typedef struct {
    char     name[128];
    uint8_t *data;
    size_t   len;
    char     sha256[65];
} staged_file_t;

static void free_staged_files(staged_file_t *files, int count) {
    for (int i = 0; i < count; ++i) {
        free(files[i].data);
        files[i].data = NULL;
    }
}

static int collect_save_files(const char *save_dir,
                              staged_file_t *out_files,
                              int *out_count,
                              char out_composite[65]) {
    *out_count = 0;
    out_composite[0] = '\0';

    DIR *d = opendir(save_dir);
    if (!d) return -errno;

    char *names[DW8_BACKUP_MAX_FILES];
    char name_storage[DW8_BACKUP_MAX_FILES][128];
    int ncount = 0;

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && ncount < DW8_BACKUP_MAX_FILES) {
        if (!is_backup_eligible_name(ent->d_name)) continue;
        char full[PATH_MAX];
        int n = snprintf(full, sizeof(full), "%s/%s", save_dir, ent->d_name);
        if (n < 0 || (size_t)n >= sizeof(full)) continue;
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) continue;
        snprintf(name_storage[ncount], sizeof(name_storage[ncount]), "%s", ent->d_name);
        names[ncount] = name_storage[ncount];
        ncount++;
    }
    closedir(d);

    if (ncount == 0) return -ENOENT;

    qsort(names, (size_t)ncount, sizeof(names[0]), cmp_str_ptr);

    dw8_sha256_ctx_t comp_ctx;
    sha256_init(&comp_ctx);

    int loaded = 0;
    for (int i = 0; i < ncount; ++i) {
        char full[PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", save_dir, names[i]);
        uint8_t *buf = NULL;
        size_t len = 0u;
        if (read_file_bytes(full, &buf, &len) != 0 || len == 0u) {
            free(buf);
            continue;
        }
        staged_file_t *sf = &out_files[loaded++];
        memset(sf, 0, sizeof(*sf));
        snprintf(sf->name, sizeof(sf->name), "%s", names[i]);
        sf->data = buf;
        sf->len = len;
        dw8_sha256_hex(buf, len, sf->sha256);

        char sz_str[32];
        snprintf(sz_str, sizeof(sz_str), "%llu", (unsigned long long)len);
        sha256_update(&comp_ctx, sf->name, strlen(sf->name) + 1u);
        sha256_update(&comp_ctx, sz_str, strlen(sz_str) + 1u);
        sha256_update(&comp_ctx, sf->data, sf->len);
    }

    if (loaded == 0) return -ENOENT;

    uint8_t comp_digest[32];
    sha256_final(&comp_ctx, comp_digest);
    digest_to_hex(comp_digest, out_composite);
    *out_count = loaded;
    return 0;
}

static int trigger_backup_locked(const char *save_dir, int bypass_debounce, const char *reason) {
    const char *disable_env = getenv("DW8_SAVE_BACKUP_DISABLE");
    if (disable_env && disable_env[0] == '1' && disable_env[1] == '\0') {
        return 0;
    }
    if (!save_dir || !save_dir[0]) return -EINVAL;

    int is_pre_rollback = (reason && strcmp(reason, "pre_rollback") == 0);
    int force_bypass = bypass_debounce || is_pre_rollback;

    char root[PATH_MAX];
    get_backup_root_locked(root, sizeof(root));
    int rc = mkdir_p(root);
    if (rc != 0) return rc;

    backup_manifest_t *m = (backup_manifest_t *)calloc(1u, sizeof(*m));
    if (!m) return -ENOMEM;
    (void)manifest_load(root, m);

    int64_t now_s = get_now_sec_locked();
    if (!force_bypass && m->has_last_auto) {
        int debounce_s = get_debounce_seconds();
        if (debounce_s > 0 && now_s >= m->last_auto_backup_s &&
            (now_s - m->last_auto_backup_s) < (int64_t)debounce_s) {
            free(m);
            return 0; /* Debounced */
        }
    }

    staged_file_t *files = (staged_file_t *)calloc(DW8_BACKUP_MAX_FILES, sizeof(*files));
    if (!files) {
        free(m);
        return -ENOMEM;
    }
    int fcount = 0;
    char composite[65];
    rc = collect_save_files(save_dir, files, &fcount, composite);
    if (rc != 0) {
        free(files);
        free(m);
        return (rc == -ENOENT) ? 0 : rc;
    }

    /* Composite SHA-256 zero-I/O deduplication (skipped for explicit pre_rollback safety snapshots) */
    if (!is_pre_rollback && m->slot_count > 0 &&
        strcmp(m->slots[m->slot_count - 1].composite_sha256, composite) == 0) {
        free_staged_files(files, fcount);
        free(files);
        free(m);
        return 0;
    }

    uint32_t seq = ++m->seq;
    char slot_id[64];
    char day[16];
    format_timestamp_id(now_s, seq, reason, slot_id, day);

    char staging_dir[PATH_MAX];
    char final_dir[PATH_MAX];
    snprintf(staging_dir, sizeof(staging_dir), "%s/.staging_%s", root, slot_id);
    snprintf(final_dir, sizeof(final_dir), "%s/%s", root, slot_id);

    /* Ensure staging dir is clean before use */
    (void)remove_dir_recursive(staging_dir);
    rc = mkdir_p(staging_dir);
    if (rc != 0) {
        free_staged_files(files, fcount);
        free(files);
        free(m);
        return rc;
    }

    char sha_manifest[DW8_BACKUP_MAX_FILES * 256 + 128];
    size_t sha_off = 0u;

    backup_slot_t new_slot;
    memset(&new_slot, 0, sizeof(new_slot));
    snprintf(new_slot.slot_id, sizeof(new_slot.slot_id), "%s", slot_id);
    snprintf(new_slot.day, sizeof(new_slot.day), "%s", day);
    snprintf(new_slot.reason, sizeof(new_slot.reason), "%s", (reason && reason[0]) ? reason : "auto");
    new_slot.timestamp = now_s;
    snprintf(new_slot.composite_sha256, sizeof(new_slot.composite_sha256), "%s", composite);
    new_slot.file_count = fcount;

    for (int i = 0; i < fcount; ++i) {
        char dst[PATH_MAX];
        snprintf(dst, sizeof(dst), "%s/%s", staging_dir, files[i].name);
        rc = dw8_atomic_write_file(dst, files[i].data, files[i].len, DW8_ATOMIC_REGENERABLE_CACHE);
        if (rc != 0) {
            (void)remove_dir_recursive(staging_dir);
            free_staged_files(files, fcount);
            free(files);
            free(m);
            return rc;
        }
        snprintf(new_slot.files[i].name, sizeof(new_slot.files[i].name), "%s", files[i].name);
        new_slot.files[i].size = (uint64_t)files[i].len;
        snprintf(new_slot.files[i].sha256, sizeof(new_slot.files[i].sha256), "%s", files[i].sha256);

        int wn = snprintf(sha_manifest + sha_off, sizeof(sha_manifest) - sha_off,
                          "%s  %s\n", files[i].sha256, files[i].name);
        if (wn > 0 && sha_off + (size_t)wn < sizeof(sha_manifest)) sha_off += (size_t)wn;
    }

    int wn = snprintf(sha_manifest + sha_off, sizeof(sha_manifest) - sha_off,
                      "# composite=%s\n", composite);
    if (wn > 0 && sha_off + (size_t)wn < sizeof(sha_manifest)) sha_off += (size_t)wn;

    free_staged_files(files, fcount);
    free(files);

    char sha_path[PATH_MAX];
    snprintf(sha_path, sizeof(sha_path), "%s/slot.sha256", staging_dir);
    rc = dw8_atomic_write_file(sha_path, sha_manifest, sha_off, DW8_ATOMIC_CRITICAL_DATA);
    if (rc != 0) {
        (void)remove_dir_recursive(staging_dir);
        free(m);
        return rc;
    }

    /* Atomic rename staging -> final slot dir */
    if (rename(staging_dir, final_dir) != 0) {
        int e = errno;
        (void)remove_dir_recursive(staging_dir);
        free(m);
        return -e;
    }
    rc = dw8_atomic_fsync_parent_dir(final_dir);
    if (rc != 0) {
        free(m);
        return rc;
    }

    /* Append to FIFO rolling slots (keep <= 10) */
    char evicted_ids[DW8_BACKUP_MAX_POOL][64];
    int evicted_count = 0;

    m->slots[m->slot_count++] = new_slot;
    while (m->slot_count > DW8_BACKUP_MAX_SLOTS) {
        snprintf(evicted_ids[evicted_count++], 64u, "%s", m->slots[0].slot_id);
        memmove(&m->slots[0], &m->slots[1], (size_t)(m->slot_count - 1) * sizeof(m->slots[0]));
        m->slot_count--;
    }

    /* Update calendar-day daily_snapshots (keep <= 7 unique days; latest snapshot per day) */
    if (!is_pre_rollback) {
        int found_day = -1;
        for (int i = 0; i < m->daily_count; ++i) {
            if (strcmp(m->daily[i].day, new_slot.day) == 0) {
                found_day = i;
                break;
            }
        }
        if (found_day >= 0) {
            if (strcmp(m->daily[found_day].slot_id, new_slot.slot_id) != 0) {
                snprintf(evicted_ids[evicted_count++], 64u, "%s", m->daily[found_day].slot_id);
            }
            m->daily[found_day] = new_slot;
        } else {
            m->daily[m->daily_count++] = new_slot;
            while (m->daily_count > DW8_BACKUP_MAX_DAILY) {
                snprintf(evicted_ids[evicted_count++], 64u, "%s", m->daily[0].slot_id);
                memmove(&m->daily[0], &m->daily[1], (size_t)(m->daily_count - 1) * sizeof(m->daily[0]));
                m->daily_count--;
            }
        }
        m->last_auto_backup_s = now_s;
        m->has_last_auto = 1;
    }

    rc = manifest_save(root, m);

    /* Delete unreferenced evicted slot dirs (never delete a slot still pinned by daily_snapshots or slots) */
    for (int i = 0; i < evicted_count; ++i) {
        if (!slot_is_referenced(m, evicted_ids[i])) {
            char old_dir[PATH_MAX];
            snprintf(old_dir, sizeof(old_dir), "%s/%s", root, evicted_ids[i]);
            (void)remove_dir_recursive(old_dir);
        }
    }

    free(m);
    return rc;
}

int dw8_save_backup_trigger(const char *save_dir, int bypass_debounce, const char *reason) {
    pthread_mutex_lock(&g_backup_mtx);
    int rc = trigger_backup_locked(save_dir, bypass_debounce, reason);
    pthread_mutex_unlock(&g_backup_mtx);
    return rc;
}

int dw8_save_backup_rollback(const char *save_dir, const char *slot_id) {
    if (!save_dir || !save_dir[0] || !is_safe_name(slot_id)) return -EINVAL;

    pthread_mutex_lock(&g_backup_mtx);

    /* Hard lock while game is running */
    if (g_backup_is_running_fn != NULL && g_backup_is_running_fn() != 0) {
        pthread_mutex_unlock(&g_backup_mtx);
        fprintf(stderr, "[save_backup] Rollback BLOCKED while game is running (slot=\"%s\")\n", slot_id);
        return -EBUSY;
    }

    char root[PATH_MAX];
    get_backup_root_locked(root, sizeof(root));

    backup_manifest_t *m = (backup_manifest_t *)calloc(1u, sizeof(*m));
    if (!m) {
        pthread_mutex_unlock(&g_backup_mtx);
        return -ENOMEM;
    }
    (void)manifest_load(root, m);

    const backup_slot_t *slot = manifest_find_slot(m, slot_id);
    if (!slot || slot->file_count <= 0) {
        free(m);
        pthread_mutex_unlock(&g_backup_mtx);
        return -ENOENT;
    }

    char slot_dir[PATH_MAX];
    snprintf(slot_dir, sizeof(slot_dir), "%s/%s", root, slot_id);

    /* Verify EVERY file in slot matches manifest size + full SHA-256 BEFORE touching save_dir */
    staged_file_t *verified = (staged_file_t *)calloc((size_t)slot->file_count, sizeof(*verified));
    if (!verified) {
        free(m);
        pthread_mutex_unlock(&g_backup_mtx);
        return -ENOMEM;
    }

    for (int i = 0; i < slot->file_count; ++i) {
        if (!is_safe_name(slot->files[i].name)) {
            free_staged_files(verified, i);
            free(verified);
            free(m);
            pthread_mutex_unlock(&g_backup_mtx);
            return -EINVAL;
        }
        char src[PATH_MAX];
        snprintf(src, sizeof(src), "%s/%s", slot_dir, slot->files[i].name);
        uint8_t *buf = NULL;
        size_t len = 0u;
        int rc = read_file_bytes(src, &buf, &len);
        if (rc != 0 || (uint64_t)len != slot->files[i].size) {
            free(buf);
            free_staged_files(verified, i);
            free(verified);
            free(m);
            pthread_mutex_unlock(&g_backup_mtx);
            return -EBADMSG;
        }
        char actual_hex[65];
        dw8_sha256_hex(buf, len, actual_hex);
        if (strcasecmp(actual_hex, slot->files[i].sha256) != 0) {
            fprintf(stderr, "[save_backup] Rollback REJECTED: SHA-256 mismatch on \"%s\" in slot \"%s\"\n",
                    slot->files[i].name, slot_id);
            free(buf);
            free_staged_files(verified, i);
            free(verified);
            free(m);
            pthread_mutex_unlock(&g_backup_mtx);
            return -EBADMSG;
        }
        snprintf(verified[i].name, sizeof(verified[i].name), "%s", slot->files[i].name);
        verified[i].data = buf;
        verified[i].len = len;
        snprintf(verified[i].sha256, sizeof(verified[i].sha256), "%s", actual_hex);
    }

    int vcount = slot->file_count;
    free(m);

    /* Automatic pre_rollback safety snapshot before overwriting save_dir */
    int rc = mkdir_p(save_dir);
    if (rc == 0) {
        int pre_rc = trigger_backup_locked(save_dir, 1, "pre_rollback");
        if (pre_rc != 0 && pre_rc != -ENOENT) {
            free_staged_files(verified, vcount);
            free(verified);
            pthread_mutex_unlock(&g_backup_mtx);
            return pre_rc;
        }
    }

    /* Restore verified files atomically into save_dir */
    for (int i = 0; i < vcount; ++i) {
        char dst[PATH_MAX];
        snprintf(dst, sizeof(dst), "%s/%s", save_dir, verified[i].name);
        rc = dw8_atomic_write_file(dst, verified[i].data, verified[i].len, DW8_ATOMIC_CRITICAL_DATA);
        if (rc != 0) break;
    }

    free_staged_files(verified, vcount);
    free(verified);
    pthread_mutex_unlock(&g_backup_mtx);
    return rc;
}

int dw8_save_backup_list_json(char *out_buf, size_t cap) {
    if (!out_buf || cap == 0u) return -EINVAL;

    pthread_mutex_lock(&g_backup_mtx);
    char root[PATH_MAX];
    get_backup_root_locked(root, sizeof(root));
    backup_manifest_t *m = (backup_manifest_t *)calloc(1u, sizeof(*m));
    if (!m) {
        pthread_mutex_unlock(&g_backup_mtx);
        return -ENOMEM;
    }
    (void)manifest_load(root, m);
    size_t len = 0u;
    char *json = manifest_serialize_json(m, &len);
    free(m);
    pthread_mutex_unlock(&g_backup_mtx);

    if (!json) return -ENOMEM;
    if (len + 1u > cap) {
        free(json);
        return -ENOSPC;
    }
    memcpy(out_buf, json, len + 1u);
    free(json);
    return (int)len;
}
