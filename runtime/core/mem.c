/*
 * runtime/core/mem.c
 *
 * Implements the flat 4 GiB guest virtual address window, demand-committed
 * pages, TIB/stack allocators, COM arena, and segregated-freelist guest heap.
 */
#define _GNU_SOURCE
#include "mem.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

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
static uint32_t         g_com_cursor   = DW8_COM_ARENA_BASE;
static uint32_t         g_com_committed = DW8_COM_ARENA_BASE;

/*
 * Heap state: O(1) boundary-tag coalescing + doubly-linked segregated bins +
 * non-empty bin bitmap + wilderness contraction + MADV_DONTNEED page release.
 */
#define DW8_HEAP_MAGIC_ALLOC        0x44573848u /* "DW8H" */
#define DW8_HEAP_MAGIC_FREE         0x44573846u /* "DW8F" */
#define DW8_HEAP_NUM_BINS           28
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

static pthread_mutex_t g_heap_lock       = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_page_size              = 4096u;
static uint32_t g_heap_cursor            = DW8_HEAP_BASE;
static uint32_t g_heap_committed         = DW8_HEAP_BASE;
static uint32_t g_heap_bin_bitmap        = 0u;
static uint32_t g_heap_bins[DW8_HEAP_NUM_BINS];
static uint32_t g_heap_free_blocks       = 0u;
static uint64_t g_heap_free_bytes        = 0ull;
static uint64_t g_heap_coalesce_merges   = 0ull;
static uint64_t g_heap_dontneed_calls    = 0ull;
static uint64_t g_heap_dontneed_bytes    = 0ull;

static int prot_to_posix(int prot) {
    int p = 0;
    if (prot & DW8_PROT_READ)  p |= PROT_READ;
    if (prot & DW8_PROT_WRITE) p |= PROT_WRITE;
    if (prot & DW8_PROT_EXEC)  p |= PROT_EXEC;
    return p ? p : PROT_NONE;
}

static uint32_t align_up_u32(uint32_t v, uint32_t align) {
    return (v + (align - 1u)) & ~(align - 1u);
}

/* Floor log2 bin: bin i holds block_size in [16<<i, 32<<i), so every block in bin > i fits. */
static inline int heap_bin_index(uint32_t block_size) {
    uint32_t q = (block_size >= 16u) ? (block_size >> 4) : 1u;
    int bin = 31 - __builtin_clz(q);
    return (bin < DW8_HEAP_NUM_BINS) ? bin : (DW8_HEAP_NUM_BINS - 1);
}

static inline void heap_write_footer(uint32_t hdr_va, uint32_t bsize) {
    uint32_t total_span = (uint32_t)sizeof(dw8_heap_hdr_t) + bsize;
    *(uint32_t *)DW8_PTR(hdr_va + total_span - 4u) = total_span;
}

static inline void heap_bin_insert(uint32_t hdr_va) {
    dw8_heap_hdr_t *hdr = (dw8_heap_hdr_t *)DW8_PTR(hdr_va);
    uint32_t bsize = hdr->size_and_flags & DW8_HEAP_SIZE_MASK;
    int bin = heap_bin_index(bsize);
    uint32_t head_va = g_heap_bins[bin];

    hdr->magic = DW8_HEAP_MAGIC_FREE;
    hdr->req_or_prev_free = 0u;
    hdr->next_free = head_va;
    heap_write_footer(hdr_va, bsize);

    if (head_va != 0u) {
        dw8_heap_hdr_t *head = (dw8_heap_hdr_t *)DW8_PTR(head_va);
        head->req_or_prev_free = hdr_va;
    }
    g_heap_bins[bin] = hdr_va;
    g_heap_bin_bitmap |= (1u << bin);
    g_heap_free_blocks++;
    g_heap_free_bytes += bsize;
}

static inline void heap_bin_remove(uint32_t hdr_va) {
    dw8_heap_hdr_t *hdr = (dw8_heap_hdr_t *)DW8_PTR(hdr_va);
    uint32_t bsize = hdr->size_and_flags & DW8_HEAP_SIZE_MASK;
    int bin = heap_bin_index(bsize);
    uint32_t prev_va = hdr->req_or_prev_free;
    uint32_t next_va = hdr->next_free;

    if (prev_va != 0u) {
        ((dw8_heap_hdr_t *)DW8_PTR(prev_va))->next_free = next_va;
    } else {
        g_heap_bins[bin] = next_va;
        if (next_va == 0u) {
            g_heap_bin_bitmap &= ~(1u << bin);
        }
    }
    if (next_va != 0u) {
        ((dw8_heap_hdr_t *)DW8_PTR(next_va))->req_or_prev_free = prev_va;
    }
    hdr->req_or_prev_free = 0u;
    hdr->next_free = 0u;
    g_heap_free_blocks--;
    g_heap_free_bytes -= bsize;
}

static inline void heap_maybe_release_pages(uint32_t range_start, uint32_t range_end, uint32_t trigger_span) {
    if (trigger_span < DW8_HEAP_DONTNEED_THRESHOLD || range_end <= range_start) {
        return;
    }
    uint32_t ps = g_page_size ? g_page_size : 4096u;
    uint32_t p_start = align_up_u32(range_start, ps);
    uint32_t p_end   = range_end & ~(ps - 1u);
    if (p_end > p_start) {
        size_t len = (size_t)(p_end - p_start);
        if (madvise(g_dw8_mem_base + p_start, len, MADV_DONTNEED) == 0) {
            g_heap_dontneed_calls++;
            g_heap_dontneed_bytes += (uint64_t)len;
        }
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
    g_dw8_mem_base         = (uint8_t *)base;
    g_image_delta          = 0;
    g_tib_cursor           = DW8_TIB_BASE;
    g_tib_free_cnt         = 0u;
    g_stack_cursor         = DW8_STACK_END;
    g_stack_free_cnt       = 0u;
    g_heap_stack_cnt       = 0u;
    g_com_cursor           = DW8_COM_ARENA_BASE;
    g_com_committed        = DW8_COM_ARENA_BASE;
    g_heap_cursor          = DW8_HEAP_BASE;
    g_heap_committed       = DW8_HEAP_BASE;
    g_heap_bin_bitmap      = 0u;
    g_heap_free_blocks     = 0u;
    g_heap_free_bytes      = 0ull;
    g_heap_coalesce_merges = 0ull;
    g_heap_dontneed_calls  = 0ull;
    g_heap_dontneed_bytes  = 0ull;
    memset(g_heap_bins, 0, sizeof(g_heap_bins));
    return 0;
}

void dw8_mem_shutdown(void) {
    pthread_mutex_lock(&g_mem_lock);
    g_tib_free_cnt   = 0u;
    g_stack_free_cnt = 0u;
    g_heap_stack_cnt = 0u;
    pthread_mutex_unlock(&g_mem_lock);
    if (g_dw8_mem_base != NULL) {
        munmap(g_dw8_mem_base, (size_t)DW8_MEM_WINDOW_SIZE);
        g_dw8_mem_base = NULL;
    }
}

int dw8_mem_commit(uint32_t va, uint32_t size, int prot) {
    if (!g_dw8_mem_base || size == 0) return -1;
    uint64_t start = (uint64_t)va & ~0xFFFull;
    uint64_t end   = ((uint64_t)va + (uint64_t)size + 0xFFFull) & ~0xFFFull;
    if (end > DW8_MEM_WINDOW_SIZE) {
        fprintf(stderr, "[mem] dw8_mem_commit out of 4 GiB window: va=0x%08x size=0x%x\n", va, size);
        return -1;
    }
    if (mprotect(g_dw8_mem_base + start, (size_t)(end - start), prot_to_posix(prot)) != 0) {
        fprintf(stderr, "[mem] mprotect(0x%08llx, 0x%llx) failed: %s\n",
                (unsigned long long)start, (unsigned long long)(end - start), strerror(errno));
        return -1;
    }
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
    if (size == 0) size = 16;
    size = align_up_u32(size, 16u);

    pthread_mutex_lock(&g_mem_lock);
    if (g_com_cursor + size > DW8_COM_ARENA_END) {
        pthread_mutex_unlock(&g_mem_lock);
        /* Fallback to guest heap if COM arena ever fills */
        return dw8_heap_alloc(size, 1);
    }
    uint32_t va = g_com_cursor;
    g_com_cursor += size;
    if (g_com_cursor > g_com_committed) {
        uint32_t new_end = align_up_u32(g_com_cursor, 0x10000u);
        if (new_end > DW8_COM_ARENA_END) new_end = DW8_COM_ARENA_END;
        if (dw8_mem_commit(g_com_committed, new_end - g_com_committed, DW8_PROT_RW) != 0) {
            pthread_mutex_unlock(&g_mem_lock);
            return 0;
        }
        g_com_committed = new_end;
    }
    pthread_mutex_unlock(&g_mem_lock);

    memset(DW8_PTR(va), 0, size);
    return va;
}

uint32_t dw8_heap_alloc(uint32_t size, int zero_init) {
    if (DW8_UNLIKELY(size > (DW8_HEAP_END - DW8_HEAP_BASE - 64u))) {
        fprintf(stderr, "[mem] OOM in guest heap: requested %u bytes\n", size);
        return 0;
    }
    uint32_t req = size;
    uint32_t alloc_sz = (size < 16u) ? 16u : align_up_u32(size, 16u);
    int bin = heap_bin_index(alloc_sz);
    uint32_t hdr_size = (uint32_t)sizeof(dw8_heap_hdr_t);

    pthread_mutex_lock(&g_heap_lock);

    /* 1. Try first-fit within target bin, else O(1) lookup in lowest non-empty higher bin */
    uint32_t found_va = 0u;
    if (g_heap_bin_bitmap & (1u << bin)) {
        uint32_t cur_va = g_heap_bins[bin];
        while (cur_va != 0u) {
            dw8_heap_hdr_t *cur = (dw8_heap_hdr_t *)DW8_PTR(cur_va);
            if ((cur->size_and_flags & DW8_HEAP_SIZE_MASK) >= alloc_sz) {
                found_va = cur_va;
                break;
            }
            cur_va = cur->next_free;
        }
    }
    if (found_va == 0u && (bin + 1) < DW8_HEAP_NUM_BINS) {
        uint32_t higher_mask = g_heap_bin_bitmap & (~0u << (bin + 1));
        if (higher_mask != 0u) {
            int hbin = __builtin_ctz(higher_mask);
            found_va = g_heap_bins[hbin];
        }
    }

    if (found_va != 0u) {
        heap_bin_remove(found_va);
        dw8_heap_hdr_t *hdr = (dw8_heap_hdr_t *)DW8_PTR(found_va);
        uint32_t bsize = hdr->size_and_flags & DW8_HEAP_SIZE_MASK;
        uint32_t prev_flag = hdr->size_and_flags & DW8_HEAP_FLAG_PREV_FREE;

        if (bsize - alloc_sz >= (hdr_size + 16u)) {
            /* Split oversized free block and return remainder to its bin */
            uint32_t rem_va = found_va + hdr_size + alloc_sz;
            uint32_t rem_bsize = bsize - alloc_sz - hdr_size;

            hdr->magic = DW8_HEAP_MAGIC_ALLOC;
            hdr->req_or_prev_free = req;
            hdr->size_and_flags = alloc_sz | prev_flag;
            hdr->next_free = 0u;

            dw8_heap_hdr_t *rem_hdr = (dw8_heap_hdr_t *)DW8_PTR(rem_va);
            rem_hdr->size_and_flags = rem_bsize; /* front block is allocated -> PREV_FREE = 0 */
            heap_bin_insert(rem_va);

            uint32_t after_rem = rem_va + hdr_size + rem_bsize;
            if (after_rem < g_heap_cursor) {
                ((dw8_heap_hdr_t *)DW8_PTR(after_rem))->size_and_flags |= DW8_HEAP_FLAG_PREV_FREE;
            }
        } else {
            hdr->magic = DW8_HEAP_MAGIC_ALLOC;
            hdr->req_or_prev_free = req;
            hdr->size_and_flags = bsize | prev_flag;
            hdr->next_free = 0u;

            uint32_t after_va = found_va + hdr_size + bsize;
            if (after_va < g_heap_cursor) {
                ((dw8_heap_hdr_t *)DW8_PTR(after_va))->size_and_flags &= ~DW8_HEAP_FLAG_PREV_FREE;
            }
        }

        uint32_t payload_va = found_va + hdr_size;
        pthread_mutex_unlock(&g_heap_lock);
        if (zero_init && req > 0u) {
            memset(DW8_PTR(payload_va), 0, req);
        }
        return payload_va;
    }

    /* 2. Bump allocate from guest heap wilderness (block below g_heap_cursor is always allocated) */
    uint32_t total = hdr_size + alloc_sz;
    if ((uint64_t)g_heap_cursor + (uint64_t)total > (uint64_t)DW8_HEAP_END) {
        pthread_mutex_unlock(&g_heap_lock);
        fprintf(stderr, "[mem] OOM in guest heap: requested %u bytes\n", size);
        return 0;
    }

    uint32_t hdr_va = g_heap_cursor;
    uint32_t new_cursor = g_heap_cursor + total;
    if (new_cursor > g_heap_committed) {
        uint32_t commit_chunk = 1024u * 1024u; /* 1 MiB granularity */
        uint32_t needed = align_up_u32(new_cursor - g_heap_committed, 0x10000u);
        if (needed < commit_chunk) needed = commit_chunk;
        if ((uint64_t)g_heap_committed + (uint64_t)needed > (uint64_t)DW8_HEAP_END) {
            needed = DW8_HEAP_END - g_heap_committed;
        }
        if (dw8_mem_commit(g_heap_committed, needed, DW8_PROT_RW) != 0) {
            pthread_mutex_unlock(&g_heap_lock);
            return 0;
        }
        g_heap_committed += needed;
    }
    g_heap_cursor = new_cursor;

    dw8_heap_hdr_t *hdr = (dw8_heap_hdr_t *)DW8_PTR(hdr_va);
    hdr->magic = DW8_HEAP_MAGIC_ALLOC;
    hdr->req_or_prev_free = req;
    hdr->size_and_flags = alloc_sz; /* PREV_FREE = 0 */
    hdr->next_free = 0u;

    uint32_t payload_va = hdr_va + hdr_size;
    pthread_mutex_unlock(&g_heap_lock);

    if (zero_init && req > 0u) {
        memset(DW8_PTR(payload_va), 0, req);
    }
    return payload_va;
}

uint32_t dw8_heap_size(uint32_t ptr) {
    uint32_t hdr_size = (uint32_t)sizeof(dw8_heap_hdr_t);
    if ((ptr & 15u) != 0u || ptr < DW8_HEAP_BASE + hdr_size || ptr >= DW8_HEAP_END) {
        return 0xFFFFFFFFu;
    }
    uint32_t hdr_va = ptr - hdr_size;
    pthread_mutex_lock(&g_heap_lock);
    if (hdr_va >= g_heap_cursor) {
        pthread_mutex_unlock(&g_heap_lock);
        return 0xFFFFFFFFu;
    }
    dw8_heap_hdr_t *hdr = (dw8_heap_hdr_t *)DW8_PTR(hdr_va);
    uint32_t sz = (hdr->magic == DW8_HEAP_MAGIC_ALLOC) ? hdr->req_or_prev_free : 0xFFFFFFFFu;
    pthread_mutex_unlock(&g_heap_lock);
    return sz;
}

int dw8_heap_free(uint32_t ptr) {
    if (ptr == 0u) return 1;
    uint32_t hdr_size = (uint32_t)sizeof(dw8_heap_hdr_t);
    if ((ptr & 15u) != 0u || ptr < DW8_HEAP_BASE + hdr_size || ptr >= DW8_HEAP_END) {
        return 0;
    }
    uint32_t hdr_va = ptr - hdr_size;

    pthread_mutex_lock(&g_heap_lock);
    if (hdr_va >= g_heap_cursor) {
        pthread_mutex_unlock(&g_heap_lock);
        return 0;
    }
    dw8_heap_hdr_t *hdr = (dw8_heap_hdr_t *)DW8_PTR(hdr_va);
    if (hdr->magic != DW8_HEAP_MAGIC_ALLOC) {
        pthread_mutex_unlock(&g_heap_lock);
        return 0;
    }

    uint32_t bsize = hdr->size_and_flags & DW8_HEAP_SIZE_MASK;
    uint32_t prev_flag = hdr->size_and_flags & DW8_HEAP_FLAG_PREV_FREE;

    /* 1. O(1) forward coalesce with next physical neighbor if free */
    uint32_t next_va = hdr_va + hdr_size + bsize;
    if (next_va < g_heap_cursor) {
        dw8_heap_hdr_t *next_hdr = (dw8_heap_hdr_t *)DW8_PTR(next_va);
        if (next_hdr->magic == DW8_HEAP_MAGIC_FREE) {
            uint32_t next_bsize = next_hdr->size_and_flags & DW8_HEAP_SIZE_MASK;
            heap_bin_remove(next_va);
            next_hdr->magic = 0u;
            bsize += hdr_size + next_bsize;
            g_heap_coalesce_merges++;
        }
    }

    /* 2. O(1) backward coalesce with previous physical neighbor via boundary-tag footer */
    if (prev_flag != 0u && hdr_va > DW8_HEAP_BASE) {
        uint32_t prev_span = *(const uint32_t *)DW8_PTR(hdr_va - 4u);
        if (prev_span >= (hdr_size + 16u) && (prev_span & 15u) == 0u &&
            hdr_va >= DW8_HEAP_BASE + prev_span) {
            uint32_t prev_va = hdr_va - prev_span;
            dw8_heap_hdr_t *prev_hdr = (dw8_heap_hdr_t *)DW8_PTR(prev_va);
            uint32_t prev_bsize = prev_hdr->size_and_flags & DW8_HEAP_SIZE_MASK;
            if (prev_hdr->magic == DW8_HEAP_MAGIC_FREE && (hdr_size + prev_bsize) == prev_span) {
                heap_bin_remove(prev_va);
                hdr->magic = 0u;
                hdr_va = prev_va;
                hdr = prev_hdr;
                bsize = prev_bsize + hdr_size + bsize;
                prev_flag = hdr->size_and_flags & DW8_HEAP_FLAG_PREV_FREE;
                g_heap_coalesce_merges++;
            }
        }
    }

    /* 3. If coalesced block reaches top of wilderness, contract g_heap_cursor directly */
    uint32_t after_va = hdr_va + hdr_size + bsize;
    if (after_va == g_heap_cursor) {
        hdr->magic = 0u;
        uint32_t old_cursor = g_heap_cursor;
        g_heap_cursor = hdr_va;
        heap_maybe_release_pages(g_heap_cursor, old_cursor, old_cursor - g_heap_cursor);
        pthread_mutex_unlock(&g_heap_lock);
        return 1;
    }

    /* 4. Interior free block: set PREV_FREE on next physical block, link into bin, release >=256 KiB core pages */
    hdr->size_and_flags = bsize | prev_flag;
    ((dw8_heap_hdr_t *)DW8_PTR(after_va))->size_and_flags |= DW8_HEAP_FLAG_PREV_FREE;
    heap_bin_insert(hdr_va);
    heap_maybe_release_pages(hdr_va + hdr_size, after_va - 4u, bsize);

    pthread_mutex_unlock(&g_heap_lock);
    return 1;
}

uint32_t dw8_heap_realloc(uint32_t ptr, uint32_t new_size, int zero_init) {
    if (ptr == 0u) {
        return dw8_heap_alloc(new_size, zero_init);
    }
    uint32_t hdr_size = (uint32_t)sizeof(dw8_heap_hdr_t);
    if ((ptr & 15u) != 0u || ptr < DW8_HEAP_BASE + hdr_size || ptr >= DW8_HEAP_END) {
        return 0;
    }
    if (DW8_UNLIKELY(new_size > (DW8_HEAP_END - DW8_HEAP_BASE - 64u))) {
        return 0;
    }
    uint32_t new_alloc_sz = (new_size < 16u) ? 16u : align_up_u32(new_size, 16u);
    uint32_t hdr_va = ptr - hdr_size;

    pthread_mutex_lock(&g_heap_lock);
    if (hdr_va >= g_heap_cursor) {
        pthread_mutex_unlock(&g_heap_lock);
        return 0;
    }
    dw8_heap_hdr_t *hdr = (dw8_heap_hdr_t *)DW8_PTR(hdr_va);
    if (hdr->magic != DW8_HEAP_MAGIC_ALLOC) {
        pthread_mutex_unlock(&g_heap_lock);
        return 0;
    }
    uint32_t old_req = hdr->req_or_prev_free;
    uint32_t bsize = hdr->size_and_flags & DW8_HEAP_SIZE_MASK;
    uint32_t prev_flag = hdr->size_and_flags & DW8_HEAP_FLAG_PREV_FREE;

    if (new_size <= bsize) {
        hdr->req_or_prev_free = new_size;
        pthread_mutex_unlock(&g_heap_lock);
        if (zero_init && new_size > old_req) {
            memset((uint8_t *)DW8_PTR(ptr) + old_req, 0, new_size - old_req);
        }
        return ptr;
    }

    /* Try in-place expansion into an adjacent free right neighbor */
    uint32_t next_va = hdr_va + hdr_size + bsize;
    if (next_va < g_heap_cursor) {
        dw8_heap_hdr_t *next_hdr = (dw8_heap_hdr_t *)DW8_PTR(next_va);
        if (next_hdr->magic == DW8_HEAP_MAGIC_FREE) {
            uint32_t next_bsize = next_hdr->size_and_flags & DW8_HEAP_SIZE_MASK;
            uint32_t combined = bsize + hdr_size + next_bsize;
            if (combined >= new_alloc_sz) {
                heap_bin_remove(next_va);
                next_hdr->magic = 0u;
                g_heap_coalesce_merges++;

                if (combined - new_alloc_sz >= (hdr_size + 16u)) {
                    uint32_t rem_va = hdr_va + hdr_size + new_alloc_sz;
                    uint32_t rem_bsize = combined - new_alloc_sz - hdr_size;
                    hdr->size_and_flags = new_alloc_sz | prev_flag;
                    hdr->req_or_prev_free = new_size;

                    dw8_heap_hdr_t *rem_hdr = (dw8_heap_hdr_t *)DW8_PTR(rem_va);
                    rem_hdr->size_and_flags = rem_bsize;
                    heap_bin_insert(rem_va);

                    uint32_t after_rem = rem_va + hdr_size + rem_bsize;
                    if (after_rem < g_heap_cursor) {
                        ((dw8_heap_hdr_t *)DW8_PTR(after_rem))->size_and_flags |= DW8_HEAP_FLAG_PREV_FREE;
                    }
                } else {
                    hdr->size_and_flags = combined | prev_flag;
                    hdr->req_or_prev_free = new_size;
                    uint32_t after_va = hdr_va + hdr_size + combined;
                    if (after_va < g_heap_cursor) {
                        ((dw8_heap_hdr_t *)DW8_PTR(after_va))->size_and_flags &= ~DW8_HEAP_FLAG_PREV_FREE;
                    }
                }

                pthread_mutex_unlock(&g_heap_lock);
                if (zero_init && new_size > old_req) {
                    memset((uint8_t *)DW8_PTR(ptr) + old_req, 0, new_size - old_req);
                }
                return ptr;
            }
        }
    }
    pthread_mutex_unlock(&g_heap_lock);

    uint32_t new_ptr = dw8_heap_alloc(new_size, zero_init);
    if (!new_ptr) return 0;
    if (old_req > 0u) {
        memcpy(DW8_PTR(new_ptr), DW8_PTR(ptr), old_req);
    }
    dw8_heap_free(ptr);
    return new_ptr;
}

void dw8_heap_get_stats(dw8_heap_stats_t *out) {
    if (!out) return;
    pthread_mutex_lock(&g_heap_lock);
    out->cursor_va       = g_heap_cursor;
    out->committed_va    = g_heap_committed;
    out->free_blocks     = g_heap_free_blocks;
    out->free_bytes      = g_heap_free_bytes;
    out->coalesce_merges = g_heap_coalesce_merges;
    out->dontneed_calls  = g_heap_dontneed_calls;
    out->dontneed_bytes  = g_heap_dontneed_bytes;
    pthread_mutex_unlock(&g_heap_lock);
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
