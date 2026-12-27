/*
 * runtime/win32/atomic_file.c
 *
 * Dual-policy 5-step atomic file writes, FUSE parent-dir sync tolerance,
 * orphan temp cleanup, content validators, and single-writer dw8_config.ini
 * protection (Phase A M1.4 / WP-A4 §7.1-§7.2).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif

#include "atomic_file.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

static uint64_t        g_atomic_tmp_seq = 0ull;
static pthread_mutex_t g_config_ini_mtx = PTHREAD_MUTEX_INITIALIZER;
static int (*g_config_is_running_fn)(void) = NULL;

#ifdef DW8_ATOMIC_ENABLE_FAULTS
static pthread_mutex_t g_fault_mtx = PTHREAD_MUTEX_INITIALIZER;
static int             g_fault_step = DW8_ATOMIC_FAULT_NONE;
static int             g_fault_errno = EIO;
static void          (*g_post_step_hook)(int step, const char *tmp_path, const char *target_path, void *ctx) = NULL;
static void           *g_post_step_ctx = NULL;

void dw8_atomic_set_fault(dw8_atomic_fault_step_t step, int err_code) {
    pthread_mutex_lock(&g_fault_mtx);
    g_fault_step = (int)step;
    g_fault_errno = (err_code > 0) ? err_code : EIO;
    pthread_mutex_unlock(&g_fault_mtx);
}

void dw8_atomic_clear_faults(void) {
    pthread_mutex_lock(&g_fault_mtx);
    g_fault_step = DW8_ATOMIC_FAULT_NONE;
    g_fault_errno = EIO;
    g_post_step_hook = NULL;
    g_post_step_ctx = NULL;
    pthread_mutex_unlock(&g_fault_mtx);
}

void dw8_atomic_set_post_step_hook(
    void (*hook)(int step, const char *tmp_path, const char *target_path, void *ctx),
    void *ctx) {
    pthread_mutex_lock(&g_fault_mtx);
    g_post_step_hook = hook;
    g_post_step_ctx = ctx;
    pthread_mutex_unlock(&g_fault_mtx);
}

static int check_fault(dw8_atomic_fault_step_t step, int *out_err) {
    int hit = 0;
    int err = 0;
    pthread_mutex_lock(&g_fault_mtx);
    if (g_fault_step == (int)step) {
        hit = 1;
        err = g_fault_errno;
    }
    pthread_mutex_unlock(&g_fault_mtx);
    if (hit && out_err) *out_err = err;
    return hit;
}

static void fire_post_step(int step, const char *tmp_path, const char *target_path) {
    void (*hook)(int, const char *, const char *, void *) = NULL;
    void *ctx = NULL;
    pthread_mutex_lock(&g_fault_mtx);
    hook = g_post_step_hook;
    ctx = g_post_step_ctx;
    pthread_mutex_unlock(&g_fault_mtx);
    if (hook) hook(step, tmp_path, target_path, ctx);
}
#else
enum {
    DW8_ATOMIC_FAULT_NONE            = 0,
    DW8_ATOMIC_FAULT_STEP1_OPEN_TMP  = 1,
    DW8_ATOMIC_FAULT_STEP2_WRITE     = 2,
    DW8_ATOMIC_FAULT_STEP3_FSYNC     = 3,
    DW8_ATOMIC_FAULT_STEP4_BAK       = 4,
    DW8_ATOMIC_FAULT_STEP5_RENAME    = 5,
    DW8_ATOMIC_FAULT_STEP5_FSYNC_DIR = 6
};
static inline int check_fault(int step, int *out_err) {
    (void)step;
    (void)out_err;
    return 0;
}
static inline void fire_post_step(int step, const char *tmp_path, const char *target_path) {
    (void)step;
    (void)tmp_path;
    (void)target_path;
}
#endif

static unsigned long get_tid_num(void) {
#if defined(__linux__) && defined(SYS_gettid)
    long tid = syscall(SYS_gettid);
    if (tid > 0) return (unsigned long)tid;
#endif
    return (unsigned long)(uintptr_t)pthread_self();
}

static int is_fuse_tolerated_errno(int e) {
    if (e == EINVAL || e == EROFS || e == EACCES || e == EBADF) return 1;
#ifdef ENOTSUP
    if (e == ENOTSUP) return 1;
#endif
    return 0;
}

static int atomic_debug_enabled(void) {
    const char *env = getenv("DW8_ATOMIC_DEBUG");
    return (env && env[0] == '1') ? 1 : 0;
}

static int atomic_keep_bak_enabled(void) {
    const char *env = getenv("DW8_ATOMIC_KEEP_BAK");
    if (env && env[0] == '0' && env[1] == '\0') return 0;
    return 1;
}

static int write_all_fd(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0u;
    while (off < len) {
        ssize_t w = write(fd, p + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        if (w == 0) return -EIO;
        off += (size_t)w;
    }
    return 0;
}

static int copy_fd_all(int sfd, int dfd) {
    uint8_t buf[32768];
    if (lseek(sfd, 0, SEEK_SET) < 0) return -errno;
    for (;;) {
        ssize_t r = read(sfd, buf, sizeof(buf));
        if (r < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        if (r == 0) break;
        int wrc = write_all_fd(dfd, buf, (size_t)r);
        if (wrc != 0) return wrc;
    }
    return 0;
}

static int make_unique_with_suffix(const char *prefix_path, char *out_buf, size_t out_cap) {
    if (!prefix_path || !prefix_path[0] || !out_buf || out_cap == 0u) return -EINVAL;
    unsigned long pid = (unsigned long)getpid();
    unsigned long tid = get_tid_num();
    unsigned long long seq = (unsigned long long)__atomic_fetch_add(&g_atomic_tmp_seq, 1ull, __ATOMIC_RELAXED);
    int n = snprintf(out_buf, out_cap, "%s.%lu.%lu.%llu.tmp", prefix_path, pid, tid, seq);
    if (n < 0 || (size_t)n >= out_cap) return -ENAMETOOLONG;
    return 0;
}

int dw8_atomic_make_unique_tmp_path(const char *target_path, char *out_buf, size_t out_cap) {
    return make_unique_with_suffix(target_path, out_buf, out_cap);
}

int dw8_atomic_fsync_parent_dir(const char *file_path) {
    if (!file_path || !file_path[0]) return -EINVAL;

    char parent[PATH_MAX];
    int pn = snprintf(parent, sizeof(parent), "%s", file_path);
    if (pn < 0 || (size_t)pn >= sizeof(parent)) return -ENAMETOOLONG;

    char *slash = strrchr(parent, '/');
    if (!slash) {
        parent[0] = '.';
        parent[1] = '\0';
    } else if (slash == parent) {
        parent[1] = '\0';
    } else {
        *slash = '\0';
    }

    int dfd = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) {
        int e = errno;
        if (is_fuse_tolerated_errno(e) || e == EISDIR) {
            if (atomic_debug_enabled()) {
                fprintf(stderr, "[atomic_file] open parent \"%s\" tolerated errno=%d (%s)\n",
                        parent, e, strerror(e));
            }
            return 0;
        }
        return -e;
    }

    int fs_rc = 0;
    int fs_errno = 0;
#ifdef DW8_ATOMIC_ENABLE_FAULTS
    int ferr = 0;
    if (check_fault(DW8_ATOMIC_FAULT_STEP5_FSYNC_DIR, &ferr)) {
        fs_rc = -1;
        fs_errno = ferr;
    } else
#endif
    {
        if (fsync(dfd) != 0) {
            fs_rc = -1;
            fs_errno = errno;
        }
    }
    (void)close(dfd);

    if (fs_rc != 0) {
        if (is_fuse_tolerated_errno(fs_errno)) {
            if (atomic_debug_enabled()) {
                fprintf(stderr, "[atomic_file] fsync parent \"%s\" tolerated errno=%d (%s)\n",
                        parent, fs_errno, strerror(fs_errno));
            }
            return 0;
        }
        fprintf(stderr, "[atomic_file] fsync parent \"%s\" FAILED errno=%d (%s)\n",
                parent, fs_errno, strerror(fs_errno));
        return -fs_errno;
    }
    return 0;
}

static int atomic_write_raw_no_bak(const char *target_path, const void *buf, size_t len) {
    if (!target_path || !target_path[0]) return -EINVAL;
    if (len > 0u && !buf) return -EINVAL;

    char tmp_path[PATH_MAX];
    int rc = make_unique_with_suffix(target_path, tmp_path, sizeof(tmp_path));
    if (rc != 0) return rc;

    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) return -errno;

    if (len > 0u) {
        rc = write_all_fd(fd, buf, len);
        if (rc != 0) {
            (void)close(fd);
            (void)unlink(tmp_path);
            return rc;
        }
    }

    if (fsync(fd) != 0 && errno != EINVAL) {
        int e = errno;
        (void)close(fd);
        (void)unlink(tmp_path);
        return -e;
    }

    if (close(fd) != 0) {
        int e = errno;
        (void)unlink(tmp_path);
        return -e;
    }

    if (rename(tmp_path, target_path) != 0) {
        int e = errno;
        (void)unlink(tmp_path);
        return -e;
    }

    return dw8_atomic_fsync_parent_dir(target_path);
}

static int snapshot_existing_to_bak(const char *target_path) {
    int sfd = open(target_path, O_RDONLY | O_CLOEXEC);
    if (sfd < 0) {
        if (errno == ENOENT) return 0;
        return -errno;
    }

    struct stat st;
    if (fstat(sfd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        (void)close(sfd);
        return 0;
    }

    char bak_path[PATH_MAX];
    int bn = snprintf(bak_path, sizeof(bak_path), "%s.bak", target_path);
    if (bn < 0 || (size_t)bn >= sizeof(bak_path)) {
        (void)close(sfd);
        return -ENAMETOOLONG;
    }

    char bak_tmp[PATH_MAX];
    int rc = make_unique_with_suffix(bak_path, bak_tmp, sizeof(bak_tmp));
    if (rc != 0) {
        (void)close(sfd);
        return rc;
    }

    int bfd = open(bak_tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (bfd < 0) {
        int e = errno;
        (void)close(sfd);
        return -e;
    }

    rc = copy_fd_all(sfd, bfd);
    (void)close(sfd);

    if (rc == 0 && fsync(bfd) != 0 && errno != EINVAL) {
        rc = -errno;
    }
    if (close(bfd) != 0 && rc == 0) {
        rc = -errno;
    }
    if (rc != 0) {
        (void)unlink(bak_tmp);
        return rc;
    }

    if (rename(bak_tmp, bak_path) != 0) {
        int e = errno;
        (void)unlink(bak_tmp);
        return -e;
    }

    return dw8_atomic_fsync_parent_dir(bak_path);
}

int dw8_atomic_write_file(const char *target_path,
                          const void *buf,
                          size_t len,
                          dw8_atomic_policy_t policy) {
    if (!target_path || !target_path[0]) return -EINVAL;
    if (len > 0u && !buf) return -EINVAL;
    if (policy != DW8_ATOMIC_CRITICAL_DATA && policy != DW8_ATOMIC_REGENERABLE_CACHE) {
        return -EINVAL;
    }

    char tmp_path[PATH_MAX];
    int rc = make_unique_with_suffix(target_path, tmp_path, sizeof(tmp_path));
    if (rc != 0) return rc;

    int ferr = 0;

    /* Step 1: Create unique temp file with O_CREAT | O_EXCL | O_CLOEXEC */
    if (check_fault(DW8_ATOMIC_FAULT_STEP1_OPEN_TMP, &ferr)) {
        return -ferr;
    }
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) return -errno;
    fire_post_step(1, tmp_path, target_path);

    /* Step 2: EINTR-safe full write loop */
    if (check_fault(DW8_ATOMIC_FAULT_STEP2_WRITE, &ferr)) {
        if (len > 0u) {
            size_t half = (len > 1u) ? (len / 2u) : 1u;
            (void)write_all_fd(fd, buf, half);
        }
        (void)close(fd);
        (void)unlink(tmp_path);
        return -ferr;
    }
    if (len > 0u) {
        rc = write_all_fd(fd, buf, len);
        if (rc != 0) {
            (void)close(fd);
            (void)unlink(tmp_path);
            return rc;
        }
    }
    fire_post_step(2, tmp_path, target_path);

    /* Step 3: fsync(fd) + checked close(fd) */
    if (check_fault(DW8_ATOMIC_FAULT_STEP3_FSYNC, &ferr)) {
        (void)close(fd);
        (void)unlink(tmp_path);
        return -ferr;
    }
    if (fsync(fd) != 0 && errno != EINVAL) {
        int e = errno;
        (void)close(fd);
        (void)unlink(tmp_path);
        return -e;
    }
    if (close(fd) != 0) {
        int e = errno;
        (void)unlink(tmp_path);
        return -e;
    }
    fire_post_step(3, tmp_path, target_path);

    /* Step 4: CRITICAL_DATA only — single-fd snapshot of existing target to <target>.bak */
    if (policy == DW8_ATOMIC_CRITICAL_DATA && atomic_keep_bak_enabled()) {
        if (check_fault(DW8_ATOMIC_FAULT_STEP4_BAK, &ferr)) {
            (void)unlink(tmp_path);
            return -ferr;
        }
        rc = snapshot_existing_to_bak(target_path);
        if (rc != 0) {
            (void)unlink(tmp_path);
            return rc;
        }
        fire_post_step(4, tmp_path, target_path);
    }

    /* Step 5: Atomic rename + FUSE-tolerant parent dir fsync */
    if (check_fault(DW8_ATOMIC_FAULT_STEP5_RENAME, &ferr)) {
        (void)unlink(tmp_path);
        return -ferr;
    }
    if (rename(tmp_path, target_path) != 0) {
        int e = errno;
        (void)unlink(tmp_path);
        return -e;
    }
    rc = dw8_atomic_fsync_parent_dir(target_path);
    fire_post_step(5, tmp_path, target_path);
    return rc;
}

static int read_entire_file(const char *path, uint8_t **out_buf, size_t *out_len) {
    if (!path || !out_buf || !out_len) return -EINVAL;
    *out_buf = NULL;
    *out_len = 0u;

    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -errno;

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        int e = (errno != 0) ? errno : EINVAL;
        (void)close(fd);
        return -e;
    }
    if (st.st_size < 0) {
        (void)close(fd);
        return -EINVAL;
    }

    size_t sz = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(sz + 1u);
    if (!buf) {
        (void)close(fd);
        return -ENOMEM;
    }

    size_t off = 0u;
    while (off < sz) {
        ssize_t r = read(fd, buf + off, sz - off);
        if (r < 0) {
            if (errno == EINTR) continue;
            int e = errno;
            free(buf);
            (void)close(fd);
            return -e;
        }
        if (r == 0) break;
        off += (size_t)r;
    }
    (void)close(fd);

    buf[off] = '\0';
    *out_buf = buf;
    *out_len = off;
    return 0;
}

int dw8_atomic_read_or_recover(const char *target_path,
                               uint8_t **out_buf,
                               size_t *out_len,
                               dw8_atomic_policy_t policy,
                               dw8_atomic_validator_fn validator,
                               void *ctx) {
    if (!target_path || !target_path[0] || !out_buf || !out_len) return -EINVAL;
    *out_buf = NULL;
    *out_len = 0u;

    uint8_t *buf = NULL;
    size_t len = 0u;
    int rc = read_entire_file(target_path, &buf, &len);
    if (rc == 0) {
        int valid = (len > 0u) && (!validator || validator(buf, len, ctx));
        if (valid) {
            *out_buf = buf;
            *out_len = len;
            return 0;
        }
        free(buf);
        buf = NULL;
        len = 0u;

        if (policy == DW8_ATOMIC_REGENERABLE_CACHE) {
            (void)unlink(target_path);
            return -EINVAL;
        }
    } else if (policy == DW8_ATOMIC_REGENERABLE_CACHE) {
        return rc;
    }

    /* CRITICAL_DATA recovery path: load <target>.bak and restore without overwriting .bak */
    char bak_path[PATH_MAX];
    int bn = snprintf(bak_path, sizeof(bak_path), "%s.bak", target_path);
    if (bn < 0 || (size_t)bn >= sizeof(bak_path)) return -ENAMETOOLONG;

    rc = read_entire_file(bak_path, &buf, &len);
    if (rc != 0) return rc;

    int valid = (len > 0u) && (!validator || validator(buf, len, ctx));
    if (!valid) {
        free(buf);
        return -EINVAL;
    }

    /* Restore target_path atomically WITHOUT touching bak_path */
    (void)atomic_write_raw_no_bak(target_path, buf, len);
    *out_buf = buf;
    *out_len = len;
    return 0;
}

int dw8_atomic_recover_from_bak(const char *target_path,
                                dw8_atomic_validator_fn validator,
                                void *ctx) {
    if (!target_path || !target_path[0]) return -EINVAL;

    uint8_t *buf = NULL;
    size_t len = 0u;
    int rc = read_entire_file(target_path, &buf, &len);
    if (rc == 0) {
        int valid = (len > 0u) && (!validator || validator(buf, len, ctx));
        free(buf);
        if (valid) return 0; /* Already healthy */
    }

    char bak_path[PATH_MAX];
    int bn = snprintf(bak_path, sizeof(bak_path), "%s.bak", target_path);
    if (bn < 0 || (size_t)bn >= sizeof(bak_path)) return -ENAMETOOLONG;

    rc = read_entire_file(bak_path, &buf, &len);
    if (rc != 0) return rc;

    int valid = (len > 0u) && (!validator || validator(buf, len, ctx));
    if (!valid) {
        free(buf);
        return -EINVAL;
    }

    rc = atomic_write_raw_no_bak(target_path, buf, len);
    free(buf);
    if (rc != 0) return rc;
    return 1; /* Recovered from .bak */
}

static int ends_with(const char *s, const char *suffix) {
    size_t slen = strlen(s);
    size_t xlen = strlen(suffix);
    if (slen < xlen) return 0;
    return strcmp(s + (slen - xlen), suffix) == 0;
}

static int remove_tree_recursive(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) {
        return (errno == ENOENT) ? 0 : -errno;
    }
    if (!S_ISDIR(st.st_mode)) {
        return (unlink(path) == 0) ? 0 : -errno;
    }

    DIR *dir = opendir(path);
    if (!dir) return -errno;

    int rc = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char child[PATH_MAX];
        int n = snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        if (n < 0 || (size_t)n >= sizeof(child)) {
            rc = -ENAMETOOLONG;
            continue;
        }
        int r = remove_tree_recursive(child);
        if (r != 0 && rc == 0) rc = r;
    }
    closedir(dir);

    if (rmdir(path) != 0 && rc == 0) rc = -errno;
    return rc;
}

int dw8_atomic_cleanup_dir(const char *dir_path) {
    if (!dir_path || !dir_path[0]) return -EINVAL;

    DIR *dir = opendir(dir_path);
    if (!dir) return -errno;

    int removed = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        const char *name = ent->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;

        /* Strictly preserve *.bak files */
        if (ends_with(name, ".bak")) continue;

        char full[PATH_MAX];
        int n = snprintf(full, sizeof(full), "%s/%s", dir_path, name);
        if (n < 0 || (size_t)n >= sizeof(full)) continue;

        struct stat st;
        if (lstat(full, &st) != 0) continue;

        if (S_ISDIR(st.st_mode) && strncmp(name, ".staging_", 9) == 0) {
            if (remove_tree_recursive(full) == 0) {
                removed++;
            }
        } else if (!S_ISDIR(st.st_mode) && ends_with(name, ".tmp")) {
            if (unlink(full) == 0) {
                removed++;
            }
        }
    }
    closedir(dir);
    return removed;
}

int dw8_validate_ini(const void *buf, size_t len, void *ctx) {
    (void)ctx;
    if (!buf || len == 0u) return 0;

    const unsigned char *p = (const unsigned char *)buf;
    int has_valid_entry = 0;
    size_t i = 0u;

    while (i < len) {
        size_t line_start = i;
        while (i < len && p[i] != '\n') {
            unsigned char ch = p[i];
            if (ch == '\0') return 0;
            if (ch < 0x20u && ch != '\r' && ch != '\t') return 0;
            i++;
        }
        size_t line_end = i;
        if (i < len && p[i] == '\n') i++;

        /* Trim leading/trailing ASCII whitespace */
        while (line_start < line_end &&
               (p[line_start] == ' ' || p[line_start] == '\t' || p[line_start] == '\r')) {
            line_start++;
        }
        while (line_end > line_start &&
               (p[line_end - 1u] == ' ' || p[line_end - 1u] == '\t' || p[line_end - 1u] == '\r')) {
            line_end--;
        }
        if (line_start == line_end) continue;

        unsigned char first = p[line_start];
        if (first == '#' || first == ';') continue;

        if (first == '[') {
            if (line_end - line_start < 3u || p[line_end - 1u] != ']') return 0;
            has_valid_entry = 1;
            continue;
        }

        const unsigned char *eq = (const unsigned char *)memchr(
            p + line_start, '=', line_end - line_start);
        if (!eq) return 0;

        size_t klen = (size_t)(eq - (p + line_start));
        while (klen > 0u && (p[line_start + klen - 1u] == ' ' || p[line_start + klen - 1u] == '\t')) {
            klen--;
        }
        if (klen == 0u) return 0;
        has_valid_entry = 1;
    }

    return has_valid_entry ? 1 : 0;
}

int dw8_validate_magic_u32(const void *buf, size_t len, void *expected_magic_u32_ptr) {
    if (!buf || !expected_magic_u32_ptr || len < 4u) return 0;
    return (memcmp(buf, expected_magic_u32_ptr, 4u) == 0) ? 1 : 0;
}

void dw8_config_set_game_running_fn(int (*is_running_fn)(void)) {
    pthread_mutex_lock(&g_config_ini_mtx);
    g_config_is_running_fn = is_running_fn;
    pthread_mutex_unlock(&g_config_ini_mtx);
}

int dw8_config_ini_write_atomic(const char *ini_path, const void *buf, size_t len, int from_launcher) {
    if (!ini_path || !ini_path[0]) return -EINVAL;
    if (!dw8_validate_ini(buf, len, NULL)) return -EINVAL;

    pthread_mutex_lock(&g_config_ini_mtx);
    if (from_launcher != 0 && g_config_is_running_fn != NULL && g_config_is_running_fn() != 0) {
        pthread_mutex_unlock(&g_config_ini_mtx);
        fprintf(stderr, "[config_ini] Blocked concurrent launcher write while game is running: \"%s\"\n",
                ini_path);
        return -EBUSY;
    }
    int rc = dw8_atomic_write_file(ini_path, buf, len, DW8_ATOMIC_CRITICAL_DATA);
    pthread_mutex_unlock(&g_config_ini_mtx);
    return rc;
}
