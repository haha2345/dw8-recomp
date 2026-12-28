/*
 * host_pc/dw8_mem_scan.h
 *
 * Phase C M3.6 (WP-C5 / ERR-C01 / D-20 / RT-C08 / RT-C09):
 * Host-only safe differential guest memory scanner, pointer-chain resolver
 * (fixed ImageBase=0x00400000, no ASLR), and JSON symbol table exporter/importer.
 *
 * Safety invariants:
 *   - Scans ONLY committed .data/.bss ([0x00A4A000, 0x00D2D000)) and committed
 *     guest heap pages ([0x10000000, 0x80000000)) verified via dw8_mem_is_committed()
 *     and dw8_probe_safe_rd8/16/32_unaligned().
 *   - NEVER touches unmapped memory (zero SIGSEGV risk).
 *   - NEVER writes into .text ([0x00400000, 0x009D3000)) or .rdata ([0x009D3000, 0x00A4A000)).
 *   - CRITICAL RT-C08: 100% physically isolated from all Android builds and
 *     compiled ONLY when DW8_TEST_AUTOMATION == 1. Every exported symbol uses
 *     the mandatory `dw8_mem_scan_` prefix.
 */
#ifndef DW8_MEM_SCAN_H
#define DW8_MEM_SCAN_H

#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if !defined(DW8_MEM_SCAN_IMPLEMENTATION) && (defined(__GNUC__) || defined(__clang__))
#define DW8_MEM_SCAN_API __attribute__((weak))
#else
#define DW8_MEM_SCAN_API
#endif

/* Fixed Launch.exe PE32 address ranges (ImageBase = 0x00400000, no ASLR) */
#define DW8_MEM_SCAN_IMAGE_BASE        0x00400000u
#define DW8_MEM_SCAN_TEXT_BEGIN        0x00401000u
#define DW8_MEM_SCAN_TEXT_END          0x009D3000u
#define DW8_MEM_SCAN_RDATA_BEGIN       0x009D3000u
#define DW8_MEM_SCAN_RDATA_END         0x00A4A000u
#define DW8_MEM_SCAN_DATA_BEGIN        0x00A4A000u
#define DW8_MEM_SCAN_DATA_END          0x00D2D000u
#define DW8_MEM_SCAN_ARENA_BEGIN       0x0E180000u
#define DW8_MEM_SCAN_STACK_END         0x10000000u
#define DW8_MEM_SCAN_TLSF_BEGIN        0x10000000u
#define DW8_MEM_SCAN_TLSF_END          0x58000000u
#define DW8_MEM_SCAN_STREAM_BEGIN      0x58000000u
#define DW8_MEM_SCAN_STREAM_END        0x80000000u
#define DW8_MEM_SCAN_PAGE_SIZE         0x00001000u

/* Scannable safe region bitmask */
#define DW8_MEM_SCAN_REGION_DATA_BSS    (1u << 0)
#define DW8_MEM_SCAN_REGION_HEAP_TLSF   (1u << 1)
#define DW8_MEM_SCAN_REGION_HEAP_STREAM (1u << 2)
#define DW8_MEM_SCAN_REGION_ALL_SAFE    \
    (DW8_MEM_SCAN_REGION_DATA_BSS | DW8_MEM_SCAN_REGION_HEAP_TLSF | DW8_MEM_SCAN_REGION_HEAP_STREAM)

#define DW8_MEM_SCAN_MAX_OFFSETS       8u
#define DW8_MEM_SCAN_MAX_SYMBOLS       96u

typedef enum dw8_mem_scan_width {
    DW8_MEM_SCAN_U8  = 1,
    DW8_MEM_SCAN_U16 = 2,
    DW8_MEM_SCAN_U32 = 4
} dw8_mem_scan_width_t;

typedef enum dw8_mem_scan_op {
    DW8_MEM_SCAN_OP_ANY       = 0,
    DW8_MEM_SCAN_OP_EQ        = 1,
    DW8_MEM_SCAN_OP_NE        = 2,
    DW8_MEM_SCAN_OP_RANGE     = 3,
    DW8_MEM_SCAN_OP_CHANGED   = 4,
    DW8_MEM_SCAN_OP_UNCHANGED = 5,
    DW8_MEM_SCAN_OP_INC       = 6,
    DW8_MEM_SCAN_OP_DEC       = 7,
    DW8_MEM_SCAN_OP_INC_BY    = 8,
    DW8_MEM_SCAN_OP_DEC_BY    = 9
} dw8_mem_scan_op_t;

typedef struct dw8_mem_scan_span {
    uint32_t base_va;
    uint32_t byte_len;
    size_t   buf_offset;
} dw8_mem_scan_span_t;

typedef struct dw8_mem_scan_snapshot {
    uint32_t             frame_idx;
    uint32_t             region_mask;
    dw8_mem_scan_span_t *spans;
    size_t               span_count;
    size_t               span_cap;
    uint8_t             *data;
    size_t               data_len;
    size_t               data_cap;
} dw8_mem_scan_snapshot_t;

typedef struct dw8_mem_scan_cand_entry {
    uint32_t va;
    uint32_t first_val;
    uint32_t prev_val;
    uint32_t cur_val;
} dw8_mem_scan_cand_entry_t;

typedef struct dw8_mem_scan_candidates {
    uint32_t                   width;
    uint32_t                   align_step;
    dw8_mem_scan_cand_entry_t *items;
    size_t                     count;
    size_t                     cap;
} dw8_mem_scan_candidates_t;

typedef struct dw8_guest_symbol {
    char     name[64];
    char     category[32];
    uint32_t base_va;       /* Static VA in [0x00A4A000, 0x00D2D000) */
    uint32_t width;         /* 1, 2, or 4 bytes */
    uint32_t num_offsets;   /* 0 = direct static VA; >=1 = *(u32*)base_va + off[0] -> ... */
    int32_t  offsets[DW8_MEM_SCAN_MAX_OFFSETS];
    int      is_signed;
    int      is_float;
} dw8_guest_symbol_t;

typedef struct dw8_mem_scan_symbol_table {
    char               schema_version[48];
    uint32_t           image_base;
    dw8_guest_symbol_t symbols[DW8_MEM_SCAN_MAX_SYMBOLS];
    size_t             count;
} dw8_mem_scan_symbol_table_t;

/* Safe guest memory range predicates & guarded read/write primitives */
DW8_MEM_SCAN_API int dw8_mem_scan_is_scannable_va(uint32_t va, uint32_t width, uint32_t region_mask);
DW8_MEM_SCAN_API int dw8_mem_scan_is_writable_va(uint32_t va, uint32_t width);
DW8_MEM_SCAN_API int dw8_mem_scan_safe_read(uint32_t va, uint32_t width, uint32_t *out_val);
DW8_MEM_SCAN_API int dw8_mem_scan_safe_write(uint32_t va, uint32_t width, uint32_t val);

/* Committed-only memory snapshots */
DW8_MEM_SCAN_API void dw8_mem_scan_snapshot_init(dw8_mem_scan_snapshot_t *snap);
DW8_MEM_SCAN_API void dw8_mem_scan_snapshot_free(dw8_mem_scan_snapshot_t *snap);
DW8_MEM_SCAN_API int  dw8_mem_scan_snapshot_capture(dw8_mem_scan_snapshot_t *snap,
                                                    uint32_t region_mask,
                                                    uint32_t frame_idx);
DW8_MEM_SCAN_API int  dw8_mem_scan_snapshot_read(const dw8_mem_scan_snapshot_t *snap,
                                                 uint32_t va,
                                                 uint32_t width,
                                                 uint32_t *out_val);

/* Differential candidate seeding & multi-pass filtering */
DW8_MEM_SCAN_API void dw8_mem_scan_candidates_init(dw8_mem_scan_candidates_t *cands);
DW8_MEM_SCAN_API void dw8_mem_scan_candidates_free(dw8_mem_scan_candidates_t *cands);
DW8_MEM_SCAN_API int  dw8_mem_scan_candidates_seed(dw8_mem_scan_candidates_t *cands,
                                                   const dw8_mem_scan_snapshot_t *snap,
                                                   uint32_t width,
                                                   uint32_t align_step,
                                                   dw8_mem_scan_op_t init_op,
                                                   uint32_t imm,
                                                   uint32_t imm2);
DW8_MEM_SCAN_API int  dw8_mem_scan_candidates_filter(dw8_mem_scan_candidates_t *cands,
                                                     const dw8_mem_scan_snapshot_t *cur_snap,
                                                     dw8_mem_scan_op_t op,
                                                     uint32_t imm,
                                                     uint32_t imm2);

/* Pointer-chain resolution & reverse static-root pointer finder */
DW8_MEM_SCAN_API int    dw8_mem_scan_resolve_chain(const dw8_guest_symbol_t *sym,
                                                   uint32_t *out_effective_va);
DW8_MEM_SCAN_API int    dw8_mem_scan_read_symbol(const dw8_guest_symbol_t *sym,
                                                 uint32_t *out_val);
DW8_MEM_SCAN_API int    dw8_mem_scan_read_symbol_i32(const dw8_guest_symbol_t *sym,
                                                     int32_t *out_sval);
DW8_MEM_SCAN_API int    dw8_mem_scan_write_symbol(const dw8_guest_symbol_t *sym,
                                                  uint32_t val);
DW8_MEM_SCAN_API size_t dw8_mem_scan_find_pointer_chains(const dw8_mem_scan_snapshot_t *snap,
                                                         uint32_t target_va,
                                                         uint32_t max_offset,
                                                         uint32_t max_depth,
                                                         dw8_guest_symbol_t *out_chains,
                                                         size_t max_out);

/* JSON export / import of verified guest symbol addresses */
DW8_MEM_SCAN_API void dw8_mem_scan_symtab_init(dw8_mem_scan_symbol_table_t *tbl);
DW8_MEM_SCAN_API int  dw8_mem_scan_symtab_add(dw8_mem_scan_symbol_table_t *tbl,
                                              const dw8_guest_symbol_t *sym);
DW8_MEM_SCAN_API const dw8_guest_symbol_t *dw8_mem_scan_symtab_find(
    const dw8_mem_scan_symbol_table_t *tbl,
    const char *name);
DW8_MEM_SCAN_API int  dw8_mem_scan_export_symbols_json(const dw8_mem_scan_symbol_table_t *tbl,
                                                       const char *json_path);
DW8_MEM_SCAN_API int  dw8_mem_scan_parse_symbols_json_str(dw8_mem_scan_symbol_table_t *tbl,
                                                          const char *json_text);
DW8_MEM_SCAN_API int  dw8_mem_scan_import_symbols_json(dw8_mem_scan_symbol_table_t *tbl,
                                                       const char *json_path);

/* Live frame-driven `--mem-scan` script hook for empirical host inspection */
DW8_MEM_SCAN_API int  dw8_mem_scan_configure_script(const char *script_or_path);
DW8_MEM_SCAN_API void dw8_mem_scan_on_tick(uint32_t frame);
DW8_MEM_SCAN_API void dw8_mem_scan_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* DW8_TEST_AUTOMATION */
#endif /* DW8_MEM_SCAN_H */
