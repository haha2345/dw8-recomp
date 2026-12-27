/*
 * runtime/hooks/dw8_hooks.c
 *
 * Signature/pattern scanner over guest .text/.rdata and Clean Hook registry
 * with DW8_FORCE_ORIG=1 / DW8_DISABLE_HOOK_<NAME>=1 fallback support.
 */
#include "dw8_hooks.h"
#include "../core/mem.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char          name[64];
    uint32_t      va;
    dw8_lifted_fn hook_fn;
    dw8_lifted_fn orig_fn;
} dw8_hook_entry_t;

static pthread_mutex_t  g_hooks_mtx = PTHREAD_MUTEX_INITIALIZER;
static dw8_hook_entry_t g_hooks[DW8_MAX_HOOKS];
static size_t           g_hook_count = 0;

static int env_truthy(const char *val) {
    if (!val || !val[0]) return 0;
    if (strcmp(val, "0") == 0) return 0;
    return 1;
}

int dw8_hook_is_disabled(const char *name) {
    const char *force_orig = getenv("DW8_FORCE_ORIG");
    if (env_truthy(force_orig)) {
        return 1;
    }
    if (!name || !name[0]) {
        return 0;
    }
    char env_name[96];
    static const char kPrefix[] = "DW8_DISABLE_HOOK_";
    size_t pos = sizeof(kPrefix) - 1u;
    memcpy(env_name, kPrefix, pos);

    for (size_t i = 0; name[i] != '\0' && pos + 1u < sizeof(env_name); ++i) {
        unsigned char ch = (unsigned char)name[i];
        env_name[pos++] = isalnum(ch) ? (char)toupper(ch) : '_';
    }
    env_name[pos] = '\0';

    return env_truthy(getenv(env_name));
}

uint32_t dw8_pattern_scan(uint32_t start_va, uint32_t end_va,
                          const uint8_t *bytes, const char *mask) {
    if (!g_dw8_mem_base || !bytes || !mask || !mask[0]) {
        return 0u;
    }

    size_t pat_len = strlen(mask);
    if (pat_len == 0u) {
        return 0u;
    }

    uint32_t lo = start_va;
    uint32_t hi = end_va;
    if (lo < DW8_PATTERN_SCAN_MIN_VA) lo = DW8_PATTERN_SCAN_MIN_VA;
    if (hi == 0u || hi > DW8_PATTERN_SCAN_MAX_VA) hi = DW8_PATTERN_SCAN_MAX_VA;
    if (hi <= lo || (size_t)(hi - lo) < pat_len) {
        return 0u;
    }

    const uint8_t *base = (const uint8_t *)DW8_PTR(lo);
    const size_t span = (size_t)(hi - lo);
    const size_t limit = span - pat_len;

    for (size_t off = 0; off <= limit; ++off) {
        const uint8_t *cur = base + off;
        size_t j = 0;
        for (; j < pat_len; ++j) {
            if (mask[j] != '?' && cur[j] != bytes[j]) {
                break;
            }
        }
        if (j == pat_len) {
            return lo + (uint32_t)off;
        }
    }
    return 0u;
}

int dw8_register_hook(const char *name, uint32_t va,
                      dw8_lifted_fn hook_fn, dw8_lifted_fn *out_orig) {
    if (!name || !name[0] || va == 0u || !hook_fn) {
        return -1;
    }

    pthread_mutex_lock(&g_hooks_mtx);

    /* Update existing hook at same VA if already registered */
    for (size_t i = 0; i < g_hook_count; ++i) {
        if (g_hooks[i].va == va) {
            dw8_lifted_fn prev = g_hooks[i].hook_fn;
            if (out_orig) {
                if (*out_orig == NULL) {
                    *out_orig = prev;
                } else {
                    g_hooks[i].orig_fn = *out_orig;
                }
            }
            snprintf(g_hooks[i].name, sizeof(g_hooks[i].name), "%s", name);
            g_hooks[i].hook_fn = hook_fn;
            if (g_hooks[i].orig_fn == NULL) {
                g_hooks[i].orig_fn = prev;
            }
            pthread_mutex_unlock(&g_hooks_mtx);
            return 0;
        }
    }

    if (g_hook_count >= DW8_MAX_HOOKS) {
        pthread_mutex_unlock(&g_hooks_mtx);
        return -1;
    }

    dw8_hook_entry_t *ent = &g_hooks[g_hook_count++];
    memset(ent, 0, sizeof(*ent));
    snprintf(ent->name, sizeof(ent->name), "%s", name);
    ent->va = va;
    ent->hook_fn = hook_fn;
    if (out_orig && *out_orig != NULL) {
        ent->orig_fn = *out_orig;
    }

    pthread_mutex_unlock(&g_hooks_mtx);
    return 0;
}

dw8_lifted_fn dw8_resolve_hook(uint32_t va, dw8_lifted_fn fallback_orig) {
    if (va == 0u) {
        return fallback_orig;
    }

    pthread_mutex_lock(&g_hooks_mtx);
    dw8_lifted_fn resolved = fallback_orig;
    for (size_t i = 0; i < g_hook_count; ++i) {
        if (g_hooks[i].va == va) {
            if (dw8_hook_is_disabled(g_hooks[i].name)) {
                resolved = fallback_orig ? fallback_orig : g_hooks[i].orig_fn;
            } else {
                resolved = g_hooks[i].hook_fn;
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_hooks_mtx);
    return resolved;
}

size_t dw8_hooks_count(void) {
    pthread_mutex_lock(&g_hooks_mtx);
    size_t n = g_hook_count;
    pthread_mutex_unlock(&g_hooks_mtx);
    return n;
}

void dw8_hooks_reset(void) {
    pthread_mutex_lock(&g_hooks_mtx);
    memset(g_hooks, 0, sizeof(g_hooks));
    g_hook_count = 0;
    pthread_mutex_unlock(&g_hooks_mtx);
}
