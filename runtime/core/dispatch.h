/*
 * runtime/core/dispatch.h
 *
 * Central function/import/COM dispatcher and shim registration interface.
 */
#ifndef DW8_RECOMP_DISPATCH_H
#define DW8_RECOMP_DISPATCH_H

#include <stdint.h>
#include "cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Lifted function table contract (defined by libdw8_lifted.a or smoke_test stub) */
typedef struct {
    uint32_t      va;
    dw8_lifted_fn fn;
} dw8_func_entry_t;

extern const dw8_func_entry_t g_dw8_lifted_funcs[];
extern const uint32_t         g_dw8_lifted_count;

/* Shim callback type */
typedef void (*dw8_shim_fn)(CPU *c);

/* Calling convention helpers for x86-32 shims */
#define DW8_ARG(c, n)                 rd32((c)->esp + 4u + 4u * (uint32_t)(n))
#define DW8_ARG64(c, n)               ((uint64_t)DW8_ARG((c), (n)) | ((uint64_t)DW8_ARG((c), (n) + 1) << 32))
#define DW8_RET_STDCALL(c, nargs, v)  do { (c)->eax = (uint32_t)(v); (c)->esp += 4u + 4u * (uint32_t)(nargs); } while (0)
#define DW8_RET_STDCALL_VOID(c, n)    do { (c)->esp += 4u + 4u * (uint32_t)(n); } while (0)
#define DW8_RET_CDECL(c, v)           do { (c)->eax = (uint32_t)(v); (c)->esp += 4u; } while (0)
#define DW8_RET_CDECL_VOID(c)         do { (c)->esp += 4u; } while (0)
#define DW8_RET_THISCALL(c, nargs, v) do { (c)->eax = (uint32_t)(v); (c)->esp += 4u + 4u * (uint32_t)(nargs); } while (0)

/* Dispatcher initialization & teardown */
int  dw8_dispatch_init(void);
void dw8_dispatch_shutdown(void);
void dw8_dispatch_set_trace(int enabled);

/* Tail-jump dispatch alias used by lifted switch tables / indirect jumps */
void dispatch_jmp(CPU *c, uint32_t target_va);

/* Fast lifted-table lookup (checks dw8_hooks overrides; returns NULL for IAT/COM/unknown VAs) */
dw8_lifted_fn dw8_lookup_fn(uint32_t va);

/* Pure binary-search lookup in g_dw8_lifted_funcs[] (bypasses dw8_hooks & runtime overrides) */
dw8_lifted_fn dw8_dispatch_find_lifted(uint32_t va);

/* Override an entry in the dispatch lookup table (used by game-specific patch TUs) */
void dw8_dispatch_override_lifted(uint32_t va, dw8_lifted_fn fn);

/* Direct-callable native CRT overrides (also registered in dispatch table for indirect calls) */
void dw8_crt_native_memcpy(CPU *c);
void dw8_crt_native_memmove(CPU *c);
void dw8_crt_native_memset(CPU *c);

/* Import shim registration & resolution */
uint32_t dw8_register_import(const char *dll, const char *name, dw8_shim_fn fn);
int      dw8_resolve_import(const char *dll, const char *name, uint32_t *out_thunk_va);
uint32_t dw8_lookup_proc_address(const char *dll, const char *name);

/* COM method thunk registration (returns synthetic VA in 0x0E100000..0x0E17FFFF) */
uint32_t dw8_register_com_method(const char *iface_name, const char *method_name, dw8_shim_fn fn);

/* Helper to build a guest COM vtable in the COM arena */
uint32_t dw8_com_build_vtable(const char *iface_name, const char *const *method_names,
                              const dw8_shim_fn *fns, uint32_t count);

/* Diagnostic helper */
void dw8_dump_cpu(const CPU *c, const char *reason, uint32_t target_va);

/* Master registration entry point (registers all 12 DLLs / 201 imports) */
void dw8_register_all_shims(void);

/* Subsystem shim registration hooks */
void dw8_register_kernel32_shims(void);
void dw8_register_user32_gdi32_shims(void);
void dw8_register_advapi32_shell32_winmm_ole32_shims(void);
void dw8_register_steam_shims(void);
void dw8_register_vcomp_shims(void);
void dw8_register_d3d9_shims(void);
void dw8_register_dinput8_shims(void);

#ifdef __cplusplus
}
#endif

#endif /* DW8_RECOMP_DISPATCH_H */
