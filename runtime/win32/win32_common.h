/*
 * runtime/win32/win32_common.h
 *
 * Shared Win32 emulation helpers (path resolution, LastError, COM GUIDs,
 * synchronization/handle helpers, and subsystem COM factory hooks).
 */
#ifndef DW8_WIN32_COMMON_H
#define DW8_WIN32_COMMON_H

#include <stddef.h>
#include <stdint.h>
#include "../core/cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Win32 error codes */
#define DW8_ERROR_SUCCESS             0u
#define DW8_ERROR_FILE_NOT_FOUND      2u
#define DW8_ERROR_PATH_NOT_FOUND      3u
#define DW8_ERROR_ACCESS_DENIED       5u
#define DW8_ERROR_INVALID_HANDLE      6u
#define DW8_ERROR_NOT_ENOUGH_MEMORY   8u
#define DW8_ERROR_NO_MORE_FILES       18u
#define DW8_ERROR_FILE_EXISTS         80u
#define DW8_ERROR_INVALID_PARAMETER   87u
#define DW8_ERROR_INSUFFICIENT_BUFFER 122u
#define DW8_ERROR_MOD_NOT_FOUND       126u
#define DW8_ERROR_PROC_NOT_FOUND      127u
#define DW8_ERROR_ALREADY_EXISTS      183u
#define DW8_ERROR_MORE_DATA           234u
#define DW8_WSAENETUNREACH            10051u
#define DW8_WSAHOST_NOT_FOUND         11001u

/* Win32 HRESULTs */
#define DW8_S_OK                      0x00000000u
#define DW8_S_FALSE                   0x00000001u
#define DW8_E_NOTIMPL                 0x80004001u
#define DW8_E_NOINTERFACE             0x80004002u
#define DW8_E_POINTER                 0x80004003u
#define DW8_E_FAIL                    0x80004005u
#define DW8_E_INVALIDARG              0x80070057u
#define DW8_CLASS_E_CLASSNOTAVAILABLE 0x80040111u

/* Win32 wait return codes */
#define DW8_WAIT_OBJECT_0             0x00000000u
#define DW8_WAIT_TIMEOUT              0x00000102u
#define DW8_WAIT_FAILED               0xFFFFFFFFu

/* Standard 16-byte COM GUID */
typedef struct {
    uint32_t data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t  data4[8];
} dw8_guid_t;

/* Set base game directory (e.g. /mnt/d/BaiduNetdiskDownload/wushuang7/DW8 or .part1.rar/.zip) */
void        dw8_win32_set_game_dir(const char *dir);
const char *dw8_win32_get_game_dir(void);
const char *dw8_win32_get_writable_base_dir(void);
void        dw8_win32_set_exe_path(const char *win_path);

/* Cooperative process exit, shutdown, and subsystem reset hooks */
void dw8_win32_request_process_exit(int exit_code);
void dw8_win32_drain_guest_workers(uint32_t timeout_ms);
void dw8_win32_worker_exit_if_shutting_down(void);
void dw8_win32_exit_process_now(uint32_t exit_code);
int  dw8_win32_is_shutting_down(void);
void dw8_win32_set_main_exit_jmpbuf(void *jmpbuf_ptr, int valid);
void dw8_win32_shutdown(void);
void dw8_user32_reset(void);
void dw8_misc_win32_reset(void);
void dw8_steam_reset(void);
void dw8_vcomp_shutdown(void);
void dw8_d3d9_shutdown(void);
void dw8_d3d9_ctab_shutdown(void);
void dw8_xaudio2_shutdown(void);
void dw8_dshow_shutdown(void);
void dw8_dinput8_shutdown(void);

/* Contract C: app pause lifecycle, virtual .dpk VFS queries, and CPU affinity pinning */
void dw8_win32_set_app_paused(int paused);
int  dw8_win32_is_app_paused(void);
void dw8_reg_reload_config_ini(void);
int  dw8_vfs_file_exists(const char *rel_path);
int  dw8_vfs_get_dpk_stats(int *out_part_count, int *out_entry_count);
void dw8_cpu_pin_main_thread(void);
void dw8_cpu_pin_main_perf_cluster(void);
void dw8_cpu_refresh_main_affinity(int force);
int  dw8_cpu_is_main_on_prime(void);
void dw8_cpu_pin_guest_worker_thread(void);
void dw8_cpu_pin_background_thread(void);
int  dw8_vcomp_get_worker_tids(int32_t *out_tids, int max_tids);
int  dw8_vcomp_get_worker_cpu_mask(uint32_t *out_mask);

/* Bionic / ARMv9.2 NEON CRT primitives & guest overrides (zero MOPS, _orig fallback) */
void *dw8_neon_memcpy(void *dst, const void *src, size_t len);
void *dw8_neon_memmove(void *dst, const void *src, size_t len);
void *dw8_neon_memset(void *dst, int val, size_t len);
void  dw8_crt_neon_memcpy(CPU *c);
void  dw8_crt_neon_memmove(CPU *c);
void  dw8_crt_neon_memset(CPU *c);

/* Y700 native display & dt normalization helpers */
void  dw8_misc_get_y700_native_res(uint32_t *out_w, uint32_t *out_h);
void     dw8_dt_set_target_fps(float target_fps);
float    dw8_dt_get_scale(uint64_t frame_delta_ns);
float    dw8_dt_normalize_sec(float raw_dt_sec);
uint64_t dw8_dt_advance_monotonic_ns(uint64_t raw_ns);

/* Offline network / Winsock / WinHTTP instant-reject registration */
void  dw8_register_network_offline_shims(void);

/* Resolve Windows/relative path to case-insensitive host POSIX path */
int  dw8_win32_resolve_path(const char *win_path, char *out_host, size_t cap, int for_write);
void dw8_win32_invalidate_path_cache(void);
void dw8_win32_get_path_cache_stats(uint64_t *out_lookups, uint64_t *out_hits, uint32_t *out_fadv_random);

/* Per-thread LastError (stored in FS:[0x34] when fs_base is valid) */
void     dw8_set_last_error(CPU *c, uint32_t err);
uint32_t dw8_get_last_error(CPU *c);

/* GUID comparison & reading from guest memory */
void dw8_read_guid(uint32_t va, dw8_guid_t *out);
int  dw8_guid_eq(const dw8_guid_t *a, const dw8_guid_t *b);
void dw8_guid_format(const dw8_guid_t *g, char *buf, size_t cap);

/* Synchronizable handle wait exported by kernel32_shim.c for MsgWaitForMultipleObjects */
uint32_t dw8_wait_handle(uint32_t handle, uint32_t timeout_ms);
uint32_t dw8_wait_multiple(uint32_t count, const uint32_t *handles, int wait_all, uint32_t timeout_ms);

/* Monotonic milliseconds */
uint64_t dw8_monotonic_ms(void);

/* COM factories provided by audio & video subsystems */
uint32_t dw8_xaudio2_create_instance(const dw8_guid_t *riid);
uint32_t dw8_xaudio2_create_xapo(const char *kind, const dw8_guid_t *riid);
uint32_t dw8_dshow_create_filter_graph(const dw8_guid_t *riid);
uint32_t dw8_dshow_create_wmasf_reader(const dw8_guid_t *riid);

/* D3D9 bring-up controls & stats */
void     dw8_d3d9_set_max_frames(uint32_t max_frames);
uint32_t dw8_d3d9_get_frame_count(void);
uint32_t dw8_d3d9_get_last_frame_draws(void);
uint32_t dw8_d3d9_get_peak_frame_draws(void);
uint32_t dw8_d3d9_get_active_ib_count(void);
void     dw8_d3d9_print_stats(void);

/* VCOMP & Audio stats */
void     dw8_vcomp_print_stats(void);
void     dw8_xaudio2_print_stats(void);

/* Scripted input control (frame:key:dur,...) & file-backed gamepad replay */
void     dw8_input_script_reset(void);
int      dw8_input_script_parse(const char *spec);
void     dw8_input_script_tick(uint32_t frame);

#ifdef __cplusplus
}
#endif

#endif /* DW8_WIN32_COMMON_H */
