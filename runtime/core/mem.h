/*
 * runtime/core/mem.h
 *
 * 4 GiB flat guest virtual address space, TIB/stack allocators, COM arena,
 * and thread-safe 32-bit guest heap for dw8-recomp (Linux x86_64 & Android ARM64).
 */
#ifndef DW8_RECOMP_MEM_H
#define DW8_RECOMP_MEM_H

#include <stddef.h>
#include <stdint.h>
#include "cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Guest virtual address space layout ---- */
#define DW8_MEM_WINDOW_SIZE  (4ULL << 30)

#define DW8_TIB_BASE         0x00010000u
#define DW8_TIB_END          0x00100000u
#define DW8_TIB_STRIDE       0x00001000u  /* 4 KiB per thread TIB + TLS slots */

#define DW8_IMAGE_BASE       0x00400000u
#define DW8_IMAGE_MAX_END    0x00E00000u

#define DW8_IAT_THUNK_BASE   0x0E000000u
#define DW8_IAT_THUNK_END    0x0E100000u

#define DW8_COM_THUNK_BASE   0x0E100000u
#define DW8_COM_THUNK_END    0x0E180000u
#define DW8_COM_ARENA_BASE   0x0E180000u
#define DW8_COM_ARENA_END    0x0E800000u

#define DW8_STACK_BASE             0x0E800000u
#define DW8_STACK_END              0x10000000u
#define DW8_MAIN_STACK_SIZE        (4u * 1024u * 1024u)
#define DW8_MIN_THREAD_STACK_SIZE  (256u * 1024u)

#define DW8_HEAP_BASE        0x10000000u
#define DW8_HEAP_END         0x80000000u
#define DW8_TLSF_BASE        0x10000000u  /* 1,152 MiB O(1) TLSF general heap */
#define DW8_TLSF_END         0x58000000u
#define DW8_STREAM_POOL_BASE 0x58000000u  /* 640 MiB streaming isolation pool */
#define DW8_STREAM_POOL_END  0x80000000u
#define DW8_THP_CHUNK_SIZE   (2u * 1024u * 1024u)

/* Protection flags (mapped to POSIX PROT_* in mem.c) */
#define DW8_PROT_NONE        0
#define DW8_PROT_READ        1
#define DW8_PROT_WRITE       2
#define DW8_PROT_EXEC        4
#define DW8_PROT_RW          (DW8_PROT_READ | DW8_PROT_WRITE)
#define DW8_PROT_RX          (DW8_PROT_READ | DW8_PROT_EXEC)
#define DW8_PROT_RWX         (DW8_PROT_READ | DW8_PROT_WRITE | DW8_PROT_EXEC)

/* Core lifecycle */
int  dw8_mem_init(void);
void dw8_mem_shutdown(void);
int  dw8_mem_commit(uint32_t va, uint32_t size, int prot);

/* Per-thread TIB & guest stack allocation (recycled on thread exit) */
uint32_t dw8_tib_alloc(uint32_t tid, uint32_t stack_top, uint32_t stack_bottom);
void     dw8_tib_free(uint32_t tib_va);
uint32_t dw8_stack_alloc(uint32_t size, uint32_t *out_bottom);
void     dw8_stack_free(uint32_t stack_bottom, uint32_t size);

/* Guest COM arena allocator (0x0E180000..0x0E7FFFFF) with locked 16/32/64 B
 * slab freelists and registered heap-fallback tracking (NEW-B09 / M2.8). */
typedef struct {
    uint64_t slab_allocs[3];     /* 16B, 32B, 64B */
    uint64_t slab_reused[3];     /* served from slab freelist */
    uint64_t slab_frees[3];      /* returned to slab freelist */
    uint64_t arena_allocs;       /* bump-allocated in COM arena */
    uint64_t fallback_allocs;    /* heap-fallback allocations */
    uint64_t fallback_frees;     /* heap-fallback frees */
    uint32_t fallback_active;    /* currently tracked heap-fallback objects */
} dw8_com_stats_t;

uint32_t dw8_com_alloc(uint32_t size);
void     dw8_com_free(uint32_t va, uint32_t size);
int      dw8_com_is_valid_ptr(uint32_t va, uint32_t min_bytes);
void     dw8_com_get_stats(dw8_com_stats_t *out);
void     dw8_com_set_force_fallback_for_test(int enable);

/* Thread-safe 32-bit guest heap (0x10000000..0x7FFFFFFF) */
typedef struct {
    uint32_t cursor_va;
    uint32_t committed_va;
    uint32_t free_blocks;
    uint64_t free_bytes;
    uint64_t coalesce_merges;
    uint64_t dontneed_calls;
    uint64_t dontneed_bytes;
} dw8_heap_stats_t;

uint32_t dw8_heap_alloc(uint32_t size, int zero_init);
uint32_t dw8_heap_realloc(uint32_t ptr, uint32_t new_size, int zero_init);
int      dw8_heap_free(uint32_t ptr);
uint32_t dw8_heap_size(uint32_t ptr);
void     dw8_heap_get_stats(dw8_heap_stats_t *out);

/* 640 MiB streaming isolation pool (0x58000000..0x80000000) & governance */
typedef struct {
    uint32_t stream_cursor_va;
    uint32_t stream_committed_va;
    uint32_t stream_free_blocks;
    uint64_t stream_free_bytes;
    uint64_t stream_dontneed_calls;
    uint64_t stream_dontneed_bytes;
    uint64_t thp_advised_bytes;
    uint64_t rejected_2gb_allocs;
} dw8_mem_gov_stats_t;

uint32_t dw8_stream_pool_alloc(uint32_t size, int zero_init);
int      dw8_stream_pool_free(uint32_t ptr);
uint32_t dw8_stream_pool_size(uint32_t ptr);
void     dw8_mem_on_level_transition(void);
void     dw8_mem_get_gov_stats(dw8_mem_gov_stats_t *out);
int      dw8_mem_check_guest_range(uint64_t va, uint64_t size);
int      dw8_mem_is_committed(uint32_t va, uint32_t size);

/* Guest string helpers */
uint32_t dw8_guest_strdup(const char *s);
uint32_t dw8_guest_strdup_utf16(const char *utf8);
size_t   dw8_read_cstr(uint32_t va, char *dst, size_t dst_cap);
size_t   dw8_read_wstr_utf8(uint32_t va, char *dst, size_t dst_cap);
size_t   dw8_write_wstr_from_utf8(uint32_t va, size_t max_wchars, const char *utf8);

#ifdef __cplusplus
}
#endif

#endif /* DW8_RECOMP_MEM_H */
