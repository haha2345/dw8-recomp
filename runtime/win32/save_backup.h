/*
 * runtime/win32/save_backup.h
 *
 * 10-slot rolling + 7-day daily SHA-256 save backup time machine
 * (Phase A M1.4 / WP-A4 §7.3, D-05).
 * Pure C stdlib SHA-256 (zero OpenSSL dependency).
 */
#ifndef DW8_SAVE_BACKUP_H
#define DW8_SAVE_BACKUP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Trigger a backup snapshot of save_dir into the backup root.
 * Respects:
 *   - DW8_SAVE_BACKUP_DISABLE=1 (no-op, returns 0)
 *   - Composite SHA-256 zero-I/O deduplication (skipped for reason == "pre_rollback")
 *   - 60 s debounce (DW8_SAVE_BACKUP_DEBOUNCE_S override), bypassed when bypass_debounce != 0
 *     or reason == "pre_rollback"
 *   - <= 10 FIFO rolling slots + <= 7 calendar-day daily_snapshots (total unique slots <= 17)
 * Returns 0 on success (including dedup/debounce skip), negative -errno on error.
 */
int dw8_save_backup_trigger(const char *save_dir, int bypass_debounce, const char *reason);

/*
 * Roll back save_dir to the given slot_id.
 *   - Returns -EBUSY if game is currently running (hard lock).
 *   - Recomputes full SHA-256 of every file in slot_id; rejects tampered slots (-EBADMSG).
 *   - Automatically captures a "pre_rollback" snapshot before overwriting save_dir.
 *   - Restores files atomically via DW8_ATOMIC_CRITICAL_DATA.
 * Returns 0 on success, negative -errno on failure.
 */
int dw8_save_backup_rollback(const char *save_dir, const char *slot_id);

/*
 * Write manifest JSON into out_buf (NUL-terminated).
 * Returns number of bytes written (excluding NUL) on success, negative -errno on error.
 */
int dw8_save_backup_list_json(char *out_buf, size_t cap);

/* Override backup root directory (otherwise DW8_BACKUP_ROOT env or /sdcard/DW8_Backups/saves). */
void dw8_save_backup_set_root(const char *backup_root_dir);

/* Register callback returning non-zero while the game session is running. */
void dw8_save_backup_set_game_running_fn(int (*is_running_fn)(void));

/* Optional test clock hook returning Unix epoch seconds (NULL restores real time(NULL)). */
void dw8_save_backup_set_clock_fn(int64_t (*now_sec_fn)(void));

/* Utility exposed for unit testing: compute lowercase hex SHA-256 of buffer. */
void dw8_sha256_hex(const void *data, size_t len, char out_hex[65]);

#ifdef __cplusplus
}
#endif

#endif /* DW8_SAVE_BACKUP_H */
