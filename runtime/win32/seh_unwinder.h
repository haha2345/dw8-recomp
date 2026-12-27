/*
 * runtime/win32/seh_unwinder.h
 *
 * SafeSEH table-driven exception handler validator and RaiseException /
 * RtlUnwind frame unwinder for DW8 Launch.exe (PE32 LoadConfig SEHandlerTable).
 */
#ifndef DW8_SEH_UNWINDER_H
#define DW8_SEH_UNWINDER_H

#include <setjmp.h>
#include <stdint.h>
#include "../core/cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Win32 EXCEPTION_DISPOSITION values */
#define DW8_EXCEPTION_CONTINUE_EXECUTION  0u
#define DW8_EXCEPTION_CONTINUE_SEARCH     1u
#define DW8_EXCEPTION_NESTED_EXCEPTION    2u
#define DW8_EXCEPTION_COLLIDED_UNWIND     3u

/* Win32 EXCEPTION_RECORD::ExceptionFlags */
#define DW8_EXCEPTION_NONCONTINUABLE      0x00000001u
#define DW8_EXCEPTION_UNWINDING           0x00000002u
#define DW8_EXCEPTION_EXIT_UNWIND         0x00000004u
#define DW8_EXCEPTION_STACK_INVALID       0x00000008u
#define DW8_EXCEPTION_NESTED_CALL         0x00000010u
#define DW8_EXCEPTION_TARGET_UNWIND       0x00000020u
#define DW8_EXCEPTION_COLLIDED_FLAG       0x00000040u
#define DW8_EXCEPTION_UNWIND_MASK         0x00000066u

#define DW8_SEH_MAX_HANDLERS              4096u

/* Host setjmp/longjmp frame for nested SEH unwind targets */
typedef struct dw8_seh_frame {
    jmp_buf               jb;
    uint32_t              target_frame;
    uint32_t              target_ip;
    uint32_t              return_value;
    uint32_t              exception_code;
    int                   active;
    struct dw8_seh_frame *prev;
} dw8_seh_frame_t;

/* SafeSEH table management (populated from PE LoadConfig SEHandlerTable) */
int      dw8_seh_init_safeseh_table(const uint32_t *handler_vas, uint32_t count);
void     dw8_seh_reset_safeseh_table(void);
uint32_t dw8_seh_get_safeseh_count(void);
int      dw8_seh_is_safeseh_enabled(void);
int      dw8_seh_is_valid_handler(uint32_t handler_va);

/* Host unwind frame stack helpers */
void dw8_seh_push_frame(dw8_seh_frame_t *frame, uint32_t target_frame, uint32_t target_ip);
void dw8_seh_pop_frame(dw8_seh_frame_t *frame);

/* SafeSEH-validated Win32 RaiseException & RtlUnwind handlers */
void dw8_seh_raise_exception(CPU *c);
void dw8_seh_rtl_unwind(CPU *c);

/* Weak _orig fallback hooks (honors DW8_FORCE_ORIG / DW8_DISABLE_HOOK_SEH) */
void dw8_seh_raise_exception_orig(CPU *c);
void dw8_seh_rtl_unwind_orig(CPU *c);

/* Register SEH shims in dispatch table (called by dw8_register_all_shims) */
void dw8_register_seh_shims(void);

#ifdef __cplusplus
}
#endif

#endif /* DW8_SEH_UNWINDER_H */
