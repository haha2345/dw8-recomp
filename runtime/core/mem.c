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
static pthread_mutex_t g_mem_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_tib_cursor   = DW8_TIB_BASE;
static uint32_t g_stack_cursor = DW8_STACK_END;
static uint32_t g_com_cursor   = DW8_COM_ARENA_BASE;
static uint32_t g_com_committed = DW8_COM_ARENA_BASE;

/* Heap state */
#define DW8_HEAP_MAGIC_ALLOC 0x44573848u /* "DW8H" */
#define DW8_HEAP_MAGIC_FREE  0x44573846u /* "DW8F" */
#define DW8_HEAP_NUM_BINS    28

typedef struct {
    uint32_t magic;
    uint32_t req_size;
    uint32_t block_size;
    uint32_t next_free;
} dw8_heap_hdr_t;

static pthread_mutex_t g_heap_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_heap_cursor    = DW8_HEAP_BASE;
static uint32_t g_heap_committed = DW8_HEAP_BASE;
static uint32_t g_heap_bins[DW8_HEAP_NUM_BINS];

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

static int heap_bin_index(uint32_t block_size) {
    uint32_t sz = 16u;
    for (int i = 0; i < DW8_HEAP_NUM_BINS - 1; ++i) {
        if (block_size <= sz) return i;
        sz <<= 1;
    }
    return DW8_HEAP_NUM_BINS - 1;
}

int dw8_mem_init(void) {
    if (g_dw8_mem_base != NULL) {
        return 0;
    }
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
    g_stack_cursor   = DW8_STACK_END;
    g_com_cursor     = DW8_COM_ARENA_BASE;
    g_com_committed  = DW8_COM_ARENA_BASE;
    g_heap_cursor    = DW8_HEAP_BASE;
    g_heap_committed = DW8_HEAP_BASE;
    memset(g_heap_bins, 0, sizeof(g_heap_bins));
    return 0;
}

void dw8_mem_shutdown(void) {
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
    pthread_mutex_lock(&g_mem_lock);
    uint32_t va = g_tib_cursor;
    if (va + DW8_TIB_STRIDE > DW8_TIB_END) {
        pthread_mutex_unlock(&g_mem_lock);
        fprintf(stderr, "[mem] FATAL: TIB region exhausted\n");
        return 0;
    }
    g_tib_cursor += DW8_TIB_STRIDE;
    pthread_mutex_unlock(&g_mem_lock);

    if (dw8_mem_commit(va, DW8_TIB_STRIDE, DW8_PROT_RW) != 0) {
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

uint32_t dw8_stack_alloc(uint32_t size, uint32_t *out_bottom) {
    if (size < 0x10000u) size = 0x10000u;
    size = align_up_u32(size, 0x1000u);
    uint32_t guard = 0x1000u;
    uint32_t total = size + guard;

    pthread_mutex_lock(&g_mem_lock);
    if (g_stack_cursor < DW8_STACK_BASE + total) {
        pthread_mutex_unlock(&g_mem_lock);
        uint32_t hbuf = dw8_heap_alloc(size + 0x2000u, 0);
        if (!hbuf) {
            fprintf(stderr, "[mem] FATAL: Stack region and heap fallback exhausted\n");
            return 0;
        }
        uint32_t bottom_h = align_up_u32(hbuf, 0x1000u);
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
    uint32_t req = size;
    uint32_t alloc_sz = (size < 16u) ? 16u : align_up_u32(size, 16u);
    int bin = heap_bin_index(alloc_sz);

    pthread_mutex_lock(&g_heap_lock);

    /* Try first-fit within the target bin */
    uint32_t prev_va = 0;
    uint32_t cur_va = g_heap_bins[bin];
    while (cur_va != 0) {
        dw8_heap_hdr_t *hdr = (dw8_heap_hdr_t *)DW8_PTR(cur_va);
        if (hdr->block_size >= alloc_sz) {
            if (prev_va == 0) {
                g_heap_bins[bin] = hdr->next_free;
            } else {
                dw8_heap_hdr_t *prev = (dw8_heap_hdr_t *)DW8_PTR(prev_va);
                prev->next_free = hdr->next_free;
            }
            hdr->magic = DW8_HEAP_MAGIC_ALLOC;
            hdr->req_size = req;
            hdr->next_free = 0;
            uint32_t payload_va = cur_va + (uint32_t)sizeof(dw8_heap_hdr_t);
            pthread_mutex_unlock(&g_heap_lock);
            if (zero_init && req > 0) {
                memset(DW8_PTR(payload_va), 0, req);
            }
            return payload_va;
        }
        prev_va = cur_va;
        cur_va = hdr->next_free;
    }

    /* Bump allocate from guest heap arena */
    uint32_t total = (uint32_t)sizeof(dw8_heap_hdr_t) + alloc_sz;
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
    hdr->req_size = req;
    hdr->block_size = alloc_sz;
    hdr->next_free = 0;

    uint32_t payload_va = hdr_va + (uint32_t)sizeof(dw8_heap_hdr_t);
    pthread_mutex_unlock(&g_heap_lock);

    /* Fresh mmap pages are zeroed, but zero explicitly if requested */
    if (zero_init && req > 0) {
        memset(DW8_PTR(payload_va), 0, req);
    }
    return payload_va;
}

uint32_t dw8_heap_size(uint32_t ptr) {
    if (ptr < DW8_HEAP_BASE + sizeof(dw8_heap_hdr_t) || ptr >= DW8_HEAP_END) {
        return 0xFFFFFFFFu;
    }
    pthread_mutex_lock(&g_heap_lock);
    dw8_heap_hdr_t *hdr = (dw8_heap_hdr_t *)DW8_PTR(ptr - (uint32_t)sizeof(dw8_heap_hdr_t));
    uint32_t sz = (hdr->magic == DW8_HEAP_MAGIC_ALLOC) ? hdr->req_size : 0xFFFFFFFFu;
    pthread_mutex_unlock(&g_heap_lock);
    return sz;
}

int dw8_heap_free(uint32_t ptr) {
    if (ptr == 0) return 1;
    if (ptr < DW8_HEAP_BASE + sizeof(dw8_heap_hdr_t) || ptr >= DW8_HEAP_END) {
        return 0;
    }
    uint32_t hdr_va = ptr - (uint32_t)sizeof(dw8_heap_hdr_t);
    pthread_mutex_lock(&g_heap_lock);
    dw8_heap_hdr_t *hdr = (dw8_heap_hdr_t *)DW8_PTR(hdr_va);
    if (hdr->magic != DW8_HEAP_MAGIC_ALLOC) {
        pthread_mutex_unlock(&g_heap_lock);
        return 0;
    }
    hdr->magic = DW8_HEAP_MAGIC_FREE;
    int bin = heap_bin_index(hdr->block_size);
    hdr->next_free = g_heap_bins[bin];
    g_heap_bins[bin] = hdr_va;
    pthread_mutex_unlock(&g_heap_lock);
    return 1;
}

uint32_t dw8_heap_realloc(uint32_t ptr, uint32_t new_size, int zero_init) {
    if (ptr == 0) {
        return dw8_heap_alloc(new_size, zero_init);
    }
    if (ptr < DW8_HEAP_BASE + sizeof(dw8_heap_hdr_t) || ptr >= DW8_HEAP_END) {
        return 0;
    }
    uint32_t hdr_va = ptr - (uint32_t)sizeof(dw8_heap_hdr_t);
    pthread_mutex_lock(&g_heap_lock);
    dw8_heap_hdr_t *hdr = (dw8_heap_hdr_t *)DW8_PTR(hdr_va);
    if (hdr->magic != DW8_HEAP_MAGIC_ALLOC) {
        pthread_mutex_unlock(&g_heap_lock);
        return 0;
    }
    uint32_t old_req = hdr->req_size;
    if (new_size <= hdr->block_size) {
        hdr->req_size = new_size;
        pthread_mutex_unlock(&g_heap_lock);
        if (zero_init && new_size > old_req) {
            memset((uint8_t *)DW8_PTR(ptr) + old_req, 0, new_size - old_req);
        }
        return ptr;
    }
    pthread_mutex_unlock(&g_heap_lock);

    uint32_t new_ptr = dw8_heap_alloc(new_size, zero_init);
    if (!new_ptr) return 0;
    if (old_req > 0) {
        memcpy(DW8_PTR(new_ptr), DW8_PTR(ptr), old_req);
    }
    dw8_heap_free(ptr);
    return new_ptr;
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
