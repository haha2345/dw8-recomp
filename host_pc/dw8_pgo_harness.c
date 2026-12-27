/*
 * host_pc/dw8_pgo_harness.c
 *
 * Offline ARM64 PGO instrumentation workload for dw8-recomp (Y700 Gen 5).
 * Compiled with NDK 28.2.13676358 aarch64-linux-android29-clang -static
 * -flto=thin -fprofile-generate=... using identical ARMv9.2-A+nosve +
 * -ffixed-x28 flags as libdw8recomp.so, and executed under /usr/bin/qemu-aarch64
 * with DW8_Y700_SIM=1 against DW8_RP6_Test/DW8 to emit .profraw ->
 * build/pgo/dw8_y700_sim.profdata.
 */
#define _POSIX_C_SOURCE 200809L

#include "../runtime/core/cpu.h"
#include "../runtime/core/dw8_abi.h"
#include "../runtime/core/dispatch.h"
#include "../runtime/core/mem.h"
#include "../runtime/core/pe_loader.h"
#include "../runtime/hooks/dw8_hooks.h"
#include "../runtime/sim/y700_sim.h"
#include "../runtime/win32/win32_common.h"
#include "../runtime/win32/archive_vfs.h"
#include "../runtime/win32/seh_unwinder.h"
#include "../runtime/d3d9_bridge/ui_glyphs.h"
#ifdef DW8_ENABLE_KTGL_HOOK
#include "../runtime/ktgl_hook/ktgl_hook.h"
#endif
#ifdef DW8_ENABLE_VK_ADRENO
#include "../tools/shader_lift/sm3_spv_emit.h"
#include "../runtime/vk_adreno/vk_adreno_backend.h"
#endif
#ifdef DW8_HAVE_Y700_SCHED
#include "../runtime/sched/dw8_sched.h"
#endif
#ifdef DW8_HAVE_Y700_TELEMETRY
#include "../runtime/sched/dw8_telemetry.h"
#endif

#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void *dw8_d3dx9_matrix_multiply(void *out, const void *m1, const void *m2);
extern void *dw8_d3dx9_matrix_inverse(void *out, float *out_det, const void *m);
extern int   dw8_input_script_parse(const char *spec);

/* Satisfy strong reference from user32_gdi32_shim.c when linking static ARM64 PGO harness */
__attribute__((weak)) void dw8_android_get_window_size(uint32_t *out_w, uint32_t *out_h) {
    if (out_w) *out_w = 3040u;
    if (out_h) *out_h = 1904u;
}

#ifdef __ANDROID__
/* Prevent static Bionic libc.a from pulling MOPS (cpyp/setp) IFUNC objects into dw8_pgo_harness_arm64
 * so the binary strictly passes check_arm64_isa.sh (SVE=0 MOPS=0 CSSC=0). */
extern void *__memmove_aarch64_simd(void *dst, const void *src, size_t n);
extern void *__memset_aarch64(void *dst, int c, size_t n);

__attribute__((used, visibility("hidden")))
void *__memmove_aarch64_mops(void *dst, const void *src, size_t n) {
    return __memmove_aarch64_simd(dst, src, n);
}

__attribute__((used, visibility("hidden")))
void *__memset_aarch64_mops(void *dst, int c, size_t n) {
    return __memset_aarch64(dst, c, n);
}

/* Satisfy __android_log_print references from M3/M4 Android telemetry when linking static qemu-aarch64 PGO harness */
__attribute__((weak, visibility("hidden")))
int __android_log_write(int prio, const char *tag, const char *text) {
    (void)prio; (void)tag; (void)text;
    return 0;
}

__attribute__((weak, visibility("hidden")))
int __android_log_vprint(int prio, const char *tag, const char *fmt, va_list ap) {
    (void)prio; (void)tag; (void)fmt; (void)ap;
    return 0;
}

__attribute__((weak, visibility("hidden")))
int __android_log_print(int prio, const char *tag, const char *fmt, ...) {
    (void)prio; (void)tag; (void)fmt;
    return 0;
}
#endif

static void pgo_exercise_memory_subsystem(void) {
    /* Exercise O(1) TLSF general heap across small, medium, and >2 MiB THP blocks */
    uint32_t ptrs[32];
    for (uint32_t round = 0; round < 16u; ++round) {
        for (uint32_t i = 0; i < 32u; ++i) {
            uint32_t sz = (i == 31u) ? (2u * 1024u * 1024u + 64u) : (128u + i * 1024u);
            ptrs[i] = dw8_heap_alloc(sz, (i & 1u) != 0u);
            if (ptrs[i]) {
                wr32(ptrs[i], 0xD8000000u | i);
            }
        }
        for (uint32_t i = 0; i < 32u; i += 2u) {
            if (ptrs[i]) ptrs[i] = dw8_heap_realloc(ptrs[i], 2048u + i * 256u, 1);
        }
        for (uint32_t i = 0; i < 32u; ++i) {
            if (ptrs[i]) dw8_heap_free(ptrs[i]);
        }
    }

    /* Exercise 640 MiB streaming isolation pool + level-transition MADV_DONTNEED */
    for (uint32_t k = 0; k < 8u; ++k) {
        uint32_t s = dw8_stream_pool_alloc(1024u * 1024u, 1);
        if (s) {
            wr32(s, 0x57EA0000u + k);
            dw8_stream_pool_free(s);
        }
    }
    dw8_mem_on_level_transition();
    (void)dw8_mem_check_guest_range(0x80000000ULL, 4096ULL);
}

static void pgo_exercise_runtime_subsystems(const char *game_dir) {
    /* 1. VFS & DPK/RES probing */
    if (game_dir && game_dir[0]) {
        (void)dw8_vfs_file_exists("RES/D00000E.bin");
        (void)dw8_vfs_file_exists("RES/M00000.bin");
        int dpk_parts = 0, dpk_entries = 0;
        dw8_vfs_get_dpk_stats(&dpk_parts, &dpk_entries);
    }

    /* 2. Pack-7 y700_glyphs polarity & synthetic glyph rendering */
    {
        uint8_t rgba_buf[64 * 64 * 4];
        memset(rgba_buf, 0, sizeof(rgba_buf));
        dw8_ui_set_glyph_layout(DW8_UI_GLYPH_LAYOUT_TOUCH);
        dw8_ui_render_glyph_bgra(DW8_UI_BTN_SOUTH, DW8_UI_GLYPH_LAYOUT_TOUCH, 64u, 64u, rgba_buf);
        dw8_ui_set_glyph_layout(DW8_UI_GLYPH_LAYOUT_XBOX);
        dw8_ui_render_glyph_bgra(DW8_UI_BTN_EAST, DW8_UI_GLYPH_LAYOUT_XBOX, 64u, 64u, rgba_buf);
        (void)dw8_ui_identify_pack7_tex(512u, 512u, 2048u, rgba_buf);
        dw8_ui_set_glyph_layout(DW8_UI_GLYPH_LAYOUT_TOUCH);
    }

#ifdef DW8_ENABLE_KTGL_HOOK
    /* 3. ktgl_hook 5-pass pipeline, 16:10 Hor+ projection, dirty UBO coalescing */
    dw8_ktgl_hook_init();
    for (uint32_t f = 0; f < 10u; ++f) {
        float proj_in[16] = {0}, proj_out[16] = {0};
        float c_vs[16] = {1.0f, 2.0f, 3.0f, 4.0f};
        float c_ps[16] = {0.5f, 0.25f, 0.75f, 1.0f};
        uint32_t vs_min = 0, vs_cnt = 0, ps_min = 0, ps_cnt = 0;

        dw8_ktgl_begin_frame(3040u, 1904u);
        dw8_ktgl_enter_pass(DW8_KTGL_PASS_SHADOW_LSP);
        dw8_ktgl_const_set_vs_f(0u, c_vs, 4u);
        dw8_ktgl_enter_pass(DW8_KTGL_PASS_GBUFFER_MODEL);
        proj_in[0] = 1.0f; proj_in[5] = 1.7777778f; proj_in[10] = 1.0f; proj_in[11] = 1.0f;
        (void)dw8_ktgl_on_set_transform(3u, proj_in, proj_out);
        dw8_ktgl_notify_draw(0, 128u);
        dw8_ktgl_enter_pass(DW8_KTGL_PASS_EFFECT);
        dw8_ktgl_const_set_ps_f(0u, c_ps, 4u);
        dw8_ktgl_notify_draw(0, 64u);
        dw8_ktgl_enter_pass(DW8_KTGL_PASS_POST_EFFECT);
        dw8_ktgl_enter_pass(DW8_KTGL_PASS_UI_2D);
        dw8_ktgl_notify_draw(1, 2u);
        (void)dw8_ktgl_coalesce_dirty_constants(&vs_min, &vs_cnt, &ps_min, &ps_cnt);
        dw8_ktgl_end_frame();
    }
    dw8_ktgl_hook_shutdown();
#endif

#ifdef DW8_ENABLE_VK_ADRENO
    /* 4. SM3.0 -> SPIR-V shader lifter & builtin SPIR-V modules */
    {
        for (int k = 0; k <= (int)DW8_VK_BUILTIN_FS_SGSR2_UPSCALE; ++k) {
            uint32_t *words = NULL;
            uint32_t wc = 0;
            if (dw8_vk_build_builtin_spv((dw8_vk_builtin_spv_kind_t)k, &words, &wc) == 0 && words) {
                (void)dw8_vk_spv_count_float16_types(words, wc);
                dw8_vk_free_spv_words(words);
            }
        }
        /* Minimal valid vs_3_0 (mov o0, v0; end) & ps_3_0 (mov oC0, c0; end) */
        const uint32_t vs_sm3[] = {
            0xFFFE0300u,
            0x0200001Fu, 0x80000000u, 0x900F0000u,
            0x02000001u, 0xE00F0000u, 0x90E40000u,
            0x0000FFFFu
        };
        const uint32_t ps_sm3[] = {
            0xFFFF0300u,
            0x02000001u, 0x800F0800u, 0xA0E40000u,
            0x0000FFFFu
        };
        dw8_vk_spv_options_t opts;
        memset(&opts, 0, sizeof(opts));
        opts.ps_allowed_loc_mask = 0xFFFFFFFFu;
        opts.strict_fp16_taint = 1;
        opts.water_refl_fp32 = 1;
        dw8_vk_shader_info_t info;
        char err[128] = "";
        if (dw8_vk_translate_sm3_to_spv(vs_sm3, sizeof(vs_sm3) / 4u, 0, &opts, &info, err, sizeof(err)) == 0) {
            dw8_vk_free_shader_info(&info);
        }
        if (dw8_vk_translate_sm3_to_spv(ps_sm3, sizeof(ps_sm3) / 4u, 1, &opts, &info, err, sizeof(err)) == 0) {
            dw8_vk_free_shader_info(&info);
        }
    }
#endif

#ifdef DW8_HAVE_Y700_SCHED
    /* 5. Oryon 2+6 scheduler, ADPF frame pacing, and lock-free rumble ring */
    {
        dw8_cpu_topo_t topo;
        dw8_sched_get_topology(&topo);
        (void)dw8_sched_target_ns_for_fps(60);
        for (int f = 0; f < 15; ++f) {
            dw8_sched_on_frame_end_v2(8300000ULL, 4200000ULL, 3900000ULL, 60);
        }
        dw8_rumble_push(16000u, 8000u, 40u);
        dw8_rumble_event_t ev;
        (void)dw8_rumble_pop(&ev);
    }
#endif

#ifdef DW8_HAVE_Y700_TELEMETRY
    /* 6. Y700 thermal & power telemetry snapshot */
    {
        dw8_telemetry_snapshot_t snap;
        char buf[256];
        dw8_telemetry_poll_once(&snap);
        dw8_telemetry_format_summary(&snap, buf, sizeof(buf));
    }
#endif
}

static void pgo_exercise_vcomp_and_math(void) {
    /* Exercise d3dx9 NEON math */
    uint32_t m1 = dw8_heap_alloc(64u, 1);
    uint32_t m2 = dw8_heap_alloc(64u, 1);
    uint32_t mo = dw8_heap_alloc(64u, 1);
    if (m1 && m2 && mo) {
        for (int i = 0; i < 4; ++i) {
            wrf32(m1 + (uint32_t)((i * 4 + i) * 4), 2.0);
            wrf32(m2 + (uint32_t)((i * 4 + i) * 4), 0.5);
        }
        float det = 0.0f;
        dw8_d3dx9_matrix_multiply(DW8_PTR(mo), DW8_PTR(m1), DW8_PTR(m2));
        dw8_d3dx9_matrix_inverse(DW8_PTR(m2), &det, DW8_PTR(mo));
    }
    if (m1) dw8_heap_free(m1);
    if (m2) dw8_heap_free(m2);
    if (mo) dw8_heap_free(mo);

    /* Exercise VCOMP100 thread pool + SafeSEH validation + pattern scan */
    (void)dw8_seh_get_safeseh_count();
    {
        uint32_t iat_procs = dw8_lookup_proc_address("VCOMP100.dll", "omp_get_num_procs");
        uint32_t sb = 0;
        uint32_t st = dw8_stack_alloc(DW8_MIN_THREAD_STACK_SIZE, &sb);
        uint32_t tb = dw8_tib_alloc(9001u, st, sb);
        if (iat_procs && st && tb) {
            CPU c;
            memset(&c, 0, sizeof(c));
            c.esp = st;
            c.fs_base = tb;
            push32(&c, 0x00401200u);
            dispatch(&c, iat_procs);
        }
        if (tb) dw8_tib_free(tb);
        if (sb) dw8_stack_free(sb, DW8_MIN_THREAD_STACK_SIZE);
    }
}

int main(int argc, char **argv) {
#if defined(__aarch64__) && defined(DW8_USE_FIXED_X28)
    uint64_t saved_x28 = dw8_x28_enter_host();
#endif

    const char *game_dir = "/mnt/d/BaiduNetdiskDownload/wushuang7/DW8_RP6_Test/DW8";
    const char *input_script = getenv("DW8_PGO_INPUT_SCRIPT");
    uint32_t max_frames = 20u;
    const char *env_frames = getenv("DW8_PGO_FRAMES");
    if (env_frames && env_frames[0]) {
        uint32_t parsed = (uint32_t)strtoul(env_frames, NULL, 10);
        if (parsed > 0u) max_frames = parsed;
    }

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--max-frames") == 0 && i + 1 < argc) {
            max_frames = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strncmp(argv[i], "--max-frames=", 13) == 0) {
            max_frames = (uint32_t)strtoul(argv[i] + 13, NULL, 10);
        } else if (strcmp(argv[i], "--input-script") == 0 && i + 1 < argc) {
            input_script = argv[++i];
        } else if (strncmp(argv[i], "--input-script=", 15) == 0) {
            input_script = argv[i] + 15;
        } else if (argv[i][0] != '-') {
            game_dir = argv[i];
        }
    }
    if ((!input_script || !input_script[0]) && max_frames >= 120u) {
        input_script = "40:SPACE:6,90:SPACE:6,140:RETURN:6,190:RETURN:6,225:RETURN:6";
    }

    /* Enable Y700 digital twin in headless simulation mode (no desktop ICD needed under qemu-aarch64) */
    setenv("DW8_Y700_SIM", "1", 0);
    setenv("DW8_HEADLESS", "1", 0);
    setenv("DW8_SKIP_MOVIES", "1", 0);
    setenv("DW8_VCOMP_THREADS", "4", 0);
    dw8_y700_sim_init(getenv("DW8_Y700_SIM_ALLOWLIST"));

    if (dw8_mem_init() != 0) {
        fprintf(stderr, "[pgo_harness] dw8_mem_init() failed\n");
#if defined(__aarch64__) && defined(DW8_USE_FIXED_X28)
        dw8_x28_exit_host(saved_x28);
#endif
        return 1;
    }
    dw8_x28_ensure_base();

#ifdef DW8_HAVE_Y700_SCHED
    dw8_sched_init();
#endif
#ifdef DW8_HAVE_Y700_TELEMETRY
    dw8_telemetry_init();
#endif

    dw8_win32_set_game_dir(game_dir);
    dw8_d3d9_set_max_frames(max_frames);
    if (dw8_dispatch_init() != 0) {
        fprintf(stderr, "[pgo_harness] dw8_dispatch_init() failed\n");
        dw8_mem_shutdown();
#if defined(__aarch64__) && defined(DW8_USE_FIXED_X28)
        dw8_x28_exit_host(saved_x28);
#endif
        return 1;
    }
    dw8_register_all_shims();
    if (input_script && input_script[0]) {
        dw8_input_script_parse(input_script);
    }

    pgo_exercise_memory_subsystem();

    char exe_path[1200];
    snprintf(exe_path, sizeof(exe_path), "%s/Launch.exe", game_dir);

    dw8_pe_info_t pe;
    memset(&pe, 0, sizeof(pe));
    int exit_code = 0;
    if (dw8_pe_load(exe_path, &pe) == 0) {
        pgo_exercise_runtime_subsystems(game_dir);
        pgo_exercise_vcomp_and_math();

        uint32_t stack_bottom = 0;
        uint32_t stack_top = dw8_stack_alloc(DW8_MAIN_STACK_SIZE, &stack_bottom);
        uint32_t tib_va = dw8_tib_alloc(1000u, stack_top, stack_bottom);
        if (stack_top && tib_va) {
            CPU cpu;
            memset(&cpu, 0, sizeof(cpu));
            cpu.esp = stack_top;
            cpu.fs_base = tib_va;
            cpu.eip = pe.entry_point_va;
            push32(&cpu, 0x0EFFFFFEu);

            fprintf(stderr, "[pgo_harness] Running Launch.exe (%u frames, lifted=%u) under qemu-aarch64 PGO...\n",
                    max_frames, g_dw8_lifted_count);

            jmp_buf exit_jb;
            dw8_win32_set_main_exit_jmpbuf(&exit_jb, 1);
            if (setjmp(exit_jb) == 0) {
                dispatch(&cpu, pe.entry_point_va);
                exit_code = (int)cpu.eax;
            } else {
                exit_code = 0;
            }
            dw8_win32_set_main_exit_jmpbuf(NULL, 0);
        }
    } else {
        fprintf(stderr, "[pgo_harness] Warning: %s not found; collecting runtime-only PGO profile\n", exe_path);
        (void)dw8_mem_commit(DW8_PATTERN_SCAN_MIN_VA, DW8_PATTERN_SCAN_MAX_VA - DW8_PATTERN_SCAN_MIN_VA, DW8_PROT_RW);
        pgo_exercise_runtime_subsystems(game_dir);
    }

    dw8_win32_request_process_exit(exit_code);
    dw8_d3d9_print_stats();
    dw8_dshow_shutdown();
    dw8_xaudio2_shutdown();
    dw8_d3d9_shutdown();
    dw8_dinput8_shutdown();
    dw8_vcomp_shutdown();
    dw8_win32_shutdown();
#ifdef DW8_HAVE_Y700_TELEMETRY
    dw8_telemetry_shutdown();
#endif
#ifdef DW8_HAVE_Y700_SCHED
    dw8_sched_shutdown();
#endif
    dw8_dispatch_shutdown();
    dw8_mem_shutdown();

#if defined(__aarch64__) && defined(DW8_USE_FIXED_X28)
    dw8_x28_exit_host(saved_x28);
#endif
    fprintf(stderr, "[pgo_harness] Completed PGO workload cleanly (exit=%d)\n", exit_code);
    return exit_code;
}
