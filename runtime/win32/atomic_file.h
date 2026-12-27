/*
 * runtime/win32/atomic_file.h
 *
 * Dual-policy 5-step atomic file writes, FUSE parent-dir sync tolerance,
 * startup orphan temp cleanup, content validators, and single-writer
 * dw8_config.ini protection (Phase A M1.4 / WP-A4 §7.1-§7.2).
 */
#ifndef DW8_ATOMIC_FILE_H
#define DW8_ATOMIC_FILE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum dw8_atomic_policy {
    DW8_ATOMIC_CRITICAL_DATA     = 0, /* Full 5-step flow with single-fd .bak snapshot */
    DW8_ATOMIC_REGENERABLE_CACHE = 1  /* Steps 1-3 + 5 only; NO .bak file created */
} dw8_atomic_policy_t;

/* Returns 1 if buffer content is valid, 0 if corrupt/invalid. */
typedef int (*dw8_atomic_validator_fn)(const void *buf, size_t len, void *ctx);

/*
 * Generate a collision-free temp path: <target>.<pid>.<tid>.<seq>.tmp
 * Returns 0 on success, negative -errno on buffer overflow / invalid args.
 */
int dw8_atomic_make_unique_tmp_path(const char *target_path, char *out_buf, size_t out_cap);

/*
 * fsync the parent directory of file_path.
 * Tolerates Android /sdcard FUSE / sdcardfs errnos (EINVAL, EROFS, EACCES, EBADF, ENOTSUP).
 * Fails with -errno on real media errors (e.g. EIO, ENOSPC).
 */
int dw8_atomic_fsync_parent_dir(const char *file_path);

/*
 * 5-step atomic write. Returns 0 on success, negative -errno on failure.
 * For DW8_ATOMIC_CRITICAL_DATA, respects DW8_ATOMIC_KEEP_BAK != "0".
 * For DW8_ATOMIC_REGENERABLE_CACHE, never creates or updates <target>.bak.
 */
int dw8_atomic_write_file(const char *target_path,
                          const void *buf,
                          size_t len,
                          dw8_atomic_policy_t policy);

/*
 * Read target_path into a malloc()-allocated buffer (*out_buf, *out_len).
 * If missing/0-byte/validator fails:
 *   - CRITICAL_DATA: tries <target>.bak, validates it, atomically restores
 *     target_path WITHOUT clobbering <target>.bak, and returns the buffer.
 *   - REGENERABLE_CACHE: unlinks corrupt target_path (never reads .bak) and returns < 0.
 * Returns 0 on success, negative -errno on failure.
 */
int dw8_atomic_read_or_recover(const char *target_path,
                               uint8_t **out_buf,
                               size_t *out_len,
                               dw8_atomic_policy_t policy,
                               dw8_atomic_validator_fn validator,
                               void *ctx);

/*
 * Check target_path health (exists, regular, non-empty, passes validator).
 * If unhealthy and <target>.bak is valid, atomically restores target_path
 * WITHOUT clobbering <target>.bak.
 * Returns:
 *   0  -> target_path was already healthy (no action needed)
 *   1  -> target_path was recovered from <target>.bak
 *  <0  -> unrecoverable (-errno)
 */
int dw8_atomic_recover_from_bak(const char *target_path,
                                dw8_atomic_validator_fn validator,
                                void *ctx);

/*
 * Remove orphan temp files (*.<pid>.<tid>.<seq>.tmp, legacy *.tmp) and
 * interrupted backup staging directories (.staging_*) recursively.
 * Strictly preserves valid *.bak files.
 * Returns number of entries removed (>= 0), or negative -errno on error.
 */
int dw8_atomic_cleanup_dir(const char *dir_path);

/* Built-in validators (return 1 = valid, 0 = invalid). */
int dw8_validate_ini(const void *buf, size_t len, void *ctx);
int dw8_validate_magic_u32(const void *buf, size_t len, void *expected_magic_u32_ptr);

/* Single-writer mutex-protected dw8_config.ini writer. */
int  dw8_config_ini_write_atomic(const char *ini_path, const void *buf, size_t len, int from_launcher);
void dw8_config_set_game_running_fn(int (*is_running_fn)(void));

#ifdef DW8_ATOMIC_ENABLE_FAULTS
typedef enum dw8_atomic_fault_step {
    DW8_ATOMIC_FAULT_NONE            = 0,
    DW8_ATOMIC_FAULT_STEP1_OPEN_TMP  = 1,
    DW8_ATOMIC_FAULT_STEP2_WRITE     = 2,
    DW8_ATOMIC_FAULT_STEP3_FSYNC     = 3,
    DW8_ATOMIC_FAULT_STEP4_BAK       = 4,
    DW8_ATOMIC_FAULT_STEP5_RENAME    = 5,
    DW8_ATOMIC_FAULT_STEP5_FSYNC_DIR = 6
} dw8_atomic_fault_step_t;

void dw8_atomic_set_fault(dw8_atomic_fault_step_t step, int err_code);
void dw8_atomic_clear_faults(void);
void dw8_atomic_set_post_step_hook(
    void (*hook)(int step, const char *tmp_path, const char *target_path, void *ctx),
    void *ctx);
#endif

#ifdef __cplusplus
}
#endif

#endif /* DW8_ATOMIC_FILE_H */
