/*
 * runtime/hooks/dw8_hooks.c
 *
 * Signature/pattern scanner over guest .text/.rdata and environment-based
 * DW8_FORCE_ORIG=1 / DW8_DISABLE_HOOK_<NAME>=1 bisection query helper.
 */
#include "dw8_hooks.h"
#include "../core/cpu.h"
#include "../core/mem.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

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
