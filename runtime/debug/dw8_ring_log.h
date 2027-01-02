/*
 * runtime/debug/dw8_ring_log.h
 *
 * 8 MiB mmap(MAP_SHARED) persistent crash-surviving ring log with 20 B
 * packed record headers + CRC32C checksums, plus lock-free asynchronous
 * hitch event ring flushed to hitches.jsonl by a background thread.
 *
 * ABI NOTE: Must be compiled WITHOUT -ffixed-x28 (belongs to dw8recomp,
 * never dw8_runtime).
 */
#ifndef DW8_RING_LOG_H
#define DW8_RING_LOG_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DW8_RING_LOG_BYTES       (8u * 1024u * 1024u)
#define DW8_RING_MAGIC           0x31474C52u /* "RLG1" */
#define DW8_RING_VERSION         1u
#define DW8_RING_REC_RESERVED    0u
#define DW8_RING_REC_COMMITTED   1u
#define DW8_RING_REC_MAX_BYTES   4096u
#define DW8_RING_HEADER_BYTES    64u
#define DW8_RING_REC_HDR_BYTES   20u

#define DW8_HITCH_RING_CAP       256u

#ifdef __cplusplus
typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t capacity;          /* payload bytes = DW8_RING_LOG_BYTES - 64 */
    uint32_t reserved;
    uint64_t write_off;         /* monotonic CAS byte cursor (accessed atomically) */
    uint32_t wrap_gen;          /* wrap generation (accessed atomically) */
    uint8_t  pad[36];
} dw8_ring_header_t;
#else
typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t capacity;          /* payload bytes = DW8_RING_LOG_BYTES - 64 */
    uint32_t reserved;
    _Atomic uint64_t write_off; /* monotonic CAS byte cursor */
    _Atomic uint32_t wrap_gen;
    uint8_t  pad[36];
} dw8_ring_header_t;
#endif

typedef struct __attribute__((packed)) {
    uint16_t rec_len;           /* total record bytes including 20 B header, 4 B aligned */
    uint16_t state_flag;        /* 0 = RESERVED, 1 = COMMITTED */
    uint32_t seq_no;            /* monotonic sequence number */
    uint64_t ts_mono_ns;        /* CLOCK_MONOTONIC nanoseconds */
    uint32_t payload_crc32c;    /* CRC32C of (rec_len - 20) payload bytes */
} dw8_ring_rec_hdr_t;

#ifdef __cplusplus
static_assert(sizeof(dw8_ring_header_t) == 64u, "ring header must be 64 B");
static_assert(sizeof(dw8_ring_rec_hdr_t) == 20u, "record header must be 20 B");
#else
_Static_assert(sizeof(dw8_ring_header_t) == 64u, "ring header must be 64 B");
_Static_assert(sizeof(dw8_ring_rec_hdr_t) == 20u, "record header must be 20 B");
#endif

typedef struct {
    uint64_t ts_ns;
    uint32_t frame;
    float    dt_ms;
    uint32_t world_va;
    uint32_t col_va;
    uint32_t fdraws;
    uint32_t pso_misses_delta;
    uint32_t vfs_bytes_delta;
    int32_t  drs_level;
    int32_t  gpu_temp_mc;       /* -1 when telemetry source unavailable */
    int32_t  bat_temp_mc;       /* -1 when telemetry source unavailable */
    uint8_t  telemetry_source;  /* matches dw8_telemetry_source_t */
    uint8_t  pad[3];
} dw8_hitch_event_t;

int      dw8_ring_log_init(const char *diag_dir);
void     dw8_ring_log_shutdown(void);
int      dw8_ring_log_write(const char *tag, const void *payload, size_t len);
int      dw8_ring_log_export_tail(const char *dst_path, size_t max_payload_bytes);
void     dw8_hitch_record(const dw8_hitch_event_t *ev);
int      dw8_hitch_flush_now(void);
uint64_t dw8_hitch_get_dropped_count(void);
uint32_t dw8_ring_crc32c(const void *data, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* DW8_RING_LOG_H */
