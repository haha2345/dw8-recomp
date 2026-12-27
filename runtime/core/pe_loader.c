/*
 * runtime/core/pe_loader.c
 *
 * Portable PE32 loader for Launch.exe.
 * Uses only explicit little-endian reads so it works cleanly on x86_64 and ARM64.
 */
#include "pe_loader.h"
#include "dispatch.h"
#include "mem.h"
#include "../win32/archive_vfs.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__GNUC__) || defined(__clang__)
__attribute__((weak)) extern int dw8_seh_init_safeseh_table(const uint32_t *handler_vas, uint32_t count);
#else
extern int dw8_seh_init_safeseh_table(const uint32_t *handler_vas, uint32_t count);
#endif

static uint16_t get_u16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t get_u32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

int dw8_pe_load(const char *exe_path, dw8_pe_info_t *out_info) {
    if (!exe_path || !g_dw8_mem_base) return -1;

    uint8_t *buf = NULL;
    size_t fsize = 0u;
    FILE *fp = fopen(exe_path, "rb");
    if (fp) {
        if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return -1; }
        long fsize_l = ftell(fp);
        if (fsize_l <= 0x100) { fclose(fp); return -1; }
        fsize = (size_t)fsize_l;
        rewind(fp);

        buf = (uint8_t *)malloc(fsize);
        if (!buf) { fclose(fp); return -1; }
        if (fread(buf, 1, fsize, fp) != fsize) {
            fprintf(stderr, "[pe_loader] Short read on %s\n", exe_path);
            free(buf);
            fclose(fp);
            return -1;
        }
        fclose(fp);
    } else if (dw8_archive_is_mounted() &&
               dw8_archive_read_entire_file("Launch.exe", &buf, &fsize) == 0 &&
               buf != NULL && fsize > 0x100) {
        fprintf(stderr, "[pe_loader] Loaded Launch.exe directly from mounted archive (%zu bytes)\n", fsize);
    } else {
        fprintf(stderr, "[pe_loader] Failed to open %s: %s\n", exe_path, strerror(errno));
        return -1;
    }

    /* Validate DOS + PE signatures */
    if (get_u16(buf) != 0x5A4Du) { /* "MZ" */
        fprintf(stderr, "[pe_loader] Not an MZ executable\n");
        free(buf);
        return -1;
    }
    uint32_t pe_off = get_u32(buf + 0x3Cu);
    if (pe_off + 0xF8u > fsize || get_u32(buf + pe_off) != 0x00004550u) { /* "PE\0\0" */
        fprintf(stderr, "[pe_loader] Invalid PE header\n");
        free(buf);
        return -1;
    }

    const uint8_t *coff = buf + pe_off + 4u;
    uint16_t machine       = get_u16(coff + 0);
    uint16_t num_sections  = get_u16(coff + 2);
    uint16_t opt_hdr_size  = get_u16(coff + 16);

    if (machine != 0x014Cu) { /* IMAGE_FILE_MACHINE_I386 */
        fprintf(stderr, "[pe_loader] Unsupported PE machine 0x%04X (expected i386)\n", machine);
        free(buf);
        return -1;
    }

    const uint8_t *opt = coff + 20u;
    uint16_t opt_magic = get_u16(opt + 0);
    if (opt_magic != 0x010Bu) { /* PE32 */
        fprintf(stderr, "[pe_loader] Unsupported PE optional header magic 0x%04X\n", opt_magic);
        free(buf);
        return -1;
    }

    uint32_t entry_rva       = get_u32(opt + 16);
    uint32_t image_base      = get_u32(opt + 28);
    uint32_t size_of_image   = get_u32(opt + 56);
    uint32_t size_of_headers = get_u32(opt + 60);
    uint32_t num_data_dirs   = get_u32(opt + 92);

    uint32_t import_dir_rva  = 0;
    uint32_t import_dir_size = 0;
    if (num_data_dirs >= 2) {
        import_dir_rva  = get_u32(opt + 96 + 8);
        import_dir_size = get_u32(opt + 96 + 12);
    }

    uint32_t load_cfg_rva  = 0;
    uint32_t load_cfg_size = 0;
    if (num_data_dirs >= 11) {
        load_cfg_rva  = get_u32(opt + 96 + 10 * 8);
        load_cfg_size = get_u32(opt + 96 + 10 * 8 + 4);
    }

    dw8_pe_info_t info;
    memset(&info, 0, sizeof(info));
    info.image_base     = image_base;
    info.image_size     = size_of_image;
    info.entry_point_va = image_base + entry_rva;
    info.section_count  = num_sections;

    g_image_delta = 0;
#ifndef DW8_DYNAMIC_IMAGE_DELTA
    if (image_base != DW8_IMAGE_BASE) {
        fprintf(stderr, "[pe_loader] FATAL: expected fixed ImageBase 0x%08X, got 0x%08X\n",
                DW8_IMAGE_BASE, image_base);
        free(buf);
        return -1;
    }
#endif

    /* Commit and copy PE headers */
    if (dw8_mem_commit(image_base, size_of_headers, DW8_PROT_RW) != 0) {
        free(buf);
        return -1;
    }
    size_t hdr_copy = size_of_headers < fsize ? size_of_headers : fsize;
    memcpy(DW8_PTR(image_base), buf, hdr_copy);

    /* Load sections (skipping .bind) */
    const uint8_t *sec_tbl = opt + opt_hdr_size;
    for (uint16_t i = 0; i < num_sections; ++i) {
        const uint8_t *sec = sec_tbl + (size_t)i * 40u;
        char sec_name[9];
        memcpy(sec_name, sec, 8);
        sec_name[8] = '\0';

        uint32_t vsize    = get_u32(sec + 8);
        uint32_t vaddr    = get_u32(sec + 12);
        uint32_t raw_size = get_u32(sec + 16);
        uint32_t raw_off  = get_u32(sec + 20);
        uint32_t chars    = get_u32(sec + 36);

        if (strcmp(sec_name, ".bind") == 0) {
            info.skipped_sections++;
            continue;
        }

        uint32_t map_size = vsize > raw_size ? vsize : raw_size;
        if (map_size == 0) continue;

        /* Keep loaded sections RW during IAT patching (and data/bss stay RW).
         * Lifted C code executes natively on host, not from guest .text, so
         * guest pages only need read/write permissions. */
        (void)chars;
        if (dw8_mem_commit(image_base + vaddr, map_size, DW8_PROT_RW) != 0) {
            fprintf(stderr, "[pe_loader] Failed to commit section %s at 0x%08X\n",
                    sec_name, image_base + vaddr);
            free(buf);
            return -1;
        }
        memset(DW8_PTR(image_base + vaddr), 0, map_size);

        if (raw_size > 0 && raw_off < fsize) {
            size_t to_copy = raw_size;
            if (raw_off + to_copy > fsize) to_copy = fsize - raw_off;
            memcpy(DW8_PTR(image_base + vaddr), buf + raw_off, to_copy);
        }
        info.loaded_sections++;
    }

    free(buf);

    /* Walk PE Import Directory and patch guest IAT slots with synthetic thunks */
    if (import_dir_rva != 0 && import_dir_size >= 20) {
        uint32_t desc_va = image_base + import_dir_rva;
        while (1) {
            uint32_t orig_first_thunk = rd32(desc_va + 0);
            uint32_t name_rva         = rd32(desc_va + 12);
            uint32_t first_thunk      = rd32(desc_va + 16);

            if (orig_first_thunk == 0 && name_rva == 0 && first_thunk == 0) {
                break;
            }
            info.dll_count++;

            char dll_name[128];
            dw8_read_cstr(image_base + name_rva, dll_name, sizeof(dll_name));

            uint32_t lookup_rva = orig_first_thunk ? orig_first_thunk : first_thunk;
            uint32_t idx = 0;
            while (1) {
                uint32_t thunk_val = rd32(image_base + lookup_rva + idx * 4u);
                if (thunk_val == 0) break;

                char func_name[192];
                if (thunk_val & 0x80000000u) {
                    snprintf(func_name, sizeof(func_name), "Ordinal_%u", thunk_val & 0xFFFFu);
                } else {
                    /* IMAGE_IMPORT_BY_NAME: 2-byte hint + ASCII name */
                    dw8_read_cstr(image_base + thunk_val + 2u, func_name, sizeof(func_name));
                }

                uint32_t synth_va = 0;
                int resolved = dw8_resolve_import(dll_name, func_name, &synth_va);
                wr32(image_base + first_thunk + idx * 4u, synth_va);

                info.total_imports++;
                if (resolved) {
                    info.resolved_imports++;
                } else {
                    info.unresolved_imports++;
                    fprintf(stderr, "[pe_loader] UNRESOLVED IMPORT: %s!%s (IAT=0x%08X -> stub 0x%08X)\n",
                            dll_name, func_name, image_base + first_thunk + idx * 4u, synth_va);
                }
                idx++;
            }

            desc_va += 20u;
        }
    }

    /* Parse LoadConfig Directory (DD[10]) and populate SafeSEH handler table */
    if (load_cfg_rva != 0u && load_cfg_size >= 0x40u && load_cfg_rva + 0x48u <= size_of_image) {
        uint32_t lc_va = image_base + load_cfg_rva;
        uint32_t lc_struct_size = rd32(lc_va + 0x00u);
        if (lc_struct_size >= 0x48u) {
            uint32_t seh_tbl_va = rd32(lc_va + 0x40u);
            uint32_t seh_cnt    = rd32(lc_va + 0x44u);
            if (seh_tbl_va >= image_base && seh_tbl_va < image_base + size_of_image &&
                seh_cnt > 0u && seh_cnt <= 4096u &&
                (uint64_t)(seh_tbl_va - image_base) + (uint64_t)seh_cnt * 4u <= size_of_image) {
                uint32_t *handler_vas = (uint32_t *)malloc((size_t)seh_cnt * sizeof(uint32_t));
                if (handler_vas) {
                    for (uint32_t i = 0u; i < seh_cnt; ++i) {
                        uint32_t rva = rd32(seh_tbl_va + i * 4u);
                        handler_vas[i] = image_base + rva;
                    }
                    info.seh_table_va = seh_tbl_va;
                    info.seh_handler_count = seh_cnt;
                    if ((uintptr_t)dw8_seh_init_safeseh_table != 0u) {
                        dw8_seh_init_safeseh_table(handler_vas, seh_cnt);
                    }
                    free(handler_vas);
                }
            }
        }
    }

    if (out_info) *out_info = info;
    return 0;
}
