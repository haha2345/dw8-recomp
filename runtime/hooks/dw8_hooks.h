/*
 * runtime/hooks/dw8_hooks.h
 *
 * Clean-room guest signature/pattern scanning and environment-driven hook
 * bisection toggle helper (`DW8_FORCE_ORIG=1` / `DW8_DISABLE_HOOK_<NAME>=1`).
 *
 * All runtime hook-table indirection (`dw8_register_hook` / `dw8_resolve_hook`)
 * has been eliminated in favor of compile/link-time strong `L_XXXXXXXX`
 * overrides over `weak, noinline` lifted entry wrappers.
 */
#ifndef DW8_HOOKS_H
#define DW8_HOOKS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DW8_PATTERN_SCAN_MIN_VA 0x00401000u  /* .text start */
#define DW8_PATTERN_SCAN_MAX_VA 0x00A4A000u  /* end of .rdata */

#if defined(__GNUC__) || defined(__clang__)
#define DW8_WEAK_ORIG __attribute__((weak))
#else
#define DW8_WEAK_ORIG
#endif

/*
 * Scan guest memory in [start_va, end_va) clamped to [0x00401000, 0x00A4A000)
 * for byte pattern `bytes` using `mask` ('x' = match byte, '?' = wildcard).
 * Returns the first matching guest VA, or 0 if not found / invalid arguments.
 */
uint32_t dw8_pattern_scan(uint32_t start_va, uint32_t end_va,
                          const uint8_t *bytes, const char *mask);

/* Returns 1 if hook `name` is disabled via DW8_FORCE_ORIG=1 or DW8_DISABLE_HOOK_<NAME>=1. */
int dw8_hook_is_disabled(const char *name);

#ifdef __cplusplus
}
#endif

#endif /* DW8_HOOKS_H */
