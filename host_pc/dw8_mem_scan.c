/*
 * host_pc/dw8_mem_scan.c
 *
 * Phase C M3.6 (WP-C5 / ERR-C01 / D-20 / RT-C08 / RT-C09):
 * Host-only safe differential guest memory scanner, pointer-chain resolver,
 * JSON symbol table exporter/importer, and frame-driven `--mem-scan` engine.
 *
 * CRITICAL RT-C08: Physically isolated from all Android builds; active ONLY
 * when compiled with -DDW8_TEST_AUTOMATION=1.
 */
#define _GNU_SOURCE
#define DW8_MEM_SCAN_IMPLEMENTATION 1

#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION

#include "dw8_mem_scan.h"
#include "../runtime/core/mem.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* Safe guest memory read/write probes exported by runtime/input/dinput8_shim.c */
extern int dw8_probe_safe_rd8(uint32_t va, uint8_t *out);
extern int dw8_probe_safe_rd16(uint32_t va, uint16_t *out);
extern int dw8_probe_safe_rd32(uint32_t va, uint32_t *out);
extern int dw8_probe_safe_rd32_unaligned(uint32_t va, uint32_t *out);
extern int dw8_probe_safe_wr8(uint32_t va, uint8_t val);
extern int dw8_probe_safe_wr16(uint32_t va, uint16_t val);
extern int dw8_probe_safe_wr32(uint32_t va, uint32_t val);

/* ============================================================================
 * 1. Safe Address Predicates & Guarded Read/Write Primitives
 * ============================================================================ */

static int range_within(uint32_t va, uint32_t width, uint32_t lo, uint32_t hi) {
    uint64_t end = (uint64_t)va + (uint64_t)width;
    return (width > 0u && va >= lo && end <= (uint64_t)hi) ? 1 : 0;
}

int dw8_mem_scan_is_scannable_va(uint32_t va, uint32_t width, uint32_t region_mask) {
    if (width != 1u && width != 2u && width != 4u) return 0;
    /* Explicitly reject .text and .rdata unconditionally */
    if (va < DW8_MEM_SCAN_DATA_BEGIN) return 0;
    if ((region_mask & DW8_MEM_SCAN_REGION_DATA_BSS) != 0u &&
        range_within(va, width, DW8_MEM_SCAN_DATA_BEGIN, DW8_MEM_SCAN_DATA_END)) {
        return dw8_mem_is_committed(va, width) ? 1 : 0;
    }
    if ((region_mask & DW8_MEM_SCAN_REGION_HEAP_TLSF) != 0u &&
        range_within(va, width, DW8_MEM_SCAN_TLSF_BEGIN, DW8_MEM_SCAN_TLSF_END)) {
        return dw8_mem_is_committed(va, width) ? 1 : 0;
    }
    if ((region_mask & DW8_MEM_SCAN_REGION_HEAP_STREAM) != 0u &&
        range_within(va, width, DW8_MEM_SCAN_STREAM_BEGIN, DW8_MEM_SCAN_STREAM_END)) {
        return dw8_mem_is_committed(va, width) ? 1 : 0;
    }
    return 0;
}

static int is_committed_rw_guest_va(uint32_t va, uint32_t width) {
    if (width != 1u && width != 2u && width != 4u) return 0;
    /* Strictly reject NULL/low pages, .text [0x00401000,0x009D3000), and .rdata [0x009D3000,0x00A4A000) */
    if (va < DW8_MEM_SCAN_DATA_BEGIN) return 0;
    if (range_within(va, width, DW8_MEM_SCAN_DATA_BEGIN, DW8_MEM_SCAN_DATA_END) ||
        range_within(va, width, DW8_MEM_SCAN_ARENA_BEGIN, DW8_MEM_SCAN_STACK_END) ||
        range_within(va, width, DW8_MEM_SCAN_TLSF_BEGIN, DW8_MEM_SCAN_TLSF_END) ||
        range_within(va, width, DW8_MEM_SCAN_STREAM_BEGIN, DW8_MEM_SCAN_STREAM_END)) {
        return dw8_mem_is_committed(va, width) ? 1 : 0;
    }
    return 0;
}

int dw8_mem_scan_is_writable_va(uint32_t va, uint32_t width) {
    return is_committed_rw_guest_va(va, width);
}

int dw8_mem_scan_safe_read(uint32_t va, uint32_t width, uint32_t *out_val) {
    if (!out_val) return 0;
    *out_val = 0u;
    if (!is_committed_rw_guest_va(va, width)) {
        return 0;
    }
    if (width == 1u) {
        uint8_t v = 0u;
        if (!dw8_probe_safe_rd8(va, &v)) return 0;
        *out_val = (uint32_t)v;
        return 1;
    }
    if (width == 2u) {
        uint16_t v = 0u;
        if (!dw8_probe_safe_rd16(va, &v)) return 0;
        *out_val = (uint32_t)v;
        return 1;
    }
    if (width == 4u) {
        uint32_t v = 0u;
        if (!dw8_probe_safe_rd32_unaligned(va, &v)) return 0;
        *out_val = v;
        return 1;
    }
    return 0;
}

int dw8_mem_scan_safe_write(uint32_t va, uint32_t width, uint32_t val) {
    const char *zc = getenv("DW8_ZERO_CHEAT_ENFORCE");
    if (zc && zc[0] != '\0' && strcmp(zc, "0") != 0) {
        fprintf(stderr, "[zero_cheat] FATAL: dw8_mem_scan_safe_write forbidden at VA=0x%08X\n", va);
        fflush(stderr);
        _exit(4);
    }
    if (!dw8_mem_scan_is_writable_va(va, width)) {
        return 0;
    }
    if (width == 1u) {
        return dw8_probe_safe_wr8(va, (uint8_t)(val & 0xFFu));
    }
    if (width == 2u) {
        return dw8_probe_safe_wr16(va, (uint16_t)(val & 0xFFFFu));
    }
    if (width == 4u) {
        return dw8_probe_safe_wr32(va, val);
    }
    return 0;
}

/* ============================================================================
 * 2. Committed-Only Memory Snapshots
 * ============================================================================ */

void dw8_mem_scan_snapshot_init(dw8_mem_scan_snapshot_t *snap) {
    if (!snap) return;
    memset(snap, 0, sizeof(*snap));
}

void dw8_mem_scan_snapshot_free(dw8_mem_scan_snapshot_t *snap) {
    if (!snap) return;
    free(snap->spans);
    free(snap->data);
    memset(snap, 0, sizeof(*snap));
}

static int snapshot_append_page(dw8_mem_scan_snapshot_t *snap, uint32_t page_va, const uint8_t page_buf[4096]) {
    if (snap->data_len + DW8_MEM_SCAN_PAGE_SIZE > snap->data_cap) {
        size_t new_cap = (snap->data_cap == 0u) ? (512u * 1024u) : (snap->data_cap * 2u);
        while (new_cap < snap->data_len + DW8_MEM_SCAN_PAGE_SIZE) new_cap *= 2u;
        uint8_t *nb = (uint8_t *)realloc(snap->data, new_cap);
        if (!nb) return -1;
        snap->data = nb;
        snap->data_cap = new_cap;
    }

    size_t buf_off = snap->data_len;
    memcpy(snap->data + buf_off, page_buf, DW8_MEM_SCAN_PAGE_SIZE);
    snap->data_len += DW8_MEM_SCAN_PAGE_SIZE;

    if (snap->span_count > 0u) {
        dw8_mem_scan_span_t *last = &snap->spans[snap->span_count - 1u];
        if (last->base_va + last->byte_len == page_va &&
            last->buf_offset + (size_t)last->byte_len == buf_off) {
            last->byte_len += DW8_MEM_SCAN_PAGE_SIZE;
            return 0;
        }
    }

    if (snap->span_count >= snap->span_cap) {
        size_t new_cap = (snap->span_cap == 0u) ? 64u : (snap->span_cap * 2u);
        dw8_mem_scan_span_t *ns = (dw8_mem_scan_span_t *)realloc(
            snap->spans, new_cap * sizeof(dw8_mem_scan_span_t));
        if (!ns) return -1;
        snap->spans = ns;
        snap->span_cap = new_cap;
    }
    dw8_mem_scan_span_t *sp = &snap->spans[snap->span_count++];
    sp->base_va = page_va;
    sp->byte_len = DW8_MEM_SCAN_PAGE_SIZE;
    sp->buf_offset = buf_off;
    return 0;
}

static int snapshot_capture_range(dw8_mem_scan_snapshot_t *snap, uint32_t begin_va, uint32_t end_va) {
    uint8_t page_buf[DW8_MEM_SCAN_PAGE_SIZE];
    for (uint32_t va = begin_va; va < end_va; va += DW8_MEM_SCAN_PAGE_SIZE) {
        if (!dw8_mem_is_committed(va, DW8_MEM_SCAN_PAGE_SIZE)) {
            continue;
        }
        int page_ok = 1;
        for (uint32_t off = 0u; off < DW8_MEM_SCAN_PAGE_SIZE; off += 4u) {
            uint32_t w = 0u;
            if (!dw8_probe_safe_rd32(va + off, &w)) {
                page_ok = 0;
                break;
            }
            memcpy(page_buf + off, &w, 4u);
        }
        if (!page_ok) continue;
        if (snapshot_append_page(snap, va, page_buf) != 0) {
            return -1;
        }
    }
    return 0;
}

int dw8_mem_scan_snapshot_capture(dw8_mem_scan_snapshot_t *snap,
                                  uint32_t region_mask,
                                  uint32_t frame_idx) {
    if (!snap || (region_mask & DW8_MEM_SCAN_REGION_ALL_SAFE) == 0u) return -1;
    snap->frame_idx = frame_idx;
    snap->region_mask = region_mask & DW8_MEM_SCAN_REGION_ALL_SAFE;
    snap->span_count = 0u;
    snap->data_len = 0u;

    if ((region_mask & DW8_MEM_SCAN_REGION_DATA_BSS) != 0u) {
        if (snapshot_capture_range(snap, DW8_MEM_SCAN_DATA_BEGIN, DW8_MEM_SCAN_DATA_END) != 0) {
            return -1;
        }
    }
    if ((region_mask & DW8_MEM_SCAN_REGION_HEAP_TLSF) != 0u) {
        dw8_heap_stats_t hs;
        memset(&hs, 0, sizeof(hs));
        dw8_heap_get_stats(&hs);
        uint32_t tlsf_hi = DW8_MEM_SCAN_TLSF_END;
        if (hs.committed_va >= DW8_MEM_SCAN_TLSF_BEGIN &&
            hs.committed_va < DW8_MEM_SCAN_TLSF_END) {
            uint32_t aligned_hi = (hs.committed_va + (DW8_MEM_SCAN_PAGE_SIZE - 1u)) &
                                  ~(DW8_MEM_SCAN_PAGE_SIZE - 1u);
            if (aligned_hi > DW8_MEM_SCAN_TLSF_BEGIN) {
                /* Still scan full TLSF if pages were committed outside bump cursor */
                (void)aligned_hi;
            }
        }
        if (snapshot_capture_range(snap, DW8_MEM_SCAN_TLSF_BEGIN, tlsf_hi) != 0) {
            return -1;
        }
    }
    if ((region_mask & DW8_MEM_SCAN_REGION_HEAP_STREAM) != 0u) {
        if (snapshot_capture_range(snap, DW8_MEM_SCAN_STREAM_BEGIN, DW8_MEM_SCAN_STREAM_END) != 0) {
            return -1;
        }
    }
    return 0;
}

static uint32_t load_le_width(const uint8_t *p, uint32_t width) {
    if (width == 1u) return (uint32_t)p[0];
    if (width == 2u) {
        uint16_t v = 0u;
        memcpy(&v, p, 2u);
        return (uint32_t)v;
    }
    uint32_t v = 0u;
    memcpy(&v, p, 4u);
    return v;
}

int dw8_mem_scan_snapshot_read(const dw8_mem_scan_snapshot_t *snap,
                               uint32_t va,
                               uint32_t width,
                               uint32_t *out_val) {
    if (!snap || !out_val || (width != 1u && width != 2u && width != 4u)) return 0;
    *out_val = 0u;
    if (snap->span_count == 0u || !snap->spans || !snap->data) return 0;

    /* Binary search sorted non-overlapping spans */
    size_t lo = 0u;
    size_t hi = snap->span_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        const dw8_mem_scan_span_t *sp = &snap->spans[mid];
        if (va < sp->base_va) {
            hi = mid;
        } else if ((uint64_t)va >= (uint64_t)sp->base_va + (uint64_t)sp->byte_len) {
            lo = mid + 1u;
        } else {
            uint64_t end = (uint64_t)va + (uint64_t)width;
            if (end > (uint64_t)sp->base_va + (uint64_t)sp->byte_len) return 0;
            size_t off = sp->buf_offset + (size_t)(va - sp->base_va);
            if (off + (size_t)width > snap->data_len) return 0;
            *out_val = load_le_width(snap->data + off, width);
            return 1;
        }
    }
    return 0;
}

/* ============================================================================
 * 3. Differential Candidate Seeding & Multi-Pass Filtering
 * ============================================================================ */

void dw8_mem_scan_candidates_init(dw8_mem_scan_candidates_t *cands) {
    if (!cands) return;
    memset(cands, 0, sizeof(*cands));
}

void dw8_mem_scan_candidates_free(dw8_mem_scan_candidates_t *cands) {
    if (!cands) return;
    free(cands->items);
    memset(cands, 0, sizeof(*cands));
}

static int eval_scan_op(dw8_mem_scan_op_t op, uint32_t prev_val, uint32_t cur_val,
                        uint32_t imm, uint32_t imm2) {
    switch (op) {
        case DW8_MEM_SCAN_OP_ANY:       return 1;
        case DW8_MEM_SCAN_OP_EQ:        return (cur_val == imm) ? 1 : 0;
        case DW8_MEM_SCAN_OP_NE:        return (cur_val != imm) ? 1 : 0;
        case DW8_MEM_SCAN_OP_RANGE:     return (cur_val >= imm && cur_val <= imm2) ? 1 : 0;
        case DW8_MEM_SCAN_OP_CHANGED:   return (cur_val != prev_val) ? 1 : 0;
        case DW8_MEM_SCAN_OP_UNCHANGED: return (cur_val == prev_val) ? 1 : 0;
        case DW8_MEM_SCAN_OP_INC:       return (cur_val > prev_val) ? 1 : 0;
        case DW8_MEM_SCAN_OP_DEC:       return (cur_val < prev_val) ? 1 : 0;
        case DW8_MEM_SCAN_OP_INC_BY:    return (cur_val > prev_val && (cur_val - prev_val) == imm) ? 1 : 0;
        case DW8_MEM_SCAN_OP_DEC_BY:    return (prev_val > cur_val && (prev_val - cur_val) == imm) ? 1 : 0;
        default:                        return 0;
    }
}

int dw8_mem_scan_candidates_seed(dw8_mem_scan_candidates_t *cands,
                                 const dw8_mem_scan_snapshot_t *snap,
                                 uint32_t width,
                                 uint32_t align_step,
                                 dw8_mem_scan_op_t init_op,
                                 uint32_t imm,
                                 uint32_t imm2) {
    if (!cands || !snap) return -1;
    if (width != 1u && width != 2u && width != 4u) return -1;
    if (align_step == 0u) align_step = width;
    if (init_op != DW8_MEM_SCAN_OP_ANY &&
        init_op != DW8_MEM_SCAN_OP_EQ &&
        init_op != DW8_MEM_SCAN_OP_NE &&
        init_op != DW8_MEM_SCAN_OP_RANGE) {
        return -1;
    }

    cands->width = width;
    cands->align_step = align_step;
    cands->count = 0u;

    for (size_t s = 0u; s < snap->span_count; ++s) {
        const dw8_mem_scan_span_t *sp = &snap->spans[s];
        if (sp->byte_len < width) continue;
        uint32_t rem = sp->base_va % align_step;
        uint32_t start_off = (rem == 0u) ? 0u : (align_step - rem);
        for (uint32_t off = start_off; off + width <= sp->byte_len; off += align_step) {
            uint32_t val = load_le_width(snap->data + sp->buf_offset + off, width);
            if (!eval_scan_op(init_op, val, val, imm, imm2)) continue;
            if (cands->count >= cands->cap) {
                size_t new_cap = (cands->cap == 0u) ? 4096u : (cands->cap * 2u);
                dw8_mem_scan_cand_entry_t *ni = (dw8_mem_scan_cand_entry_t *)realloc(
                    cands->items, new_cap * sizeof(dw8_mem_scan_cand_entry_t));
                if (!ni) return -1;
                cands->items = ni;
                cands->cap = new_cap;
            }
            dw8_mem_scan_cand_entry_t *e = &cands->items[cands->count++];
            e->va = sp->base_va + off;
            e->first_val = val;
            e->prev_val = val;
            e->cur_val = val;
        }
    }
    return 0;
}

int dw8_mem_scan_candidates_filter(dw8_mem_scan_candidates_t *cands,
                                   const dw8_mem_scan_snapshot_t *cur_snap,
                                   dw8_mem_scan_op_t op,
                                   uint32_t imm,
                                   uint32_t imm2) {
    if (!cands || !cur_snap) return -1;
    if (cands->width != 1u && cands->width != 2u && cands->width != 4u) return -1;

    size_t dst = 0u;
    for (size_t i = 0u; i < cands->count; ++i) {
        dw8_mem_scan_cand_entry_t e = cands->items[i];
        uint32_t cur_val = 0u;
        if (!dw8_mem_scan_snapshot_read(cur_snap, e.va, cands->width, &cur_val)) {
            continue;
        }
        if (!eval_scan_op(op, e.cur_val, cur_val, imm, imm2)) {
            continue;
        }
        e.prev_val = e.cur_val;
        e.cur_val = cur_val;
        cands->items[dst++] = e;
    }
    cands->count = dst;
    return 0;
}

/* ============================================================================
 * 4. Pointer-Chain Resolution & Reverse Static-Root Pointer Finder
 * ============================================================================ */

int dw8_mem_scan_resolve_chain(const dw8_guest_symbol_t *sym, uint32_t *out_effective_va) {
    if (!sym || !out_effective_va) return 0;
    *out_effective_va = 0u;
    if (sym->width != 1u && sym->width != 2u && sym->width != 4u) return 0;
    if (sym->num_offsets > DW8_MEM_SCAN_MAX_OFFSETS) return 0;

    /* Static root MUST reside in Launch.exe writable .data/.bss (no ASLR, ImageBase=0x00400000)
     * or committed RW guest memory when resolving a direct runtime test symbol. */
    if (sym->num_offsets == 0u) {
        if (!is_committed_rw_guest_va(sym->base_va, sym->width)) {
            return 0;
        }
        *out_effective_va = sym->base_va;
        return 1;
    }

    if (!range_within(sym->base_va, 4u, DW8_MEM_SCAN_DATA_BEGIN, DW8_MEM_SCAN_DATA_END)) {
        return 0;
    }

    uint32_t cur_ptr = 0u;
    if (!dw8_mem_scan_safe_read(sym->base_va, 4u, &cur_ptr) || cur_ptr == 0u) {
        return 0;
    }

    for (uint32_t i = 0u; i < sym->num_offsets; ++i) {
        int64_t next_addr = (int64_t)(uint64_t)cur_ptr + (int64_t)sym->offsets[i];
        if (next_addr < (int64_t)DW8_MEM_SCAN_DATA_BEGIN ||
            next_addr >= (int64_t)DW8_MEM_SCAN_STREAM_END) {
            return 0;
        }
        uint32_t eff = (uint32_t)next_addr;
        if (i + 1u < sym->num_offsets) {
            uint32_t deref = 0u;
            if (!dw8_mem_scan_safe_read(eff, 4u, &deref) || deref == 0u) {
                return 0;
            }
            cur_ptr = deref;
        } else {
            if (!is_committed_rw_guest_va(eff, sym->width)) {
                return 0;
            }
            *out_effective_va = eff;
            return 1;
        }
    }
    return 0;
}

int dw8_mem_scan_read_symbol(const dw8_guest_symbol_t *sym, uint32_t *out_val) {
    if (!out_val) return 0;
    *out_val = 0u;
    uint32_t eff_va = 0u;
    if (!dw8_mem_scan_resolve_chain(sym, &eff_va)) return 0;
    return dw8_mem_scan_safe_read(eff_va, sym->width, out_val);
}

int dw8_mem_scan_read_symbol_i32(const dw8_guest_symbol_t *sym, int32_t *out_sval) {
    if (!out_sval) return 0;
    *out_sval = 0;
    uint32_t raw = 0u;
    if (!dw8_mem_scan_read_symbol(sym, &raw)) return 0;
    if (sym->is_signed) {
        if (sym->width == 1u) {
            *out_sval = (int32_t)(int8_t)(raw & 0xFFu);
            return 1;
        }
        if (sym->width == 2u) {
            *out_sval = (int32_t)(int16_t)(raw & 0xFFFFu);
            return 1;
        }
    }
    *out_sval = (int32_t)raw;
    return 1;
}

int dw8_mem_scan_write_symbol(const dw8_guest_symbol_t *sym, uint32_t val) {
    uint32_t eff_va = 0u;
    if (!dw8_mem_scan_resolve_chain(sym, &eff_va)) return 0;
    return dw8_mem_scan_safe_write(eff_va, sym->width, val);
}

typedef struct {
    uint32_t root_va;
    uint32_t ptr_val;
} static_ptr_t;

size_t dw8_mem_scan_find_pointer_chains(const dw8_mem_scan_snapshot_t *snap,
                                        uint32_t target_va,
                                        uint32_t max_offset,
                                        uint32_t max_depth,
                                        dw8_guest_symbol_t *out_chains,
                                        size_t max_out) {
    if (!snap || !out_chains || max_out == 0u || max_depth == 0u) return 0u;
    if (max_depth > 2u) max_depth = 2u;

    /* Collect all aligned non-null pointer candidates in static .data/.bss */
    static_ptr_t *roots = NULL;
    size_t root_cnt = 0u;
    size_t root_cap = 0u;

    for (size_t s = 0u; s < snap->span_count; ++s) {
        const dw8_mem_scan_span_t *sp = &snap->spans[s];
        if (sp->base_va < DW8_MEM_SCAN_DATA_BEGIN ||
            sp->base_va >= DW8_MEM_SCAN_DATA_END) {
            continue;
        }
        for (uint32_t off = 0u; off + 4u <= sp->byte_len; off += 4u) {
            uint32_t rva = sp->base_va + off;
            if (rva >= DW8_MEM_SCAN_DATA_END) break;
            uint32_t p = load_le_width(snap->data + sp->buf_offset + off, 4u);
            if ((p >= DW8_MEM_SCAN_DATA_BEGIN && p < DW8_MEM_SCAN_DATA_END) ||
                (p >= DW8_MEM_SCAN_TLSF_BEGIN && p < DW8_MEM_SCAN_STREAM_END)) {
                if (root_cnt >= root_cap) {
                    size_t nc = (root_cap == 0u) ? 2048u : (root_cap * 2u);
                    static_ptr_t *nr = (static_ptr_t *)realloc(roots, nc * sizeof(static_ptr_t));
                    if (!nr) { free(roots); return 0u; }
                    roots = nr;
                    root_cap = nc;
                }
                roots[root_cnt].root_va = rva;
                roots[root_cnt].ptr_val = p;
                root_cnt++;
            }
        }
    }

    size_t found = 0u;
    /* Depth 1: *(u32*)root_va + off1 == target_va (with 0 <= off1 <= max_offset) */
    for (size_t i = 0u; i < root_cnt && found < max_out; ++i) {
        if (target_va >= roots[i].ptr_val &&
            (target_va - roots[i].ptr_val) <= max_offset) {
            dw8_guest_symbol_t *sym = &out_chains[found++];
            memset(sym, 0, sizeof(*sym));
            snprintf(sym->name, sizeof(sym->name), "chain_d1_%zu", found);
            sym->base_va = roots[i].root_va;
            sym->width = 4u;
            sym->num_offsets = 1u;
            sym->offsets[0] = (int32_t)(target_va - roots[i].ptr_val);
        }
    }

    /* Depth 2: *(*(u32*)root_va + off1) + off2 == target_va */
    if (max_depth >= 2u && found < max_out) {
        uint32_t d2_scan_off = (max_offset < 0x24000u) ? max_offset : 0x24000u;
        for (size_t i = 0u; i < root_cnt && found < max_out; ++i) {
            uint32_t p1_base = roots[i].ptr_val;
            for (uint32_t off1 = 0u; off1 <= d2_scan_off && found < max_out; off1 += 4u) {
                uint32_t p2 = 0u;
                if (!dw8_mem_scan_snapshot_read(snap, p1_base + off1, 4u, &p2)) {
                    continue;
                }
                if (target_va >= p2 && (target_va - p2) <= max_offset) {
                    dw8_guest_symbol_t *sym = &out_chains[found++];
                    memset(sym, 0, sizeof(*sym));
                    snprintf(sym->name, sizeof(sym->name), "chain_d2_%zu", found);
                    sym->base_va = roots[i].root_va;
                    sym->width = 4u;
                    sym->num_offsets = 2u;
                    sym->offsets[0] = (int32_t)off1;
                    sym->offsets[1] = (int32_t)(target_va - p2);
                }
            }
        }
    }

    free(roots);
    return found;
}

/* ============================================================================
 * 5. JSON Symbol Table Export / Import
 * ============================================================================ */

void dw8_mem_scan_symtab_init(dw8_mem_scan_symbol_table_t *tbl) {
    if (!tbl) return;
    memset(tbl, 0, sizeof(*tbl));
    snprintf(tbl->schema_version, sizeof(tbl->schema_version), "dw8-guest-symbols/v1");
    tbl->image_base = DW8_MEM_SCAN_IMAGE_BASE;
}

int dw8_mem_scan_symtab_add(dw8_mem_scan_symbol_table_t *tbl, const dw8_guest_symbol_t *sym) {
    if (!tbl || !sym || !sym->name[0]) return -1;
    if (sym->width != 1u && sym->width != 2u && sym->width != 4u) return -1;
    if (sym->num_offsets > DW8_MEM_SCAN_MAX_OFFSETS) return -1;

    for (size_t i = 0u; i < tbl->count; ++i) {
        if (strcmp(tbl->symbols[i].name, sym->name) == 0) {
            tbl->symbols[i] = *sym;
            return 0;
        }
    }
    if (tbl->count >= DW8_MEM_SCAN_MAX_SYMBOLS) return -1;
    tbl->symbols[tbl->count++] = *sym;
    return 0;
}

const dw8_guest_symbol_t *dw8_mem_scan_symtab_find(const dw8_mem_scan_symbol_table_t *tbl,
                                                   const char *name) {
    if (!tbl || !name || !name[0]) return NULL;
    for (size_t i = 0u; i < tbl->count; ++i) {
        if (strcmp(tbl->symbols[i].name, name) == 0) {
            return &tbl->symbols[i];
        }
    }
    return NULL;
}

static void json_write_escaped(FILE *fp, const char *s) {
    fputc('"', fp);
    for (const char *p = s ? s : ""; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') {
            fputc('\\', fp);
            fputc((int)c, fp);
        } else if (c == '\n') {
            fputs("\\n", fp);
        } else if (c == '\r') {
            fputs("\\r", fp);
        } else if (c == '\t') {
            fputs("\\t", fp);
        } else {
            fputc((int)c, fp);
        }
    }
    fputc('"', fp);
}

int dw8_mem_scan_export_symbols_json(const dw8_mem_scan_symbol_table_t *tbl,
                                     const char *json_path) {
    if (!tbl || !json_path || !json_path[0]) return -1;
    FILE *fp = fopen(json_path, "wb");
    if (!fp) return -1;

    fprintf(fp, "{\n");
    fprintf(fp, "  \"schema_version\": ");
    json_write_escaped(fp, tbl->schema_version[0] ? tbl->schema_version : "dw8-guest-symbols/v1");
    fprintf(fp, ",\n");
    fprintf(fp, "  \"image_base\": \"0x%08X\",\n",
            tbl->image_base ? tbl->image_base : DW8_MEM_SCAN_IMAGE_BASE);
    fprintf(fp, "  \"symbols\": [\n");
    for (size_t i = 0u; i < tbl->count; ++i) {
        const dw8_guest_symbol_t *s = &tbl->symbols[i];
        fprintf(fp, "    {\n");
        fprintf(fp, "      \"name\": ");
        json_write_escaped(fp, s->name);
        fprintf(fp, ",\n");
        if (s->category[0]) {
            fprintf(fp, "      \"category\": ");
            json_write_escaped(fp, s->category);
            fprintf(fp, ",\n");
        }
        fprintf(fp, "      \"base_va\": \"0x%08X\",\n", s->base_va);
        fprintf(fp, "      \"width\": %u,\n", s->width);
        fprintf(fp, "      \"offsets\": [");
        for (uint32_t k = 0u; k < s->num_offsets; ++k) {
            if (k > 0u) fprintf(fp, ", ");
            if (s->offsets[k] < 0) {
                fprintf(fp, "\"-0x%X\"", (unsigned)(-s->offsets[k]));
            } else {
                fprintf(fp, "\"0x%X\"", (unsigned)s->offsets[k]);
            }
        }
        fprintf(fp, "],\n");
        fprintf(fp, "      \"signed\": %s,\n", s->is_signed ? "true" : "false");
        fprintf(fp, "      \"float\": %s\n", s->is_float ? "true" : "false");
        fprintf(fp, "    }%s\n", (i + 1u < tbl->count) ? "," : "");
    }
    fprintf(fp, "  ]\n");
    fprintf(fp, "}\n");

    if (fclose(fp) != 0) return -1;
    return 0;
}

/* Minimal recursive-descent JSON reader for dw8_guest_symbols.json
 * (ignores unknown metadata fields cleanly while strictly validating symbol specs). */

static void js_skip_ws(const char **pp) {
    while (**pp == ' ' || **pp == '\t' || **pp == '\n' || **pp == '\r') {
        (*pp)++;
    }
}

static int js_parse_string(const char **pp, char *out, size_t out_cap) {
    js_skip_ws(pp);
    if (**pp != '"') return 0;
    (*pp)++;
    size_t n = 0u;
    while (**pp && **pp != '"') {
        char c = *(*pp)++;
        if (c == '\\') {
            char esc = *(*pp);
            if (!esc) return 0;
            (*pp)++;
            switch (esc) {
                case '"':  c = '"'; break;
                case '\\': c = '\\'; break;
                case '/':  c = '/'; break;
                case 'n':  c = '\n'; break;
                case 'r':  c = '\r'; break;
                case 't':  c = '\t'; break;
                case 'u':
                    for (int k = 0; k < 4; ++k) {
                        if (!isxdigit((unsigned char)**pp)) return 0;
                        (*pp)++;
                    }
                    c = '?';
                    break;
                default: c = esc; break;
            }
        }
        if (out && n + 1u < out_cap) {
            out[n++] = c;
        }
    }
    if (**pp != '"') return 0;
    (*pp)++;
    if (out && out_cap > 0u) out[n] = '\0';
    return 1;
}

static int js_parse_i64_or_hex_str(const char **pp, int64_t *out_val) {
    js_skip_ws(pp);
    char buf[64];
    if (**pp == '"') {
        if (!js_parse_string(pp, buf, sizeof(buf))) return 0;
        char *endp = NULL;
        errno = 0;
        long long v = strtoll(buf, &endp, 0);
        if (errno != 0 || !endp || *endp != '\0' || buf[0] == '\0') return 0;
        *out_val = (int64_t)v;
        return 1;
    }
    const char *start = *pp;
    if (**pp == '-' || **pp == '+') (*pp)++;
    if (!isdigit((unsigned char)**pp)) return 0;
    size_t len = 0u;
    while (isalnum((unsigned char)start[len]) || start[len] == '-' || start[len] == '+') {
        len++;
    }
    if (len == 0u || len >= sizeof(buf)) return 0;
    memcpy(buf, start, len);
    buf[len] = '\0';
    char *endp = NULL;
    errno = 0;
    long long v = strtoll(buf, &endp, 0);
    if (errno != 0 || !endp || *endp != '\0') return 0;
    *pp = start + len;
    *out_val = (int64_t)v;
    return 1;
}

static int js_parse_bool(const char **pp, int *out_b) {
    js_skip_ws(pp);
    if (strncmp(*pp, "true", 4) == 0 && !isalnum((unsigned char)(*pp)[4])) {
        *pp += 4;
        *out_b = 1;
        return 1;
    }
    if (strncmp(*pp, "false", 5) == 0 && !isalnum((unsigned char)(*pp)[5])) {
        *pp += 5;
        *out_b = 0;
        return 1;
    }
    return 0;
}

static int js_skip_value(const char **pp) {
    js_skip_ws(pp);
    char c = **pp;
    if (c == '"') {
        return js_parse_string(pp, NULL, 0u);
    }
    if (c == '{') {
        (*pp)++;
        js_skip_ws(pp);
        if (**pp == '}') { (*pp)++; return 1; }
        for (;;) {
            if (!js_parse_string(pp, NULL, 0u)) return 0;
            js_skip_ws(pp);
            if (**pp != ':') return 0;
            (*pp)++;
            if (!js_skip_value(pp)) return 0;
            js_skip_ws(pp);
            if (**pp == ',') { (*pp)++; continue; }
            if (**pp == '}') { (*pp)++; return 1; }
            return 0;
        }
    }
    if (c == '[') {
        (*pp)++;
        js_skip_ws(pp);
        if (**pp == ']') { (*pp)++; return 1; }
        for (;;) {
            if (!js_skip_value(pp)) return 0;
            js_skip_ws(pp);
            if (**pp == ',') { (*pp)++; continue; }
            if (**pp == ']') { (*pp)++; return 1; }
            return 0;
        }
    }
    if (strncmp(*pp, "true", 4) == 0)  { *pp += 4; return 1; }
    if (strncmp(*pp, "false", 5) == 0) { *pp += 5; return 1; }
    if (strncmp(*pp, "null", 4) == 0)  { *pp += 4; return 1; }
    if (c == '-' || isdigit((unsigned char)c)) {
        (*pp)++;
        while (isalnum((unsigned char)**pp) || **pp == '.' || **pp == '+' || **pp == '-') {
            (*pp)++;
        }
        return 1;
    }
    return 0;
}

static int js_parse_symbol_obj(const char **pp, dw8_guest_symbol_t *out_sym) {
    js_skip_ws(pp);
    if (**pp != '{') return 0;
    (*pp)++;
    memset(out_sym, 0, sizeof(*out_sym));
    out_sym->width = 4u;

    int has_name = 0;
    int has_base = 0;
    int has_width = 0;

    js_skip_ws(pp);
    if (**pp == '}') return 0;
    for (;;) {
        char key[64];
        if (!js_parse_string(pp, key, sizeof(key))) return 0;
        js_skip_ws(pp);
        if (**pp != ':') return 0;
        (*pp)++;

        if (strcmp(key, "name") == 0) {
            if (!js_parse_string(pp, out_sym->name, sizeof(out_sym->name))) return 0;
            has_name = (out_sym->name[0] != '\0');
        } else if (strcmp(key, "category") == 0) {
            if (!js_parse_string(pp, out_sym->category, sizeof(out_sym->category))) return 0;
        } else if (strcmp(key, "base_va") == 0) {
            int64_t v = 0;
            if (!js_parse_i64_or_hex_str(pp, &v) || v < 0 || v > 0xFFFFFFFFLL) return 0;
            out_sym->base_va = (uint32_t)v;
            has_base = 1;
        } else if (strcmp(key, "width") == 0) {
            int64_t w = 0;
            if (!js_parse_i64_or_hex_str(pp, &w) || (w != 1 && w != 2 && w != 4)) return 0;
            out_sym->width = (uint32_t)w;
            has_width = 1;
        } else if (strcmp(key, "offsets") == 0) {
            js_skip_ws(pp);
            if (**pp != '[') return 0;
            (*pp)++;
            out_sym->num_offsets = 0u;
            js_skip_ws(pp);
            if (**pp == ']') {
                (*pp)++;
            } else {
                for (;;) {
                    if (out_sym->num_offsets >= DW8_MEM_SCAN_MAX_OFFSETS) return 0;
                    int64_t ov = 0;
                    if (!js_parse_i64_or_hex_str(pp, &ov) ||
                        ov < -2147483648LL || ov > 2147483647LL) {
                        return 0;
                    }
                    out_sym->offsets[out_sym->num_offsets++] = (int32_t)ov;
                    js_skip_ws(pp);
                    if (**pp == ',') { (*pp)++; continue; }
                    if (**pp == ']') { (*pp)++; break; }
                    return 0;
                }
            }
        } else if (strcmp(key, "signed") == 0) {
            if (!js_parse_bool(pp, &out_sym->is_signed)) return 0;
        } else if (strcmp(key, "float") == 0) {
            if (!js_parse_bool(pp, &out_sym->is_float)) return 0;
        } else {
            if (!js_skip_value(pp)) return 0;
        }

        js_skip_ws(pp);
        if (**pp == ',') { (*pp)++; continue; }
        if (**pp == '}') { (*pp)++; break; }
        return 0;
    }

    return (has_name && has_base && has_width) ? 1 : 0;
}

int dw8_mem_scan_parse_symbols_json_str(dw8_mem_scan_symbol_table_t *tbl,
                                        const char *json_text) {
    if (!tbl || !json_text) return -1;
    dw8_mem_scan_symbol_table_t tmp;
    dw8_mem_scan_symtab_init(&tmp);

    const char *p = json_text;
    js_skip_ws(&p);
    if (*p != '{') return -1;
    p++;

    int saw_symbols = 0;
    js_skip_ws(&p);
    if (*p == '}') return -1;

    for (;;) {
        char key[64];
        if (!js_parse_string(&p, key, sizeof(key))) return -1;
        js_skip_ws(&p);
        if (*p != ':') return -1;
        p++;

        if (strcmp(key, "schema_version") == 0) {
            if (!js_parse_string(&p, tmp.schema_version, sizeof(tmp.schema_version))) return -1;
        } else if (strcmp(key, "image_base") == 0) {
            int64_t ib = 0;
            if (!js_parse_i64_or_hex_str(&p, &ib) || ib != (int64_t)DW8_MEM_SCAN_IMAGE_BASE) {
                return -1;
            }
            tmp.image_base = (uint32_t)ib;
        } else if (strcmp(key, "symbols") == 0) {
            js_skip_ws(&p);
            if (*p != '[') return -1;
            p++;
            saw_symbols = 1;
            js_skip_ws(&p);
            if (*p == ']') {
                p++;
            } else {
                for (;;) {
                    dw8_guest_symbol_t sym;
                    if (!js_parse_symbol_obj(&p, &sym)) return -1;
                    if (dw8_mem_scan_symtab_add(&tmp, &sym) != 0) return -1;
                    js_skip_ws(&p);
                    if (*p == ',') { p++; continue; }
                    if (*p == ']') { p++; break; }
                    return -1;
                }
            }
        } else {
            if (!js_skip_value(&p)) return -1;
        }

        js_skip_ws(&p);
        if (*p == ',') { p++; continue; }
        if (*p == '}') { p++; break; }
        return -1;
    }

    js_skip_ws(&p);
    if (*p != '\0' || !saw_symbols) return -1;
    *tbl = tmp;
    return 0;
}

int dw8_mem_scan_import_symbols_json(dw8_mem_scan_symbol_table_t *tbl,
                                     const char *json_path) {
    if (!tbl || !json_path || !json_path[0]) return -1;
    FILE *fp = fopen(json_path, "rb");
    if (!fp) return -1;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return -1; }
    long sz = ftell(fp);
    if (sz <= 0 || sz > 2097152L) { fclose(fp); return -1; }
    if (fseek(fp, 0, SEEK_SET) != 0) { fclose(fp); return -1; }
    char *buf = (char *)malloc((size_t)sz + 1u);
    if (!buf) { fclose(fp); return -1; }
    size_t got = fread(buf, 1u, (size_t)sz, fp);
    fclose(fp);
    buf[got] = '\0';
    int rc = dw8_mem_scan_parse_symbols_json_str(tbl, buf);
    free(buf);
    return rc;
}

/* ============================================================================
 * 6. Live Frame-Driven `--mem-scan` Script Engine (Empirical Host Discovery)
 * ============================================================================ */

#define DW8_MS_MAX_CMDS  128u
#define DW8_MS_MAX_SNAPS 16u

typedef enum {
    DW8_MS_CMD_SNAP = 1,
    DW8_MS_CMD_SNAP_FREE,
    DW8_MS_CMD_CANDS_RESET,
    DW8_MS_CMD_CANDS_FILTER,
    DW8_MS_CMD_CANDS_PRINT,
    DW8_MS_CMD_CANDS_CLEAR,
    DW8_MS_CMD_CHAINS,
    DW8_MS_CMD_PEEK,
    DW8_MS_CMD_PEEK_PTR,
    DW8_MS_CMD_POKE,
    DW8_MS_CMD_SYMS_WATCH
} dw8_ms_cmd_kind_t;

typedef struct {
    uint32_t          frame;
    dw8_ms_cmd_kind_t kind;
    char              arg0[128];
    char              arg1[128];
    uint32_t          u0;
    uint32_t          u1;
    uint32_t          u2;
    int               done;
} dw8_ms_cmd_t;

typedef struct {
    char                    tag[32];
    int                     used;
    dw8_mem_scan_snapshot_t snap;
} dw8_ms_named_snap_t;

static dw8_ms_cmd_t                g_ms_cmds[DW8_MS_MAX_CMDS];
static size_t                      g_ms_cmd_count = 0u;
static int                         g_ms_env_checked = 0;
static dw8_ms_named_snap_t         g_ms_snaps[DW8_MS_MAX_SNAPS];
static dw8_mem_scan_candidates_t   g_ms_cands;
static dw8_mem_scan_symbol_table_t g_ms_watch_tbl;
static int                         g_ms_watch_loaded = 0;
static int                         g_ms_atexit_registered = 0;
static char                        g_ms_watch_path[256] = "";

static int parse_op_name(const char *s, dw8_mem_scan_op_t *out) {
    if (!s || !s[0] || strcasecmp(s, "any") == 0)       { *out = DW8_MEM_SCAN_OP_ANY; return 1; }
    if (strcasecmp(s, "eq") == 0)                       { *out = DW8_MEM_SCAN_OP_EQ; return 1; }
    if (strcasecmp(s, "ne") == 0)                       { *out = DW8_MEM_SCAN_OP_NE; return 1; }
    if (strcasecmp(s, "range") == 0)                    { *out = DW8_MEM_SCAN_OP_RANGE; return 1; }
    if (strcasecmp(s, "changed") == 0)                  { *out = DW8_MEM_SCAN_OP_CHANGED; return 1; }
    if (strcasecmp(s, "unchanged") == 0)                { *out = DW8_MEM_SCAN_OP_UNCHANGED; return 1; }
    if (strcasecmp(s, "inc") == 0)                      { *out = DW8_MEM_SCAN_OP_INC; return 1; }
    if (strcasecmp(s, "dec") == 0)                      { *out = DW8_MEM_SCAN_OP_DEC; return 1; }
    if (strcasecmp(s, "inc_by") == 0)                   { *out = DW8_MEM_SCAN_OP_INC_BY; return 1; }
    if (strcasecmp(s, "dec_by") == 0)                   { *out = DW8_MEM_SCAN_OP_DEC_BY; return 1; }
    return 0;
}

static dw8_ms_named_snap_t *find_or_alloc_snap(const char *tag, int alloc_new) {
    for (size_t i = 0u; i < DW8_MS_MAX_SNAPS; ++i) {
        if (g_ms_snaps[i].used && strcmp(g_ms_snaps[i].tag, tag) == 0) {
            return &g_ms_snaps[i];
        }
    }
    if (!alloc_new) return NULL;
    for (size_t i = 0u; i < DW8_MS_MAX_SNAPS; ++i) {
        if (!g_ms_snaps[i].used) {
            g_ms_snaps[i].used = 1;
            snprintf(g_ms_snaps[i].tag, sizeof(g_ms_snaps[i].tag), "%s", tag);
            dw8_mem_scan_snapshot_init(&g_ms_snaps[i].snap);
            return &g_ms_snaps[i];
        }
    }
    return NULL;
}

static int split_colon_fields(char *line, char *fields[], int max_fields) {
    int n = 0;
    char *p = line;
    while (n < max_fields) {
        fields[n++] = p;
        char *c = strchr(p, ':');
        if (!c) break;
        *c = '\0';
        p = c + 1;
    }
    return n;
}

static int parse_u32_tok(const char *s, uint32_t *out) {
    if (!s || !s[0]) return 0;
    char *endp = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &endp, 0);
    if (errno != 0 || !endp || *endp != '\0') return 0;
    *out = (uint32_t)v;
    return 1;
}

int dw8_mem_scan_configure_script(const char *script_or_path) {
    g_ms_env_checked = 1;
    if (!script_or_path || !script_or_path[0]) return 0;

    char *heap_buf = NULL;
    const char *src = script_or_path;
    struct stat st;
    if (src[0] == '@' || (stat(src, &st) == 0 && S_ISREG(st.st_mode))) {
        const char *path = (src[0] == '@') ? (src + 1) : src;
        FILE *fp = fopen(path, "rb");
        if (!fp) {
            fprintf(stderr, "[mem-scan] ERROR: cannot open '%s': %s\n", path, strerror(errno));
            return 2;
        }
        if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return 2; }
        long sz = ftell(fp);
        if (sz < 0 || sz > 262144L || fseek(fp, 0, SEEK_SET) != 0) { fclose(fp); return 2; }
        heap_buf = (char *)malloc((size_t)sz + 1u);
        if (!heap_buf) { fclose(fp); return 2; }
        size_t got = (sz > 0) ? fread(heap_buf, 1u, (size_t)sz, fp) : 0u;
        fclose(fp);
        heap_buf[got] = '\0';
        src = heap_buf;
    }

    char *work = strdup(src);
    free(heap_buf);
    if (!work) return 2;

    char *saveptr = NULL;
    for (char *tok = strtok_r(work, ";\n", &saveptr); tok; tok = strtok_r(NULL, ";\n", &saveptr)) {
        while (isspace((unsigned char)*tok)) tok++;
        char *end = tok + strlen(tok);
        while (end > tok && isspace((unsigned char)end[-1])) *--end = '\0';
        if (!tok[0] || tok[0] == '#') continue;

        if (g_ms_cmd_count >= DW8_MS_MAX_CMDS) {
            fprintf(stderr, "[mem-scan] ERROR: too many commands (max %u)\n", DW8_MS_MAX_CMDS);
            free(work);
            return 2;
        }

        char *f[8] = {0};
        int nf = split_colon_fields(tok, f, 8);
        uint32_t frame = 0u;
        if (nf < 2 || !parse_u32_tok(f[0], &frame)) {
            fprintf(stderr, "[mem-scan] ERROR: bad command '%s'\n", tok);
            free(work);
            return 2;
        }

        dw8_ms_cmd_t cmd;
        memset(&cmd, 0, sizeof(cmd));
        cmd.frame = frame;

        if (strcasecmp(f[1], "snap") == 0 && nf >= 3) {
            cmd.kind = DW8_MS_CMD_SNAP;
            snprintf(cmd.arg0, sizeof(cmd.arg0), "%s", f[2]);
            cmd.u0 = (nf >= 4 && strcasecmp(f[3], "all") == 0)
                         ? DW8_MEM_SCAN_REGION_ALL_SAFE
                         : (nf >= 4 && strcasecmp(f[3], "heap") == 0)
                               ? (DW8_MEM_SCAN_REGION_DATA_BSS | DW8_MEM_SCAN_REGION_HEAP_TLSF)
                               : DW8_MEM_SCAN_REGION_DATA_BSS;
        } else if (strcasecmp(f[1], "snap_free") == 0 && nf >= 3) {
            cmd.kind = DW8_MS_CMD_SNAP_FREE;
            snprintf(cmd.arg0, sizeof(cmd.arg0), "%s", f[2]);
        } else if (strcasecmp(f[1], "cands_reset") == 0 && nf >= 4) {
            cmd.kind = DW8_MS_CMD_CANDS_RESET;
            if (!parse_u32_tok(f[2], &cmd.u0)) { free(work); return 2; }
            snprintf(cmd.arg0, sizeof(cmd.arg0), "%s", f[3]);
            snprintf(cmd.arg1, sizeof(cmd.arg1), "%s", (nf >= 5) ? f[4] : "any");
            if (nf >= 6 && !parse_u32_tok(f[5], &cmd.u1)) { free(work); return 2; }
            if (nf >= 7 && !parse_u32_tok(f[6], &cmd.u2)) { free(work); return 2; }
        } else if (strcasecmp(f[1], "cands_filter") == 0 && nf >= 4) {
            cmd.kind = DW8_MS_CMD_CANDS_FILTER;
            snprintf(cmd.arg0, sizeof(cmd.arg0), "%s", f[2]); /* op */
            snprintf(cmd.arg1, sizeof(cmd.arg1), "%s", f[3]); /* snap tag */
            if (nf >= 5 && !parse_u32_tok(f[4], &cmd.u0)) { free(work); return 2; }
            if (nf >= 6 && !parse_u32_tok(f[5], &cmd.u1)) { free(work); return 2; }
        } else if (strcasecmp(f[1], "cands_print") == 0) {
            cmd.kind = DW8_MS_CMD_CANDS_PRINT;
            cmd.u0 = 40u;
            if (nf >= 3 && !parse_u32_tok(f[2], &cmd.u0)) { free(work); return 2; }
            snprintf(cmd.arg0, sizeof(cmd.arg0), "%s", (nf >= 4) ? f[3] : "cands");
        } else if (strcasecmp(f[1], "cands_clear") == 0) {
            cmd.kind = DW8_MS_CMD_CANDS_CLEAR;
        } else if (strcasecmp(f[1], "chains") == 0 && nf >= 4) {
            cmd.kind = DW8_MS_CMD_CHAINS;
            snprintf(cmd.arg0, sizeof(cmd.arg0), "%s", f[2]); /* snap tag */
            if (!parse_u32_tok(f[3], &cmd.u0)) { free(work); return 2; }
            cmd.u1 = 0x1000u;
            cmd.u2 = 2u;
            if (nf >= 5 && !parse_u32_tok(f[4], &cmd.u1)) { free(work); return 2; }
            if (nf >= 6 && !parse_u32_tok(f[5], &cmd.u2)) { free(work); return 2; }
        } else if (strcasecmp(f[1], "peek") == 0 && nf >= 4) {
            cmd.kind = DW8_MS_CMD_PEEK;
            if (!parse_u32_tok(f[2], &cmd.u0) || !parse_u32_tok(f[3], &cmd.u1)) {
                free(work);
                return 2;
            }
            snprintf(cmd.arg0, sizeof(cmd.arg0), "%s", (nf >= 5) ? f[4] : "peek");
        } else if (strcasecmp(f[1], "peek_ptr") == 0 && nf >= 5) {
            /* frame:peek_ptr:root_va:off1_or_chain:len[:label]
             * arg1 holds "+"-separated hex offsets e.g. "0x755C+0x0" or "0x0" */
            cmd.kind = DW8_MS_CMD_PEEK_PTR;
            if (!parse_u32_tok(f[2], &cmd.u0) || !parse_u32_tok(f[4], &cmd.u1)) {
                free(work);
                return 2;
            }
            snprintf(cmd.arg1, sizeof(cmd.arg1), "%s", f[3]);
            snprintf(cmd.arg0, sizeof(cmd.arg0), "%s", (nf >= 6) ? f[5] : "peek_ptr");
        } else if (strcasecmp(f[1], "poke") == 0 && nf >= 5) {
            cmd.kind = DW8_MS_CMD_POKE;
            if (!parse_u32_tok(f[2], &cmd.u0) ||
                !parse_u32_tok(f[3], &cmd.u1) ||
                !parse_u32_tok(f[4], &cmd.u2)) {
                free(work);
                return 2;
            }
        } else if (strcasecmp(f[1], "syms_watch") == 0 && nf >= 3) {
            cmd.kind = DW8_MS_CMD_SYMS_WATCH;
            snprintf(cmd.arg0, sizeof(cmd.arg0), "%s", f[2]);
        } else {
            fprintf(stderr, "[mem-scan] ERROR: unknown command '%s'\n", f[1]);
            free(work);
            return 2;
        }

        g_ms_cmds[g_ms_cmd_count++] = cmd;
    }

    free(work);
    if (!g_ms_atexit_registered) {
        g_ms_atexit_registered = 1;
        atexit(dw8_mem_scan_shutdown);
    }
    fprintf(stderr, "[mem-scan] Configured %zu frame commands\n", g_ms_cmd_count);
    return 0;
}

void dw8_mem_scan_on_tick(uint32_t frame) {
    if (!g_ms_env_checked) {
        g_ms_env_checked = 1;
        const char *env_ms = getenv("DW8_MEM_SCAN_SCRIPT");
        if (env_ms && env_ms[0]) {
            if (dw8_mem_scan_configure_script(env_ms) != 0) {
                exit(2);
            }
        }
    }
    if (g_ms_cmd_count == 0u) return;

    for (size_t i = 0u; i < g_ms_cmd_count; ++i) {
        dw8_ms_cmd_t *c = &g_ms_cmds[i];
        if (c->done || c->frame != frame) continue;
        c->done = 1;

        if (c->kind == DW8_MS_CMD_SNAP) {
            dw8_ms_named_snap_t *ns = find_or_alloc_snap(c->arg0, 1);
            if (!ns || dw8_mem_scan_snapshot_capture(&ns->snap, c->u0, frame) != 0) {
                fprintf(stderr, "[mem-scan] frame=%u snap='%s' FAILED\n", frame, c->arg0);
            } else {
                fprintf(stderr, "[mem-scan] frame=%u snap='%s' spans=%zu bytes=%zu\n",
                        frame, c->arg0, ns->snap.span_count, ns->snap.data_len);
            }
        } else if (c->kind == DW8_MS_CMD_SNAP_FREE) {
            if (strcasecmp(c->arg0, "all") == 0) {
                for (size_t s = 0u; s < DW8_MS_MAX_SNAPS; ++s) {
                    if (g_ms_snaps[s].used) {
                        dw8_mem_scan_snapshot_free(&g_ms_snaps[s].snap);
                        g_ms_snaps[s].used = 0;
                        g_ms_snaps[s].tag[0] = '\0';
                    }
                }
            } else {
                dw8_ms_named_snap_t *ns = find_or_alloc_snap(c->arg0, 0);
                if (ns) {
                    dw8_mem_scan_snapshot_free(&ns->snap);
                    ns->used = 0;
                    ns->tag[0] = '\0';
                }
            }
        } else if (c->kind == DW8_MS_CMD_CANDS_RESET) {
            dw8_ms_named_snap_t *ns = find_or_alloc_snap(c->arg0, 0);
            dw8_mem_scan_op_t op = DW8_MEM_SCAN_OP_ANY;
            if (!ns || !parse_op_name(c->arg1, &op) ||
                dw8_mem_scan_candidates_seed(&g_ms_cands, &ns->snap, c->u0, c->u0, op, c->u1, c->u2) != 0) {
                fprintf(stderr, "[mem-scan] frame=%u cands_reset FAILED\n", frame);
            } else {
                fprintf(stderr, "[mem-scan] frame=%u cands_reset width=%u snap='%s' op=%s count=%zu\n",
                        frame, c->u0, c->arg0, c->arg1, g_ms_cands.count);
            }
        } else if (c->kind == DW8_MS_CMD_CANDS_FILTER) {
            dw8_mem_scan_op_t op = DW8_MEM_SCAN_OP_ANY;
            dw8_ms_named_snap_t *ns = find_or_alloc_snap(c->arg1, 0);
            if (!ns || !parse_op_name(c->arg0, &op) ||
                dw8_mem_scan_candidates_filter(&g_ms_cands, &ns->snap, op, c->u0, c->u1) != 0) {
                fprintf(stderr, "[mem-scan] frame=%u cands_filter FAILED\n", frame);
            } else {
                fprintf(stderr, "[mem-scan] frame=%u cands_filter op=%s snap='%s' imm=%u count=%zu\n",
                        frame, c->arg0, c->arg1, c->u0, g_ms_cands.count);
            }
        } else if (c->kind == DW8_MS_CMD_CANDS_PRINT) {
            size_t lim = (c->u0 < g_ms_cands.count) ? (size_t)c->u0 : g_ms_cands.count;
            fprintf(stderr, "[mem-scan] frame=%u tag='%s' printing %zu/%zu candidates (w=%u):\n",
                    frame, c->arg0, lim, g_ms_cands.count, g_ms_cands.width);
            for (size_t k = 0u; k < lim; ++k) {
                const dw8_mem_scan_cand_entry_t *e = &g_ms_cands.items[k];
                fprintf(stderr, "  [cand %zu] va=0x%08X first=%u(0x%X) prev=%u(0x%X) cur=%u(0x%X)\n",
                        k, e->va, e->first_val, e->first_val, e->prev_val, e->prev_val, e->cur_val, e->cur_val);
            }
        } else if (c->kind == DW8_MS_CMD_CANDS_CLEAR) {
            dw8_mem_scan_candidates_free(&g_ms_cands);
        } else if (c->kind == DW8_MS_CMD_CHAINS) {
            dw8_ms_named_snap_t *ns = find_or_alloc_snap(c->arg0, 0);
            if (ns) {
                dw8_guest_symbol_t chains[24];
                size_t n = dw8_mem_scan_find_pointer_chains(&ns->snap, c->u0, c->u1, c->u2, chains, 24u);
                fprintf(stderr, "[mem-scan] frame=%u chains->0x%08X found=%zu:\n", frame, c->u0, n);
                for (size_t k = 0u; k < n; ++k) {
                    if (chains[k].num_offsets == 1u) {
                        fprintf(stderr, "  [chain %zu] *(u32*)0x%08X + 0x%X\n",
                                k, chains[k].base_va, (unsigned)chains[k].offsets[0]);
                    } else if (chains[k].num_offsets == 2u) {
                        fprintf(stderr, "  [chain %zu] *(*(u32*)0x%08X + 0x%X) + 0x%X\n",
                                k, chains[k].base_va,
                                (unsigned)chains[k].offsets[0],
                                (unsigned)chains[k].offsets[1]);
                    }
                }
            }
        } else if (c->kind == DW8_MS_CMD_PEEK) {
            uint32_t base = c->u0;
            uint32_t len  = (c->u1 > 512u) ? 512u : c->u1;
            fprintf(stderr, "[mem-scan] frame=%u peek '%s' va=0x%08X len=%u:\n",
                    frame, c->arg0, base, len);
            for (uint32_t off = 0u; off < len; off += 16u) {
                fprintf(stderr, "  0x%08X:", base + off);
                for (uint32_t b = 0u; b < 16u && (off + b) < len; b += 4u) {
                    uint32_t v = 0u;
                    if (dw8_mem_scan_safe_read(base + off + b, 4u, &v)) {
                        fprintf(stderr, " %08X", v);
                    } else {
                        fprintf(stderr, " ????????");
                    }
                }
                fprintf(stderr, "\n");
            }
        } else if (c->kind == DW8_MS_CMD_PEEK_PTR) {
            dw8_guest_symbol_t sym;
            memset(&sym, 0, sizeof(sym));
            snprintf(sym.name, sizeof(sym.name), "%s", c->arg0);
            sym.base_va = c->u0;
            sym.width = 4u;
            char chain_copy[128];
            snprintf(chain_copy, sizeof(chain_copy), "%s", c->arg1);
            char *sp = NULL;
            for (char *ot = strtok_r(chain_copy, "+", &sp);
                 ot && sym.num_offsets < DW8_MEM_SCAN_MAX_OFFSETS;
                 ot = strtok_r(NULL, "+", &sp)) {
                sym.offsets[sym.num_offsets++] = (int32_t)strtol(ot, NULL, 0);
            }
            uint32_t base = 0u;
            uint32_t len = (c->u1 > 1024u) ? 1024u : c->u1;
            if (!dw8_mem_scan_resolve_chain(&sym, &base)) {
                fprintf(stderr, "[mem-scan] frame=%u peek_ptr '%s' (root=0x%08X + %s) UNRESOLVED\n",
                        frame, c->arg0, c->u0, c->arg1);
            } else {
                fprintf(stderr, "[mem-scan] frame=%u peek_ptr '%s' -> va=0x%08X len=%u:\n",
                        frame, c->arg0, base, len);
                for (uint32_t off = 0u; off < len; off += 16u) {
                    fprintf(stderr, "  +0x%03X (0x%08X):", off, base + off);
                    for (uint32_t b = 0u; b < 16u && (off + b) < len; b += 4u) {
                        uint32_t v = 0u;
                        if (dw8_mem_scan_safe_read(base + off + b, 4u, &v)) {
                            fprintf(stderr, " %08X", v);
                        } else {
                            fprintf(stderr, " ????????");
                        }
                    }
                    fprintf(stderr, "\n");
                }
            }
        } else if (c->kind == DW8_MS_CMD_POKE) {
            int ok = dw8_mem_scan_safe_write(c->u0, c->u1, c->u2);
            fprintf(stderr, "[mem-scan] frame=%u poke va=0x%08X w=%u val=%u(0x%X) -> %s\n",
                    frame, c->u0, c->u1, c->u2, c->u2, ok ? "OK" : "REJECTED");
        } else if (c->kind == DW8_MS_CMD_SYMS_WATCH) {
            if (!g_ms_watch_loaded || strcmp(g_ms_watch_path, c->arg0) != 0) {
                if (dw8_mem_scan_import_symbols_json(&g_ms_watch_tbl, c->arg0) == 0) {
                    g_ms_watch_loaded = 1;
                    snprintf(g_ms_watch_path, sizeof(g_ms_watch_path), "%s", c->arg0);
                } else {
                    fprintf(stderr, "[mem-scan] frame=%u syms_watch FAILED loading '%s'\n",
                            frame, c->arg0);
                    continue;
                }
            }
            fprintf(stderr, "[mem-scan] frame=%u syms_watch (%zu symbols):\n",
                    frame, g_ms_watch_tbl.count);
            for (size_t k = 0u; k < g_ms_watch_tbl.count; ++k) {
                const dw8_guest_symbol_t *s = &g_ms_watch_tbl.symbols[k];
                uint32_t eff = 0u, val = 0u;
                if (dw8_mem_scan_resolve_chain(s, &eff) &&
                    dw8_mem_scan_safe_read(eff, s->width, &val)) {
                    fprintf(stderr, "  %-24s eff=0x%08X val=%u (0x%X)\n",
                            s->name, eff, val, val);
                } else {
                    fprintf(stderr, "  %-24s <unresolved>\n", s->name);
                }
            }
        }
    }
}

void dw8_mem_scan_shutdown(void) {
    for (size_t i = 0u; i < DW8_MS_MAX_SNAPS; ++i) {
        if (g_ms_snaps[i].used) {
            dw8_mem_scan_snapshot_free(&g_ms_snaps[i].snap);
            g_ms_snaps[i].used = 0;
            g_ms_snaps[i].tag[0] = '\0';
        }
    }
    dw8_mem_scan_candidates_free(&g_ms_cands);
    memset(g_ms_cmds, 0, sizeof(g_ms_cmds));
    g_ms_cmd_count = 0u;
    g_ms_env_checked = 0;
    g_ms_watch_loaded = 0;
    g_ms_watch_path[0] = '\0';
}

#endif /* DW8_TEST_AUTOMATION */
