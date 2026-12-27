/*
 * runtime/win32/archive_vfs.h
 *
 * Multi-volume RAR5 (Store -m0) and ZIP/ZIP64 (.zip / .zip.001..NNN)
 * virtual filesystem & background extractor for dw8-recomp.
 *
 * Supports:
 *   1. Direct zero-extraction VFS mounting (pread64 across split volumes,
 *      including nested DW8_DLC_00..15.dpk virtual packs and Launch.exe).
 *   2. Background cancellable extraction with free-space check, auto DW8/
 *      root prefix stripping, Store + Deflate (zlib) support, and CRC32 check.
 */
#ifndef DW8_ARCHIVE_VFS_H
#define DW8_ARCHIVE_VFS_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    DW8_ARC_FMT_NONE = 0,
    DW8_ARC_FMT_RAR5 = 1,
    DW8_ARC_FMT_ZIP  = 2
} dw8_arc_format_t;

typedef enum {
    DW8_EXTRACT_IDLE      = 0,
    DW8_EXTRACT_RUNNING   = 1,
    DW8_EXTRACT_DONE      = 2,
    DW8_EXTRACT_FAILED    = 3,
    DW8_EXTRACT_CANCELLED = 4
} dw8_extract_state_t;

typedef struct {
    int      ok;
    int      format;                /* dw8_arc_format_t */
    int      volume_count;
    int      direct_play_supported; /* 1 if all game files are Store (-m0) */
    int      has_core_files;        /* 1 if Launch.exe, LINKDATA.IDX, LINKDATA0..3.BIN, RES/ present */
    int      dpk_parts;
    uint64_t dpk_entries;
    int      sd_movies;
    int      hd_movies;
    int      bgm_files;
    uint32_t game_file_count;
    uint64_t total_unpacked_bytes;
    char     normalized_first_vol[1024];
    char     message[512];
} dw8_archive_summary_t;

typedef void (*dw8_arc_enum_cb_t)(
    const char *name,
    int         is_dir,
    uint64_t    size,
    uint32_t    mtime,
    void       *userdata
);

/* Path detection and first-volume normalization (.part3.rar -> .part1.rar, .zip.002 -> .zip.001) */
int dw8_archive_is_archive_path(const char *path);
int dw8_archive_normalize_first_volume(const char *selected_path, char *out_first, size_t cap);

/* Global mounted VFS lifecycle (thread-safe via internal rwlock) */
int  dw8_archive_mount(const char *archive_path, char *err_buf, size_t err_cap);
void dw8_archive_unmount(void);
int  dw8_archive_is_mounted(void);

/* Mounted VFS queries & random-access reads */
int dw8_archive_lookup(
    const char *win_or_rel_path,
    uint32_t   *out_entry_idx,
    uint64_t   *out_size,
    uint32_t   *out_mtime
);
int     dw8_archive_is_dir_prefix(const char *win_or_rel_path);
ssize_t dw8_archive_pread_entry(uint32_t entry_idx, void *buf, size_t nbytes, uint64_t offset);
int     dw8_archive_read_entire_file(const char *rel_path, uint8_t **out_buf, size_t *out_size);
int     dw8_archive_enum_dir(const char *dir_rel, dw8_arc_enum_cb_t cb, void *userdata);

/* On-demand NEON/CRC32 & zlib decompression helpers (stream pool aware, zero io_uring/MOPS) */
uint32_t dw8_vfs_crc32_fast(uint32_t seed, const void *data, size_t len);
int      dw8_vfs_decompress_zlib(const void *src, size_t src_len,
                                 void *dst, size_t dst_cap, size_t *out_len);
uint32_t dw8_vfs_inflate_to_stream_pool(const void *src, size_t src_len,
                                        size_t expected_out_len, size_t *out_len);

/* Non-destructive standalone archive inspector (does not disturb mounted game) */
int dw8_archive_inspect(const char *archive_path, dw8_archive_summary_t *out);

/* Background cancellable extractor */
int dw8_archive_extract_start(
    const char *archive_path,
    const char *dest_dir,
    char       *err_buf,
    size_t      err_cap
);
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
);
void dw8_archive_extract_cancel(void);
void dw8_archive_extract_shutdown(void);

/* Lazy 32,768-slot path cache & resource diagnostics (P1-20 / ERR-B12) */
void dw8_archive_path_cache_reset(void);
void dw8_archive_path_cache_get_stats(uint64_t *out_hits, uint64_t *out_misses,
                                      uint64_t *out_evictions, uint32_t *out_allocated);
int  dw8_archive_get_open_fd_count(void);
int  dw8_archive_is_extract_thread_alive(void);

#ifdef __cplusplus
}
#endif

#endif /* DW8_ARCHIVE_VFS_H */
