/*
 * host_pc/main.c
 *
 * Desktop PC bring-up host for dw8-recomp.
 * Usage: dw8_host [--trace] [--max-frames N] <path-to-DW8-dir>
 */
#define _GNU_SOURCE
#include "../runtime/core/cpu.h"
#include "../runtime/core/dw8_abi.h"
#include "../runtime/core/dispatch.h"
#include "../runtime/core/dw8_stub_tracker.h"
#include "../runtime/core/mem.h"
#include "../runtime/core/pe_loader.h"
#include "../runtime/debug/dw8_crash_handler.h"
#include "../runtime/debug/dw8_ring_log.h"
#include "../runtime/d3d9_bridge/dxvk_backend.h"
#include "../runtime/win32/atomic_file.h"
#include "../runtime/win32/win32_common.h"

/* Frozen handshake with wp-a5-sim (runtime/input/dinput8_shim.c) */
extern int dw8_input_load_state_script(const char *path_or_inline) __attribute__((weak));
#ifdef DW8_ENABLE_FAUDIO
#include "../runtime/audio/faudio_backend.h"
#endif
#ifdef DW8_ENABLE_SDL2
#include "../runtime/input/sdl_input_backend.h"
#endif
#ifdef DW8_HAVE_Y700_SCHED
#include "../runtime/sched/dw8_sched.h"
#endif
#ifdef DW8_HAVE_Y700_TELEMETRY
#include "../runtime/sched/dw8_telemetry.h"
#endif
#if defined(DW8_ENABLE_VK_ADRENO) && !defined(DW8_ENABLE_DXVK_NATIVE)
#include "../runtime/vk_adreno/vk_adreno_backend.h"
#endif
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
#include "dw8_det_runtime.h"
#include "dw8_mem_scan.h"
#include "dw8_nav_bot.h"
#include "dw8_test_bot.h"
#include "dw8_combat_bot.h"
#if defined(__GLIBC__)
#include <malloc.h>
#endif
#endif

#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

static uint64_t g_host_start_ns = 0;
static int      g_metrics_printed = 0;

static uint64_t dw8_host_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void dw8_mkdir_p(const char *path) {
    if (!path || !path[0]) return;
    char tmp[4096];
    size_t len = strlen(path);
    if (len >= sizeof(tmp)) return;
    memcpy(tmp, path, len + 1);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                /* keep going; leaf check handles fatal errors */
            }
            *p = '/';
        }
    }
    (void)mkdir(tmp, 0755);
}

static double dw8_get_peak_rss_mb(void) {
    FILE *fp = fopen("/proc/self/status", "r");
    if (fp) {
        char line[256];
        while (fgets(line, sizeof(line), fp)) {
            if (strncmp(line, "VmHWM:", 6) == 0) {
                unsigned long kb = strtoul(line + 6, NULL, 10);
                fclose(fp);
                return (double)kb / 1024.0;
            }
        }
        fclose(fp);
    }
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        return (double)ru.ru_maxrss / 1024.0;
    }
    return 0.0;
}

static int dw8_load_calibrated_perf_weights(double gpu_w[4], double watts_w[4], int *out_ver) {
    /* Canonical real-Y700 (TB323FU / Adreno 840) v2 resolution-aware weights */
    gpu_w[0]   = 1.50000; gpu_w[1]   = 1.55137; gpu_w[2]   = 0.67301; gpu_w[3]   = 1.08302;
    watts_w[0] = 1.75000; watts_w[1] = 0.25000; watts_w[2] = 0.57301; watts_w[3] = 0.31361;
    if (out_ver) *out_ver = 2;

    const char *mpath = getenv("Y700_PERF_MODEL_JSON");
    if (!mpath || !mpath[0]) return 0;
    FILE *fp = fopen(mpath, "r");
    if (!fp) return 0;
    char buf[16384];
    size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    buf[n] = '\0';

    int loaded_v2 = 0;
    const char *gp = strstr(buf, "\"gpu_ms_weights\"");
    if (gp) {
        gp = strchr(gp, '[');
        if (gp) {
            double a, b, c, d;
            if (sscanf(gp + 1, " %lf , %lf , %lf , %lf", &a, &b, &c, &d) == 4) {
                gpu_w[0] = a; gpu_w[1] = b; gpu_w[2] = c; gpu_w[3] = d;
                loaded_v2 = 1;
            } else if (sscanf(gp + 1, " %lf , %lf , %lf", &a, &b, &c) == 3) {
                gpu_w[0] = a; gpu_w[1] = b; gpu_w[2] = c; gpu_w[3] = 0.0;
                loaded_v2 = 0;
            }
        }
    }
    const char *wp = strstr(buf, "\"watts_weights\"");
    if (wp) {
        wp = strchr(wp, '[');
        if (wp) {
            double a, b, c, d;
            if (sscanf(wp + 1, " %lf , %lf , %lf , %lf", &a, &b, &c, &d) == 4) {
                watts_w[0] = a; watts_w[1] = b; watts_w[2] = c; watts_w[3] = d;
            } else if (sscanf(wp + 1, " %lf , %lf , %lf", &a, &b, &c) == 3) {
                watts_w[0] = a; watts_w[1] = b; watts_w[2] = c; watts_w[3] = 0.0;
            }
        }
    }
    if (out_ver) *out_ver = loaded_v2 ? 2 : 1;
    return 1;
}

static void dw8_print_host_metrics(void) {
    if (__atomic_exchange_n(&g_metrics_printed, 1, __ATOMIC_ACQ_REL) != 0) return;

    uint32_t frames = 0;
    double avg_ms = 0.0;
    double p99_ms = 0.0;
    double last_frame_ms = 0.0;
    double sched_fps = 0.0;
    double sched_p99_ms = 0.0;
    uint32_t scene_w = 0u;
    uint32_t scene_h = 0u;
    uint32_t depth_fmt = 0u;
    uint32_t swap_imgs = 0u;
    uint64_t vk_vuid = 0u;
    uint64_t vk_sim_viol = 0u;

#if defined(DW8_ENABLE_VK_ADRENO) && !defined(DW8_ENABLE_DXVK_NATIVE)
    dw8_vk_telemetry_t vt;
    memset(&vt, 0, sizeof(vt));
    if (dw8_vk_get_frame_telemetry(&vt)) {
        frames = (uint32_t)vt.frames_presented;
        last_frame_ms = vt.last_frame_ms;
        scene_w = vt.scene_width;
        scene_h = vt.scene_height;
        depth_fmt = vt.depth_vk_format;
        swap_imgs = vt.swapchain_image_count;
        vk_vuid = vt.vuid_errors;
        vk_sim_viol = vt.sim_violations;
    }
#endif
#ifdef DW8_HAVE_Y700_SCHED
    uint64_t sched_frames = 0;
    dw8_sched_get_frame_metrics(&sched_fps, &sched_p99_ms, &sched_frames);
    if (frames == 0 && sched_frames > 0) {
        frames = (uint32_t)sched_frames;
    }
#endif

    double elapsed_ms = 0.0;
    if (g_host_start_ns > 0) {
        uint64_t now_ns = dw8_host_now_ns();
        if (now_ns > g_host_start_ns) {
            elapsed_ms = (double)(now_ns - g_host_start_ns) / 1e6;
        }
    }
    if (frames > 0 && elapsed_ms > 0.0) {
        avg_ms = elapsed_ms / (double)frames;
    } else if (sched_fps > 0.0) {
        avg_ms = 1000.0 / sched_fps;
    } else if (last_frame_ms > 0.0) {
        avg_ms = last_frame_ms;
    }

    if (sched_p99_ms > 0.0) {
        p99_ms = sched_p99_ms;
    } else if (last_frame_ms > 0.0) {
        p99_ms = last_frame_ms;
    } else {
        p99_ms = avg_ms;
    }

    double rss_mb = dw8_get_peak_rss_mb();
    uint32_t total_sim_viol = (uint32_t)vk_sim_viol;

    /* Real-Y700 (TB323FU / Adreno 840) calibrated GPU ms & Board Watts estimate */
    double gpu_w[4], watts_w[4];
    int model_ver = 2;
    (void)dw8_load_calibrated_perf_weights(gpu_w, watts_w, &model_ver);
    uint32_t peak_draws = dw8_d3d9_get_peak_frame_draws();
    uint32_t last_draws = dw8_d3d9_get_last_frame_draws();
    uint32_t eff_draws  = (peak_draws > last_draws) ? peak_draws : last_draws;
    uint32_t active_ib  = dw8_d3d9_get_active_ib_count();
    double fdraws_k = (double)eff_draws / 1000.0;
    double ib_k     = (double)active_ib / 1000.0;
    double mpix_3d  = (scene_w > 0u && scene_h > 0u)
                          ? ((double)scene_w * (double)scene_h) / 1000000.0
                          : (3040.0 * 1904.0) / 1000000.0; /* fallback only when 0 */
    double cal_gpu_ms = 0.0, cal_watts = 0.0;
    if (model_ver == 2) {
        cal_gpu_ms = gpu_w[0] + gpu_w[1] * mpix_3d + gpu_w[2] * fdraws_k + gpu_w[3] * ib_k;
        cal_watts  = watts_w[0] + watts_w[1] * mpix_3d + watts_w[2] * fdraws_k + watts_w[3] * cal_gpu_ms;
    } else {
        cal_gpu_ms = gpu_w[0] + gpu_w[1] * fdraws_k + gpu_w[2] * ib_k;
        cal_watts  = watts_w[0] + watts_w[1] * fdraws_k + watts_w[2] * ib_k;
    }
    if (cal_gpu_ms < 0.0) cal_gpu_ms = 0.0;
    if (cal_watts  < 0.0) cal_watts  = 0.0;

    fprintf(stderr,
            "[y700_host_metrics] frames=%u rss_mb=%.1f avg_ms=%.3f p99_ms=%.3f "
            "sim_viol=%u vuid=%llu depth_fmt=%u swap_imgs=%u ftz=%d cal_gpu_ms=%.2f cal_watts=%.2f\n",
            frames, rss_mb, avg_ms, p99_ms,
            total_sim_viol, (unsigned long long)vk_vuid,
            depth_fmt, swap_imgs, 0,
            cal_gpu_ms, cal_watts);
    fflush(stderr);
}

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

int main(int argc, char **argv) {
    g_host_start_ns = dw8_host_now_ns();

    const char *game_dir = NULL;
    const char *writable_dir = NULL;
    const char *inject_crash_mode = NULL;
    const char *state_scripts[16];
    int num_state_scripts = 0;
    int drs_sweep = 0;
    int trace = 0;
    uint32_t max_frames = 0;
    const char *cli_stub_report_json = NULL;
    const char *cli_auto_load_save = NULL;
    const char *cli_gamepad_replay = NULL;
    const char *cli_record_gamepad = NULL;
    int cli_zero_cheat = 0;
    struct { uint32_t frame; const char *path; } dumps[32];
    int num_dumps = 0;
    const char *input_scripts[16];
    int num_scripts = 0;
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    int cli_det_set = 0;
    int cli_det_val = 0;
    int cli_seed_set = 0;
    uint32_t cli_rng_seed = DW8_DET_DEFAULT_RNG_SEED;
    const char *cli_det_trace = NULL;
    const char *cli_save_fixture = NULL;
    const char *cli_bot_cheats = NULL;
    int cli_has_fv_frame = 0;
    uint32_t cli_fv_frame = 0u;
    const char *cli_mem_scan_scripts[16];
    int num_mem_scan_scripts = 0;
    dw8_nav_config_t cli_nav_cfg;
    int cli_nav_requested = 0;
    if (dw8_nav_config_set_defaults) {
        dw8_nav_config_set_defaults(&cli_nav_cfg);
    } else {
        memset(&cli_nav_cfg, 0, sizeof(cli_nav_cfg));
    }
    dw8_combat_config_t cli_combat_cfg;
    int cli_combat_requested = 0;
    if (dw8_combat_config_set_defaults) {
        dw8_combat_config_set_defaults(&cli_combat_cfg);
    } else {
        memset(&cli_combat_cfg, 0, sizeof(cli_combat_cfg));
    }
#if defined(__GLIBC__)
    (void)mallopt(M_ARENA_MAX, 1);
    (void)mallopt(M_MMAP_THRESHOLD, 8192);
    (void)mallopt(M_TRIM_THRESHOLD, 8192);
#endif
#endif

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--trace") == 0) {
            trace = 1;
        } else if (strcmp(argv[i], "--drs-sweep") == 0) {
            drs_sweep = 1;
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
        } else if (strcmp(argv[i], "--deterministic") == 0) {
            cli_det_set = 1;
            cli_det_val = 1;
        } else if (strncmp(argv[i], "--deterministic=", 16) == 0) {
            cli_det_set = 1;
            cli_det_val = (strcmp(argv[i] + 16, "0") != 0 && strcasecmp(argv[i] + 16, "false") != 0) ? 1 : 0;
        } else if (strcmp(argv[i], "--rng-seed") == 0 && i + 1 < argc) {
            char *endp = NULL;
            errno = 0;
            unsigned long sv = strtoul(argv[++i], &endp, 0);
            if (errno != 0 || !endp || *endp != '\0') {
                fprintf(stderr, "[host] ERROR: invalid --rng-seed '%s'\n", argv[i]);
                return 2;
            }
            cli_seed_set = 1;
            cli_rng_seed = (uint32_t)sv;
        } else if (strncmp(argv[i], "--rng-seed=", 11) == 0) {
            char *endp = NULL;
            errno = 0;
            unsigned long sv = strtoul(argv[i] + 11, &endp, 0);
            if (errno != 0 || !endp || *endp != '\0') {
                fprintf(stderr, "[host] ERROR: invalid --rng-seed '%s'\n", argv[i] + 11);
                return 2;
            }
            cli_seed_set = 1;
            cli_rng_seed = (uint32_t)sv;
        } else if (strcmp(argv[i], "--det-trace") == 0 && i + 1 < argc) {
            cli_det_trace = argv[++i];
        } else if (strncmp(argv[i], "--det-trace=", 12) == 0) {
            cli_det_trace = argv[i] + 12;
        } else if (strcmp(argv[i], "--mem-scan") == 0 && i + 1 < argc) {
            if (num_mem_scan_scripts < 16) cli_mem_scan_scripts[num_mem_scan_scripts++] = argv[++i];
        } else if (strncmp(argv[i], "--mem-scan=", 11) == 0) {
            if (num_mem_scan_scripts < 16) cli_mem_scan_scripts[num_mem_scan_scripts++] = argv[i] + 11;
        } else if (strcmp(argv[i], "--guest-symbols") == 0 && i + 1 < argc) {
            cli_nav_cfg.symbols_json_path = argv[++i];
        } else if (strncmp(argv[i], "--guest-symbols=", 16) == 0) {
            cli_nav_cfg.symbols_json_path = argv[i] + 16;
        } else if (strcmp(argv[i], "--nav-goal") == 0 && i + 1 < argc) {
            const char *gs = argv[++i];
            if (!dw8_nav_parse_goal || !dw8_nav_parse_goal(gs, &cli_nav_cfg.goal)) {
                fprintf(stderr, "[host] ERROR: invalid --nav-goal '%s'\n", gs);
                return 2;
            }
            cli_nav_requested = 1;
        } else if (strncmp(argv[i], "--nav-goal=", 11) == 0) {
            const char *gs = argv[i] + 11;
            if (!dw8_nav_parse_goal || !dw8_nav_parse_goal(gs, &cli_nav_cfg.goal)) {
                fprintf(stderr, "[host] ERROR: invalid --nav-goal '%s'\n", gs);
                return 2;
            }
            cli_nav_requested = 1;
        } else if (strcmp(argv[i], "--nav-stage") == 0 && i + 1 < argc) {
            cli_nav_cfg.prep.has_stage_id = 1;
            cli_nav_cfg.prep.stage_id = (uint32_t)strtoul(argv[++i], NULL, 0);
        } else if (strncmp(argv[i], "--nav-stage=", 12) == 0) {
            cli_nav_cfg.prep.has_stage_id = 1;
            cli_nav_cfg.prep.stage_id = (uint32_t)strtoul(argv[i] + 12, NULL, 0);
        } else if (strcmp(argv[i], "--nav-officer") == 0 && i + 1 < argc) {
            cli_nav_cfg.prep.has_officer_id = 1;
            cli_nav_cfg.prep.officer_id = (uint32_t)strtoul(argv[++i], NULL, 0);
        } else if (strncmp(argv[i], "--nav-officer=", 14) == 0) {
            cli_nav_cfg.prep.has_officer_id = 1;
            cli_nav_cfg.prep.officer_id = (uint32_t)strtoul(argv[i] + 14, NULL, 0);
        } else if ((strcmp(argv[i], "--nav-weapons") == 0 && i + 1 < argc) ||
                   strncmp(argv[i], "--nav-weapons=", 14) == 0) {
            const char *ws = (argv[i][13] == '=') ? (argv[i] + 14) : argv[++i];
            const char *comma = strchr(ws, ',');
            cli_nav_cfg.prep.has_weapon_0 = 1;
            cli_nav_cfg.prep.weapon_id_0 = (uint32_t)strtoul(ws, NULL, 0);
            if (comma && comma[1] != '\0') {
                cli_nav_cfg.prep.has_weapon_1 = 1;
                cli_nav_cfg.prep.weapon_id_1 = (uint32_t)strtoul(comma + 1, NULL, 0);
            }
        } else if (strcmp(argv[i], "--nav-difficulty") == 0 && i + 1 < argc) {
            cli_nav_cfg.prep.has_difficulty = 1;
            cli_nav_cfg.prep.difficulty = (uint32_t)strtoul(argv[++i], NULL, 0);
        } else if (strncmp(argv[i], "--nav-difficulty=", 17) == 0) {
            cli_nav_cfg.prep.has_difficulty = 1;
            cli_nav_cfg.prep.difficulty = (uint32_t)strtoul(argv[i] + 17, NULL, 0);
        } else if (strcmp(argv[i], "--nav-2p") == 0) {
            cli_nav_cfg.prep.two_player_split = 1;
        } else if (strcmp(argv[i], "--nav-timeout") == 0 && i + 1 < argc) {
            cli_nav_cfg.nav_timeout_frames = (uint32_t)strtoul(argv[++i], NULL, 0);
        } else if (strncmp(argv[i], "--nav-timeout=", 14) == 0) {
            cli_nav_cfg.nav_timeout_frames = (uint32_t)strtoul(argv[i] + 14, NULL, 0);
        } else if (strcmp(argv[i], "--nav-status-json") == 0 && i + 1 < argc) {
            cli_nav_cfg.status_json_path = argv[++i];
        } else if (strncmp(argv[i], "--nav-status-json=", 18) == 0) {
            cli_nav_cfg.status_json_path = argv[i] + 18;
        } else if (strcmp(argv[i], "--nav-no-strict-exit") == 0) {
            cli_nav_cfg.strict_exit_on_fail = 0;
        } else if (strcmp(argv[i], "--save-fixture") == 0 && i + 1 < argc) {
            cli_save_fixture = argv[++i];
        } else if (strncmp(argv[i], "--save-fixture=", 15) == 0) {
            cli_save_fixture = argv[i] + 15;
        } else if (strcmp(argv[i], "--bot-cheats") == 0 && i + 1 < argc) {
            cli_bot_cheats = argv[++i];
        } else if (strncmp(argv[i], "--bot-cheats=", 13) == 0) {
            cli_bot_cheats = argv[i] + 13;
        } else if (strcmp(argv[i], "--force-victory-frame") == 0 && i + 1 < argc) {
            char *endp = NULL;
            errno = 0;
            unsigned long fv = strtoul(argv[++i], &endp, 0);
            if (errno != 0 || !endp || *endp != '\0') {
                fprintf(stderr, "[host] ERROR: invalid --force-victory-frame '%s'\n", argv[i]);
                return 2;
            }
            cli_has_fv_frame = 1;
            cli_fv_frame = (uint32_t)fv;
        } else if (strncmp(argv[i], "--force-victory-frame=", 22) == 0) {
            char *endp = NULL;
            errno = 0;
            unsigned long fv = strtoul(argv[i] + 22, &endp, 0);
            if (errno != 0 || !endp || *endp != '\0') {
                fprintf(stderr, "[host] ERROR: invalid --force-victory-frame '%s'\n", argv[i] + 22);
                return 2;
            }
            cli_has_fv_frame = 1;
            cli_fv_frame = (uint32_t)fv;
        } else if (strcmp(argv[i], "--combat-bot") == 0) {
            cli_combat_requested = 1;
            cli_combat_cfg.enabled = 1;
        } else if (strcmp(argv[i], "--camp-tour") == 0) {
            cli_combat_requested = 1;
            cli_combat_cfg.enabled = 1;
            cli_combat_cfg.skip_force_victory = 1;
        } else if (strncmp(argv[i], "--combat-bot=", 13) == 0) {
            cli_combat_requested = 1;
            cli_combat_cfg.enabled =
                (strcmp(argv[i] + 13, "0") != 0 && strcasecmp(argv[i] + 13, "false") != 0) ? 1 : 0;
        } else if (strcmp(argv[i], "--combat-frames") == 0 && i + 1 < argc) {
            cli_combat_requested = 1;
            cli_combat_cfg.enabled = 1;
            cli_combat_cfg.combat_frames_per_battle = (uint32_t)strtoul(argv[++i], NULL, 0);
        } else if (strncmp(argv[i], "--combat-frames=", 16) == 0) {
            cli_combat_requested = 1;
            cli_combat_cfg.enabled = 1;
            cli_combat_cfg.combat_frames_per_battle = (uint32_t)strtoul(argv[i] + 16, NULL, 0);
        } else if (strcmp(argv[i], "--soak-battles") == 0 && i + 1 < argc) {
            cli_combat_requested = 1;
            cli_combat_cfg.enabled = 1;
            cli_combat_cfg.soak_battles = (uint32_t)strtoul(argv[++i], NULL, 0);
        } else if (strncmp(argv[i], "--soak-battles=", 15) == 0) {
            cli_combat_requested = 1;
            cli_combat_cfg.enabled = 1;
            cli_combat_cfg.soak_battles = (uint32_t)strtoul(argv[i] + 15, NULL, 0);
        } else if (strcmp(argv[i], "--rss-soak-out") == 0 && i + 1 < argc) {
            cli_combat_requested = 1;
            cli_combat_cfg.enabled = 1;
            cli_combat_cfg.rss_soak_jsonl_path = argv[++i];
        } else if (strncmp(argv[i], "--rss-soak-out=", 15) == 0) {
            cli_combat_requested = 1;
            cli_combat_cfg.enabled = 1;
            cli_combat_cfg.rss_soak_jsonl_path = argv[i] + 15;
        } else if (strcmp(argv[i], "--combat-status-json") == 0 && i + 1 < argc) {
            cli_combat_cfg.status_json_path = argv[++i];
        } else if (strncmp(argv[i], "--combat-status-json=", 21) == 0) {
            cli_combat_cfg.status_json_path = argv[i] + 21;
#endif
        } else if (strcmp(argv[i], "--inject-crash") == 0 && i + 1 < argc) {
            inject_crash_mode = argv[++i];
        } else if (strncmp(argv[i], "--inject-crash=", 15) == 0) {
            inject_crash_mode = argv[i] + 15;
        } else if (strcmp(argv[i], "--state-script") == 0 && i + 1 < argc) {
            if (num_state_scripts < 16) state_scripts[num_state_scripts++] = argv[++i];
        } else if (strncmp(argv[i], "--state-script=", 15) == 0) {
            if (num_state_scripts < 16) state_scripts[num_state_scripts++] = argv[i] + 15;
        } else if (strcmp(argv[i], "--writable-dir") == 0 && i + 1 < argc) {
            writable_dir = argv[++i];
        } else if (strncmp(argv[i], "--writable-dir=", 15) == 0) {
            writable_dir = argv[i] + 15;
        } else if (strcmp(argv[i], "--max-frames") == 0 && i + 1 < argc) {
            max_frames = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strncmp(argv[i], "--max-frames=", 13) == 0) {
            max_frames = (uint32_t)strtoul(argv[i] + 13, NULL, 10);
        } else if (strcmp(argv[i], "--stub-report-json") == 0 && i + 1 < argc) {
            cli_stub_report_json = argv[++i];
        } else if (strncmp(argv[i], "--stub-report-json=", 19) == 0) {
            cli_stub_report_json = argv[i] + 19;
        } else if (strcmp(argv[i], "--zero-cheat") == 0) {
            cli_zero_cheat = 1;
        } else if (strcmp(argv[i], "--auto-load-save") == 0 && i + 1 < argc) {
            cli_auto_load_save = argv[++i];
        } else if (strncmp(argv[i], "--auto-load-save=", 17) == 0) {
            cli_auto_load_save = argv[i] + 17;
        } else if (strcmp(argv[i], "--gamepad-replay") == 0 && i + 1 < argc) {
            cli_gamepad_replay = argv[++i];
        } else if (strncmp(argv[i], "--gamepad-replay=", 17) == 0) {
            cli_gamepad_replay = argv[i] + 17;
        } else if (strcmp(argv[i], "--record-gamepad") == 0 && i + 1 < argc) {
            cli_record_gamepad = argv[++i];
        } else if (strncmp(argv[i], "--record-gamepad=", 17) == 0) {
            cli_record_gamepad = argv[i] + 17;
        } else if (strcmp(argv[i], "--dump-frame") == 0 && i + 1 < argc) {
            /* Support both `--dump-frame N out.ppm` and `--dump-frame out.ppm` */
            const char *a1 = argv[++i];
            char *endp = NULL;
            unsigned long parsed_n = strtoul(a1, &endp, 10);
            if (endp && *endp == '\0' && a1[0] != '\0' && i + 1 < argc) {
                uint32_t df = (uint32_t)parsed_n;
                const char *dp = argv[++i];
                if (df > 0 && dp && num_dumps < 32) {
                    dumps[num_dumps].frame = df;
                    dumps[num_dumps].path  = dp;
                    num_dumps++;
                }
            } else if (num_dumps < 32) {
                dumps[num_dumps].frame = 0u; /* resolved after max_frames is known */
                dumps[num_dumps].path  = a1;
                num_dumps++;
            }
        } else if (strncmp(argv[i], "--dump-frame=", 13) == 0) {
            const char *spec = argv[i] + 13;
            const char *colon = strchr(spec, ':');
            if (colon && colon > spec) {
                uint32_t df = (uint32_t)strtoul(spec, NULL, 10);
                if (df > 0 && colon[1] != '\0' && num_dumps < 32) {
                    dumps[num_dumps].frame = df;
                    dumps[num_dumps].path  = colon + 1;
                    num_dumps++;
                }
            } else if (spec[0] != '\0' && num_dumps < 32) {
                dumps[num_dumps].frame = 0u;
                dumps[num_dumps].path  = spec;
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

    if (!game_dir && !inject_crash_mode) {
        fprintf(stderr, "Usage: %s [--trace] [--drs-sweep] [--inject-crash=segv|abrt|hang|x28_poison] [--writable-dir DIR] [--max-frames N] [--dump-frame [N] out.ppm ...] [--input-script \"frame:key:dur,...\"] [--state-script ARG] <path-to-DW8-dir>\n", argv[0]);
        return 1;
    }

    const char *env_zc = getenv("DW8_ZERO_CHEAT_ENFORCE");
    if (cli_zero_cheat || (env_zc && env_zc[0] != '\0' && strcmp(env_zc, "0") != 0)) {
        cli_zero_cheat = 1;
        setenv("DW8_ZERO_CHEAT_ENFORCE", "1", 1);
        fprintf(stderr, "[zero_cheat] ENFORCED: guest memory writes & bot cheats forbidden (exit 4 on violation)\n");
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
        if ((cli_bot_cheats && cli_bot_cheats[0] && strcmp(cli_bot_cheats, "none") != 0) ||
            cli_has_fv_frame ||
            cli_nav_cfg.prep.has_stage_id ||
            cli_nav_cfg.prep.has_officer_id ||
            cli_nav_cfg.prep.has_weapon_0 ||
            cli_nav_cfg.prep.has_weapon_1 ||
            (cli_save_fixture && cli_save_fixture[0])) {
            fprintf(stderr, "[zero_cheat] FATAL: cheat/prep-injection CLI flags rejected under --zero-cheat\n");
            return 4;
        }
#endif
    }
    if (cli_gamepad_replay && cli_gamepad_replay[0]) {
        setenv("DW8_GAMEPAD_REPLAY", cli_gamepad_replay, 1);
        setenv("DW8_VIRTUAL_GAMEPAD", "1", 1);
    }
    if (cli_record_gamepad && cli_record_gamepad[0]) {
        setenv("DW8_RECORD_GAMEPAD_REPLAY", cli_record_gamepad, 1);
        setenv("DW8_VIRTUAL_GAMEPAD", "1", 1);
    }

    if (drs_sweep) {
        setenv("DW8_DRS_SWEEP", "1", 1);
    }

    const uint32_t default_dump_frame = max_frames ? max_frames : 30u;
    static char dump_abs_paths[32][4096];
    static char env_dump_abs[4096];
    static char stub_report_abs[4096];
    static char writable_abs[4096];
    char startup_cwd[2048];
    if (!getcwd(startup_cwd, sizeof(startup_cwd))) startup_cwd[0] = '\0';
    if (cli_stub_report_json && cli_stub_report_json[0]) {
        if (cli_stub_report_json[0] != '/' && startup_cwd[0] != '\0') {
            snprintf(stub_report_abs, sizeof(stub_report_abs), "%s/%s",
                     startup_cwd, cli_stub_report_json);
            setenv("DW8_STUB_REPORT_JSON", stub_report_abs, 1);
        } else {
            setenv("DW8_STUB_REPORT_JSON", cli_stub_report_json, 1);
        }
    } else {
        const char *env_sr = getenv("DW8_STUB_REPORT_JSON");
        if (env_sr && env_sr[0] && env_sr[0] != '/' && startup_cwd[0] != '\0') {
            snprintf(stub_report_abs, sizeof(stub_report_abs), "%s/%s", startup_cwd, env_sr);
            setenv("DW8_STUB_REPORT_JSON", stub_report_abs, 1);
        }
    }

#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    static char det_trace_abs[4096];
    if (cli_det_trace && cli_det_trace[0] && cli_det_trace[0] != '/' && startup_cwd[0] != '\0') {
        snprintf(det_trace_abs, sizeof(det_trace_abs), "%s/%s", startup_cwd, cli_det_trace);
        cli_det_trace = det_trace_abs;
    } else if (!cli_det_trace || !cli_det_trace[0]) {
        const char *env_dt = getenv("DW8_DET_TRACE");
        if (env_dt && env_dt[0] && env_dt[0] != '/' && startup_cwd[0] != '\0') {
            snprintf(det_trace_abs, sizeof(det_trace_abs), "%s/%s", startup_cwd, env_dt);
            setenv("DW8_DET_TRACE", det_trace_abs, 1);
        }
    }
    if (dw8_det_init_from_env_and_cli) {
        if (dw8_det_init_from_env_and_cli(cli_det_set, cli_det_val,
                                          cli_seed_set, cli_rng_seed,
                                          cli_det_trace) != 0) {
            return 2;
        }
    }
    static char nav_sym_abs[4096];
    static char nav_status_abs[4096];
    static char combat_soak_abs[4096];
    static char combat_status_abs[4096];
    if (cli_nav_cfg.symbols_json_path && cli_nav_cfg.symbols_json_path[0] &&
        cli_nav_cfg.symbols_json_path[0] != '/' && startup_cwd[0] != '\0') {
        snprintf(nav_sym_abs, sizeof(nav_sym_abs), "%s/%s", startup_cwd, cli_nav_cfg.symbols_json_path);
        cli_nav_cfg.symbols_json_path = nav_sym_abs;
    }
    if (cli_nav_cfg.status_json_path && cli_nav_cfg.status_json_path[0] &&
        cli_nav_cfg.status_json_path[0] != '/' && startup_cwd[0] != '\0') {
        snprintf(nav_status_abs, sizeof(nav_status_abs), "%s/%s", startup_cwd, cli_nav_cfg.status_json_path);
        cli_nav_cfg.status_json_path = nav_status_abs;
    }
    if (cli_combat_cfg.rss_soak_jsonl_path && cli_combat_cfg.rss_soak_jsonl_path[0]) {
        if (cli_combat_cfg.rss_soak_jsonl_path[0] != '/' && startup_cwd[0] != '\0') {
            snprintf(combat_soak_abs, sizeof(combat_soak_abs), "%s/%s",
                     startup_cwd, cli_combat_cfg.rss_soak_jsonl_path);
            cli_combat_cfg.rss_soak_jsonl_path = combat_soak_abs;
        }
        char soak_dir[4096];
        snprintf(soak_dir, sizeof(soak_dir), "%s", cli_combat_cfg.rss_soak_jsonl_path);
        char *slash = strrchr(soak_dir, '/');
        if (slash && slash > soak_dir) {
            *slash = '\0';
            dw8_mkdir_p(soak_dir);
        }
    }
    if (cli_combat_cfg.status_json_path && cli_combat_cfg.status_json_path[0]) {
        if (cli_combat_cfg.status_json_path[0] != '/' && startup_cwd[0] != '\0') {
            snprintf(combat_status_abs, sizeof(combat_status_abs), "%s/%s",
                     startup_cwd, cli_combat_cfg.status_json_path);
            cli_combat_cfg.status_json_path = combat_status_abs;
        }
        char cstat_dir[4096];
        snprintf(cstat_dir, sizeof(cstat_dir), "%s", cli_combat_cfg.status_json_path);
        char *slash = strrchr(cstat_dir, '/');
        if (slash && slash > cstat_dir) {
            *slash = '\0';
            dw8_mkdir_p(cstat_dir);
        }
    }
    if (cli_combat_requested && cli_combat_cfg.enabled) {
        for (int di = 0; di < num_dumps; ++di) {
            uint32_t eff_df = dumps[di].frame ? dumps[di].frame : default_dump_frame;
            if (eff_df > cli_combat_cfg.min_exit_frame) {
                cli_combat_cfg.min_exit_frame = eff_df;
            }
        }
        if (cli_nav_cfg.goal == DW8_NAV_GOAL_AMBITION_BATTLE &&
            (!cli_nav_cfg.prep.has_stage_id || cli_nav_cfg.prep.stage_id == 0u)) {
            cli_combat_cfg.skip_force_victory = 1;
        }
        cli_combat_cfg.symbols_json_path = cli_nav_cfg.symbols_json_path;
        cli_combat_cfg.strict_exit_on_fail = cli_nav_cfg.strict_exit_on_fail;
        cli_combat_cfg.per_battle_nav_timeout = cli_nav_cfg.nav_timeout_frames;

        dw8_combat_roster_entry_t b1;
        memset(&b1, 0, sizeof(b1));
        if (dw8_combat_get_roster_entry) {
            dw8_combat_get_roster_entry(1u, &b1);
        }
        int any_prep_override = (cli_nav_cfg.prep.has_stage_id ||
                                 cli_nav_cfg.prep.has_officer_id ||
                                 cli_nav_cfg.prep.has_weapon_0 ||
                                 cli_nav_cfg.prep.has_weapon_1 ||
                                 cli_nav_cfg.prep.has_difficulty);
        if (!cli_nav_requested) {
            cli_nav_requested = 1;
            cli_nav_cfg.goal = DW8_NAV_GOAL_FREE_BATTLE;
        }
        if (!cli_nav_cfg.prep.has_stage_id)   { cli_nav_cfg.prep.has_stage_id = 1;   cli_nav_cfg.prep.stage_id = b1.stage_id; }
        if (!cli_nav_cfg.prep.has_officer_id) { cli_nav_cfg.prep.has_officer_id = 1; cli_nav_cfg.prep.officer_id = b1.officer_id; }
        if (!cli_nav_cfg.prep.has_weapon_0)   { cli_nav_cfg.prep.has_weapon_0 = 1;   cli_nav_cfg.prep.weapon_id_0 = b1.weapon_id_0; }
        if (!cli_nav_cfg.prep.has_weapon_1)   { cli_nav_cfg.prep.has_weapon_1 = 1;   cli_nav_cfg.prep.weapon_id_1 = b1.weapon_id_1; }
        if (!cli_nav_cfg.prep.has_difficulty) { cli_nav_cfg.prep.has_difficulty = 1; cli_nav_cfg.prep.difficulty = b1.difficulty; }
        if (any_prep_override) {
            cli_combat_cfg.has_initial_override = 1;
            cli_combat_cfg.initial_override.stage_id    = cli_nav_cfg.prep.stage_id;
            cli_combat_cfg.initial_override.officer_id  = cli_nav_cfg.prep.officer_id;
            cli_combat_cfg.initial_override.weapon_id_0 = cli_nav_cfg.prep.weapon_id_0;
            cli_combat_cfg.initial_override.weapon_id_1 = cli_nav_cfg.prep.weapon_id_1;
            cli_combat_cfg.initial_override.difficulty  = cli_nav_cfg.prep.difficulty;
        }
    }
    for (int i = 0; i < num_mem_scan_scripts; ++i) {
        if (!dw8_mem_scan_configure_script ||
            dw8_mem_scan_configure_script(cli_mem_scan_scripts[i]) != 0) {
            fprintf(stderr, "[host] ERROR: invalid --mem-scan '%s'\n", cli_mem_scan_scripts[i]);
            return 2;
        }
    }
    if (cli_nav_requested) {
        if (!dw8_nav_global_configure || dw8_nav_global_configure(&cli_nav_cfg) != 0) {
            return 2;
        }
    }
    if (cli_combat_requested) {
        if (!dw8_combat_global_configure || dw8_combat_global_configure(&cli_combat_cfg) != 0) {
            return 2;
        }
    }
#endif

    /* Multi-instance writable isolation: keep game_dir read-only for Launch.exe/RES/RES_EMP/.dpk */
    if (!writable_dir || !writable_dir[0]) {
        const char *env_wdir = getenv("DW8_WRITABLE_DIR");
        if (env_wdir && env_wdir[0]) writable_dir = env_wdir;
    }
    if (writable_dir && writable_dir[0]) {
        if (writable_dir[0] != '/' && startup_cwd[0] != '\0') {
            snprintf(writable_abs, sizeof(writable_abs), "%s/%s", startup_cwd, writable_dir);
            writable_dir = writable_abs;
        }
        char save_dir[4096];
        char ini_path[4096];
        snprintf(save_dir, sizeof(save_dir), "%s/dw8_save", writable_dir);
        snprintf(ini_path, sizeof(ini_path), "%s/dw8_config.ini", writable_dir);
        dw8_mkdir_p(writable_dir);
        dw8_mkdir_p(save_dir);
        setenv("DW8_WRITABLE_DIR", writable_dir, 1);
        setenv("DW8_DOCS_DIR", save_dir, 0);
        setenv("DW8_CONFIG_INI", ini_path, 0);
        fprintf(stderr, "[host] Isolated writable dir: %s (DW8_DOCS_DIR=%s DW8_CONFIG_INI=%s)\n",
                writable_dir, getenv("DW8_DOCS_DIR"), getenv("DW8_CONFIG_INI"));
    }

    /* Pure file-level save staging (--auto-load-save), matching Android debug-repro */
    if (cli_auto_load_save && cli_auto_load_save[0]) {
        if (!writable_dir || !writable_dir[0]) {
            fprintf(stderr, "[host] ERROR: --auto-load-save requires an explicit isolated --writable-dir\n");
            return 2;
        }
        char src_abs[4096];
        const char *src_p = cli_auto_load_save;
        if (src_p[0] != '/' && startup_cwd[0] != '\0') {
            snprintf(src_abs, sizeof(src_abs), "%s/%s", startup_cwd, src_p);
            src_p = src_abs;
        }
        FILE *sfp = fopen(src_p, "rb");
        if (!sfp) {
            fprintf(stderr, "[host] ERROR: --auto-load-save failed to open '%s': %s\n", src_p, strerror(errno));
            return 2;
        }
        fseek(sfp, 0, SEEK_END);
        long ssz = ftell(sfp);
        fseek(sfp, 0, SEEK_SET);
        if (ssz <= 0 || ssz > 4 * 1024 * 1024) {
            fclose(sfp);
            fprintf(stderr, "[host] ERROR: --auto-load-save invalid size (%ld) for '%s'\n", ssz, src_p);
            return 2;
        }
        uint8_t *sbuf = (uint8_t *)malloc((size_t)ssz);
        if (!sbuf || fread(sbuf, 1u, (size_t)ssz, sfp) != (size_t)ssz) {
            if (sbuf) free(sbuf);
            fclose(sfp);
            fprintf(stderr, "[host] ERROR: --auto-load-save read error for '%s'\n", src_p);
            return 2;
        }
        fclose(sfp);
        char dst_dir[4096], dst_save[4096];
        snprintf(dst_dir, sizeof(dst_dir), "%s/dw8_save/TecmoKoei/Shin Sangokumusou 7 TC/Savedata", writable_dir);
        dw8_mkdir_p(dst_dir);
        snprintf(dst_save, sizeof(dst_save), "%s/save.dat", dst_dir);
        int awrc = dw8_atomic_write_file(dst_save, sbuf, (size_t)ssz, DW8_ATOMIC_CRITICAL_DATA);
        free(sbuf);
        if (awrc != 0) {
            fprintf(stderr, "[host] ERROR: --auto-load-save atomic write failed -> %s (rc=%d)\n", dst_save, awrc);
            return 2;
        }
        fprintf(stderr, "[host] Auto-loaded save atomically: %s (%ld B) -> %s\n", src_p, ssz, dst_save);
    }

#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    static char save_fixture_abs[4096];
    if (!cli_save_fixture || !cli_save_fixture[0]) {
        const char *env_sf = getenv("DW8_SAVE_FIXTURE");
        if (env_sf && env_sf[0]) cli_save_fixture = env_sf;
    }
    if (cli_save_fixture && cli_save_fixture[0]) {
        if (cli_save_fixture[0] != '/' && startup_cwd[0] != '\0') {
            snprintf(save_fixture_abs, sizeof(save_fixture_abs), "%s/%s", startup_cwd, cli_save_fixture);
            cli_save_fixture = save_fixture_abs;
        }
        if (!writable_dir || !writable_dir[0]) {
            fprintf(stderr, "[host] ERROR: --save-fixture requires an explicit isolated --writable-dir\n");
            return 2;
        }
        if (!dw8_cheat_stage_save_fixture) {
            fprintf(stderr, "[host] ERROR: --save-fixture requested but dw8_cheat_stage_save_fixture is not linked\n");
            return 2;
        }
        int sfrc = dw8_cheat_stage_save_fixture(writable_dir, cli_save_fixture, NULL, 0u);
        if (sfrc != 0) {
            fprintf(stderr, "[host] ERROR: failed to stage --save-fixture '%s' into '%s' (rc=%d)\n",
                    cli_save_fixture, writable_dir, sfrc);
            return 2;
        }
    }
    if (dw8_cheat_init_from_env_and_cli) {
        if (dw8_cheat_init_from_env_and_cli(cli_bot_cheats, cli_has_fv_frame, cli_fv_frame) != 0) {
            return 2;
        }
    }
    if (num_dumps > 0 && dw8_cheat_set_oracle_dump_frame) {
        uint32_t eff_df0 = dumps[0].frame ? dumps[0].frame : default_dump_frame;
        dw8_cheat_set_oracle_dump_frame(eff_df0);
    }
#endif

    for (int i = 0; i < num_dumps; ++i) {
        if (dumps[i].frame == 0u) dumps[i].frame = default_dump_frame;
        if (dumps[i].path && dumps[i].path[0] != '/' && startup_cwd[0] != '\0') {
            snprintf(dump_abs_paths[i], sizeof(dump_abs_paths[i]), "%s/%s",
                     startup_cwd, dumps[i].path);
            dumps[i].path = dump_abs_paths[i];
        }
    }
    const char *env_dump_frame = getenv("DW8_DUMP_FRAME");
    if (env_dump_frame && env_dump_frame[0] && env_dump_frame[0] != '/' && startup_cwd[0] != '\0') {
        snprintf(env_dump_abs, sizeof(env_dump_abs), "%s/%s", startup_cwd, env_dump_frame);
        setenv("DW8_DUMP_FRAME", env_dump_abs, 1);
        env_dump_frame = getenv("DW8_DUMP_FRAME");
    }
    if (env_dump_frame && env_dump_frame[0] && num_dumps == 0) {
        dumps[num_dumps].frame = default_dump_frame;
        dumps[num_dumps].path  = env_dump_frame;
        num_dumps++;
    } else if (num_dumps > 0 && (!env_dump_frame || !env_dump_frame[0])) {
        setenv("DW8_DUMP_FRAME", dumps[num_dumps - 1].path, 1);
    }

    /* Single-threaded startup: cleanup orphan .tmp/.staging_* dirs & init observability */
    {
        char diag_dir[4096];
        const char *env_diag = getenv("DW8_DIAG_DIR");
        if (env_diag && env_diag[0]) {
            snprintf(diag_dir, sizeof(diag_dir), "%s", env_diag);
        } else if (writable_dir && writable_dir[0]) {
            snprintf(diag_dir, sizeof(diag_dir), "%s/diagnostics", writable_dir);
        } else {
            snprintf(diag_dir, sizeof(diag_dir), "/tmp/dw8_diagnostics");
        }
        dw8_mkdir_p(diag_dir);

        if (writable_dir && writable_dir[0]) {
            char save_dir[4096];
            snprintf(save_dir, sizeof(save_dir), "%s/dw8_save", writable_dir);
            (void)dw8_atomic_cleanup_dir(writable_dir);
            (void)dw8_atomic_cleanup_dir(save_dir);
        }
        const char *pw_dir = getenv("DW8_PREWARM_DIR");
        if (pw_dir && pw_dir[0]) (void)dw8_atomic_cleanup_dir(pw_dir);
        const char *vk_cache_dir = getenv("DW8_VK_CACHE_DIR");
        if (vk_cache_dir && vk_cache_dir[0]) (void)dw8_atomic_cleanup_dir(vk_cache_dir);

        (void)dw8_ring_log_init(diag_dir);
        (void)dw8_crash_handler_init(diag_dir, NULL);
        dw8_crash_register_own_thread("DW8_Main");
    }
    dw8_install_profiler_if_enabled();
    /* Registered before vk_adreno's atexit(dw8_vk_shutdown) so metrics print cleanly even on exit(0) */
    atexit(dw8_print_host_metrics);

    if (dw8_mem_init() != 0) {
        fprintf(stderr, "[host] Failed to initialize 4 GiB guest memory window\n");
        return 1;
    }
    dw8_x28_ensure_base();
    dw8_crash_set_guest_mem_base(g_dw8_mem_base);

    if (inject_crash_mode && inject_crash_mode[0]) {
        CPU inject_cpu;
        memset(&inject_cpu, 0, sizeof(inject_cpu));
        inject_cpu.eip = 0x00401000u;
        inject_cpu.esp = 0x0012FF00u;
        inject_cpu.eax = 0x12345678u;
        if (strcmp(inject_crash_mode, "segv") == 0) {
            dw8_crash_set_active_cpu(&inject_cpu);
        }
        fprintf(stderr, "[host] Injecting crash/hang mode='%s'\n", inject_crash_mode);
        fflush(stderr);
        dw8_x28_reload_base();
        int irc = dw8_crash_inject(inject_crash_mode);
        if (irc != 0) {
            fprintf(stderr, "[host] ERROR: unknown --inject-crash mode '%s' (rc=%d)\n",
                    inject_crash_mode, irc);
            return 2;
        }
        return 0;
    }

    if (num_state_scripts > 0) {
        if (!dw8_input_load_state_script) {
            fprintf(stderr, "[host] ERROR: --state-script requested but dw8_input_load_state_script is not linked\n");
            return 2;
        }
        for (int i = 0; i < num_state_scripts; ++i) {
            int src = dw8_input_load_state_script(state_scripts[i]);
            if (src != 0) {
                fprintf(stderr, "[host] ERROR: invalid --state-script '%s' (rc=%d)\n",
                        state_scripts[i], src);
                return 2;
            }
        }
    }

#ifdef DW8_HAVE_Y700_SCHED
    dw8_sched_init();
#endif
#ifdef DW8_HAVE_Y700_TELEMETRY
    dw8_telemetry_init();
#endif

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

#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (dw8_det_is_enabled && dw8_det_is_enabled() && dw8_det_seed_guest_rng) {
        dw8_det_seed_guest_rng();
    }
#endif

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
    dw8_crash_set_active_cpu(&cpu);
    dw8_win32_set_main_exit_jmpbuf(&main_exit_jb, 1);
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (dw8_det_is_enabled && dw8_det_is_enabled() && dw8_det_k32_enter_main_guest) {
        dw8_det_k32_enter_main_guest();
    }
#endif
    if (setjmp(main_exit_jb) == 0) {
        dispatch(&cpu, pe.entry_point_va);
        exit_code = (int)cpu.eax;
        fprintf(stderr, "[host] Main thread returned cleanly: EAX=0x%08X\n", cpu.eax);
    } else {
        exit_code = 0;
        fprintf(stderr, "[host] Main thread exited cooperatively via ExitProcess/TerminateProcess\n");
    }
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (dw8_det_k32_leave_main_guest) {
        dw8_det_k32_leave_main_guest();
    }
#endif
    dw8_win32_set_main_exit_jmpbuf(NULL, 0);
    dw8_crash_set_active_cpu(NULL);

    dw8_win32_request_process_exit(exit_code);
    dw8_win32_drain_guest_workers(1500u);
    dw8_dshow_shutdown();
    dw8_xaudio2_shutdown();
#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_shutdown();
#endif
    dw8_d3d9_shutdown();
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (dw8_cheat_shutdown) {
        dw8_cheat_shutdown();
    }
    if (dw8_nav_global_finalize) {
        int nav_rc = dw8_nav_global_finalize();
        if (nav_rc != 0 && exit_code == 0) {
            exit_code = nav_rc;
        }
    }
#endif
    dw8_dinput8_shutdown();
#ifdef DW8_ENABLE_SDL2
    dw8_sdl_shutdown();
#endif
#ifdef DW8_HAVE_Y700_TELEMETRY
    dw8_telemetry_shutdown();
#endif
#ifdef DW8_HAVE_Y700_SCHED
    dw8_sched_shutdown();
#endif
    dw8_vcomp_shutdown();
    dw8_print_host_metrics();
    dw8_win32_shutdown();
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    {
        const char *fi_stub = getenv("DW8_FAULT_INJECT_HIGH_RISK_STUB");
        if (fi_stub && fi_stub[0] && strcmp(fi_stub, "0") != 0) {
            if (dw8_stub_hit_by_name(fi_stub, 0xCAFEBABEu) != 0) {
                fprintf(stderr, "[stub_gate] WARNING: unknown fault-inject stub '%s', hitting default HIGH stub\n", fi_stub);
                dw8_stub_hit(DW8_STUB_D3D9DEV_SET_LIGHT, 0xCAFEBABEu);
            }
        }
    }
#endif
    if (dw8_stub_verify_and_report_exit() != 0 && exit_code == 0) {
        exit_code = 3;
    }
    dw8_dispatch_shutdown();
    dw8_crash_handler_shutdown();
    dw8_ring_log_shutdown();
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (dw8_det_shutdown) {
        dw8_det_shutdown();
    }
#endif
    dw8_mem_shutdown();
    return exit_code;
}
