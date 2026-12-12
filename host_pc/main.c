/*
 * host_pc/main.c
 *
 * Desktop PC bring-up host for dw8-recomp.
 * Usage: dw8_host [--trace] [--max-frames N] <path-to-DW8-dir>
 */
#define _GNU_SOURCE
#include "../runtime/core/cpu.h"
#include "../runtime/core/dispatch.h"
#include "../runtime/core/mem.h"
#include "../runtime/core/pe_loader.h"
#include "../runtime/d3d9_bridge/dxvk_backend.h"
#include "../runtime/win32/win32_common.h"
#ifdef DW8_ENABLE_FAUDIO
#include "../runtime/audio/faudio_backend.h"
#endif
#ifdef DW8_ENABLE_SDL2
#include "../runtime/input/sdl_input_backend.h"
#endif

#include <dlfcn.h>
#include <execinfo.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <ucontext.h>
#include <unistd.h>

/* Optional 1 kHz SIGPROF PC sampler when DW8_PROFILE_OUT=<path> is set (zero overhead when unset) */
#if defined(__x86_64__)
#define DW8_PROF_MAX_SAMPLES 1048576u
static void    *g_prof_pcs[DW8_PROF_MAX_SAMPLES];
static uint32_t g_prof_count = 0;
static char     g_prof_out_path[512] = "";

static void dw8_prof_handler(int sig, siginfo_t *info, void *uctx) {
    (void)sig; (void)info;
    ucontext_t *uc = (ucontext_t *)uctx;
    uint32_t idx = __atomic_fetch_add(&g_prof_count, 1u, __ATOMIC_RELAXED);
    if (idx < DW8_PROF_MAX_SAMPLES && uc) {
        g_prof_pcs[idx] = (void *)(uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    }
}

static void dw8_prof_dump(void) {
    struct itimerval z;
    memset(&z, 0, sizeof(z));
    setitimer(ITIMER_PROF, &z, NULL);
    if (!g_prof_out_path[0]) return;
    uint32_t n = __atomic_load_n(&g_prof_count, __ATOMIC_RELAXED);
    if (n > DW8_PROF_MAX_SAMPLES) n = DW8_PROF_MAX_SAMPLES;
    FILE *fp = fopen(g_prof_out_path, "w");
    if (!fp) return;
    fprintf(fp, "# total_samples=%u\n", n);
    for (uint32_t i = 0; i < n; ++i) {
        Dl_info dli;
        if (dladdr(g_prof_pcs[i], &dli) && dli.dli_sname) {
            fprintf(fp, "%s\n", dli.dli_sname);
        } else {
            fprintf(fp, "0x%llx\n", (unsigned long long)(uintptr_t)g_prof_pcs[i]);
        }
    }
    fclose(fp);
}

static void dw8_install_profiler_if_enabled(void) {
    const char *out = getenv("DW8_PROFILE_OUT");
    if (!out || !out[0]) return;
    snprintf(g_prof_out_path, sizeof(g_prof_out_path), "%s", out);
    atexit(dw8_prof_dump);
    struct sigaction sp;
    memset(&sp, 0, sizeof(sp));
    sp.sa_sigaction = dw8_prof_handler;
    sp.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sp.sa_mask);
    sigaction(SIGPROF, &sp, NULL);
    struct itimerval it;
    it.it_interval.tv_sec = 0;
    it.it_interval.tv_usec = 1000; /* 1 kHz */
    it.it_value = it.it_interval;
    setitimer(ITIMER_PROF, &it, NULL);
    fprintf(stderr, "[prof] Enabled 1 kHz SIGPROF PC profiler -> %s\n", g_prof_out_path);
}
#else
static void dw8_install_profiler_if_enabled(void) {}
#endif

static void dw8_crash_handler(int sig, siginfo_t *info, void *ucontext) {
    (void)ucontext;
    const char *sname = (sig == SIGSEGV) ? "SIGSEGV" :
                        (sig == SIGBUS)  ? "SIGBUS"  :
                        (sig == SIGILL)  ? "SIGILL"  :
                        (sig == SIGFPE)  ? "SIGFPE"  : "SIGNAL";
    uintptr_t fault = info ? (uintptr_t)info->si_addr : 0;
    uintptr_t base  = (uintptr_t)g_dw8_mem_base;

    char msg[512];
    int len = 0;
    if (base != 0 && fault >= base && (fault - base) < (uintptr_t)DW8_MEM_WINDOW_SIZE) {
        uint32_t guest_va = (uint32_t)(fault - base);
        len = snprintf(msg, sizeof(msg),
                       "\n[CRASH] %s (si_code=%d) host_addr=0x%llx mem_base=0x%llx -> guest_va=0x%08X\n",
                       sname, info ? info->si_code : 0,
                       (unsigned long long)fault, (unsigned long long)base, guest_va);
    } else {
        len = snprintf(msg, sizeof(msg),
                       "\n[CRASH] %s (si_code=%d) host_addr=0x%llx mem_base=0x%llx (outside 4 GiB guest window)\n",
                       sname, info ? info->si_code : 0,
                       (unsigned long long)fault, (unsigned long long)base);
    }
    if (len > 0) (void)write(STDERR_FILENO, msg, (size_t)len);

    void *bt[32];
    int n = backtrace(bt, 32);
    if (n > 0) {
        const char *hdr = "[CRASH] Native backtrace:\n";
        (void)write(STDERR_FILENO, hdr, strlen(hdr));
        backtrace_symbols_fd(bt, n, STDERR_FILENO);
    }
    _exit(128 + sig);
}

static void dw8_usr1_handler(int sig) {
    (void)sig;
    const char *hdr = "\n[DIAG] SIGUSR1 native backtrace:\n";
    (void)write(STDERR_FILENO, hdr, strlen(hdr));
    void *bt[32];
    int n = backtrace(bt, 32);
    if (n > 0) backtrace_symbols_fd(bt, n, STDERR_FILENO);
}

static void dw8_install_crash_handler(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = dw8_crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);

    struct sigaction su;
    memset(&su, 0, sizeof(su));
    su.sa_handler = dw8_usr1_handler;
    sigemptyset(&su.sa_mask);
    sigaction(SIGUSR1, &su, NULL);
}

int main(int argc, char **argv) {
    const char *game_dir = NULL;
    int trace = 0;
    uint32_t max_frames = 0;
    struct { uint32_t frame; const char *path; } dumps[32];
    int num_dumps = 0;
    const char *input_scripts[16];
    int num_scripts = 0;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--trace") == 0) {
            trace = 1;
        } else if (strcmp(argv[i], "--max-frames") == 0 && i + 1 < argc) {
            max_frames = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strncmp(argv[i], "--max-frames=", 13) == 0) {
            max_frames = (uint32_t)strtoul(argv[i] + 13, NULL, 10);
        } else if (strcmp(argv[i], "--dump-frame") == 0 && i + 2 < argc) {
            uint32_t df = (uint32_t)strtoul(argv[++i], NULL, 10);
            const char *dp = argv[++i];
            if (df > 0 && dp && num_dumps < 32) {
                dumps[num_dumps].frame = df;
                dumps[num_dumps].path  = dp;
                num_dumps++;
            }
        } else if (strcmp(argv[i], "--input-script") == 0 && i + 1 < argc) {
            if (num_scripts < 16) input_scripts[num_scripts++] = argv[++i];
        } else if (strncmp(argv[i], "--input-script=", 15) == 0) {
            if (num_scripts < 16) input_scripts[num_scripts++] = argv[i] + 15;
        } else if (!game_dir) {
            game_dir = argv[i];
        }
    }

    if (!game_dir) {
        fprintf(stderr, "Usage: %s [--trace] [--max-frames N] [--dump-frame N out.ppm ...] [--input-script \"frame:key:dur,...\"] <path-to-DW8-dir>\n", argv[0]);
        return 1;
    }

    dw8_install_crash_handler();
    dw8_install_profiler_if_enabled();

    if (dw8_mem_init() != 0) {
        fprintf(stderr, "[host] Failed to initialize 4 GiB guest memory window\n");
        return 1;
    }

    dw8_win32_set_game_dir(game_dir);
    dw8_d3d9_set_max_frames(max_frames);
    for (int i = 0; i < num_dumps; ++i) {
        dw8_d3d9_add_dump_frame(dumps[i].frame, dumps[i].path);
    }
    for (int i = 0; i < num_scripts; ++i) {
        dw8_input_script_parse(input_scripts[i]);
    }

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

    volatile int exit_code = 0;
    jmp_buf main_exit_jb;
    dw8_win32_set_main_exit_jmpbuf(&main_exit_jb, 1);
    if (setjmp(main_exit_jb) == 0) {
        dispatch(&cpu, pe.entry_point_va);
        exit_code = (int)cpu.eax;
        fprintf(stderr, "[host] Main thread returned cleanly: EAX=0x%08X\n", cpu.eax);
    } else {
        exit_code = 0;
        fprintf(stderr, "[host] Main thread exited cooperatively via ExitProcess/TerminateProcess\n");
    }
    dw8_win32_set_main_exit_jmpbuf(NULL, 0);

    dw8_win32_request_process_exit(exit_code);
    dw8_dshow_shutdown();
    dw8_xaudio2_shutdown();
#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_shutdown();
#endif
    dw8_d3d9_shutdown();
    dw8_dinput8_shutdown();
#ifdef DW8_ENABLE_SDL2
    dw8_sdl_shutdown();
#endif
    dw8_vcomp_shutdown();
    dw8_win32_shutdown();
    dw8_dispatch_shutdown();
    dw8_mem_shutdown();
    return exit_code;
}
