/*
 * runtime/core/mem.c
 *
 * Implements the flat 4 GiB guest virtual address window, strict <0x80000000
 * governance, demand-committed 2 MiB THP pages, TIB/stack allocators, COM
 * arena, O(1) TLSF general heap (0x10000000..0x58000000, 1,152 MiB), and
 * 640 MiB streaming isolation pool (0x58000000..0x80000000).
 */
#define _GNU_SOURCE
#include "mem.h"
#include "../sim/y700_sim.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MADV_HUGEPAGE
#define MADV_HUGEPAGE 14
#endif

/* Defined for cpu.h */
uint8_t *g_dw8_mem_base = NULL;
uint32_t g_image_delta  = 0;

/* Internal allocator state */
#define DW8_TIB_FREELIST_CAP   256u
#define DW8_STACK_FREELIST_CAP 128u

typedef struct {
    uint32_t bottom;
    uint32_t size;
    uint32_t top;
} dw8_free_stack_t;

typedef struct {
    uint32_t bottom;
    uint32_t hbuf;
} dw8_heap_stack_t;

static pthread_mutex_t  g_mem_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t         g_tib_cursor   = DW8_TIB_BASE;
static uint32_t         g_tib_freelist[DW8_TIB_FREELIST_CAP];
static uint32_t         g_tib_free_cnt = 0u;
static uint32_t         g_stack_cursor = DW8_STACK_END;
static dw8_free_stack_t g_stack_freelist[DW8_STACK_FREELIST_CAP];
static uint32_t         g_stack_free_cnt = 0u;
static dw8_heap_stack_t g_heap_stacks[DW8_STACK_FREELIST_CAP];
static uint32_t         g_heap_stack_cnt = 0u;
static pthread_mutex_t  g_com_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t         g_com_cursor   = DW8_COM_ARENA_BASE;
static uint32_t         g_com_committed = DW8_COM_ARENA_BASE;

#define DW8_COM_SLAB_CLASSES      3u /* 16 B, 32 B, 64 B */
#define DW8_COM_FALLBACK_INIT_CAP 256u
typedef struct dw8_com_slab_node {
    uint32_t next_va;
} dw8_com_slab_node_t;

typedef struct {
    uint32_t va;   /* 0 = empty, 0xFFFFFFFFu = tombstone */
    uint32_t size; /* aligned allocation size */
} dw8_com_fb_entry_t;

static uint32_t            g_com_slab_free[DW8_COM_SLAB_CLASSES] = { 0u, 0u, 0u };
static uint64_t            g_com_slab_allocs[DW8_COM_SLAB_CLASSES] = { 0u, 0u, 0u };
static uint64_t            g_com_slab_reused[DW8_COM_SLAB_CLASSES] = { 0u, 0u, 0u };
static uint64_t            g_com_slab_frees[DW8_COM_SLAB_CLASSES] = { 0u, 0u, 0u };
static uint64_t            g_com_arena_allocs = 0u;
static uint64_t            g_com_fb_allocs = 0u;
static uint64_t            g_com_fb_frees = 0u;
static dw8_com_fb_entry_t *g_com_fb_tab = NULL;
static uint32_t            g_com_fb_cap = 0u;
static uint32_t            g_com_fb_count = 0u;
static uint32_t            g_com_fb_used = 0u; /* count + tombstones */
static int                 g_com_force_fallback_test = 0;

static inline int com_size_to_class(uint32_t size) {
    if (size <= 16u) return 0;
    if (size <= 32u) return 1;
    if (size <= 64u) return 2;
    return -1;
}

static inline uint32_t com_class_size(int cls) {
    return (cls == 0) ? 16u : ((cls == 1) ? 32u : 64u);
}

static inline uint32_t com_fb_hash(uint32_t va) {
    va ^= va >> 16;
    va *= 0x7FEB352Du;
    va ^= va >> 15;
    va *= 0x846CA68Bu;
    va ^= va >> 16;
    return va;
}

static int com_fb_rehash_locked(uint32_t new_cap) {
    dw8_com_fb_entry_t *ntab = (dw8_com_fb_entry_t *)calloc(new_cap, sizeof(*ntab));
    if (!ntab) return -1;
    uint32_t mask = new_cap - 1u;
    uint32_t ncount = 0u;
    if (g_com_fb_tab) {
        for (uint32_t i = 0u; i < g_com_fb_cap; ++i) {
            uint32_t va = g_com_fb_tab[i].va;
            if (va != 0u && va != 0xFFFFFFFFu) {
                uint32_t idx = com_fb_hash(va) & mask;
                while (ntab[idx].va != 0u) idx = (idx + 1u) & mask;
                ntab[idx] = g_com_fb_tab[i];
                ncount++;
            }
        }
        free(g_com_fb_tab);
    }
    g_com_fb_tab = ntab;
    g_com_fb_cap = new_cap;
    g_com_fb_count = ncount;
    g_com_fb_used = ncount;
    return 0;
}

static int com_fb_insert_locked(uint32_t va, uint32_t size) {
    if (va == 0u || va == 0xFFFFFFFFu) return -1;
    if (!g_com_fb_tab || (g_com_fb_used + 1u) * 4u >= g_com_fb_cap * 3u) {
        uint32_t ncap = g_com_fb_cap ? g_com_fb_cap : DW8_COM_FALLBACK_INIT_CAP;
        if (g_com_fb_count * 2u >= ncap) ncap *= 2u;
        if (com_fb_rehash_locked(ncap) != 0) return -1;
    }
    uint32_t mask = g_com_fb_cap - 1u;
    uint32_t idx = com_fb_hash(va) & mask;
    uint32_t first_tomb = g_com_fb_cap;
    for (;;) {
        uint32_t cur = g_com_fb_tab[idx].va;
        if (cur == va) {
            g_com_fb_tab[idx].size = size;
            return 0;
        }
        if (cur == 0xFFFFFFFFu) {
            if (first_tomb == g_com_fb_cap) first_tomb = idx;
        } else if (cur == 0u) {
            uint32_t dst = (first_tomb != g_com_fb_cap) ? first_tomb : idx;
            if (first_tomb == g_com_fb_cap) g_com_fb_used++;
            g_com_fb_tab[dst].va = va;
            g_com_fb_tab[dst].size = size;
            g_com_fb_count++;
            return 0;
        }
        idx = (idx + 1u) & mask;
    }
}

static int com_fb_find_locked(uint32_t va, uint32_t *out_size) {
    if (!g_com_fb_tab || g_com_fb_count == 0u || va == 0u || va == 0xFFFFFFFFu) return 0;
    uint32_t mask = g_com_fb_cap - 1u;
    uint32_t idx = com_fb_hash(va) & mask;
    for (uint32_t probe = 0u; probe < g_com_fb_cap; ++probe) {
        uint32_t cur = g_com_fb_tab[idx].va;
        if (cur == va) {
            if (out_size) *out_size = g_com_fb_tab[idx].size;
            return 1;
        }
        if (cur == 0u) return 0;
        idx = (idx + 1u) & mask;
    }
    return 0;
}

static int com_fb_remove_locked(uint32_t va, uint32_t *out_size) {
    if (!g_com_fb_tab || g_com_fb_count == 0u || va == 0u || va == 0xFFFFFFFFu) return 0;
    uint32_t mask = g_com_fb_cap - 1u;
    uint32_t idx = com_fb_hash(va) & mask;
    for (uint32_t probe = 0u; probe < g_com_fb_cap; ++probe) {
        uint32_t cur = g_com_fb_tab[idx].va;
        if (cur == va) {
            if (out_size) *out_size = g_com_fb_tab[idx].size;
            g_com_fb_tab[idx].va = 0xFFFFFFFFu;
            g_com_fb_tab[idx].size = 0u;
            g_com_fb_count--;
            return 1;
        }
        if (cur == 0u) return 0;
        idx = (idx + 1u) & mask;
    }
    return 0;
}

static void com_state_reset_locked(void) {
    g_com_cursor = DW8_COM_ARENA_BASE;
    g_com_committed = DW8_COM_ARENA_BASE;
    for (uint32_t i = 0u; i < DW8_COM_SLAB_CLASSES; ++i) {
        g_com_slab_free[i] = 0u;
        g_com_slab_allocs[i] = 0u;
        g_com_slab_reused[i] = 0u;
        g_com_slab_frees[i] = 0u;
    }
    g_com_arena_allocs = 0u;
    g_com_fb_allocs = 0u;
    g_com_fb_frees = 0u;
    free(g_com_fb_tab);
    g_com_fb_tab = NULL;
    g_com_fb_cap = 0u;
    g_com_fb_count = 0u;
    g_com_fb_used = 0u;
    g_com_force_fallback_test = 0;
}

/*
 * O(1) Two-Level Segregated Fit (TLSF) allocator with boundary-tag coalescing,
 * 16-byte payload alignment, 2 MiB MADV_HUGEPAGE commits, and MADV_DONTNEED.
 */
#define DW8_HEAP_MAGIC_ALLOC        0x44573848u /* "DW8H" */
#define DW8_HEAP_MAGIC_FREE         0x44573846u /* "DW8F" */
#define DW8_TLSF_FL_COUNT           26
#define DW8_TLSF_SL_COUNT           16
#define DW8_HEAP_SIZE_MASK          (~0xFu)
#define DW8_HEAP_FLAG_PREV_FREE     0x1u
#define DW8_HEAP_DONTNEED_THRESHOLD (256u * 1024u)

typedef struct {
    uint32_t magic;            /* DW8_HEAP_MAGIC_ALLOC or DW8_HEAP_MAGIC_FREE */
    uint32_t req_or_prev_free; /* ALLOC: exact req_size; FREE: prev_free hdr_va */
    uint32_t size_and_flags;   /* (block_size & ~0xF) | DW8_HEAP_FLAG_PREV_FREE */
    uint32_t next_free;        /* FREE: next_free hdr_va; ALLOC: 0 */
} dw8_heap_hdr_t;

_Static_assert(sizeof(dw8_heap_hdr_t) == 16, "dw8_heap_hdr_t must remain 16 bytes for SSE/NEON alignment");

typedef struct {
    pthread_mutex_t lock;
    uint32_t base_va;
    uint32_t end_va;
    uint32_t cursor_va;
    uint32_t committed_va;
    uint32_t fl_bitmap;
    uint16_t sl_bitmap[DW8_TLSF_FL_COUNT];
    uint32_t bins[DW8_TLSF_FL_COUNT][DW8_TLSF_SL_COUNT];
    uint32_t free_blocks;
    uint64_t free_bytes;
    uint64_t coalesce_merges;
    uint64_t dontneed_calls;
    uint64_t dontneed_bytes;
    uint64_t thp_advised_bytes;
    uint64_t rejected_2gb;
} dw8_tlsf_arena_t;

static uint32_t g_page_size = 4096u;
/* Lock-free page-commit bitmap covering [0, DW8_HEAP_END) (2 GiB / 4 KiB = 524,288 pages = 64 KiB BSS). */
#define DW8_COMMIT_PAGE_SHIFT  12u
#define DW8_COMMIT_PAGE_COUNT  (DW8_HEAP_END >> DW8_COMMIT_PAGE_SHIFT)
#define DW8_COMMIT_BITMAP_WORDS (DW8_COMMIT_PAGE_COUNT >> 6)
static uint64_t g_commit_bitmap[DW8_COMMIT_BITMAP_WORDS];
static dw8_tlsf_arena_t g_general_arena = {
    .lock    = PTHREAD_MUTEX_INITIALIZER,
    .base_va = DW8_TLSF_BASE,
    .end_va  = DW8_TLSF_END,
    .cursor_va = DW8_TLSF_BASE,
    .committed_va = DW8_TLSF_BASE,
};
static dw8_tlsf_arena_t g_stream_arena = {
    .lock    = PTHREAD_MUTEX_INITIALIZER,
    .base_va = DW8_STREAM_POOL_BASE,
    .end_va  = DW8_STREAM_POOL_END,
    .cursor_va = DW8_STREAM_POOL_BASE,
    .committed_va = DW8_STREAM_POOL_BASE,
};

static int prot_to_posix(int prot) {
    int p = 0;
    if (prot & DW8_PROT_READ)  p |= PROT_READ;
    if (prot & DW8_PROT_WRITE) p |= PROT_WRITE;
    if (prot & DW8_PROT_EXEC)  p |= PROT_EXEC;
    return p ? p : PROT_NONE;
}

static inline uint32_t align_up_u32(uint32_t v, uint32_t align) {
    return (v + (align - 1u)) & ~(align - 1u);
}

static inline void tlsf_mapping_insert(uint32_t size, int *out_fl, int *out_sl) {
    if (size < 256u) {
        *out_fl = 0;
        *out_sl = (int)((size >= 16u ? (size - 16u) : 0u) >> 4);
        return;
    }
    int fl_raw = 31 - __builtin_clz(size);
    int fl = fl_raw - 7;
    if (fl >= DW8_TLSF_FL_COUNT) fl = DW8_TLSF_FL_COUNT - 1;
    int sl = (int)((size >> (fl_raw - 4)) ^ 16u);
    *out_fl = fl;
    *out_sl = sl & (DW8_TLSF_SL_COUNT - 1);
}

static inline void tlsf_mapping_search(uint32_t size, int *out_fl, int *out_sl) {
    if (size >= 256u) {
        int fl_raw = 31 - __builtin_clz(size);
        uint32_t round = (1u << (fl_raw - 4)) - 1u;
        if (size <= UINT32_MAX - round) {
            size += round;
        }
    }
    tlsf_mapping_insert(size, out_fl, out_sl);
}

static inline void tlsf_write_footer(uint32_t hdr_va, uint32_t bsize) {
    uint32_t total_span = (uint32_t)sizeof(dw8_heap_hdr_t) + bsize;
    *(uint32_t *)DW8_PTR(hdr_va + total_span - 4u) = total_span;
}

static inline void tlsf_bin_insert(dw8_tlsf_arena_t *a, uint32_t hdr_va) {
    dw8_heap_hdr_t *hdr = (dw8_heap_hdr_t *)DW8_PTR(hdr_va);
    uint32_t bsize = hdr->size_and_flags & DW8_HEAP_SIZE_MASK;
    int fl = 0, sl = 0;
    tlsf_mapping_insert(bsize, &fl, &sl);
    uint32_t head_va = a->bins[fl][sl];

    hdr->magic = DW8_HEAP_MAGIC_FREE;
    hdr->req_or_prev_free = 0u;
    hdr->next_free = head_va;
    tlsf_write_footer(hdr_va, bsize);

    if (head_va != 0u) {
        dw8_heap_hdr_t *head = (dw8_heap_hdr_t *)DW8_PTR(head_va);
        head->req_or_prev_free = hdr_va;
    }
    a->bins[fl][sl] = hdr_va;
    a->sl_bitmap[fl] |= (uint16_t)(1u << sl);
    a->fl_bitmap |= (1u << fl);
    a->free_blocks++;
    a->free_bytes += bsize;
}

static inline void tlsf_bin_remove(dw8_tlsf_arena_t *a, uint32_t hdr_va) {
    dw8_heap_hdr_t *hdr = (dw8_heap_hdr_t *)DW8_PTR(hdr_va);
    uint32_t bsize = hdr->size_and_flags & DW8_HEAP_SIZE_MASK;
    int fl = 0, sl = 0;
    tlsf_mapping_insert(bsize, &fl, &sl);
    uint32_t prev_va = hdr->req_or_prev_free;
    uint32_t next_va = hdr->next_free;

    if (prev_va != 0u) {
        ((dw8_heap_hdr_t *)DW8_PTR(prev_va))->next_free = next_va;
    } else {
        a->bins[fl][sl] = next_va;
        if (next_va == 0u) {
            a->sl_bitmap[fl] &= (uint16_t)~(1u << sl);
            if (a->sl_bitmap[fl] == 0u) {
                a->fl_bitmap &= ~(1u << fl);
            }
        }
    }
    if (next_va != 0u) {
        ((dw8_heap_hdr_t *)DW8_PTR(next_va))->req_or_prev_free = prev_va;
    }
    hdr->req_or_prev_free = 0u;
    hdr->next_free = 0u;
    a->free_blocks--;
    a->free_bytes -= bsize;
}

static inline uint32_t tlsf_find_suitable_block(dw8_tlsf_arena_t *a, uint32_t alloc_sz) {
    /* Fast check on exact bin head first (O(1)) */
    int ex_fl = 0, ex_sl = 0;
    tlsf_mapping_insert(alloc_sz, &ex_fl, &ex_sl);
    uint32_t cand = a->bins[ex_fl][ex_sl];
    if (cand != 0u) {
        dw8_heap_hdr_t *chdr = (dw8_heap_hdr_t *)DW8_PTR(cand);
        if ((chdr->size_and_flags & DW8_HEAP_SIZE_MASK) >= alloc_sz) {
            return cand;
        }
    }

    /* Standard O(1) TLSF two-level bitmap lookup (guaranteed >= alloc_sz) */
    int fl = 0, sl = 0;
    tlsf_mapping_search(alloc_sz, &fl, &sl);
    uint32_t sl_map = (uint32_t)a->sl_bitmap[fl] & (~0u << sl);
    if (sl_map == 0u) {
        uint32_t fl_map = (fl + 1 < DW8_TLSF_FL_COUNT)
                              ? (a->fl_bitmap & (~0u << (fl + 1)))
                              : 0u;
        if (fl_map == 0u) {
            return 0u;
        }
        fl = __builtin_ctz(fl_map);
        sl_map = (uint32_t)a->sl_bitmap[fl];
    }
    sl = __builtin_ctz(sl_map);
    return a->bins[fl][sl];
}

static inline void tlsf_maybe_release_pages(dw8_tlsf_arena_t *a,
                                            uint32_t range_start,
                                            uint32_t range_end,
                                            uint32_t trigger_span,
                                            uint32_t threshold) {
    if (trigger_span < threshold || range_end <= range_start) {
        return;
    }
    uint32_t ps = g_page_size ? g_page_size : 4096u;
    uint32_t p_start = align_up_u32(range_start, ps);
    uint32_t p_end   = range_end & ~(ps - 1u);
    if (p_end > p_start) {
        size_t len = (size_t)(p_end - p_start);
        if (madvise(g_dw8_mem_base + p_start, len, MADV_DONTNEED) == 0) {
            a->dontneed_calls++;
            a->dontneed_bytes += (uint64_t)len;
        }
    }
}

static void tlsf_advise_thp_range(dw8_tlsf_arena_t *a, uint32_t start_va, uint32_t size) {
    if (!g_dw8_mem_base || size < DW8_THP_CHUNK_SIZE) return;
    uint64_t end_va = (uint64_t)start_va + (uint64_t)size;
    uint64_t p_start = ((uint64_t)start_va + (DW8_THP_CHUNK_SIZE - 1u)) & ~((uint64_t)DW8_THP_CHUNK_SIZE - 1u);
    uint64_t p_end   = end_va & ~((uint64_t)DW8_THP_CHUNK_SIZE - 1u);
    if (p_end > p_start) {
        size_t len = (size_t)(p_end - p_start);
        (void)madvise(g_dw8_mem_base + p_start, len, MADV_HUGEPAGE);
        a->thp_advised_bytes += (uint64_t)len;
    }
}

static void tlsf_arena_reset(dw8_tlsf_arena_t *a, uint32_t base_va, uint32_t end_va) {
    a->base_va           = base_va;
    a->end_va            = end_va;
    a->cursor_va         = base_va;
    a->committed_va      = base_va;
    a->fl_bitmap         = 0u;
    a->free_blocks       = 0u;
    a->free_bytes        = 0ull;
    a->coalesce_merges   = 0ull;
    a->dontneed_calls    = 0ull;
    a->dontneed_bytes    = 0ull;
    a->thp_advised_bytes = 0ull;
    a->rejected_2gb      = 0ull;
    memset(a->sl_bitmap, 0, sizeof(a->sl_bitmap));
    memset(a->bins, 0, sizeof(a->bins));
}

int dw8_mem_check_guest_range(uint64_t va, uint64_t size) {
    if (dw8_y700_sim_check_guest_addr(va, size) != 0) {
        return -1;
    }
    if (va >= (uint64_t)DW8_HEAP_END || size > (uint64_t)DW8_HEAP_END ||
        va + size > (uint64_t)DW8_HEAP_END) {
        errno = ENOMEM;
        return -1;
    }
    return 0;
}

int dw8_mem_is_committed(uint32_t va, uint32_t size) {
    if (!g_dw8_mem_base || size == 0u) return 0;
    if (dw8_mem_check_guest_range((uint64_t)va, (uint64_t)size) != 0) return 0;
    uint64_t end_excl = (uint64_t)va + (uint64_t)size;
    if (end_excl > (uint64_t)DW8_HEAP_END) return 0;
    uint32_t p_start = va >> DW8_COMMIT_PAGE_SHIFT;
    uint32_t p_end   = (uint32_t)((end_excl - 1u) >> DW8_COMMIT_PAGE_SHIFT);
    if (p_end >= DW8_COMMIT_PAGE_COUNT) return 0;

    uint32_t p = p_start;
    while (p <= p_end) {
        uint32_t word_idx = p >> 6;
        uint32_t bit_lo   = p & 63u;
        uint32_t bit_hi   = ((p_end >> 6) == word_idx) ? (p_end & 63u) : 63u;
        uint32_t width    = bit_hi - bit_lo + 1u;
        uint64_t mask     = (width == 64u) ? ~0ull : (((1ull << width) - 1ull) << bit_lo);
        uint64_t cur      = __atomic_load_n(&g_commit_bitmap[word_idx], __ATOMIC_ACQUIRE);
        if ((cur & mask) != mask) return 0;
        p = (word_idx + 1u) << 6;
    }
    return 1;
}

static void mem_commit_bitmap_update(uint64_t start_byte, uint64_t end_byte_excl, int readable) {
    if (end_byte_excl <= start_byte) return;
    uint32_t p_start = (uint32_t)(start_byte >> DW8_COMMIT_PAGE_SHIFT);
    uint32_t p_end   = (uint32_t)((end_byte_excl - 1u) >> DW8_COMMIT_PAGE_SHIFT);
    if (p_end >= DW8_COMMIT_PAGE_COUNT) p_end = DW8_COMMIT_PAGE_COUNT - 1u;

    uint32_t p = p_start;
    while (p <= p_end) {
        uint32_t word_idx = p >> 6;
        uint32_t bit_lo   = p & 63u;
        uint32_t bit_hi   = ((p_end >> 6) == word_idx) ? (p_end & 63u) : 63u;
        uint32_t width    = bit_hi - bit_lo + 1u;
        uint64_t mask     = (width == 64u) ? ~0ull : (((1ull << width) - 1ull) << bit_lo);
        if (readable) {
            __atomic_fetch_or(&g_commit_bitmap[word_idx], mask, __ATOMIC_RELEASE);
        } else {
            __atomic_fetch_and(&g_commit_bitmap[word_idx], ~mask, __ATOMIC_RELEASE);
        }
        p = (word_idx + 1u) << 6;
    }
}

int dw8_mem_init(void) {
    if (g_dw8_mem_base != NULL) {
        return 0;
    }
    long ps = sysconf(_SC_PAGESIZE);
    g_page_size = (ps > 0 && ((ps & (ps - 1)) == 0)) ? (uint32_t)ps : 4096u;

    void *base = mmap(NULL, (size_t)DW8_MEM_WINDOW_SIZE,
                      PROT_NONE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
                      -1, 0);
    if (base == MAP_FAILED) {
        fprintf(stderr, "[mem] FATAL: mmap(4 GiB) failed: %s\n", strerror(errno));
        return -1;
    }
    g_dw8_mem_base   = (uint8_t *)base;
    g_image_delta    = 0;
    g_tib_cursor     = DW8_TIB_BASE;
    g_tib_free_cnt   = 0u;
    g_stack_cursor   = DW8_STACK_END;
    g_stack_free_cnt = 0u;
    g_heap_stack_cnt = 0u;
    pthread_mutex_lock(&g_com_lock);
    com_state_reset_locked();
    pthread_mutex_unlock(&g_com_lock);
    memset(g_commit_bitmap, 0, sizeof(g_commit_bitmap));
    tlsf_arena_reset(&g_general_arena, DW8_TLSF_BASE, DW8_TLSF_END);
    tlsf_arena_reset(&g_stream_arena, DW8_STREAM_POOL_BASE, DW8_STREAM_POOL_END);
    return 0;
}

void dw8_mem_shutdown(void) {
    pthread_mutex_lock(&g_mem_lock);
    g_tib_free_cnt   = 0u;
    g_stack_free_cnt = 0u;
    g_heap_stack_cnt = 0u;
    pthread_mutex_unlock(&g_mem_lock);
    pthread_mutex_lock(&g_com_lock);
    com_state_reset_locked();
    pthread_mutex_unlock(&g_com_lock);
    if (g_dw8_mem_base != NULL) {
        munmap(g_dw8_mem_base, (size_t)DW8_MEM_WINDOW_SIZE);
        g_dw8_mem_base = NULL;
    }
    memset(g_commit_bitmap, 0, sizeof(g_commit_bitmap));
}

int dw8_mem_commit(uint32_t va, uint32_t size, int prot) {
    if (!g_dw8_mem_base || size == 0) return -1;
    uint64_t start = (uint64_t)va & ~0xFFFull;
    uint64_t end   = ((uint64_t)va + (uint64_t)size + 0xFFFull) & ~0xFFFull;
    if (dw8_mem_check_guest_range(start, end - start) != 0) {
        fprintf(stderr, "[mem] dw8_mem_commit rejected >=2GiB address: va=0x%08x size=0x%x\n", va, size);
        return -1;
    }
    if (mprotect(g_dw8_mem_base + start, (size_t)(end - start), prot_to_posix(prot)) != 0) {
        fprintf(stderr, "[mem] mprotect(0x%08llx, 0x%llx) failed: %s\n",
                (unsigned long long)start, (unsigned long long)(end - start), strerror(errno));
        return -1;
    }
    mem_commit_bitmap_update(start, end, (prot & DW8_PROT_READ) != 0);
    return 0;
}

uint32_t dw8_tib_alloc(uint32_t tid, uint32_t stack_top, uint32_t stack_bottom) {
    uint32_t va = 0u;
    int reused = 0;
    pthread_mutex_lock(&g_mem_lock);
    if (g_tib_free_cnt > 0u) {
        va = g_tib_freelist[--g_tib_free_cnt];
        reused = 1;
    } else {
        va = g_tib_cursor;
        if (va + DW8_TIB_STRIDE > DW8_TIB_END) {
            pthread_mutex_unlock(&g_mem_lock);
            fprintf(stderr, "[mem] FATAL: TIB region exhausted\n");
            return 0;
        }
        g_tib_cursor += DW8_TIB_STRIDE;
    }
    pthread_mutex_unlock(&g_mem_lock);

    if (!reused && dw8_mem_commit(va, DW8_TIB_STRIDE, DW8_PROT_RW) != 0) {
        return 0;
    }
    memset(DW8_PTR(va), 0, DW8_TIB_STRIDE);

    /* Standard Win32 NT_TIB / TEB fields */
    wr32(va + 0x00u, 0xFFFFFFFFu);    /* ExceptionList (SEH chain end) */
    wr32(va + 0x04u, stack_top);      /* StackBase (high address) */
    wr32(va + 0x08u, stack_bottom);   /* StackLimit (low address) */
    wr32(va + 0x18u, va);             /* Self pointer (FS:[0x18]) */
    wr32(va + 0x20u, (uint32_t)getpid()); /* ClientId.UniqueProcess */
    wr32(va + 0x24u, tid);            /* ClientId.UniqueThread */
    wr32(va + 0x2Cu, va + 0x100u);    /* ThreadLocalStoragePointer */
    wr32(va + 0x30u, va + 0x080u);    /* ProcessEnvironmentBlock stub */
    wr32(va + 0x34u, 0u);             /* LastErrorValue */
    return va;
}

void dw8_tib_free(uint32_t tib_va) {
    if (tib_va < DW8_TIB_BASE || tib_va >= DW8_TIB_END) return;
    if (((tib_va - DW8_TIB_BASE) % DW8_TIB_STRIDE) != 0u) return;
    pthread_mutex_lock(&g_mem_lock);
    if (g_tib_free_cnt < DW8_TIB_FREELIST_CAP) {
        g_tib_freelist[g_tib_free_cnt++] = tib_va;
    }
    pthread_mutex_unlock(&g_mem_lock);
}

uint32_t dw8_stack_alloc(uint32_t size, uint32_t *out_bottom) {
    if (size < DW8_MIN_THREAD_STACK_SIZE) size = DW8_MIN_THREAD_STACK_SIZE;
    size = align_up_u32(size, 0x1000u);
    uint32_t guard = 0x1000u;
    uint32_t total = size + guard;

    pthread_mutex_lock(&g_mem_lock);
    for (uint32_t i = 0; i < g_stack_free_cnt; ++i) {
        if (g_stack_freelist[i].size == size) {
            dw8_free_stack_t reused = g_stack_freelist[i];
            g_stack_freelist[i] = g_stack_freelist[--g_stack_free_cnt];
            pthread_mutex_unlock(&g_mem_lock);
            if (out_bottom) *out_bottom = reused.bottom;
            return reused.top;
        }
    }
    if (g_stack_cursor < DW8_STACK_BASE + total) {
        pthread_mutex_unlock(&g_mem_lock);
        uint32_t hbuf = dw8_heap_alloc(size + 0x2000u, 0);
        if (!hbuf) {
            fprintf(stderr, "[mem] FATAL: Stack region and heap fallback exhausted\n");
            return 0;
        }
        uint32_t bottom_h = align_up_u32(hbuf, 0x1000u);
        pthread_mutex_lock(&g_mem_lock);
        if (g_heap_stack_cnt < DW8_STACK_FREELIST_CAP) {
            g_heap_stacks[g_heap_stack_cnt].bottom = bottom_h;
            g_heap_stacks[g_heap_stack_cnt].hbuf   = hbuf;
            g_heap_stack_cnt++;
        } else {
            fprintf(stderr, "[mem] Warning: heap stack tracking table full (bottom=0x%08X)\n", bottom_h);
        }
        pthread_mutex_unlock(&g_mem_lock);
        if (out_bottom) *out_bottom = bottom_h;
        return bottom_h + size - 0x1000u;
    }
    uint32_t top_limit = g_stack_cursor;
    g_stack_cursor -= total;
    uint32_t bottom = g_stack_cursor + guard; /* leave guard page uncommitted */
    pthread_mutex_unlock(&g_mem_lock);

    if (dw8_mem_commit(bottom, size, DW8_PROT_RW) != 0) {
        return 0;
    }
    if (out_bottom) *out_bottom = bottom;
    /* Leave 4 KiB headroom at top of stack so e.g. main stack starts at 0x0FFFF000 */
    return top_limit - 0x1000u;
}

void dw8_stack_free(uint32_t stack_bottom, uint32_t size) {
    if (!stack_bottom) return;
    if (stack_bottom >= DW8_HEAP_BASE) {
        uint32_t hbuf = 0u;
        pthread_mutex_lock(&g_mem_lock);
        for (uint32_t i = 0; i < g_heap_stack_cnt; ++i) {
            if (g_heap_stacks[i].bottom == stack_bottom) {
                hbuf = g_heap_stacks[i].hbuf;
                g_heap_stacks[i] = g_heap_stacks[--g_heap_stack_cnt];
                break;
            }
        }
        pthread_mutex_unlock(&g_mem_lock);
        if (hbuf != 0u) {
            dw8_heap_free(hbuf);
        }
        return;
    }
    if (size < DW8_MIN_THREAD_STACK_SIZE) size = DW8_MIN_THREAD_STACK_SIZE;
    size = align_up_u32(size, 0x1000u);
    if (size >= DW8_HEAP_DONTNEED_THRESHOLD && g_dw8_mem_base != NULL) {
        (void)madvise(g_dw8_mem_base + stack_bottom, size, MADV_DONTNEED);
    }
    pthread_mutex_lock(&g_mem_lock);
    if (g_stack_free_cnt < DW8_STACK_FREELIST_CAP) {
        g_stack_freelist[g_stack_free_cnt].bottom = stack_bottom;
        g_stack_freelist[g_stack_free_cnt].size   = size;
        g_stack_freelist[g_stack_free_cnt].top    = stack_bottom + size - 0x1000u;
        g_stack_free_cnt++;
    }
    pthread_mutex_unlock(&g_mem_lock);
}

uint32_t dw8_com_alloc(uint32_t size) {
    if (size == 0u) size = 16u;
    int cls = com_size_to_class(size);
    uint32_t alloc_sz = (cls >= 0) ? com_class_size(cls) : align_up_u32(size, 16u);

    pthread_mutex_lock(&g_com_lock);
    if (__builtin_expect(g_com_force_fallback_test, 0)) {
        pthread_mutex_unlock(&g_com_lock);
        uint32_t fb_va = dw8_heap_alloc(alloc_sz, 1);
        if (fb_va != 0u) {
            pthread_mutex_lock(&g_com_lock);
            if (com_fb_insert_locked(fb_va, alloc_sz) != 0) {
                pthread_mutex_unlock(&g_com_lock);
                dw8_heap_free(fb_va);
                return 0u;
            }
            if (cls >= 0) g_com_slab_allocs[cls]++;
            g_com_fb_allocs++;
            pthread_mutex_unlock(&g_com_lock);
        }
        return fb_va;
    }

    if (cls >= 0 && g_com_slab_free[cls] != 0u) {
        uint32_t va = g_com_slab_free[cls];
        dw8_com_slab_node_t *node = (dw8_com_slab_node_t *)DW8_PTR(va);
        g_com_slab_free[cls] = node->next_va;
        g_com_slab_allocs[cls]++;
        g_com_slab_reused[cls]++;
        pthread_mutex_unlock(&g_com_lock);
        memset(DW8_PTR(va), 0, alloc_sz);
        return va;
    }

    if (g_com_cursor + alloc_sz > DW8_COM_ARENA_END ||
        g_com_cursor + alloc_sz < g_com_cursor) {
        pthread_mutex_unlock(&g_com_lock);
        /* Fallback to guest heap if COM arena ever fills, registered in g_com_fb_tab */
        uint32_t fb_va = dw8_heap_alloc(alloc_sz, 1);
        if (fb_va != 0u) {
            pthread_mutex_lock(&g_com_lock);
            if (com_fb_insert_locked(fb_va, alloc_sz) != 0) {
                pthread_mutex_unlock(&g_com_lock);
                dw8_heap_free(fb_va);
                return 0u;
            }
            if (cls >= 0) g_com_slab_allocs[cls]++;
            g_com_fb_allocs++;
            pthread_mutex_unlock(&g_com_lock);
        }
        return fb_va;
    }
    uint32_t va = g_com_cursor;
    g_com_cursor += alloc_sz;
    if (g_com_cursor > g_com_committed) {
        uint32_t new_end = align_up_u32(g_com_cursor, 0x10000u);
        if (new_end > DW8_COM_ARENA_END) new_end = DW8_COM_ARENA_END;
        if (dw8_mem_commit(g_com_committed, new_end - g_com_committed, DW8_PROT_RW) != 0) {
            g_com_cursor = va;
            pthread_mutex_unlock(&g_com_lock);
            return 0u;
        }
        g_com_committed = new_end;
    }
    if (cls >= 0) g_com_slab_allocs[cls]++;
    g_com_arena_allocs++;
    pthread_mutex_unlock(&g_com_lock);

    memset(DW8_PTR(va), 0, alloc_sz);
    return va;
}

void dw8_com_free(uint32_t va, uint32_t size) {
    if (va == 0u || (va & 15u) != 0u) return;
    if (va >= DW8_COM_ARENA_BASE && va < DW8_COM_ARENA_END) {
        int cls = com_size_to_class(size ? size : 16u);
        if (cls < 0) return;
        uint32_t sz = com_class_size(cls);
        if ((uint64_t)va + sz > DW8_COM_ARENA_END) return;
        pthread_mutex_lock(&g_com_lock);
        dw8_com_slab_node_t *node = (dw8_com_slab_node_t *)DW8_PTR(va);
        node->next_va = g_com_slab_free[cls];
        g_com_slab_free[cls] = va;
        g_com_slab_frees[cls]++;
        pthread_mutex_unlock(&g_com_lock);
        return;
    }
    uint32_t fb_sz = 0u;
    int removed = 0;
    pthread_mutex_lock(&g_com_lock);
    removed = com_fb_remove_locked(va, &fb_sz);
    if (removed) g_com_fb_frees++;
    pthread_mutex_unlock(&g_com_lock);
    if (removed) {
        (void)fb_sz;
        dw8_heap_free(va);
    }
}

int dw8_com_is_valid_ptr(uint32_t va, uint32_t min_bytes) {
    if (va == 0u || (va & 15u) != 0u) return 0;
    if (va >= DW8_COM_ARENA_BASE && (uint64_t)va + min_bytes <= DW8_COM_ARENA_END) {
        return 1;
    }
    if (va >= DW8_HEAP_BASE && va < DW8_HEAP_END) {
        uint32_t fb_sz = 0u;
        pthread_mutex_lock(&g_com_lock);
        int ok = com_fb_find_locked(va, &fb_sz);
        pthread_mutex_unlock(&g_com_lock);
        return (ok && fb_sz >= min_bytes) ? 1 : 0;
    }
    return 0;
}

void dw8_com_get_stats(dw8_com_stats_t *out) {
    if (!out) return;
    pthread_mutex_lock(&g_com_lock);
    for (uint32_t i = 0u; i < DW8_COM_SLAB_CLASSES; ++i) {
        out->slab_allocs[i] = g_com_slab_allocs[i];
        out->slab_reused[i] = g_com_slab_reused[i];
        out->slab_frees[i] = g_com_slab_frees[i];
    }
    out->arena_allocs = g_com_arena_allocs;
    out->fallback_allocs = g_com_fb_allocs;
    out->fallback_frees = g_com_fb_frees;
    out->fallback_active = g_com_fb_count;
    pthread_mutex_unlock(&g_com_lock);
}

void dw8_com_set_force_fallback_for_test(int enable) {
    pthread_mutex_lock(&g_com_lock);
    g_com_force_fallback_test = enable ? 1 : 0;
    pthread_mutex_unlock(&g_com_lock);
}

static uint32_t tlsf_arena_alloc(dw8_tlsf_arena_t *a, uint32_t size, int zero_init) {
    uint32_t max_span = a->end_va - a->base_va;
    if (DW8_UNLIKELY(size > max_span - 64u)) {
        pthread_mutex_lock(&a->lock);
        a->rejected_2gb++;
        pthread_mutex_unlock(&a->lock);
        errno = ENOMEM;
        fprintf(stderr, "[mem] Rejected >=2GiB / oversized alloc (%u bytes in [0x%08X..0x%08X))\n",
                size, a->base_va, a->end_va);
        return 0u;
    }

    uint32_t req = size;
    uint32_t alloc_sz = (size < 16u) ? 16u : align_up_u32(size, 16u);
    uint32_t hdr_size = (uint32_t)sizeof(dw8_heap_hdr_t);

    pthread_mutex_lock(&a->lock);

    /* 1. O(1) two-level bitmap lookup */
    uint32_t found_va = tlsf_find_suitable_block(a, alloc_sz);
    if (found_va != 0u) {
        tlsf_bin_remove(a, found_va);
        dw8_heap_hdr_t *hdr = (dw8_heap_hdr_t *)DW8_PTR(found_va);
        uint32_t bsize = hdr->size_and_flags & DW8_HEAP_SIZE_MASK;
        uint32_t prev_flag = hdr->size_and_flags & DW8_HEAP_FLAG_PREV_FREE;

        if (bsize - alloc_sz >= (hdr_size + 16u)) {
            uint32_t rem_va = found_va + hdr_size + alloc_sz;
            uint32_t rem_bsize = bsize - alloc_sz - hdr_size;

            hdr->magic = DW8_HEAP_MAGIC_ALLOC;
            hdr->req_or_prev_free = req;
            hdr->size_and_flags = alloc_sz | prev_flag;
            hdr->next_free = 0u;

            dw8_heap_hdr_t *rem_hdr = (dw8_heap_hdr_t *)DW8_PTR(rem_va);
            rem_hdr->size_and_flags = rem_bsize;
            tlsf_bin_insert(a, rem_va);

            uint32_t after_rem = rem_va + hdr_size + rem_bsize;
            if (after_rem < a->cursor_va) {
                ((dw8_heap_hdr_t *)DW8_PTR(after_rem))->size_and_flags |= DW8_HEAP_FLAG_PREV_FREE;
            }
        } else {
            hdr->magic = DW8_HEAP_MAGIC_ALLOC;
            hdr->req_or_prev_free = req;
            hdr->size_and_flags = bsize | prev_flag;
            hdr->next_free = 0u;

            uint32_t after_va = found_va + hdr_size + bsize;
            if (after_va < a->cursor_va) {
                ((dw8_heap_hdr_t *)DW8_PTR(after_va))->size_and_flags &= ~DW8_HEAP_FLAG_PREV_FREE;
            }
        }

        uint32_t payload_va = found_va + hdr_size;
        pthread_mutex_unlock(&a->lock);
        if (zero_init && req > 0u) {
            memset(DW8_PTR(payload_va), 0, req);
        }
        return payload_va;
    }

    /* 2. Bump allocate from wilderness with strict <0x80000000 check & 2 MiB THP chunks */
    uint32_t total = hdr_size + alloc_sz;
    if ((uint64_t)a->cursor_va + (uint64_t)total > (uint64_t)a->end_va ||
        dw8_mem_check_guest_range((uint64_t)a->cursor_va, (uint64_t)total) != 0) {
        a->rejected_2gb++;
        pthread_mutex_unlock(&a->lock);
        errno = ENOMEM;
        fprintf(stderr, "[mem] OOM / <2GiB boundary reached in [0x%08X..0x%08X): req=%u\n",
                a->base_va, a->end_va, size);
        return 0u;
    }

    uint32_t hdr_va = a->cursor_va;
    uint32_t new_cursor = a->cursor_va + total;
    if (new_cursor > a->committed_va) {
        uint32_t needed = align_up_u32(new_cursor - a->committed_va, DW8_THP_CHUNK_SIZE);
        if (needed < DW8_THP_CHUNK_SIZE) needed = DW8_THP_CHUNK_SIZE;
        if ((uint64_t)a->committed_va + (uint64_t)needed > (uint64_t)a->end_va) {
            needed = a->end_va - a->committed_va;
        }
        uint32_t commit_start = a->committed_va;
        if (dw8_mem_commit(commit_start, needed, DW8_PROT_RW) != 0) {
            pthread_mutex_unlock(&a->lock);
            return 0u;
        }
        tlsf_advise_thp_range(a, commit_start, needed);
        a->committed_va += needed;
    }
    a->cursor_va = new_cursor;

    dw8_heap_hdr_t *hdr = (dw8_heap_hdr_t *)DW8_PTR(hdr_va);
    hdr->magic = DW8_HEAP_MAGIC_ALLOC;
    hdr->req_or_prev_free = req;
    hdr->size_and_flags = alloc_sz;
    hdr->next_free = 0u;

    uint32_t payload_va = hdr_va + hdr_size;
    pthread_mutex_unlock(&a->lock);

    if (zero_init && req > 0u) {
        memset(DW8_PTR(payload_va), 0, req);
    }
    return payload_va;
}

static uint32_t tlsf_arena_size(dw8_tlsf_arena_t *a, uint32_t ptr) {
    uint32_t hdr_size = (uint32_t)sizeof(dw8_heap_hdr_t);
    if ((ptr & 15u) != 0u || ptr < a->base_va + hdr_size || ptr >= a->end_va) {
        return 0xFFFFFFFFu;
    }
    uint32_t hdr_va = ptr - hdr_size;
    pthread_mutex_lock(&a->lock);
    if (hdr_va >= a->cursor_va) {
        pthread_mutex_unlock(&a->lock);
        return 0xFFFFFFFFu;
    }
    dw8_heap_hdr_t *hdr = (dw8_heap_hdr_t *)DW8_PTR(hdr_va);
    uint32_t sz = (hdr->magic == DW8_HEAP_MAGIC_ALLOC) ? hdr->req_or_prev_free : 0xFFFFFFFFu;
    pthread_mutex_unlock(&a->lock);
    return sz;
}

static int tlsf_arena_free(dw8_tlsf_arena_t *a, uint32_t ptr) {
    if (ptr == 0u) return 1;
    uint32_t hdr_size = (uint32_t)sizeof(dw8_heap_hdr_t);
    if ((ptr & 15u) != 0u || ptr < a->base_va + hdr_size || ptr >= a->end_va) {
        return 0;
    }
    uint32_t hdr_va = ptr - hdr_size;

    pthread_mutex_lock(&a->lock);
    if (hdr_va >= a->cursor_va) {
        pthread_mutex_unlock(&a->lock);
        return 0;
    }
    dw8_heap_hdr_t *hdr = (dw8_heap_hdr_t *)DW8_PTR(hdr_va);
    if (hdr->magic != DW8_HEAP_MAGIC_ALLOC) {
        pthread_mutex_unlock(&a->lock);
        return 0;
    }

    uint32_t bsize = hdr->size_and_flags & DW8_HEAP_SIZE_MASK;
    uint32_t prev_flag = hdr->size_and_flags & DW8_HEAP_FLAG_PREV_FREE;

    /* 1. O(1) forward coalesce with next physical neighbor if free */
    uint32_t next_va = hdr_va + hdr_size + bsize;
    if (next_va < a->cursor_va) {
        dw8_heap_hdr_t *next_hdr = (dw8_heap_hdr_t *)DW8_PTR(next_va);
        if (next_hdr->magic == DW8_HEAP_MAGIC_FREE) {
            uint32_t next_bsize = next_hdr->size_and_flags & DW8_HEAP_SIZE_MASK;
            tlsf_bin_remove(a, next_va);
            next_hdr->magic = 0u;
            bsize += hdr_size + next_bsize;
            a->coalesce_merges++;
        }
    }

    /* 2. O(1) backward coalesce with previous physical neighbor via boundary-tag footer */
    if (prev_flag != 0u && hdr_va > a->base_va) {
        uint32_t prev_span = *(const uint32_t *)DW8_PTR(hdr_va - 4u);
        if (prev_span >= (hdr_size + 16u) && (prev_span & 15u) == 0u &&
            hdr_va >= a->base_va + prev_span) {
            uint32_t prev_va = hdr_va - prev_span;
            dw8_heap_hdr_t *prev_hdr = (dw8_heap_hdr_t *)DW8_PTR(prev_va);
            uint32_t prev_bsize = prev_hdr->size_and_flags & DW8_HEAP_SIZE_MASK;
            if (prev_hdr->magic == DW8_HEAP_MAGIC_FREE && (hdr_size + prev_bsize) == prev_span) {
                tlsf_bin_remove(a, prev_va);
                hdr->magic = 0u;
                hdr_va = prev_va;
                hdr = prev_hdr;
                bsize = prev_bsize + hdr_size + bsize;
                prev_flag = hdr->size_and_flags & DW8_HEAP_FLAG_PREV_FREE;
                a->coalesce_merges++;
            }
        }
    }

    /* 3. If coalesced block reaches top of wilderness, contract cursor directly */
    uint32_t after_va = hdr_va + hdr_size + bsize;
    if (after_va == a->cursor_va) {
        hdr->magic = 0u;
        uint32_t old_cursor = a->cursor_va;
        a->cursor_va = hdr_va;
        tlsf_maybe_release_pages(a, a->cursor_va, old_cursor,
                                 old_cursor - a->cursor_va,
                                 DW8_HEAP_DONTNEED_THRESHOLD);
        pthread_mutex_unlock(&a->lock);
        return 1;
    }

    /* 4. Interior free block: set PREV_FREE on next physical block, link into TLSF bin */
    hdr->size_and_flags = bsize | prev_flag;
    ((dw8_heap_hdr_t *)DW8_PTR(after_va))->size_and_flags |= DW8_HEAP_FLAG_PREV_FREE;
    tlsf_bin_insert(a, hdr_va);
    tlsf_maybe_release_pages(a, hdr_va + hdr_size, after_va - 4u,
                             bsize, DW8_HEAP_DONTNEED_THRESHOLD);

    pthread_mutex_unlock(&a->lock);
    return 1;
}

static uint32_t tlsf_arena_realloc(dw8_tlsf_arena_t *a, uint32_t ptr, uint32_t new_size, int zero_init) {
    if (ptr == 0u) {
        return tlsf_arena_alloc(a, new_size, zero_init);
    }
    uint32_t hdr_size = (uint32_t)sizeof(dw8_heap_hdr_t);
    if ((ptr & 15u) != 0u || ptr < a->base_va + hdr_size || ptr >= a->end_va) {
        return 0u;
    }
    uint32_t max_span = a->end_va - a->base_va;
    if (DW8_UNLIKELY(new_size > max_span - 64u)) {
        pthread_mutex_lock(&a->lock);
        a->rejected_2gb++;
        pthread_mutex_unlock(&a->lock);
        errno = ENOMEM;
        return 0u;
    }
    uint32_t new_alloc_sz = (new_size < 16u) ? 16u : align_up_u32(new_size, 16u);
    uint32_t hdr_va = ptr - hdr_size;

    pthread_mutex_lock(&a->lock);
    if (hdr_va >= a->cursor_va) {
        pthread_mutex_unlock(&a->lock);
        return 0u;
    }
    dw8_heap_hdr_t *hdr = (dw8_heap_hdr_t *)DW8_PTR(hdr_va);
    if (hdr->magic != DW8_HEAP_MAGIC_ALLOC) {
        pthread_mutex_unlock(&a->lock);
        return 0u;
    }
    uint32_t old_req = hdr->req_or_prev_free;
    uint32_t bsize = hdr->size_and_flags & DW8_HEAP_SIZE_MASK;
    uint32_t prev_flag = hdr->size_and_flags & DW8_HEAP_FLAG_PREV_FREE;

    if (new_size <= bsize) {
        hdr->req_or_prev_free = new_size;
        pthread_mutex_unlock(&a->lock);
        if (zero_init && new_size > old_req) {
            memset((uint8_t *)DW8_PTR(ptr) + old_req, 0, new_size - old_req);
        }
        return ptr;
    }

    /* Try in-place expansion into an adjacent free right neighbor */
    uint32_t next_va = hdr_va + hdr_size + bsize;
    if (next_va < a->cursor_va) {
        dw8_heap_hdr_t *next_hdr = (dw8_heap_hdr_t *)DW8_PTR(next_va);
        if (next_hdr->magic == DW8_HEAP_MAGIC_FREE) {
            uint32_t next_bsize = next_hdr->size_and_flags & DW8_HEAP_SIZE_MASK;
            uint32_t combined = bsize + hdr_size + next_bsize;
            if (combined >= new_alloc_sz) {
                tlsf_bin_remove(a, next_va);
                next_hdr->magic = 0u;
                a->coalesce_merges++;

                if (combined - new_alloc_sz >= (hdr_size + 16u)) {
                    uint32_t rem_va = hdr_va + hdr_size + new_alloc_sz;
                    uint32_t rem_bsize = combined - new_alloc_sz - hdr_size;
                    hdr->size_and_flags = new_alloc_sz | prev_flag;
                    hdr->req_or_prev_free = new_size;

                    dw8_heap_hdr_t *rem_hdr = (dw8_heap_hdr_t *)DW8_PTR(rem_va);
                    rem_hdr->size_and_flags = rem_bsize;
                    tlsf_bin_insert(a, rem_va);

                    uint32_t after_rem = rem_va + hdr_size + rem_bsize;
                    if (after_rem < a->cursor_va) {
                        ((dw8_heap_hdr_t *)DW8_PTR(after_rem))->size_and_flags |= DW8_HEAP_FLAG_PREV_FREE;
                    }
                } else {
                    hdr->size_and_flags = combined | prev_flag;
                    hdr->req_or_prev_free = new_size;
                    uint32_t after_va = hdr_va + hdr_size + combined;
                    if (after_va < a->cursor_va) {
                        ((dw8_heap_hdr_t *)DW8_PTR(after_va))->size_and_flags &= ~DW8_HEAP_FLAG_PREV_FREE;
                    }
                }

                pthread_mutex_unlock(&a->lock);
                if (zero_init && new_size > old_req) {
                    memset((uint8_t *)DW8_PTR(ptr) + old_req, 0, new_size - old_req);
                }
                return ptr;
            }
        }
    }
    pthread_mutex_unlock(&a->lock);

    uint32_t new_ptr = tlsf_arena_alloc(a, new_size, zero_init);
    if (!new_ptr) return 0u;
    if (old_req > 0u) {
        memcpy(DW8_PTR(new_ptr), DW8_PTR(ptr), old_req);
    }
    tlsf_arena_free(a, ptr);
    return new_ptr;
}

static void tlsf_reclaim_cold_pages(dw8_tlsf_arena_t *a, uint32_t min_span) {
    if (!g_dw8_mem_base) return;
    uint32_t hdr_size = (uint32_t)sizeof(dw8_heap_hdr_t);
    pthread_mutex_lock(&a->lock);
    uint32_t fl_map = a->fl_bitmap;
    while (fl_map != 0u) {
        int fl = __builtin_ctz(fl_map);
        fl_map &= ~(1u << fl);
        uint32_t sl_map = a->sl_bitmap[fl];
        while (sl_map != 0u) {
            int sl = __builtin_ctz(sl_map);
            sl_map &= ~(1u << sl);
            uint32_t cur_va = a->bins[fl][sl];
            while (cur_va != 0u) {
                dw8_heap_hdr_t *hdr = (dw8_heap_hdr_t *)DW8_PTR(cur_va);
                uint32_t bsize = hdr->size_and_flags & DW8_HEAP_SIZE_MASK;
                uint32_t after_va = cur_va + hdr_size + bsize;
                if (bsize >= min_span) {
                    tlsf_maybe_release_pages(a, cur_va + hdr_size, after_va - 4u, bsize, min_span);
                }
                cur_va = hdr->next_free;
            }
        }
    }
    /* Reclaim committed tail wilderness above cursor_va */
    if (a->committed_va > a->cursor_va) {
        tlsf_maybe_release_pages(a, a->cursor_va, a->committed_va,
                                 a->committed_va - a->cursor_va, g_page_size);
    }
    pthread_mutex_unlock(&a->lock);
}

uint32_t dw8_heap_alloc(uint32_t size, int zero_init) {
    return tlsf_arena_alloc(&g_general_arena, size, zero_init);
}

uint32_t dw8_heap_size(uint32_t ptr) {
    if (ptr >= DW8_STREAM_POOL_BASE && ptr < DW8_STREAM_POOL_END) {
        return tlsf_arena_size(&g_stream_arena, ptr);
    }
    return tlsf_arena_size(&g_general_arena, ptr);
}

int dw8_heap_free(uint32_t ptr) {
    if (ptr >= DW8_STREAM_POOL_BASE && ptr < DW8_STREAM_POOL_END) {
        return tlsf_arena_free(&g_stream_arena, ptr);
    }
    return tlsf_arena_free(&g_general_arena, ptr);
}

uint32_t dw8_heap_realloc(uint32_t ptr, uint32_t new_size, int zero_init) {
    if (ptr >= DW8_STREAM_POOL_BASE && ptr < DW8_STREAM_POOL_END) {
        return tlsf_arena_realloc(&g_stream_arena, ptr, new_size, zero_init);
    }
    return tlsf_arena_realloc(&g_general_arena, ptr, new_size, zero_init);
}

void dw8_heap_get_stats(dw8_heap_stats_t *out) {
    if (!out) return;
    pthread_mutex_lock(&g_general_arena.lock);
    out->cursor_va       = g_general_arena.cursor_va;
    out->committed_va    = g_general_arena.committed_va;
    out->free_blocks     = g_general_arena.free_blocks;
    out->free_bytes      = g_general_arena.free_bytes;
    out->coalesce_merges = g_general_arena.coalesce_merges;
    out->dontneed_calls  = g_general_arena.dontneed_calls;
    out->dontneed_bytes  = g_general_arena.dontneed_bytes;
    pthread_mutex_unlock(&g_general_arena.lock);
}

uint32_t dw8_stream_pool_alloc(uint32_t size, int zero_init) {
    return tlsf_arena_alloc(&g_stream_arena, size, zero_init);
}

int dw8_stream_pool_free(uint32_t ptr) {
    return tlsf_arena_free(&g_stream_arena, ptr);
}

uint32_t dw8_stream_pool_size(uint32_t ptr) {
    return tlsf_arena_size(&g_stream_arena, ptr);
}

void dw8_mem_on_level_transition(void) {
    uint32_t ps = g_page_size ? g_page_size : 4096u;
    tlsf_reclaim_cold_pages(&g_stream_arena, ps);
    tlsf_reclaim_cold_pages(&g_general_arena, 64u * 1024u);
}

void dw8_mem_get_gov_stats(dw8_mem_gov_stats_t *out) {
    if (!out) return;
    pthread_mutex_lock(&g_stream_arena.lock);
    out->stream_cursor_va      = g_stream_arena.cursor_va;
    out->stream_committed_va   = g_stream_arena.committed_va;
    out->stream_free_blocks    = g_stream_arena.free_blocks;
    out->stream_free_bytes     = g_stream_arena.free_bytes;
    out->stream_dontneed_calls = g_stream_arena.dontneed_calls;
    out->stream_dontneed_bytes = g_stream_arena.dontneed_bytes;
    uint64_t thp_stream        = g_stream_arena.thp_advised_bytes;
    uint64_t rej_stream        = g_stream_arena.rejected_2gb;
    pthread_mutex_unlock(&g_stream_arena.lock);

    pthread_mutex_lock(&g_general_arena.lock);
    out->thp_advised_bytes     = thp_stream + g_general_arena.thp_advised_bytes;
    out->rejected_2gb_allocs   = rej_stream + g_general_arena.rejected_2gb;
    pthread_mutex_unlock(&g_general_arena.lock);
}

uint32_t dw8_guest_strdup(const char *s) {
    if (!s) return 0;
    size_t len = strlen(s) + 1;
    uint32_t va = dw8_heap_alloc((uint32_t)len, 0);
    if (va) memcpy(DW8_PTR(va), s, len);
    return va;
}

uint32_t dw8_guest_strdup_utf16(const char *utf8) {
    if (!utf8) return 0;
    size_t len = strlen(utf8);
    uint32_t va = dw8_heap_alloc((uint32_t)((len + 1) * 2), 1);
    if (va) {
        dw8_write_wstr_from_utf8(va, len + 1, utf8);
    }
    return va;
}

size_t dw8_read_cstr(uint32_t va, char *dst, size_t dst_cap) {
    if (!dst || dst_cap == 0) return 0;
    if (va == 0) {
        dst[0] = '\0';
        return 0;
    }
    const char *src = (const char *)DW8_PTR(va);
    size_t i = 0;
    for (; i + 1 < dst_cap && src[i] != '\0'; ++i) {
        dst[i] = src[i];
    }
    dst[i] = '\0';
    return i;
}

size_t dw8_read_wstr_utf8(uint32_t va, char *dst, size_t dst_cap) {
    if (!dst || dst_cap == 0) return 0;
    if (va == 0) {
        dst[0] = '\0';
        return 0;
    }
    size_t out = 0;
    uint32_t p = va;
    while (1) {
        uint16_t ch = rd16(p);
        p += 2;
        if (ch == 0) break;
        if (ch < 0x80) {
            if (out + 1 >= dst_cap) break;
            dst[out++] = (char)ch;
        } else if (ch < 0x800) {
            if (out + 2 >= dst_cap) break;
            dst[out++] = (char)(0xC0 | (ch >> 6));
            dst[out++] = (char)(0x80 | (ch & 0x3F));
        } else {
            if (out + 3 >= dst_cap) break;
            dst[out++] = (char)(0xE0 | (ch >> 12));
            dst[out++] = (char)(0x80 | ((ch >> 6) & 0x3F));
            dst[out++] = (char)(0x80 | (ch & 0x3F));
        }
    }
    dst[out] = '\0';
    return out;
}

size_t dw8_write_wstr_from_utf8(uint32_t va, size_t max_wchars, const char *utf8) {
    if (!va || max_wchars == 0 || !utf8) return 0;
    size_t out = 0;
    const uint8_t *s = (const uint8_t *)utf8;
    while (*s && out + 1 < max_wchars) {
        uint32_t cp;
        if (*s < 0x80) {
            cp = *s++;
        } else if ((*s & 0xE0) == 0xC0 && s[1]) {
            cp = ((*s & 0x1Fu) << 6) | (s[1] & 0x3Fu);
            s += 2;
        } else if ((*s & 0xF0) == 0xE0 && s[1] && s[2]) {
            cp = ((*s & 0x0Fu) << 12) | ((s[1] & 0x3Fu) << 6) | (s[2] & 0x3Fu);
            s += 3;
        } else {
            cp = '?';
            s++;
        }
        wr16(va + (uint32_t)(out * 2), (uint16_t)(cp & 0xFFFFu));
        out++;
    }
    wr16(va + (uint32_t)(out * 2), 0);
    return out;
}
