/*
 * runtime/hooks/dw8_hooks.h
 *
 * Clean-room guest signature/pattern scanning and Clean Hook / _orig
 * weak-symbol fallback registry (SPEC §4.1.1).
 */
#ifndef DW8_HOOKS_H
#define DW8_HOOKS_H

#include <stddef.h>
#include <stdint.h>
#include "../core/cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DW8_PATTERN_SCAN_MIN_VA 0x00401000u  /* .text start */
#define DW8_PATTERN_SCAN_MAX_VA 0x00A4A000u  /* end of .rdata */
#define DW8_MAX_HOOKS           512u

/* Weak-symbol declaration helper for _orig fallback targets */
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

/*
 * Register a Clean Hook at guest `va`.
 * - `name`: logical hook name (checked against DW8_DISABLE_HOOK_<NAME>=1).
 * - `hook_fn`: replacement lifted/native function.
 * - `out_orig`: optional pointer; if non-NULL and `*out_orig` is NULL, receives
 *   any previously registered hook at `va`. If `*out_orig` is pre-populated
 *   (e.g. weak `L_XXXXXXXX_orig`), it is stored as the fallback target.
 * Returns 0 on success, -1 on invalid args or table full.
 */
int dw8_register_hook(const char *name, uint32_t va,
                      dw8_lifted_fn hook_fn, dw8_lifted_fn *out_orig);

/*
 * Resolve active function for `va`, honoring DW8_FORCE_ORIG=1 and
 * DW8_DISABLE_HOOK_<NAME>=1 without relinking.
 * If a hook is registered and active, returns hook_fn; otherwise returns
 * `fallback_orig` (or stored `orig_fn` if `fallback_orig` is NULL).
 */
dw8_lifted_fn dw8_resolve_hook(uint32_t va, dw8_lifted_fn fallback_orig);

/* Returns 1 if hook `name` is disabled via DW8_FORCE_ORIG=1 or DW8_DISABLE_HOOK_<NAME>=1. */
int dw8_hook_is_disabled(const char *name);

/* Introspection & teardown */
size_t dw8_hooks_count(void);
void   dw8_hooks_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* DW8_HOOKS_H */
