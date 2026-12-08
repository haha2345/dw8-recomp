/*
 * host_pc/main.c
 *
 * Desktop PC bring-up host for dw8-recomp.
 * Usage: dw8_host [--trace] <path-to-DW8-dir>
 */
#include "../runtime/core/cpu.h"
#include "../runtime/core/dispatch.h"
#include "../runtime/core/mem.h"
#include "../runtime/core/pe_loader.h"
#include "../runtime/win32/win32_common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    const char *game_dir = NULL;
    int trace = 0;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--trace") == 0) {
            trace = 1;
        } else if (!game_dir) {
            game_dir = argv[i];
        }
    }

    if (!game_dir) {
        fprintf(stderr, "Usage: %s [--trace] <path-to-DW8-dir>\n", argv[0]);
        return 1;
    }

    if (dw8_mem_init() != 0) {
        fprintf(stderr, "[host] Failed to initialize 4 GiB guest memory window\n");
        return 1;
    }

    dw8_win32_set_game_dir(game_dir);

    if (dw8_dispatch_init() != 0) {
        fprintf(stderr, "[host] Failed to initialize dispatcher\n");
        return 1;
    }
    if (trace) dw8_dispatch_set_trace(1);

    dw8_register_all_shims();

    char exe_path[1200];
    snprintf(exe_path, sizeof(exe_path), "%s/Launch.exe", game_dir);

    dw8_pe_info_t pe;
    if (dw8_pe_load(exe_path, &pe) != 0) {
        fprintf(stderr, "[host] Failed to load %s\n", exe_path);
        return 1;
    }

    fprintf(stderr,
            "[host] Loaded Launch.exe: ImageBase=0x%08X Entry=0x%08X "
            "Sections=%u (skipped=%u) DLLs=%u Imports=%u/%u resolved (unresolved=%u)\n",
            pe.image_base, pe.entry_point_va,
            pe.loaded_sections, pe.skipped_sections,
            pe.dll_count, pe.resolved_imports, pe.total_imports, pe.unresolved_imports);

    uint32_t stack_bottom = 0;
    uint32_t stack_top = dw8_stack_alloc(DW8_MAIN_STACK_SIZE, &stack_bottom);
    uint32_t tib_va = dw8_tib_alloc(1000u, stack_top, stack_bottom);
    if (!stack_top || !tib_va) {
        fprintf(stderr, "[host] Failed to allocate main thread stack/TIB\n");
        return 1;
    }

    CPU cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.esp = stack_top;
    cpu.fs_base = tib_va;
    cpu.eip = pe.entry_point_va;

    fprintf(stderr, "[host] Starting main thread: ESP=0x%08X FS_BASE=0x%08X Entry=0x%08X (lifted=%u)\n",
            cpu.esp, cpu.fs_base, pe.entry_point_va, g_dw8_lifted_count);

    push32(&cpu, 0x0EFFFFFEu); /* sentinel return address */
    dispatch(&cpu, pe.entry_point_va);

    fprintf(stderr, "[host] Main thread returned cleanly: EAX=0x%08X\n", cpu.eax);
    dw8_dispatch_shutdown();
    dw8_mem_shutdown();
    return (int)cpu.eax;
}
