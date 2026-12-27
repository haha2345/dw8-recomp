/*
 * runtime/core/pe_loader.h
 *
 * PE32 loader for Launch.exe into the flat 4 GiB guest window.
 * Maps PE headers and all sections (skipping .bind), then resolves the
 * Import Directory into synthetic IAT thunks.
 */
#ifndef DW8_RECOMP_PE_LOADER_H
#define DW8_RECOMP_PE_LOADER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t image_base;
    uint32_t image_size;
    uint32_t entry_point_va;
    uint32_t section_count;
    uint32_t loaded_sections;
    uint32_t skipped_sections;
    uint32_t dll_count;
    uint32_t total_imports;
    uint32_t resolved_imports;
    uint32_t unresolved_imports;
    uint32_t seh_table_va;
    uint32_t seh_handler_count;
} dw8_pe_info_t;

/* Loads a PE32 executable into guest memory at its native ImageBase. */
int dw8_pe_load(const char *exe_path, dw8_pe_info_t *out_info);

#ifdef __cplusplus
}
#endif

#endif /* DW8_RECOMP_PE_LOADER_H */
