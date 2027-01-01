// android/app/src/main/cpp/jni_bridge.cpp
//
// JNI bridge between MainActivity.kt (Lenovo Legion Y700 Gen 5 launcher & Musou
// touch/gamepad UX) and the native ARM64 dw8-recomp runtime + stock Adreno 840
// Vulkan 1.4 loader (/system/lib64/libvulkan.so).
//
// ABI Note (SPEC §4.2.2):
//   jni_bridge.cpp is an external JNI/OS boundary compiled WITHOUT -ffixed-x28,
//   whereas libdw8_runtime.a and libdw8_lifted_arm64.a ARE compiled WITH
//   -ffixed-x28 (x28 == g_dw8_mem_base). Every call from jni_bridge.cpp into
//   dw8_runtime/lifted code passes through an AArch64 assembly trampoline that
//   saves caller x28, loads x28 = g_dw8_mem_base, invokes the target, and
//   restores caller x28 before returning.

#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csetjmp>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fstream>
#include <jni.h>
#include <link.h>
#include <mutex>
#include <pthread.h>
#include <sstream>
#include <string>
#ifdef __ANDROID__
#include <sys/prctl.h>
#endif
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>
#include <vector>

// jni_bridge.cpp MUST be compiled WITHOUT -ffixed-x28 / DW8_USE_FIXED_X28.
#ifdef DW8_USE_FIXED_X28
#error "Must compile jni_bridge.cpp without -ffixed-x28"
#endif

#include "dw8_crash_handler.h"
#include "dw8_ring_log.h"

#ifdef DW8_LINK_RUNTIME
#include "dispatch.h"
#include "dw8_stub_tracker.h"
#include "mem.h"
#include "pe_loader.h"
#include "ui_glyphs.h"
#include "win32_common.h"
#include "archive_vfs.h"
#include "atomic_file.h"
#include "save_backup.h"
#include "dw8_sched.h"
#include "dw8_surface_lease.h"
#include "dw8_telemetry.h"
#ifdef DW8_ENABLE_FAUDIO
#include "faudio_backend.h"
#endif
#ifdef DW8_ENABLE_SDL2
#ifndef SDL_MAIN_HANDLED
#define SDL_MAIN_HANDLED
#endif
#include <SDL_hints.h>
#include <SDL_main.h>
#include "sdl_input_backend.h"
extern "C" {
void dw8_android_request_quit(void);
}
#endif

/* Weak lifecycle, telemetry & thermal hooks implemented by M3 (runtime/vk_adreno) */
extern "C" {
__attribute__((weak)) void dw8_vk_adreno_wait_idle_for_surface_loss(void);
__attribute__((weak)) void dw8_vk_adreno_notify_surface_changed(uint32_t surface_gen);
__attribute__((weak)) void dw8_vk_adreno_set_thermal_mode(int prefer_power_eff,
                                                          int enable_fdm_32x32,
                                                          int enable_drs_sgsr);
__attribute__((weak)) int  dw8_vk_set_drs_level(int level, int bypass_cooldown);
__attribute__((weak)) uint64_t dw8_vk_get_pso_misses(void);
__attribute__((weak)) uint64_t dw8_vk_get_vuid_count(void);
__attribute__((weak)) int      dw8_vk_is_validation_layer_active(void);
int      dw8_vk_run_device_facts_probe(void *native_window,
                                       uint32_t win_w,
                                       uint32_t win_h,
                                       const char *build_id,
                                       int caller_x28_trampoline_ok,
                                       const char *out_json_path);
}
#else
#ifdef DW8_ENABLE_SDL2
#ifndef SDL_MAIN_HANDLED
#define SDL_MAIN_HANDLED
#endif
#include <SDL_main.h>
#endif
#endif

#define DW8_JNI_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "DW8JNI", __VA_ARGS__)
#define DW8_JNI_LOGW(...) __android_log_print(ANDROID_LOG_WARN, "DW8JNI", __VA_ARGS__)
#define DW8_JNI_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "DW8JNI", __VA_ARGS__)

/* ============================================================================
 * AArch64 -ffixed-x28 boundary trampolines (non-x28 JNI <-> -ffixed-x28 runtime)
 * ============================================================================ */
#if defined(__aarch64__) && defined(DW8_LINK_RUNTIME)
extern "C" {
uintptr_t dw8_x28_trampoline6(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                              uintptr_t a3, uintptr_t a4, uintptr_t a5,
                              void *fn, void *mem_base);
uintptr_t dw8_x28_trampoline9(uintptr_t a0, uintptr_t a1, uintptr_t a2,
                              uintptr_t a3, uintptr_t a4, uintptr_t a5,
                              uintptr_t a6, uintptr_t a7, uintptr_t a8,
                              void *fn, void *mem_base);
void dw8_x28_trampoline_iif(int a0, int a1, float f0, void *fn, void *mem_base);
void dw8_x28_trampoline_touch(uint32_t xbtns, void *fn, void *mem_base,
                              float lx, float ly, float rx, float ry, float lt, float rt);
}

__asm__(
    ".text\n"
    ".p2align 4\n"
    ".hidden dw8_x28_trampoline6\n"
    ".global dw8_x28_trampoline6\n"
    ".type dw8_x28_trampoline6, %function\n"
    "dw8_x28_trampoline6:\n"
    "  hint #34\n"
    "  stp x29, x30, [sp, #-32]!\n"
    "  mov x29, sp\n"
    "  str x28, [sp, #16]\n"
    "  mov x28, x7\n"
    "  blr x6\n"
    "  ldr x28, [sp, #16]\n"
    "  ldp x29, x30, [sp], #32\n"
    "  ret\n"
    ".size dw8_x28_trampoline6, .-dw8_x28_trampoline6\n"

    ".p2align 4\n"
    ".hidden dw8_x28_trampoline9\n"
    ".global dw8_x28_trampoline9\n"
    ".type dw8_x28_trampoline9, %function\n"
    "dw8_x28_trampoline9:\n"
    "  hint #34\n"
    "  ldr x11, [sp, #0]\n"
    "  ldp x9, x10, [sp, #8]\n"
    "  sub sp, sp, #48\n"
    "  stp x29, x30, [sp, #16]\n"
    "  add x29, sp, #16\n"
    "  str x28, [sp, #32]\n"
    "  str x11, [sp, #0]\n"
    "  mov x28, x10\n"
    "  blr x9\n"
    "  ldr x28, [sp, #32]\n"
    "  ldp x29, x30, [sp, #16]\n"
    "  add sp, sp, #48\n"
    "  ret\n"
    ".size dw8_x28_trampoline9, .-dw8_x28_trampoline9\n"

    ".p2align 4\n"
    ".hidden dw8_x28_trampoline_iif\n"
    ".global dw8_x28_trampoline_iif\n"
    ".type dw8_x28_trampoline_iif, %function\n"
    "dw8_x28_trampoline_iif:\n"
    "  hint #34\n"
    "  stp x29, x30, [sp, #-32]!\n"
    "  mov x29, sp\n"
    "  str x28, [sp, #16]\n"
    "  mov x28, x3\n"
    "  blr x2\n"
    "  ldr x28, [sp, #16]\n"
    "  ldp x29, x30, [sp], #32\n"
    "  ret\n"
    ".size dw8_x28_trampoline_iif, .-dw8_x28_trampoline_iif\n"

    ".p2align 4\n"
    ".hidden dw8_x28_trampoline_touch\n"
    ".global dw8_x28_trampoline_touch\n"
    ".type dw8_x28_trampoline_touch, %function\n"
    "dw8_x28_trampoline_touch:\n"
    "  hint #34\n"
    "  stp x29, x30, [sp, #-32]!\n"
    "  mov x29, sp\n"
    "  str x28, [sp, #16]\n"
    "  mov x9, x1\n"
    "  mov x28, x2\n"
    "  blr x9\n"
    "  ldr x28, [sp, #16]\n"
    "  ldp x29, x30, [sp], #32\n"
    "  ret\n"
    ".size dw8_x28_trampoline_touch, .-dw8_x28_trampoline_touch\n"
);

template <typename Fn>
inline auto X28Call(Fn fn) {
    using Ret = decltype(fn());
    uintptr_t r = dw8_x28_trampoline6(0, 0, 0, 0, 0, 0,
                                      reinterpret_cast<void *>(fn),
                                      static_cast<void *>(g_dw8_mem_base));
    if constexpr (!std::is_void_v<Ret>) {
        return (Ret)r;
    }
}

template <typename Fn, typename A0>
inline auto X28Call(Fn fn, A0 a0) {
    using Ret = decltype(fn(a0));
    uintptr_t r = dw8_x28_trampoline6((uintptr_t)a0, 0, 0, 0, 0, 0,
                                      reinterpret_cast<void *>(fn),
                                      static_cast<void *>(g_dw8_mem_base));
    if constexpr (!std::is_void_v<Ret>) {
        return (Ret)r;
    }
}

template <typename Fn, typename A0, typename A1>
inline auto X28Call(Fn fn, A0 a0, A1 a1) {
    using Ret = decltype(fn(a0, a1));
    uintptr_t r = dw8_x28_trampoline6((uintptr_t)a0, (uintptr_t)a1, 0, 0, 0, 0,
                                      reinterpret_cast<void *>(fn),
                                      static_cast<void *>(g_dw8_mem_base));
    if constexpr (!std::is_void_v<Ret>) {
        return (Ret)r;
    }
}

template <typename Fn, typename A0, typename A1, typename A2>
inline auto X28Call(Fn fn, A0 a0, A1 a1, A2 a2) {
    using Ret = decltype(fn(a0, a1, a2));
    uintptr_t r = dw8_x28_trampoline6((uintptr_t)a0, (uintptr_t)a1, (uintptr_t)a2,
                                      0, 0, 0,
                                      reinterpret_cast<void *>(fn),
                                      static_cast<void *>(g_dw8_mem_base));
    if constexpr (!std::is_void_v<Ret>) {
        return (Ret)r;
    }
}

template <typename Fn, typename A0, typename A1, typename A2, typename A3>
inline auto X28Call(Fn fn, A0 a0, A1 a1, A2 a2, A3 a3) {
    using Ret = decltype(fn(a0, a1, a2, a3));
    uintptr_t r = dw8_x28_trampoline6((uintptr_t)a0, (uintptr_t)a1, (uintptr_t)a2,
                                      (uintptr_t)a3, 0, 0,
                                      reinterpret_cast<void *>(fn),
                                      static_cast<void *>(g_dw8_mem_base));
    if constexpr (!std::is_void_v<Ret>) {
        return (Ret)r;
    }
}

template <typename Fn, typename A0, typename A1, typename A2, typename A3, typename A4>
inline auto X28Call(Fn fn, A0 a0, A1 a1, A2 a2, A3 a3, A4 a4) {
    using Ret = decltype(fn(a0, a1, a2, a3, a4));
    uintptr_t r = dw8_x28_trampoline6((uintptr_t)a0, (uintptr_t)a1, (uintptr_t)a2,
                                      (uintptr_t)a3, (uintptr_t)a4, 0,
                                      reinterpret_cast<void *>(fn),
                                      static_cast<void *>(g_dw8_mem_base));
    if constexpr (!std::is_void_v<Ret>) {
        return (Ret)r;
    }
}
#else
template <typename Fn, typename... Args>
inline auto X28Call(Fn fn, Args... args) {
    return fn(args...);
}
#endif

namespace {

std::mutex g_state_mutex;
std::mutex g_surface_mutex;
std::condition_variable g_surface_cv;
std::condition_variable g_stop_cv;
bool g_surface_ready = false;
bool g_stop_requested = false;
uint32_t g_active_presents = 0;
std::atomic<bool> g_surface_alive{false};
std::atomic<bool> g_app_paused{false};
std::atomic<uint32_t> g_surface_generation{1};
std::atomic<bool> g_game_running{false};
std::atomic<int> g_configured_vsync{1};
std::atomic<int> g_gpu_power_mode{0};
std::atomic<int> g_glyph_layout{0};
std::atomic<bool> g_rumble_enabled{true};
std::thread g_game_thread;
std::thread g_stop_escalator_thread;
ANativeWindow *g_native_window = nullptr;
std::string g_last_status = "Idle (Y700 Gen 5 ready)";
std::string g_game_data_dir;
std::string g_docs_dir;
std::string g_save_dir;
std::string g_diag_dir;
std::string g_internal_data_dir;
std::string g_build_id_hex;
std::once_flag g_surface_lease_once;
std::once_flag g_obs_init_once;
std::once_flag g_build_id_once;
void *g_system_vk_handle = nullptr;
void *g_system_vk_get_proc = nullptr;

int IsGameRunningCallback() {
    return g_game_running.load(std::memory_order_acquire) ? 1 : 0;
}

void AndroidNativeWindowAcquireAdapter(void *win) {
    if (win) {
        ANativeWindow_acquire(static_cast<ANativeWindow *>(win));
    }
}

void AndroidNativeWindowReleaseAdapter(void *win) {
    if (win) {
        ANativeWindow_release(static_cast<ANativeWindow *>(win));
    }
}

void EnsureSurfaceLeaseInitialized() {
#ifdef DW8_LINK_RUNTIME
    std::call_once(g_surface_lease_once, []() {
        dw8_surface_lease_ops_t ops{};
        ops.acquire = AndroidNativeWindowAcquireAdapter;
        ops.release = AndroidNativeWindowReleaseAdapter;
#if defined(__aarch64__) && defined(DW8_LINK_RUNTIME)
        (void)dw8_x28_trampoline6(
            reinterpret_cast<uintptr_t>(ops.acquire),
            reinterpret_cast<uintptr_t>(ops.release),
            0, 0, 0, 0,
            reinterpret_cast<void *>(dw8_surface_lease_init),
            static_cast<void *>(g_dw8_mem_base));
#else
        dw8_surface_lease_init(ops);
#endif
        X28Call(dw8_config_set_game_running_fn, IsGameRunningCallback);
        X28Call(dw8_save_backup_set_game_running_fn, IsGameRunningCallback);
    });
#endif
}

std::string ReadOwnBuildIdHex() {
    std::call_once(g_build_id_once, []() {
        struct SearchCtx {
            uintptr_t target_addr;
            char hex[128];
        } ctx{};
        ctx.target_addr = reinterpret_cast<uintptr_t>(&ReadOwnBuildIdHex);
        dl_iterate_phdr([](struct dl_phdr_info *info, size_t /*size*/, void *data) -> int {
            auto *sc = static_cast<SearchCtx *>(data);
            bool found_self = false;
            for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i) {
                const auto &ph = info->dlpi_phdr[i];
                if (ph.p_type != PT_LOAD) continue;
                const uintptr_t lo = info->dlpi_addr + ph.p_vaddr;
                const uintptr_t hi = lo + ph.p_memsz;
                if (sc->target_addr >= lo && sc->target_addr < hi) {
                    found_self = true;
                    break;
                }
            }
            if (!found_self) return 0;
            for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i) {
                const auto &ph = info->dlpi_phdr[i];
                if (ph.p_type != PT_NOTE) continue;
                const auto *p = reinterpret_cast<const uint8_t *>(info->dlpi_addr + ph.p_vaddr);
                const auto *end = p + ph.p_memsz;
                while (p + sizeof(ElfW(Nhdr)) <= end) {
                    ElfW(Nhdr) nh{};
                    memcpy(&nh, p, sizeof(nh));
                    p += sizeof(nh);
                    const size_t nsz = (nh.n_namesz + 3u) & ~3u;
                    const size_t dsz = (nh.n_descsz + 3u) & ~3u;
                    if (p + nsz + dsz > end) break;
                    if (nh.n_type == NT_GNU_BUILD_ID && nh.n_namesz == 4 &&
                        memcmp(p, "GNU\0", 4) == 0 && nh.n_descsz > 0 && nh.n_descsz <= 60) {
                        const uint8_t *desc = p + nsz;
                        static const char kHex[] = "0123456789abcdef";
                        for (uint32_t j = 0; j < nh.n_descsz; ++j) {
                            sc->hex[j * 2] = kHex[(desc[j] >> 4) & 0xFu];
                            sc->hex[j * 2 + 1] = kHex[desc[j] & 0xFu];
                        }
                        sc->hex[nh.n_descsz * 2] = '\0';
                        return 1;
                    }
                    p += nsz + dsz;
                }
            }
            return 1;
        }, &ctx);
        g_build_id_hex = ctx.hex[0] ? std::string(ctx.hex) : std::string("unknown");
    });
    return g_build_id_hex;
}

std::string TrimWhitespace(const std::string &s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

bool IsEnvKeyAllowed(const std::string &key) {
    return key.rfind("DW8_", 0) == 0 || key.rfind("Y700_", 0) == 0;
}

int ApplyEnvKv(const std::string &raw_line, const char *source_tag) {
    const std::string line = TrimWhitespace(raw_line);
    if (line.empty() || line[0] == '#' || line[0] == ';') return 0;
    const size_t eq = line.find('=');
    if (eq == std::string::npos || eq == 0) {
        DW8_JNI_LOGW("env_override(%s): ignored malformed entry '%s'", source_tag, line.c_str());
        return 0;
    }
    const std::string key = TrimWhitespace(line.substr(0, eq));
    const std::string val = TrimWhitespace(line.substr(eq + 1));
    if (!IsEnvKeyAllowed(key)) {
        DW8_JNI_LOGW("env_override(%s): REJECTED non-whitelisted key '%s'", source_tag, key.c_str());
        return 0;
    }
    if (setenv(key.c_str(), val.c_str(), 1) == 0) {
        DW8_JNI_LOGI("env_override(%s): set %s=%s", source_tag, key.c_str(), val.c_str());
        return 1;
    }
    return 0;
}

void EnsureObservabilityInitialized(const std::string &internal_dir) {
    if (internal_dir.empty()) return;
    std::string diag_dir;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        if (g_internal_data_dir.empty()) g_internal_data_dir = internal_dir;
        if (g_diag_dir.empty()) g_diag_dir = internal_dir + "/diagnostics";
        diag_dir = g_diag_dir;
    }
    std::call_once(g_obs_init_once, [diag_dir, internal_dir]() {
        mkdir(diag_dir.c_str(), 0755);
#ifdef DW8_LINK_RUNTIME
        (void)X28Call(dw8_atomic_cleanup_dir, (internal_dir + "/dw8_docs").c_str());
        (void)X28Call(dw8_atomic_cleanup_dir, (internal_dir + "/prewarm").c_str());
        const char *vk_cache = getenv("DW8_VK_CACHE_DIR");
        if (vk_cache && vk_cache[0]) {
            (void)X28Call(dw8_atomic_cleanup_dir, vk_cache);
        }
#endif
        const std::string bid = ReadOwnBuildIdHex();
        (void)dw8_ring_log_init(diag_dir.c_str());
        (void)dw8_crash_handler_init(diag_dir.c_str(), bid.c_str());
        DW8_JNI_LOGI("Observability ready: diag_dir=%s build_id=%s", diag_dir.c_str(), bid.c_str());
    });
}

bool EnsureSystemVulkanLoaded(std::string *out_err) {
    if (g_system_vk_handle && g_system_vk_get_proc) {
        return true;
    }
    void *h = dlopen("libvulkan.so", RTLD_NOLOAD | RTLD_LAZY);
    if (!h) {
        h = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    }
    if (!h) {
        if (out_err) {
            const char *e = dlerror();
            *out_err = e ? e : "dlopen(libvulkan.so) failed";
        }
        return false;
    }
    void *p = dlsym(h, "vkGetInstanceProcAddr");
    if (!p) {
        if (out_err) *out_err = "dlsym(vkGetInstanceProcAddr) failed";
        return false;
    }
    g_system_vk_handle = h;
    g_system_vk_get_proc = p;
    return true;
}

// JVM + Activity callback state for haptic rumble forwarding
JavaVM *g_jvm = nullptr;
std::mutex g_jni_cb_mutex;
jobject g_activity_ref = nullptr;
jmethodID g_mid_on_rumble = nullptr;

using PfnSetFrameRate = int32_t (*)(ANativeWindow *, float, int8_t);
std::once_flag g_set_frame_rate_once;
PfnSetFrameRate g_pfn_set_frame_rate = nullptr;

std::atomic<int64_t>  g_last_frame_end_ns{0};
std::atomic<int64_t>  g_frame_work_start_ns{0};
std::atomic<int64_t>  g_last_jni_telemetry_ns{0};
std::atomic<int64_t>  g_last_hot_recovery_us{0};
std::atomic<bool>     g_main_thread_promoted{false};
std::atomic<bool>     g_affinity_needs_refresh{false};
std::atomic<uint32_t> g_present_tick_counter{0};

int64_t MonotonicNowNs() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
}

void ApplyNativeWindowFrameRate(ANativeWindow *win) {
    if (!win) return;
    std::call_once(g_set_frame_rate_once, []() {
        void *lib = dlopen("libandroid.so", RTLD_NOLOAD | RTLD_LAZY);
        if (!lib) lib = dlopen("libandroid.so", RTLD_LAZY);
        if (lib) {
            g_pfn_set_frame_rate = reinterpret_cast<PfnSetFrameRate>(
                dlsym(lib, "ANativeWindow_setFrameRate"));
        }
    });
    if (!g_pfn_set_frame_rate) return;
    // Y700 120 Hz panel 2:1 pacing -> 60 FPS (or 30 FPS when VSync=2)
    const float hz = (g_configured_vsync.load(std::memory_order_acquire) == 2) ? 60.0f : 120.0f;
    (void)g_pfn_set_frame_rate(win, hz, 0);
}

std::string JStringToStd(JNIEnv *env, jstring jstr) {
    if (!jstr) return {};
    const char *chars = env->GetStringUTFChars(jstr, nullptr);
    if (!chars) return {};
    std::string result(chars);
    env->ReleaseStringUTFChars(jstr, chars);
    return result;
}

void RegisterActivityRef(JNIEnv *env, jobject thiz) {
    if (!env || !thiz) return;
    if (!g_jvm) {
        env->GetJavaVM(&g_jvm);
    }
    std::lock_guard<std::mutex> lk(g_jni_cb_mutex);
    if (!g_activity_ref) {
        g_activity_ref = env->NewGlobalRef(thiz);
    }
    if (!g_mid_on_rumble && g_activity_ref) {
        jclass cls = env->GetObjectClass(g_activity_ref);
        if (cls) {
            g_mid_on_rumble = env->GetMethodID(cls, "onNativeRumble", "(IIII)V");
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                g_mid_on_rumble = nullptr;
            }
            env->DeleteLocalRef(cls);
        }
    }
}

#if defined(DW8_LINK_RUNTIME)
void TelemetryGovernorCallback(const dw8_governor_action_t *action,
                               const dw8_telemetry_snapshot_t *snap,
                               void * /*user*/) {
    if (!action || !snap) return;
    if (dw8_vk_adreno_set_thermal_mode) {
        X28Call(dw8_vk_adreno_set_thermal_mode,
                action->prefer_power_efficiency,
                action->enable_fdm_32x32,
                action->enable_drs_sgsr);
    }
    if (action->level != DW8_THERM_LEVEL_NORMAL) {
        char buf[256];
        X28Call(dw8_telemetry_format_summary, snap, buf, sizeof(buf));
        DW8_JNI_LOGW("Thermal governor transition: %s", buf);
    }
}

#ifdef DW8_ENABLE_SDL2
thread_local JNIEnv *g_rumble_env = nullptr;

void SchedRumbleHandler(const dw8_rumble_event_t *ev, void * /*user*/) {
    if (!ev || !g_rumble_enabled.load(std::memory_order_acquire)) return;
    JavaVM *jvm = g_jvm;
    if (!jvm) return;

    jobject act = nullptr;
    jmethodID mid = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_jni_cb_mutex);
        act = g_activity_ref;
        mid = g_mid_on_rumble;
    }
    if (!act || !mid) return;

    if (!g_rumble_env) {
        const jint rc = jvm->GetEnv(reinterpret_cast<void **>(&g_rumble_env), JNI_VERSION_1_6);
        if (rc == JNI_EDETACHED) {
            JavaVMAttachArgs args{};
            args.version = JNI_VERSION_1_6;
            args.name = const_cast<char *>("DW8_Rumble");
            args.group = nullptr;
            if (jvm->AttachCurrentThread(&g_rumble_env, &args) != JNI_OK) {
                g_rumble_env = nullptr;
            }
        } else if (rc != JNI_OK) {
            g_rumble_env = nullptr;
        }
    }
    if (!g_rumble_env) return;

    g_rumble_env->CallVoidMethod(
        act, mid,
        static_cast<jint>(ev->pad_idx),
        static_cast<jint>(ev->left_motor),
        static_cast<jint>(ev->right_motor),
        static_cast<jint>(ev->duration_ms));
    if (g_rumble_env->ExceptionCheck()) {
        g_rumble_env->ExceptionClear();
    }
}

void AndroidRumbleExCallback(int pad_idx, uint32_t preset_id, uint16_t low_freq, uint16_t high_freq, uint32_t duration_ms) {
    if (!g_rumble_enabled.load(std::memory_order_acquire)) return;
    (void)X28Call(dw8_rumble_push_ex, static_cast<int32_t>(pad_idx), preset_id, low_freq, high_freq, duration_ms);
}
#endif
#endif

bool FileExists(const std::string &path) {
    struct stat st{};
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool DirExists(const std::string &path) {
    struct stat st{};
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool EnsureDir(const std::string &dir) {
    if (dir.empty()) return false;
    std::string cur;
    for (size_t i = 0; i < dir.size(); ++i) {
        cur.push_back(dir[i]);
        if (dir[i] == '/' && cur.size() > 1) {
            mkdir(cur.c_str(), 0755);
        }
    }
    return mkdir(cur.c_str(), 0755) == 0 || DirExists(dir);
}

std::string JoinPath(const std::string &a, const std::string &b) {
    if (a.empty()) return b;
    if (a.back() == '/') return a + b;
    return a + "/" + b;
}

bool EndsWithNoCase(const std::string &s, const char *suffix) {
    const size_t slen = strlen(suffix);
    if (s.size() < slen) return false;
    return strncasecmp(s.c_str() + s.size() - slen, suffix, slen) == 0;
}

std::atomic<bool> g_logcat_pipe_started{false};

void StartStderrLogcatForwarder() {
    if (g_logcat_pipe_started.exchange(true)) {
        return;
    }
    int pfd[2];
    if (pipe(pfd) != 0) {
        return;
    }
    setvbuf(stderr, nullptr, _IOLBF, 0);
    dup2(pfd[1], STDERR_FILENO);
    close(pfd[1]);
    const int read_fd = pfd[0];
    std::thread([read_fd]() {
        (void)pthread_setname_np(pthread_self(), "DW8_LogPipe");
        dw8_crash_register_own_thread("DW8_LogPipe");
#ifdef DW8_LINK_RUNTIME
        X28Call(dw8_sched_pin_role, DW8_THREAD_BACKGROUND);
#endif
        char buf[1024];
        std::string line;
        for (;;) {
            const ssize_t n = read(read_fd, buf, sizeof(buf));
            if (n <= 0) break;
            for (ssize_t i = 0; i < n; ++i) {
                if (buf[i] == '\n') {
                    if (!line.empty()) {
                        __android_log_write(ANDROID_LOG_INFO, "DW8Native", line.c_str());
                        line.clear();
                    }
                } else if (buf[i] != '\r') {
                    line.push_back(buf[i]);
                    if (line.size() >= 960) {
                        __android_log_write(ANDROID_LOG_INFO, "DW8Native", line.c_str());
                        line.clear();
                    }
                }
            }
        }
        if (!line.empty()) {
            __android_log_write(ANDROID_LOG_INFO, "DW8Native", line.c_str());
        }
        close(read_fd);
    }).detach();
}

void SetStatus(const std::string &status) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    g_last_status = status;
}

const char *GlyphLayoutEnvName(int layout) {
    switch (layout) {
        case 1: return "xbox";
        case 2: return "orig";
        case 3: return "dualsense";
        case 4: return "gamesir_x5l";
        default: return "touch";
    }
}

void ApplyGlyphLayoutSetting(int layout) {
    if (layout < 0 || layout > 4) layout = 0;
    g_glyph_layout.store(layout, std::memory_order_release);
    setenv("DW8_UI_GLYPH_LAYOUT", GlyphLayoutEnvName(layout), 1);
#ifdef DW8_LINK_RUNTIME
    X28Call(dw8_ui_set_glyph_layout, layout);
#endif
}

struct ContentScanStats {
    int dpk_parts = 0;
    uint64_t dpk_entries = 0;
    int loose_dlc_files = 0;
    int wmv_files = 0;
    int hd_movie_files = 0;
    int sd_movie_files = 0;
    int movie_audio_files = 0;
    int bgm_files = 0;
    bool has_res_emp = false;
};

void ScanResDir(const std::string &dir, ContentScanStats *st) {
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    struct dirent *ent = nullptr;
    while ((ent = readdir(d)) != nullptr) {
        if (ent->d_name[0] == '.') continue;
        std::string name(ent->d_name);
        if (EndsWithNoCase(name, ".wmv")) {
            st->wmv_files++;
            continue;
        }
        if (!EndsWithNoCase(name, ".bin")) continue;
        const char c0 = static_cast<char>(toupper(static_cast<unsigned char>(name[0])));
        if (c0 == 'H') st->hd_movie_files++;
        else if (c0 == 'M') st->sd_movie_files++;
        else if (c0 == 'J') st->movie_audio_files++;
        else if (c0 == 'B') st->bgm_files++;
        else if (c0 == 'D' || c0 == '3') st->loose_dlc_files++;
    }
    closedir(d);
}

ContentScanStats InspectGameContentDir(const std::string &game_dir) {
    ContentScanStats st;
    for (int i = 0; i < 16; ++i) {
        char fname[32];
        std::snprintf(fname, sizeof(fname), "DW8_DLC_%02d.dpk", i);
        const std::string dpk_path = JoinPath(game_dir, fname);
        FILE *fp = std::fopen(dpk_path.c_str(), "rb");
        if (!fp) continue;
        uint8_t hdr[16]{};
        if (std::fread(hdr, 1, sizeof(hdr), fp) == sizeof(hdr) &&
            std::memcmp(hdr, "DW8DPK01", 8) == 0) {
            uint32_t ver = 0;
            uint32_t cnt = 0;
            std::memcpy(&ver, hdr + 8, 4);
            std::memcpy(&cnt, hdr + 12, 4);
            if (ver == 1u) {
                st.dpk_parts++;
                st.dpk_entries += cnt;
            }
        }
        std::fclose(fp);
    }
    std::string res_dir = JoinPath(game_dir, "RES");
    if (!DirExists(res_dir)) res_dir = JoinPath(game_dir, "res");
    ScanResDir(res_dir, &st);

    std::string res_emp = JoinPath(game_dir, "RES_EMP");
    if (!DirExists(res_emp)) res_emp = JoinPath(game_dir, "res_emp");
    if (DirExists(res_emp)) {
        st.has_res_emp = true;
        ScanResDir(res_emp, &st);
    }
    return st;
}

bool IsArchiveSourcePath(const std::string &path) {
    if (path.empty()) return false;
#ifdef DW8_LINK_RUNTIME
    if (X28Call(dw8_archive_is_archive_path, path.c_str())) return true;
#endif
    return FileExists(path);
}

std::string SanitizeTsvField(std::string s) {
    for (char &ch : s) {
        if (ch == '\t' || ch == '\r' || ch == '\n') ch = ' ';
    }
    return s;
}

}  // namespace

extern "C" {

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void * /*reserved*/) {
    g_jvm = vm;
    return JNI_VERSION_1_6;
}

// 1. Initialize stock system Adreno 840 Vulkan (/system/lib64/libvulkan.so).
JNIEXPORT jstring JNICALL
Java_com_dw8recomp_MainActivity_nativeInitDriver(
    JNIEnv *env,
    jobject thiz,
    jstring /*jHookLibDir*/,
    jstring jInternalDataDir,
    jstring jCacheDir,
    jstring /*jDriverZipPath*/,
    jboolean /*jUseCustomDriver*/,
    jint jGpuPowerMode,
    jstring /*jTuDebug*/,
    jstring /*jDxvkHud*/) {

    RegisterActivityRef(env, thiz);

    if (g_game_running.load(std::memory_order_acquire)) {
        const std::string err = "DRIVER_ERR: Cannot re-init Vulkan driver while game is running";
        DW8_JNI_LOGW("%s", err.c_str());
        return env->NewStringUTF(err.c_str());
    }

    const int power_mode = (jGpuPowerMode < 0 || jGpuPowerMode > 2) ? 0 : static_cast<int>(jGpuPowerMode);
    g_gpu_power_mode.store(power_mode, std::memory_order_release);

    const std::string internal_dir = JStringToStd(env, jInternalDataDir);
    if (!internal_dir.empty()) {
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            g_internal_data_dir = internal_dir;
            g_docs_dir = JoinPath(internal_dir, "dw8_docs");
            g_save_dir = JoinPath(g_docs_dir, "TecmoKoei/Shin Sangokumusou 7 TC/Savedata");
            g_diag_dir = JoinPath(internal_dir, "diagnostics");
        }
        const std::string prewarm_dir = JoinPath(internal_dir, "prewarm");
        const char *cur_pw = getenv("DW8_PREWARM_DIR");
        if (!cur_pw || !cur_pw[0]) {
            setenv("DW8_PREWARM_DIR", prewarm_dir.c_str(), 1);
        }
    }

    const std::string cache_dir = JStringToStd(env, jCacheDir);
    if (!cache_dir.empty()) {
        setenv("DW8_VK_CACHE_DIR", cache_dir.c_str(), 1);
    }

    EnsureSurfaceLeaseInitialized();
    EnsureObservabilityInitialized(internal_dir);

    // Native 3040x1904 direct rendering (DRS + SGSR v2 off by default unless thermal fallback)
    setenv("DW8_VK_ENABLE_DRS", "0", 0);
    setenv("DW8_VK_UPSCALER", "none", 0);

    std::string vk_err;
    const bool ok = EnsureSystemVulkanLoaded(&vk_err);

#ifdef DW8_LINK_RUNTIME
    // M2.7 / NEW-B02: Respect explicit user power mode (0=Balanced, 1=Eco, 2=Turbo) instead of forcing pe=1.
    const int prefer_pe = (power_mode == DW8_POWER_MODE_ECO) ? 1 : 0;
    X28Call(dw8_telemetry_set_power_mode, power_mode);
    X28Call(dw8_sched_set_prefer_power_efficiency, prefer_pe);
#endif

    std::ostringstream oss;
    if (ok) {
        oss << "SYSTEM_VK: Adreno 840 (/system/lib64/libvulkan.so)";
        if (power_mode == 0) {
            oss << " [ADPF_AUTO]";
        } else if (power_mode == 1) {
            oss << " [ECO_BALANCED]";
        } else {
            oss << " [TURBO_60]";
        }
    } else {
        oss << "DRIVER_ERR: " << vk_err;
    }

    const std::string msg = oss.str();
    DW8_JNI_LOGI("nativeInitDriver -> %s", msg.c_str());
    SetStatus(msg);
    return env->NewStringUTF(msg.c_str());
}

__attribute__((visibility("default")))
void *dw8_android_get_vk_instance_proc_addr(void) {
    std::string err;
    (void)EnsureSystemVulkanLoaded(&err);
    return g_system_vk_get_proc;
}

__attribute__((visibility("default")))
void *dw8_android_get_vulkan_handle(void) {
    std::string err;
    (void)EnsureSystemVulkanLoaded(&err);
    return g_system_vk_handle;
}

// 2. Verify external DW8XLCE asset directory or multi-volume/single archive.
JNIEXPORT jstring JNICALL
Java_com_dw8recomp_MainActivity_nativeVerifyAssets(
    JNIEnv *env,
    jobject /*thiz*/,
    jstring jGameDir) {

    const std::string dir = JStringToStd(env, jGameDir);
    if (dir.empty()) {
        const std::string err = "MISSING: Game path is empty";
        SetStatus(err);
        return env->NewStringUTF(err.c_str());
    }

    if (IsArchiveSourcePath(dir)) {
#ifdef DW8_LINK_RUNTIME
        dw8_archive_summary_t sum{};
        if (X28Call(dw8_archive_inspect, dir.c_str(), &sum) != 0 || !sum.ok) {
            const std::string err = std::string("MISSING: ") + (sum.message[0] ? sum.message : "Failed to inspect archive");
            DW8_JNI_LOGW("nativeVerifyAssets(arc=%s) -> %s", dir.c_str(), err.c_str());
            SetStatus(err);
            return env->NewStringUTF(err.c_str());
        }
        if (!sum.has_core_files) {
            const std::string err = "MISSING: Archive missing DW8 core files (Launch.exe / LINKDATA0..3.BIN / RES/)";
            SetStatus(err);
            return env->NewStringUTF(err.c_str());
        }
        if (!sum.direct_play_supported) {
            const std::string err = "NEED_EXTRACT: Archive uses solid/compressed blocks; extract before launching";
            SetStatus(err);
            return env->NewStringUTF(err.c_str());
        }
        {
            std::lock_guard<std::mutex> lock(g_state_mutex);
            g_game_data_dir = sum.normalized_first_vol;
        }
        const std::string ok_msg = "OK: [Archive Direct VFS] " +
            std::to_string(sum.volume_count) + " vol(s) (" +
            std::to_string(sum.game_file_count) + " files)";
        DW8_JNI_LOGI("nativeVerifyAssets(arc=%s) -> %s", dir.c_str(), ok_msg.c_str());
        SetStatus(ok_msg);
        return env->NewStringUTF(ok_msg.c_str());
#else
        const std::string err = "MISSING: Archive VFS requires DW8_LINK_RUNTIME=ON";
        SetStatus(err);
        return env->NewStringUTF(err.c_str());
#endif
    }

    if (!DirExists(dir)) {
        const std::string err = "MISSING: Game directory does not exist (" + dir + ")";
        SetStatus(err);
        return env->NewStringUTF(err.c_str());
    }

    const char *required_files[] = {
        "Launch.exe",
        "LINKDATA.IDX",
        "LINKDATA0.BIN",
        "LINKDATA1.BIN",
        "LINKDATA2.BIN",
        "LINKDATA3.BIN",
    };

    std::vector<std::string> missing;
    for (const char *rel : required_files) {
        if (!FileExists(JoinPath(dir, rel))) {
            missing.emplace_back(rel);
        }
    }

    const bool has_res = DirExists(JoinPath(dir, "RES")) || DirExists(JoinPath(dir, "res"));
    if (!has_res) {
        missing.emplace_back("RES/");
    }

    if (!missing.empty()) {
        std::ostringstream oss;
        oss << "MISSING: ";
        for (size_t i = 0; i < missing.size(); ++i) {
            if (i > 0) oss << ", ";
            oss << missing[i];
        }
        const std::string msg = oss.str();
        DW8_JNI_LOGW("nativeVerifyAssets(%s) -> %s", dir.c_str(), msg.c_str());
        SetStatus(msg);
        return env->NewStringUTF(msg.c_str());
    }

    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_game_data_dir = dir;
    }

    const std::string ok_msg = "OK: Verified Launch.exe, LINKDATA.IDX, LINKDATA0..3.BIN, RES/";
    DW8_JNI_LOGI("nativeVerifyAssets(%s) -> %s", dir.c_str(), ok_msg.c_str());
    SetStatus(ok_msg);
    return env->NewStringUTF(ok_msg.c_str());
}

// Inspect DLC (.dpk + loose) and cutscene (M*.bin SD / H*.bin HD / .wmv) content status.
JNIEXPORT jstring JNICALL
Java_com_dw8recomp_MainActivity_nativeInspectContent(
    JNIEnv *env,
    jobject /*thiz*/,
    jstring jGameDir) {

    const std::string dir = JStringToStd(env, jGameDir);
    if (dir.empty()) {
        return env->NewStringUTF("Content: path not set");
    }

#ifdef DW8_ENABLE_FFMPEG
    const char *ffmpeg_str = "ON";
#else
    const char *ffmpeg_str = "OFF";
#endif

    if (IsArchiveSourcePath(dir)) {
#ifdef DW8_LINK_RUNTIME
        dw8_archive_summary_t sum{};
        if (X28Call(dw8_archive_inspect, dir.c_str(), &sum) != 0 || !sum.ok) {
            const std::string err = std::string("Archive Error: ") + (sum.message[0] ? sum.message : "Failed to index archive");
            return env->NewStringUTF(err.c_str());
        }
        std::ostringstream oss;
        oss << "Archive (" << sum.volume_count << " vols, "
            << (sum.direct_play_supported ? "Direct VFS" : "Extract Req") << ")"
            << " | DLC: " << sum.dpk_parts << " .dpk (" << sum.dpk_entries << " packed)"
            << " | Movies: " << sum.sd_movies << " SD (M*.bin)"
            << " | BGM: " << sum.bgm_files
            << " [FFmpeg: " << ffmpeg_str << "]";
        return env->NewStringUTF(oss.str().c_str());
#else
        return env->NewStringUTF("Content: archive inspection unavailable");
#endif
    }

    if (!DirExists(dir)) {
        return env->NewStringUTF("Content: directory not found");
    }

    ContentScanStats st = InspectGameContentDir(dir);
#ifdef DW8_LINK_RUNTIME
    int dpk_parts = 0, dpk_entries = 0;
    if (g_game_running.load(std::memory_order_acquire) &&
        X28Call(dw8_vfs_get_dpk_stats, &dpk_parts, &dpk_entries) && dpk_parts > 0) {
        st.dpk_parts = dpk_parts;
        st.dpk_entries = static_cast<uint64_t>(dpk_entries);
    }
#endif

    const bool has_ext_save = DirExists(JoinPath(dir, "dw8_save/TecmoKoei"));

    std::ostringstream oss;
    oss << "DLC: " << st.dpk_parts << " .dpk (" << st.dpk_entries << " packed)"
        << " + " << st.loose_dlc_files << " loose"
        << " | Movies: " << st.sd_movie_files << " SD (M*.bin), "
        << st.hd_movie_files << " HD (H*.bin) [FFmpeg: " << ffmpeg_str << "]"
        << " | ExtSave: " << (has_ext_save ? "dw8_save/" : "internal");
    return env->NewStringUTF(oss.str().c_str());
}

// 3. Persist the 17 DW8 registry settings to <internalDataDir>/dw8_docs/dw8_config.ini.
JNIEXPORT jboolean JNICALL
Java_com_dw8recomp_MainActivity_nativeApplyConfig(
    JNIEnv *env,
    jobject /*thiz*/,
    jstring jInternalDataDir,
    jint resolution,
    jint windowMode,
    jint vsync,
    jint filter,
    jint settingPreset,
    jint characterDensity,
    jint fog,
    jint lod,
    jint textureQuality,
    jint shadowQuality,
    jint shaderQuality,
    jint postEffect,
    jint movieMode,
    jint language,
    jint bgmVolume,
    jint seVolume,
    jint voiceVolume) {

    g_configured_vsync.store(static_cast<int>(vsync), std::memory_order_release);

    const std::string internal_dir = JStringToStd(env, jInternalDataDir);
    const std::string docs_dir = JoinPath(internal_dir, "dw8_docs");
    const std::string save_dir = JoinPath(docs_dir, "TecmoKoei/Shin Sangokumusou 7 TC/Savedata");
    if (!EnsureDir(save_dir)) {
        DW8_JNI_LOGE("Failed to create save/config directory: %s", save_dir.c_str());
        return JNI_FALSE;
    }

    const std::string ini_path = JoinPath(docs_dir, "dw8_config.ini");
    std::ostringstream ini_buf;
    ini_buf << "[Graphic Setting]\n"
            << "Resolution=" << resolution << "\n"
            << "WindowMode=" << windowMode << "\n"
            << "Vsync=" << vsync << "\n"
            << "Filter=" << filter << "\n"
            << "Setting=" << settingPreset << "\n"
            << "Character=" << characterDensity << "\n"
            << "Fog=" << fog << "\n"
            << "LOD=" << lod << "\n"
            << "Texture=" << textureQuality << "\n"
            << "Shadow=" << shadowQuality << "\n"
            << "Shader=" << shaderQuality << "\n"
            << "PostEffect=" << postEffect << "\n"
            << "MovieMode=" << movieMode << "\n"
            << "Language=" << language << "\n\n"
            << "[Sound Setting]\n"
            << "BgmVolume=" << bgmVolume << "\n"
            << "SeVolume=" << seVolume << "\n"
            << "VoiceVolume=" << voiceVolume << "\n";
    const std::string ini_content = ini_buf.str();

#ifdef DW8_LINK_RUNTIME
    EnsureSurfaceLeaseInitialized();
    const int wrc = X28Call(dw8_config_ini_write_atomic,
                            ini_path.c_str(),
                            ini_content.data(),
                            ini_content.size(),
                            1 /* from_launcher */);
    if (wrc != 0) {
        DW8_JNI_LOGE("dw8_config_ini_write_atomic(%s) failed: rc=%d", ini_path.c_str(), wrc);
        return JNI_FALSE;
    }
#else
    const std::string tmp_path = ini_path + ".tmp";
    std::ofstream ofs(tmp_path, std::ios::trunc);
    if (!ofs.is_open()) {
        DW8_JNI_LOGE("Failed to write %s", tmp_path.c_str());
        return JNI_FALSE;
    }
    ofs << ini_content;
    ofs.flush();
    const bool write_ok = ofs.good();
    ofs.close();
    if (!write_ok || rename(tmp_path.c_str(), ini_path.c_str()) != 0) {
        unlink(tmp_path.c_str());
        DW8_JNI_LOGE("Failed to finalize %s", ini_path.c_str());
        return JNI_FALSE;
    }
#endif

    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_docs_dir = docs_dir;
        g_save_dir = save_dir;
    }

    setenv("DW8_DOCS_DIR", docs_dir.c_str(), 1);
    setenv("DW8_CONFIG_INI", ini_path.c_str(), 1);
#ifdef DW8_LINK_RUNTIME
    X28Call(dw8_reg_reload_config_ini);
#endif

    DW8_JNI_LOGI("Wrote Y700 DW8 config INI (%s): Res=%d Vsync=%d Filter=%d Preset=%d Char=%d Fog=%d LOD=%d Tex=%d Shadow=%d Shader=%d Post=%d Movie=%d",
                 ini_path.c_str(), resolution, vsync, filter, settingPreset,
                 characterDensity, fog, lod, textureQuality, shadowQuality, shaderQuality, postEffect, movieMode);
    return JNI_TRUE;
}

// Exported C accessors consumed by runtime/vk_adreno (M3)
__attribute__((visibility("default")))
ANativeWindow *dw8_android_get_native_window(void) {
#ifdef DW8_LINK_RUNTIME
    EnsureSurfaceLeaseInitialized();
    dw8_window_lease_t lease{};
    if (X28Call(dw8_android_acquire_native_window, &lease) && lease.valid && lease.win) {
        auto *win = static_cast<ANativeWindow *>(lease.win);
        X28Call(dw8_android_release_native_window, &lease);
        return win;
    }
    return nullptr;
#else
    if (!g_surface_alive.load(std::memory_order_acquire)) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(g_state_mutex);
    return g_native_window;
#endif
}

__attribute__((visibility("default")))
void dw8_android_get_window_size(uint32_t *out_w, uint32_t *out_h) {
    uint32_t w = 3040u;
    uint32_t h = 1904u;
#ifdef DW8_LINK_RUNTIME
    EnsureSurfaceLeaseInitialized();
    uint32_t lw = 0u, lh = 0u;
    if (X28Call(dw8_android_get_leased_window_size, &lw, &lh) && lw > 0u && lh > 0u) {
        w = lw;
        h = lh;
    }
#else
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        if (g_native_window && g_surface_alive.load(std::memory_order_acquire)) {
            const int32_t nw = ANativeWindow_getWidth(g_native_window);
            const int32_t nh = ANativeWindow_getHeight(g_native_window);
            if (nw > 0 && nh > 0) {
                w = static_cast<uint32_t>(nw);
                h = static_cast<uint32_t>(nh);
            }
        }
    }
#endif
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
}

__attribute__((visibility("default")))
int dw8_android_is_game_running(void) {
    return g_game_running.load(std::memory_order_acquire) ? 1 : 0;
}

__attribute__((visibility("default")))
uint32_t dw8_android_get_surface_generation(void) {
    return g_surface_generation.load(std::memory_order_acquire);
}

__attribute__((visibility("default")))
int dw8_android_wait_for_surface(uint32_t timeout_ms) {
    std::unique_lock<std::mutex> lk(g_surface_mutex);
    if (g_surface_ready && !g_app_paused.load(std::memory_order_acquire) && !g_stop_requested) {
        return 1;
    }
    if (timeout_ms == 0u) {
        return 0;
    }
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while ((!g_surface_ready || g_app_paused.load(std::memory_order_acquire)) && !g_stop_requested) {
        if (g_surface_cv.wait_until(lk, deadline) == std::cv_status::timeout) {
            break;
        }
    }
    return (g_surface_ready && !g_app_paused.load(std::memory_order_acquire) && !g_stop_requested) ? 1 : 0;
}

__attribute__((visibility("default")))
int dw8_android_begin_present(void) {
    std::unique_lock<std::mutex> lk(g_surface_mutex);
    while ((!g_surface_ready || g_app_paused.load(std::memory_order_acquire)) &&
           !g_stop_requested &&
           g_game_running.load(std::memory_order_acquire)) {
#ifdef DW8_LINK_RUNTIME
        if (X28Call(dw8_win32_is_shutting_down)) {
            return 0;
        }
#endif
        g_surface_cv.wait_for(lk, std::chrono::milliseconds(32));
    }
    if (!g_surface_ready || g_app_paused.load(std::memory_order_acquire) || g_stop_requested) {
        return 0;
    }
    ++g_active_presents;
    lk.unlock();

#ifdef DW8_LINK_RUNTIME
    if (!g_main_thread_promoted.exchange(true, std::memory_order_acq_rel)) {
        (void)pthread_setname_np(pthread_self(), "DW8_Main");
        X28Call(dw8_sched_pin_main_thread);
        const int64_t tgt_ns = (g_configured_vsync.load(std::memory_order_acquire) == 2)
            ? DW8_ADPF_TARGET_30HZ_NS
            : DW8_ADPF_TARGET_60HZ_NS;
        X28Call(dw8_sched_attach_adpf_threads, static_cast<const int32_t *>(nullptr), 0, tgt_ns);
    } else {
        const bool force = g_affinity_needs_refresh.exchange(false, std::memory_order_acq_rel);
        const uint32_t tick = g_present_tick_counter.fetch_add(1u, std::memory_order_relaxed);
        if (force || (tick % DW8_SCHED_SELF_HEAL_FRAMES) == 0u) {
            X28Call(dw8_sched_refresh_main_affinity, force ? 1 : 0);
        }
    }
#endif
    return 1;
}

__attribute__((visibility("default")))
void dw8_android_end_present(void) {
    {
        std::lock_guard<std::mutex> lk(g_surface_mutex);
        if (g_active_presents > 0 && --g_active_presents == 0) {
            g_surface_cv.notify_all();
        }
    }
    const int64_t now = MonotonicNowNs();
    const int64_t prev_end = g_last_frame_end_ns.exchange(now, std::memory_order_acq_rel);
    const int64_t work_start = g_frame_work_start_ns.exchange(now, std::memory_order_acq_rel);
    const int64_t delta = (prev_end > 0 && now > prev_end) ? (now - prev_end) : 0LL;
    const int64_t work_ns = (work_start > 0 && now > work_start) ? (now - work_start) : 0LL;
    const int64_t report_ns = (delta > work_ns) ? delta : work_ns;
    dw8_watchdog_heartbeat(DW8_WD_SLOT_MAIN);
#ifdef DW8_LINK_RUNTIME
    const int target_fps = (g_configured_vsync.load(std::memory_order_acquire) == 2) ? 30 : 60;
    X28Call(dw8_sched_on_frame_end_v2,
            (report_ns > 0) ? static_cast<uint64_t>(report_ns) : 0ULL,
            0ULL, 0ULL, target_fps);

    const int64_t prev_log = g_last_jni_telemetry_ns.load(std::memory_order_acquire);
    if (prev_log == 0 || (now > prev_log && (now - prev_log) >= 1000000000LL)) {
        int64_t expected = prev_log;
        if (g_last_jni_telemetry_ns.compare_exchange_strong(expected, now, std::memory_order_acq_rel)) {
            double fps_val = static_cast<double>(target_fps);
            double p99_ms_val = (report_ns > 0) ? (static_cast<double>(report_ns) / 1e6) : 16.67;
            uint64_t frames_val = 0;
            X28Call(dw8_sched_get_frame_metrics, &fps_val, &p99_ms_val, &frames_val);
            dw8_telemetry_snapshot_t snap{};
            X28Call(dw8_telemetry_get_latest, &snap);
            const uint64_t pso_misses = dw8_vk_get_pso_misses ? X28Call(dw8_vk_get_pso_misses) : 0ULL;
            const uint64_t vuid_errs = dw8_vk_get_vuid_count ? X28Call(dw8_vk_get_vuid_count) : 0ULL;
            const int vvl_active = dw8_vk_is_validation_layer_active ? X28Call(dw8_vk_is_validation_layer_active) : 0;
            const double recov_ms =
                static_cast<double>(g_last_hot_recovery_us.load(std::memory_order_acquire)) / 1000.0;
            DW8_JNI_LOGI(
                "fps=%.1f p99_ms=%.2f pso_misses=%llu vuid_errors=%llu vvl=%d Pwr=%.2fW power_w=%.2f Bat=%.1fC bat_c=%.1f Skin=%.1fC skin_c=%.1f hot_recovery_ms=%.2f frames=%llu",
                fps_val,
                p99_ms_val,
                static_cast<unsigned long long>(pso_misses),
                static_cast<unsigned long long>(vuid_errs),
                vvl_active,
                snap.power_w,
                snap.power_w,
                snap.battery_temp_c,
                snap.battery_temp_c,
                snap.skin_max_c,
                snap.skin_max_c,
                recov_ms,
                static_cast<unsigned long long>(frames_val));
        }
    }
#else
    (void)report_ns;
#endif
}

// 4. Attach/detach ANativeWindow from SurfaceView (<20 ms swapchain hot-recovery lifecycle).
JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeSetSurface(
    JNIEnv *env,
    jobject thiz,
    jobject jSurface) {

    RegisterActivityRef(env, thiz);
    EnsureSurfaceLeaseInitialized();
    const int64_t t0_ns = MonotonicNowNs();

    ANativeWindow *new_win = nullptr;
    uint32_t nw = 0u, nh = 0u;
    if (jSurface) {
        new_win = ANativeWindow_fromSurface(env, jSurface);
        if (new_win) {
            ApplyNativeWindowFrameRate(new_win);
            const int32_t w = ANativeWindow_getWidth(new_win);
            const int32_t h = ANativeWindow_getHeight(new_win);
            nw = (w > 0) ? static_cast<uint32_t>(w) : 0u;
            nh = (h > 0) ? static_cast<uint32_t>(h) : 0u;
        }
    }

    // Exempt watchdog before waiting for in-flight presents, then perform a bounded
    // safe drain so we never tear down prev_win underneath an active Present call.
    dw8_watchdog_set_exempt(DW8_WD_EXEMPT_SURFACE_LOST, 1);
    {
        std::unique_lock<std::mutex> surf_lk(g_surface_mutex);
        g_surface_alive.store(false, std::memory_order_release);
        g_surface_ready = false;
        g_surface_cv.notify_all();
        const bool fast_drained = g_surface_cv.wait_for(
            surf_lk, std::chrono::milliseconds(15),
            [] { return g_active_presents == 0; });
        if (!fast_drained) {
            DW8_JNI_LOGW("nativeSetSurface: fast-drain 15ms elapsed with %u active present(s); waiting up to 2000ms",
                         g_active_presents);
            const bool safe_drained = g_surface_cv.wait_for(
                surf_lk, std::chrono::milliseconds(2000),
                [] { return g_active_presents == 0; });
            if (!safe_drained) {
                DW8_JNI_LOGE("nativeSetSurface: safe-drain 2000ms timed out with %u active present(s) still running",
                             g_active_presents);
            }
        }
    }

    ANativeWindow *prev_win = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        prev_win = g_native_window;
        g_native_window = nullptr;
    }

    if (prev_win) {
#ifdef DW8_LINK_RUNTIME
        if (dw8_vk_adreno_wait_idle_for_surface_loss) {
            X28Call(dw8_vk_adreno_wait_idle_for_surface_loss);
        }
#endif
    }

    uint32_t notify_gen = g_surface_generation.load(std::memory_order_acquire);
    double lease_drain_ms = 0.0;
#ifdef DW8_LINK_RUNTIME
    (void)X28Call(dw8_surface_lease_set_window,
                  static_cast<void *>(new_win),
                  nw, nh,
                  &notify_gen,
                  &lease_drain_ms);
    X28Call(dw8_surface_lease_pump_retired);
#else
    if (prev_win) {
        ANativeWindow_release(prev_win);
    }
    notify_gen = g_surface_generation.fetch_add(1u, std::memory_order_acq_rel) + 1u;
#endif
    if (new_win) {
        g_surface_generation.store(notify_gen, std::memory_order_release);
        // Release caller's extra ref only when surface lease took its own acquire ref
#ifdef DW8_LINK_RUNTIME
        ANativeWindow_release(new_win);
#endif
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_native_window = new_win;
        g_surface_alive.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> lk2(g_surface_mutex);
        g_surface_ready = true;
    } else {
        g_surface_generation.store(notify_gen, std::memory_order_release);
    }

    // All audio / input / watchdog calls strictly OUTSIDE g_surface_mutex and g_state_mutex!
    if (!new_win) {
        dw8_watchdog_set_exempt(DW8_WD_EXEMPT_SURFACE_LOST, 1);
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_SDL2)
        X28Call(dw8_input_clear_injected);
#endif
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_FAUDIO)
        X28Call(dw8_faudio_set_surface_paused, 1);
#endif
        DW8_JNI_LOGI("Detached ANativeWindow via surface lease (gen=%u, drain=%.2fms)",
                     notify_gen, lease_drain_ms);
    } else {
        dw8_watchdog_set_exempt(DW8_WD_EXEMPT_SURFACE_LOST, 0);
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_FAUDIO)
        X28Call(dw8_faudio_set_surface_paused, 0);
#endif
        DW8_JNI_LOGI("Attached ANativeWindow %ux%u via surface lease (gen=%u, drain=%.2fms)",
                     nw, nh, notify_gen, lease_drain_ms);
    }

#ifdef DW8_LINK_RUNTIME
    if (dw8_vk_adreno_notify_surface_changed) {
        X28Call(dw8_vk_adreno_notify_surface_changed, notify_gen);
    }
#endif
    g_surface_cv.notify_all();
    const int64_t elapsed_ns = MonotonicNowNs() - t0_ns;
    const double elapsed_ms = static_cast<double>(elapsed_ns) / 1e6;
    g_last_hot_recovery_us.store(elapsed_ns / 1000LL, std::memory_order_release);
    DW8_JNI_LOGI("nativeSetSurface(%s) completed in %.2f ms hot_recovery_ms=%.2f",
                 new_win ? "create" : "destroy", elapsed_ms, elapsed_ms);
}

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeSurfaceResized(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jint jWidth,
    jint jHeight) {
    if (jWidth <= 0 || jHeight <= 0) {
        return;
    }
    EnsureSurfaceLeaseInitialized();

    ANativeWindow *cur_win = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        cur_win = g_native_window;
        if (cur_win) {
            ANativeWindow_acquire(cur_win);
        }
    }
    if (!cur_win) {
        return;
    }

    uint32_t notify_gen = g_surface_generation.load(std::memory_order_acquire);
    double drain_ms = 0.0;
#ifdef DW8_LINK_RUNTIME
    (void)X28Call(dw8_surface_lease_set_window,
                  static_cast<void *>(cur_win),
                  static_cast<uint32_t>(jWidth),
                  static_cast<uint32_t>(jHeight),
                  &notify_gen,
                  &drain_ms);
    if (dw8_vk_adreno_notify_surface_changed) {
        X28Call(dw8_vk_adreno_notify_surface_changed, notify_gen);
    }
#endif
    ANativeWindow_release(cur_win);
    g_surface_cv.notify_all();
    DW8_JNI_LOGI("nativeSurfaceResized(%dx%d) in-place via surface lease (gen=%u, drain=%.2fms)",
                 static_cast<int>(jWidth), static_cast<int>(jHeight), notify_gen, drain_ms);
}

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeSetAppPaused(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jboolean jPaused) {

    const bool paused = (jPaused == JNI_TRUE);
    const bool prev = g_app_paused.exchange(paused, std::memory_order_acq_rel);
    if (prev == paused) {
        return;
    }

    DW8_JNI_LOGI("nativeSetAppPaused(%d)", paused ? 1 : 0);
    dw8_watchdog_set_exempt(DW8_WD_EXEMPT_PAUSED, paused ? 1 : 0);

#ifdef DW8_LINK_RUNTIME
    EnsureSurfaceLeaseInitialized();
    X28Call(dw8_surface_lease_set_app_paused, paused ? 1 : 0);
    X28Call(dw8_win32_set_app_paused, paused ? 1 : 0);
#ifdef DW8_ENABLE_FAUDIO
    X28Call(dw8_faudio_set_app_paused, paused ? 1 : 0);
#endif
#ifdef DW8_ENABLE_SDL2
    if (paused) {
        X28Call(dw8_input_clear_injected);
    }
#endif
#endif

    if (!paused) {
        g_last_frame_end_ns.store(0, std::memory_order_release);
        g_frame_work_start_ns.store(0, std::memory_order_release);
        g_affinity_needs_refresh.store(true, std::memory_order_release);
        g_surface_cv.notify_all();
    }
}

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeSetGlyphLayout(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jint layout) {
    ApplyGlyphLayoutSetting(static_cast<int>(layout));
}

JNIEXPORT jint JNICALL
Java_com_dw8recomp_MainActivity_nativeGetGlyphLayout(
    JNIEnv * /*env*/,
    jobject /*thiz*/) {
#ifdef DW8_LINK_RUNTIME
    return static_cast<jint>(X28Call(dw8_ui_get_glyph_layout));
#else
    return static_cast<jint>(g_glyph_layout.load(std::memory_order_acquire));
#endif
}

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeSetRumbleEnabled(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jboolean enabled) {
    g_rumble_enabled.store(enabled == JNI_TRUE, std::memory_order_release);
}

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeSetTouchActive(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jboolean active) {
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_SDL2)
    X28Call(dw8_input_set_touch_active, (active == JNI_TRUE) ? 1 : 0);
#else
    (void)active;
#endif
}

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeOnTouchState(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jint xbtns,
    jfloat lx,
    jfloat ly,
    jfloat rx,
    jfloat ry,
    jfloat lt,
    jfloat rt) {
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_SDL2)
#if defined(__aarch64__)
    dw8_x28_trampoline_touch(static_cast<uint32_t>(xbtns),
                             reinterpret_cast<void *>(dw8_input_set_touch_state),
                             static_cast<void *>(g_dw8_mem_base),
                             static_cast<float>(lx), static_cast<float>(ly),
                             static_cast<float>(rx), static_cast<float>(ry),
                             static_cast<float>(lt), static_cast<float>(rt));
#else
    dw8_input_set_touch_state(static_cast<uint32_t>(xbtns),
                              static_cast<float>(lx), static_cast<float>(ly),
                              static_cast<float>(rx), static_cast<float>(ry),
                              static_cast<float>(lt), static_cast<float>(rt));
#endif
#else
    (void)xbtns; (void)lx; (void)ly; (void)rx; (void)ry; (void)lt; (void)rt;
#endif
}

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeSetAutoGlyphSync(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jboolean enabled) {
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_SDL2)
    X28Call(dw8_input_set_auto_glyph_sync, (enabled == JNI_TRUE) ? 1 : 0);
#else
    (void)enabled;
#endif
}

JNIEXPORT jstring JNICALL
Java_com_dw8recomp_MainActivity_nativeGetTelemetrySummary(
    JNIEnv *env,
    jobject /*thiz*/) {
#ifdef DW8_LINK_RUNTIME
    dw8_telemetry_snapshot_t snap{};
    X28Call(dw8_telemetry_get_latest, &snap);
    char buf[256] = "";
    X28Call(dw8_telemetry_format_summary, &snap, buf, sizeof(buf));
    return env->NewStringUTF(buf);
#else
    return env->NewStringUTF("Telemetry inactive");
#endif
}

// 5. Launch the native ARM64 recompiled game thread.
JNIEXPORT jboolean JNICALL
Java_com_dw8recomp_MainActivity_nativeStartGame(
    JNIEnv *env,
    jobject thiz,
    jstring jGameDir,
    jint jMaxFrames) {

    RegisterActivityRef(env, thiz);

    if (g_game_running.exchange(true)) {
        DW8_JNI_LOGW("nativeStartGame ignored: game thread already running");
        return JNI_FALSE;
    }
    StartStderrLogcatForwarder();

    const std::string game_dir = JStringToStd(env, jGameDir);
    if (g_stop_escalator_thread.joinable()) {
        g_stop_escalator_thread.join();
    }
    if (g_game_thread.joinable()) {
        g_game_thread.join();
    }
    {
        std::lock_guard<std::mutex> surf_lk(g_surface_mutex);
        g_stop_requested = false;
    }
    g_app_paused.store(false, std::memory_order_release);
    g_last_frame_end_ns.store(0, std::memory_order_release);
    g_frame_work_start_ns.store(0, std::memory_order_release);
    g_last_jni_telemetry_ns.store(0, std::memory_order_release);
    g_main_thread_promoted.store(false, std::memory_order_release);
    g_affinity_needs_refresh.store(false, std::memory_order_release);
    g_present_tick_counter.store(0u, std::memory_order_release);

    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        const char *cur_pw = getenv("DW8_PREWARM_DIR");
        if ((!cur_pw || !cur_pw[0]) && !g_internal_data_dir.empty()) {
            const std::string prewarm_dir = JoinPath(g_internal_data_dir, "prewarm");
            setenv("DW8_PREWARM_DIR", prewarm_dir.c_str(), 1);
        }
    }

    const int vsync = g_configured_vsync.load(std::memory_order_acquire);
    setenv("SDL_AUDIODRIVER", "aaudio", 1);
    setenv("SDL_AUDIO_DEVICE_STREAM_ROLE", "game", 0);
    setenv("DW8_DT_NORMALIZE", "1", 0);
    setenv("DW8_VCOMP_THREADS", "4", 0);
    setenv("DW8_VK_ENABLE_DRS", "0", 0);
    setenv("DW8_VK_UPSCALER", "none", 0);
#if defined(DW8_ENABLE_SDL2) && defined(SDL_HINT_AUDIO_DEVICE_STREAM_ROLE)
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_STREAM_ROLE, "game");
#endif
    ApplyGlyphLayoutSetting(g_glyph_layout.load(std::memory_order_acquire));

#ifdef DW8_ENABLE_SDL2
    SDL_SetMainReady();
#endif

    const int64_t adpf_target_ns = (vsync == 2) ? DW8_ADPF_TARGET_30HZ_NS : DW8_ADPF_TARGET_60HZ_NS;

    g_game_thread = std::thread([game_dir, jMaxFrames, adpf_target_ns]() {
        (void)pthread_setname_np(pthread_self(), "DW8_Main");
        (void)setpriority(PRIO_PROCESS, 0, -4);
        dw8_crash_register_own_thread("DW8_Main");
        EnsureSurfaceLeaseInitialized();
        {
            std::string idir;
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                idir = g_internal_data_dir;
            }
            EnsureObservabilityInitialized(idir);
        }

        std::string vk_err;
        (void)EnsureSystemVulkanLoaded(&vk_err);
        DW8_JNI_LOGI("Y700 game thread started (dir=%s, maxFrames=%d, vkHandle=%p, glyph=%d)",
                     game_dir.c_str(), jMaxFrames, g_system_vk_handle,
                     g_glyph_layout.load(std::memory_order_acquire));
        SetStatus("Running: initializing 4 GiB guest window...");

#ifdef DW8_LINK_RUNTIME
        if (X28Call(dw8_mem_init) != 0) {
            DW8_JNI_LOGE("dw8_mem_init() failed");
            SetStatus("ERROR: Failed to reserve 4 GiB guest memory");
            g_game_running.store(false, std::memory_order_release);
            g_stop_cv.notify_all();
            return;
        }
        dw8_crash_set_guest_mem_base(g_dw8_mem_base);
        (void)dw8_watchdog_start(250u, 2000u);

        X28Call(dw8_sched_init);
        X28Call(dw8_sched_pin_main_thread);
        X28Call(dw8_sched_attach_adpf_threads, static_cast<const int32_t *>(nullptr), 0, adpf_target_ns);

        X28Call(dw8_telemetry_init);
        X28Call(dw8_telemetry_register_governor_cb, TelemetryGovernorCallback, nullptr);
        X28Call(dw8_telemetry_start_poller, 250u);

#ifdef DW8_ENABLE_SDL2
        X28Call(dw8_rumble_start_worker, SchedRumbleHandler, nullptr);
        X28Call(dw8_input_set_rumble_ex_callback, AndroidRumbleExCallback);
#endif

        X28Call(dw8_win32_set_app_paused, 0);
        std::string effective_game_dir = game_dir;
        const bool is_arc = IsArchiveSourcePath(game_dir);
        if (is_arc) {
            char norm_first[1024] = "";
            if (X28Call(dw8_archive_normalize_first_volume, game_dir.c_str(), norm_first, sizeof(norm_first)) == 0 && norm_first[0]) {
                effective_game_dir = norm_first;
            }
        }
        X28Call(dw8_win32_set_game_dir, effective_game_dir.c_str());
        if (is_arc && !X28Call(dw8_archive_is_mounted)) {
            DW8_JNI_LOGE("Failed to mount game archive: %s", effective_game_dir.c_str());
            SetStatus("ERROR: Failed to mount game archive");
            X28Call(dw8_telemetry_shutdown);
            X28Call(dw8_sched_shutdown);
            X28Call(dw8_mem_shutdown);
            g_game_running.store(false, std::memory_order_release);
            g_stop_cv.notify_all();
            return;
        }
        X28Call(dw8_win32_set_exe_path, "C:\\DW8\\Launch.exe");
        if (jMaxFrames > 0) {
            X28Call(dw8_d3d9_set_max_frames, static_cast<uint32_t>(jMaxFrames));
        }
        X28Call(dw8_dispatch_init);
        X28Call(dw8_register_all_shims);
        X28Call(dw8_ui_set_glyph_layout, g_glyph_layout.load(std::memory_order_acquire));

        dw8_pe_info_t pe_info{};
        const std::string exe_path = JoinPath(effective_game_dir, "Launch.exe");
        if (X28Call(dw8_pe_load, exe_path.c_str(), &pe_info) != 0) {
            DW8_JNI_LOGE("dw8_pe_load(%s) failed", exe_path.c_str());
            SetStatus("ERROR: Failed to load Launch.exe");
            X28Call(dw8_dispatch_shutdown);
            X28Call(dw8_telemetry_shutdown);
            X28Call(dw8_sched_shutdown);
            X28Call(dw8_mem_shutdown);
            g_game_running.store(false, std::memory_order_release);
            g_stop_cv.notify_all();
            return;
        }

        DW8_JNI_LOGI("Loaded Launch.exe: entry=0x%08x imports=%u/%u lifted_funcs=%u",
                     pe_info.entry_point_va, pe_info.resolved_imports,
                     pe_info.total_imports, g_dw8_lifted_count);

        uint32_t stack_bottom = 0;
        const uint32_t stack_top = X28Call(dw8_stack_alloc, DW8_MAIN_STACK_SIZE, &stack_bottom);
        const uint32_t tib_va = X28Call(dw8_tib_alloc, 1u, stack_top, stack_bottom);

        CPU cpu{};
        cpu.esp = stack_top - 0x40u;
        cpu.ebp = cpu.esp;
        cpu.fs_base = tib_va;
        cpu.eip = pe_info.entry_point_va;
        wr32(cpu.esp - 4u, 0x0EFFFFFEu);
        cpu.esp -= 4u;

        SetStatus("Running: executing lifted ARM64 Launch.exe (Y700 3040x1904 @ 120Hz 2:1)...");
        jmp_buf exit_jb;
        dw8_crash_set_active_cpu(&cpu);
        X28Call(dw8_win32_set_main_exit_jmpbuf, &exit_jb, 1);
        if (setjmp(exit_jb) == 0) {
            X28Call(dispatch, &cpu, pe_info.entry_point_va);
        } else {
            DW8_JNI_LOGI("Game thread returned gracefully via ExitProcess longjmp");
        }
        X28Call(dw8_win32_set_main_exit_jmpbuf, static_cast<void *>(nullptr), 0);
        dw8_crash_set_active_cpu(nullptr);

        X28Call(dw8_win32_request_process_exit, 0);
        X28Call(dw8_win32_drain_guest_workers, 1500u);
        X28Call(dw8_d3d9_print_stats);
        X28Call(dw8_dshow_shutdown);
        X28Call(dw8_xaudio2_shutdown);
#ifdef DW8_ENABLE_FAUDIO
        X28Call(dw8_faudio_shutdown);
#endif
        X28Call(dw8_d3d9_shutdown);
        X28Call(dw8_dinput8_shutdown);
#ifdef DW8_ENABLE_SDL2
        X28Call(dw8_input_set_rumble_ex_callback, static_cast<dw8_rumble_ex_cb_t>(nullptr));
        X28Call(dw8_input_set_rumble_callback, static_cast<dw8_rumble_cb_t>(nullptr));
        X28Call(dw8_sdl_shutdown);
#endif
        X28Call(dw8_telemetry_shutdown);
        X28Call(dw8_sched_shutdown);
        X28Call(dw8_vcomp_shutdown);
        X28Call(dw8_win32_shutdown);
        const int stub_gate_rc = X28Call(dw8_stub_verify_and_report_exit);
        if (stub_gate_rc != 0) {
            DW8_JNI_LOGE("[stub_gate] FATAL: high_risk_hits > 0");
            SetStatus("ERROR: stub_gate FAIL (high_risk_hits > 0)");
            const char *abort_env = getenv("DW8_STUB_ABORT_ON_HIGH_RISK");
            const char *vvl_env   = getenv("DW8_VK_VALIDATION");
            const char *rep_env   = getenv("DW8_GAMEPAD_REPLAY");
            if ((abort_env && abort_env[0] == '1') ||
                (vvl_env && vvl_env[0] == '1') ||
                (rep_env && rep_env[0] != '\0')) {
                fflush(stderr);
                _exit(3);
            }
        }
        X28Call(dw8_dispatch_shutdown);
        dw8_watchdog_stop();
        X28Call(dw8_mem_shutdown);
        SetStatus("Stopped cleanly");
#else
        (void)adpf_target_ns;
        DW8_JNI_LOGW("Built without DW8_LINK_RUNTIME; dry-run bring-up complete");
        SetStatus("Dry-run complete (DW8_LINK_RUNTIME=OFF)");
#endif
        g_game_running.store(false, std::memory_order_release);
        g_stop_cv.notify_all();
    });

    return JNI_TRUE;
}

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeStopGame(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jboolean jWaitForJoin) {
    {
        std::lock_guard<std::mutex> surf_lk(g_surface_mutex);
        g_stop_requested = true;
    }
    g_app_paused.store(false, std::memory_order_release);
    g_surface_cv.notify_all();

#ifdef DW8_LINK_RUNTIME
    X28Call(dw8_win32_set_app_paused, 0);
    // Clear ONLY DW8_PAUSE_APP | DW8_PAUSE_SURFACE; preserve FOCUS and NOISY.
#ifdef DW8_ENABLE_FAUDIO
    X28Call(dw8_faudio_set_app_paused, 0);
    X28Call(dw8_faudio_set_surface_paused, 0);
#endif
#ifdef DW8_ENABLE_SDL2
    X28Call(dw8_android_request_quit);
#endif
#endif

    if (!g_game_running.load(std::memory_order_acquire)) {
        if (g_game_thread.joinable()) {
            g_game_thread.join();
        }
#ifdef DW8_LINK_RUNTIME
        if (jWaitForJoin == JNI_TRUE) {
            X28Call(dw8_archive_extract_shutdown);
            X28Call(dw8_archive_unmount);
        }
#endif
        SetStatus("Stopped");
        return;
    }

    SetStatus("Stopping (flushing saves & caches)...");
    if (jWaitForJoin == JNI_TRUE) {
        {
            std::unique_lock<std::mutex> lk(g_surface_mutex);
            g_stop_cv.wait_for(lk, std::chrono::milliseconds(1000),
                               [] { return !g_game_running.load(std::memory_order_acquire); });
        }
#ifdef DW8_LINK_RUNTIME
        if (g_game_running.load(std::memory_order_acquire)) {
            X28Call(dw8_win32_request_process_exit, 0);
        }
#endif
        {
            std::unique_lock<std::mutex> lk(g_surface_mutex);
            g_stop_cv.wait_for(lk, std::chrono::milliseconds(2000),
                               [] { return !g_game_running.load(std::memory_order_acquire); });
        }
        if (g_game_thread.joinable() && !g_game_running.load(std::memory_order_acquire)) {
            g_game_thread.join();
        }
#ifdef DW8_LINK_RUNTIME
        X28Call(dw8_archive_extract_shutdown);
        if (!g_game_running.load(std::memory_order_acquire)) {
            X28Call(dw8_archive_unmount);
        }
#endif
    } else {
        if (g_stop_escalator_thread.joinable()) {
            g_stop_escalator_thread.join();
        }
        g_stop_escalator_thread = std::thread([]() {
            (void)pthread_setname_np(pthread_self(), "DW8_StopEsc");
            std::unique_lock<std::mutex> lk(g_surface_mutex);
            const bool exited = g_stop_cv.wait_for(
                lk, std::chrono::milliseconds(1000),
                [] { return !g_game_running.load(std::memory_order_acquire); });
            lk.unlock();
#ifdef DW8_LINK_RUNTIME
            if (!exited && g_game_running.load(std::memory_order_acquire)) {
                DW8_JNI_LOGI("Graceful WM_QUIT window elapsed; escalating to dw8_win32_request_process_exit");
                X28Call(dw8_win32_request_process_exit, 0);
            }
#else
            (void)exited;
#endif
        });
    }
}

JNIEXPORT jboolean JNICALL
Java_com_dw8recomp_MainActivity_nativeIsGameRunning(
    JNIEnv * /*env*/,
    jobject /*thiz*/) {
    return g_game_running.load(std::memory_order_acquire) ? JNI_TRUE : JNI_FALSE;
}

// 6. Native gamepad & keyboard input passthrough from MainActivity.kt (x28-safe)
JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeOnPadButton(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jint padIdx,
    jint btnIdx,
    jboolean down) {
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_SDL2)
    X28Call(dw8_input_inject_pad_button, static_cast<int>(padIdx), static_cast<int>(btnIdx),
            (down == JNI_TRUE) ? 1 : 0);
#endif
}

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeOnPadAxis(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jint padIdx,
    jint axisIdx,
    jfloat value) {
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_SDL2)
    float clamped = static_cast<float>(value);
    if (axisIdx == 4 || axisIdx == 5) {
        if (clamped < 0.0f) clamped = 0.0f;
        if (clamped > 1.0f) clamped = 1.0f;
    } else {
        if (clamped < -1.0f) clamped = -1.0f;
        if (clamped > 1.0f) clamped = 1.0f;
    }
#if defined(__aarch64__)
    dw8_x28_trampoline_iif(static_cast<int>(padIdx), static_cast<int>(axisIdx), clamped,
                           reinterpret_cast<void *>(dw8_input_inject_pad_axis),
                           static_cast<void *>(g_dw8_mem_base));
#else
    dw8_input_inject_pad_axis(static_cast<int>(padIdx), static_cast<int>(axisIdx), clamped);
#endif
#endif
}

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeOnPadPov(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jint padIdx,
    jint povHundredthsDeg) {
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_SDL2)
    X28Call(dw8_input_inject_pad_pov, static_cast<int>(padIdx), static_cast<int>(povHundredthsDeg));
#endif
}

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeSetPadConnected(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jint padIdx,
    jboolean connected) {
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_SDL2)
    X28Call(dw8_input_set_pad_connected, static_cast<int>(padIdx), (connected == JNI_TRUE) ? 1 : 0);
    if (padIdx == 0) {
        X28Call(dw8_input_set_physical_pad_active, (connected == JNI_TRUE) ? 1 : 0);
    }
#endif
}

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeOnKey(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jint dikCode,
    jboolean down) {
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_SDL2)
    X28Call(dw8_input_inject_key, static_cast<uint8_t>(dikCode & 0xFF), (down == JNI_TRUE) ? 1 : 0);
#endif
}

JNIEXPORT jstring JNICALL
Java_com_dw8recomp_MainActivity_nativeGetRuntimeStatus(
    JNIEnv *env,
    jobject /*thiz*/) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    return env->NewStringUTF(g_last_status.c_str());
}

// 7. Archive pack inspection & background cancellable extraction
JNIEXPORT jstring JNICALL
Java_com_dw8recomp_MainActivity_nativeInspectArchive(
    JNIEnv *env,
    jobject /*thiz*/,
    jstring jArchivePath) {
    const std::string path = JStringToStd(env, jArchivePath);
#ifdef DW8_LINK_RUNTIME
    dw8_archive_summary_t sum{};
    X28Call(dw8_archive_inspect, path.c_str(), &sum);
    const double total_mib = static_cast<double>(sum.total_unpacked_bytes) / (1024.0 * 1024.0);
    std::ostringstream oss;
    oss << (sum.ok ? 1 : 0) << '\t'
        << (sum.direct_play_supported ? 1 : 0) << '\t'
        << sum.volume_count << '\t'
        << static_cast<uint64_t>(total_mib + 0.5) << '\t'
        << sum.dpk_parts << '\t'
        << sum.dpk_entries << '\t'
        << sum.sd_movies << '\t'
        << sum.bgm_files << '\t'
        << SanitizeTsvField(sum.normalized_first_vol) << '\t'
        << SanitizeTsvField(sum.message) << '\t'
        << (sum.has_core_files ? 1 : 0);
    return env->NewStringUTF(oss.str().c_str());
#else
    (void)path;
    return env->NewStringUTF("0\t0\t0\t0\t0\t0\t0\t0\t\tRuntime archive support disabled\t0");
#endif
}

JNIEXPORT jstring JNICALL
Java_com_dw8recomp_MainActivity_nativeStartArchiveExtract(
    JNIEnv *env,
    jobject /*thiz*/,
    jstring jArchivePath,
    jstring jDestDir) {
    const std::string arc_path = JStringToStd(env, jArchivePath);
    const std::string dst_dir  = JStringToStd(env, jDestDir);
#ifdef DW8_LINK_RUNTIME
    char err_buf[512] = "";
    if (X28Call(dw8_archive_extract_start, arc_path.c_str(), dst_dir.c_str(), err_buf, sizeof(err_buf)) == 0) {
        return env->NewStringUTF("OK");
    }
    return env->NewStringUTF((std::string("ERROR: ") + (err_buf[0] ? err_buf : "Extract start failed")).c_str());
#else
    (void)arc_path; (void)dst_dir;
    return env->NewStringUTF("ERROR: Runtime archive support disabled");
#endif
}

JNIEXPORT jstring JNICALL
Java_com_dw8recomp_MainActivity_nativeGetExtractProgress(
    JNIEnv *env,
    jobject /*thiz*/) {
#ifdef DW8_LINK_RUNTIME
    int st = 0;
    uint32_t fdone = 0u, ftotal = 0u;
    uint64_t bdone = 0ull, btotal = 0ull;
    char cur_file[256] = "";
    char msg[512] = "";
#if defined(__aarch64__)
    (void)dw8_x28_trampoline9(
        reinterpret_cast<uintptr_t>(&st),
        reinterpret_cast<uintptr_t>(&fdone),
        reinterpret_cast<uintptr_t>(&ftotal),
        reinterpret_cast<uintptr_t>(&bdone),
        reinterpret_cast<uintptr_t>(&btotal),
        reinterpret_cast<uintptr_t>(cur_file),
        static_cast<uintptr_t>(sizeof(cur_file)),
        reinterpret_cast<uintptr_t>(msg),
        static_cast<uintptr_t>(sizeof(msg)),
        reinterpret_cast<void *>(dw8_archive_extract_get_progress),
        static_cast<void *>(g_dw8_mem_base));
#else
    dw8_archive_extract_get_progress(&st, &fdone, &ftotal, &bdone, &btotal,
                                     cur_file, sizeof(cur_file), msg, sizeof(msg));
#endif
    std::ostringstream oss;
    oss << st << '\t'
        << fdone << '\t'
        << ftotal << '\t'
        << bdone << '\t'
        << btotal << '\t'
        << SanitizeTsvField(cur_file) << '\t'
        << SanitizeTsvField(msg);
    return env->NewStringUTF(oss.str().c_str());
#else
    return env->NewStringUTF("0\t0\t0\t0\t0\t\t");
#endif
}

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeCancelArchiveExtract(
    JNIEnv * /*env*/,
    jobject /*thiz*/) {
#ifdef DW8_LINK_RUNTIME
    X28Call(dw8_archive_extract_cancel);
#endif
}

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeOnTrimMemory(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jint level) {
    const char *trim_env = std::getenv("DW8_TRIM_MEMORY");
    if (trim_env != nullptr && trim_env[0] == '0' && trim_env[1] == '\0') {
        return;
    }
    if (level < 10) {
        return;
    }
    DW8_JNI_LOGI("nativeOnTrimMemory(level=%d): invoking memory reclaim under WD_EXEMPT_MEM_RECLAIM", (int)level);
#ifdef DW8_LINK_RUNTIME
    dw8_watchdog_set_exempt(DW8_WD_EXEMPT_MEM_RECLAIM, 1);
    X28Call(dw8_mem_on_level_transition);
    dw8_watchdog_set_exempt(DW8_WD_EXEMPT_MEM_RECLAIM, 0);
#endif
}

// 8. Phase A Wave 2 JNI exports: env overrides, audio focus, save backups, diagnostics, battery telemetry
JNIEXPORT jint JNICALL
Java_com_dw8recomp_MainActivity_nativeApplyEnvOverrides(
    JNIEnv *env,
    jobject /*thiz*/,
    jstring jIniPath,
    jstring jIntentOverrides) {

    int applied = 0;
    const std::string ini_path = JStringToStd(env, jIniPath);
    if (!ini_path.empty()) {
        std::ifstream ifs(ini_path);
        if (ifs.is_open()) {
            std::string line;
            while (std::getline(ifs, line)) {
                applied += ApplyEnvKv(line, "ini");
            }
        }
    }
    const std::string intent_overrides = JStringToStd(env, jIntentOverrides);
    if (!intent_overrides.empty()) {
        std::stringstream ss(intent_overrides);
        std::string item;
        while (std::getline(ss, item, ';')) {
            applied += ApplyEnvKv(item, "intent");
        }
    }
    DW8_JNI_LOGI("nativeApplyEnvOverrides: applied=%d override(s)", applied);
#ifdef __ANDROID__
    const char *dbg_repro = getenv("DW8_DEBUG_REPRO_BUILD");
    const char *vvl_req = getenv("DW8_VK_VALIDATION");
    if ((dbg_repro && dbg_repro[0] && std::strcmp(dbg_repro, "0") != 0) ||
        (vvl_req && vvl_req[0] && std::strcmp(vvl_req, "0") != 0)) {
        const int prev_dump = prctl(PR_GET_DUMPABLE, 0, 0, 0, 0);
        if (prev_dump <= 0) {
            const int prc = prctl(PR_SET_DUMPABLE, 1, 0, 0, 0);
            DW8_JNI_LOGI("Restored PR_SET_DUMPABLE=1 after wrap.sh execve (prev=%d rc=%d) for Vulkan layer discovery",
                         prev_dump, prc);
        }
    }
#endif
#ifdef DW8_LINK_RUNTIME
    if (applied > 0 && (getenv("DW8_CONFIG_INI") || getenv("DW8_DOCS_DIR"))) {
        X28Call(dw8_reg_reload_config_ini);
    }
#endif
    return static_cast<jint>(applied);
}

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeSetAudioFocusState(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jint jEvent) {
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_FAUDIO)
    X28Call(dw8_faudio_on_audio_focus_event, static_cast<int>(jEvent));
#else
    (void)jEvent;
#endif
}

JNIEXPORT jboolean JNICALL
Java_com_dw8recomp_MainActivity_nativeTriggerSaveBackup(
    JNIEnv *env,
    jobject /*thiz*/,
    jboolean jBypassDebounce,
    jstring jReason) {
#ifdef DW8_LINK_RUNTIME
    EnsureSurfaceLeaseInitialized();
    std::string save_dir;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        save_dir = g_save_dir;
        if (save_dir.empty() && !g_internal_data_dir.empty()) {
            save_dir = JoinPath(g_internal_data_dir, "dw8_docs/TecmoKoei/Shin Sangokumusou 7 TC/Savedata");
        }
    }
    if (save_dir.empty()) return JNI_FALSE;
    const std::string reason = JStringToStd(env, jReason);
    const int rc = X28Call(dw8_save_backup_trigger,
                           save_dir.c_str(),
                           (jBypassDebounce == JNI_TRUE) ? 1 : 0,
                           reason.empty() ? "manual" : reason.c_str());
    return (rc == 0) ? JNI_TRUE : JNI_FALSE;
#else
    (void)env; (void)jBypassDebounce; (void)jReason;
    return JNI_FALSE;
#endif
}

JNIEXPORT jstring JNICALL
Java_com_dw8recomp_MainActivity_nativeRollbackSaveBackup(
    JNIEnv *env,
    jobject /*thiz*/,
    jstring jSlotId) {
#ifdef DW8_LINK_RUNTIME
    EnsureSurfaceLeaseInitialized();
    std::string save_dir;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        save_dir = g_save_dir;
        if (save_dir.empty() && !g_internal_data_dir.empty()) {
            save_dir = JoinPath(g_internal_data_dir, "dw8_docs/TecmoKoei/Shin Sangokumusou 7 TC/Savedata");
        }
    }
    const std::string slot_id = JStringToStd(env, jSlotId);
    if (save_dir.empty() || slot_id.empty()) {
        return env->NewStringUTF("ERR: invalid save dir or slot id");
    }
    const int rc = X28Call(dw8_save_backup_rollback, save_dir.c_str(), slot_id.c_str());
    if (rc == 0) return env->NewStringUTF("OK");
    if (rc == -EBUSY) return env->NewStringUTF("ERR: game is running (rollback locked)");
    if (rc == -EBADMSG) return env->NewStringUTF("ERR: backup SHA-256 verification failed");
    return env->NewStringUTF(("ERR: rollback failed rc=" + std::to_string(rc)).c_str());
#else
    (void)jSlotId;
    return env->NewStringUTF("ERR: runtime disabled");
#endif
}

JNIEXPORT jstring JNICALL
Java_com_dw8recomp_MainActivity_nativeListSaveBackupsJson(
    JNIEnv *env,
    jobject /*thiz*/) {
#ifdef DW8_LINK_RUNTIME
    EnsureSurfaceLeaseInitialized();
    std::vector<char> buf(65536, '\0');
    const int n = X28Call(dw8_save_backup_list_json, buf.data(), buf.size());
    if (n >= 0) {
        return env->NewStringUTF(buf.data());
    }
#endif
    return env->NewStringUTF("{\"schema\":1,\"slots\":[],\"daily_snapshots\":[]}");
}

JNIEXPORT jstring JNICALL
Java_com_dw8recomp_MainActivity_nativeExportDiagnosticsZip(
    JNIEnv *env,
    jobject /*thiz*/,
    jstring jOutZipPath) {
    const std::string out_path = JStringToStd(env, jOutZipPath);
    const std::string bid = ReadOwnBuildIdHex();
    (void)dw8_hitch_flush_now();
    (void)dw8_ring_log_write("DIAG_EXPORT", out_path.data(), out_path.size());
#ifdef DW8_LINK_RUNTIME
    dw8_telemetry_snapshot_t snap{};
    X28Call(dw8_telemetry_get_latest, &snap);
    char sum[256] = "";
    X28Call(dw8_telemetry_format_summary, &snap, sum, sizeof(sum));
    (void)dw8_ring_log_write("TEL_SNAP", sum, strlen(sum));
    return env->NewStringUTF((bid + "\t" + sum).c_str());
#else
    return env->NewStringUTF((bid + "\tNO_RUNTIME").c_str());
#endif
}

JNIEXPORT jstring JNICALL
Java_com_dw8recomp_MainActivity_nativeMarkIssue(
    JNIEnv *env,
    jobject /*thiz*/,
    jstring jLabel) {
    const std::string label = JStringToStd(env, jLabel);
    const std::string tag = label.empty() ? "USER_MARK" : label;
    (void)dw8_ring_log_write("ISSUE_MARK", tag.data(), tag.size());
    (void)dw8_hitch_flush_now();
    const std::string bid = ReadOwnBuildIdHex();
#ifdef DW8_LINK_RUNTIME
    dw8_telemetry_snapshot_t snap{};
    X28Call(dw8_telemetry_get_latest, &snap);
    char sum[256] = "";
    X28Call(dw8_telemetry_format_summary, &snap, sum, sizeof(sum));
    std::ostringstream oss;
    oss << "{\"build_id\":\"" << bid << "\",\"label\":\"" << SanitizeTsvField(tag)
        << "\",\"summary\":\"" << SanitizeTsvField(sum) << "\"}";
    return env->NewStringUTF(oss.str().c_str());
#else
    std::ostringstream oss;
    oss << "{\"build_id\":\"" << bid << "\",\"label\":\"" << SanitizeTsvField(tag) << "\"}";
    return env->NewStringUTF(oss.str().c_str());
#endif
}

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativePushBatteryTelemetry(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jint jTempDeciDegC,
    jboolean jIsCharging,
    jboolean jIsBypass) {
#ifdef DW8_LINK_RUNTIME
    X28Call(dw8_telemetry_push_android_battery,
            static_cast<int>(jTempDeciDegC),
            (jIsCharging == JNI_TRUE) ? 1 : 0,
            (jIsBypass == JNI_TRUE) ? 1 : 0);
    // D-13: apply battery default DRS 2 (<7.0W) or bypass full-res DRS 0 unless DW8_VK_ENABLE_DRS=0 explicitly overrides.
    const char *drs_env = getenv("DW8_VK_ENABLE_DRS");
    const bool explicit_zero = (drs_env && drs_env[0] == '0' && drs_env[1] == '\0');
    if (!explicit_zero && dw8_vk_set_drs_level) {
        const int rec_drs = X28Call(dw8_telemetry_get_recommended_drs_level);
        (void)X28Call(dw8_vk_set_drs_level, rec_drs, 0);
    }
#else
    (void)jTempDeciDegC; (void)jIsCharging; (void)jIsBypass;
#endif
}

// 9. Stage 2a: 5-second on-device micro-probe (x28/ISA/preTransform/MUTABLE+sRGB/VS->PS linkage)
#if defined(__aarch64__) && defined(DW8_LINK_RUNTIME)
static uintptr_t probe_x28_trampoline_target(uintptr_t expected_mem_base,
                                             uintptr_t /*a1*/, uintptr_t /*a2*/,
                                             uintptr_t /*a3*/, uintptr_t /*a4*/,
                                             uintptr_t /*a5*/) {
    uintptr_t cur_x28 = 0;
    __asm__ volatile("mov %0, x28" : "=r"(cur_x28));
    /* Exercise real Android loader call through libvulkan while verifying x28 */
    void *h = dlopen("libvulkan.so", RTLD_NOLOAD | RTLD_LAZY);
    (void)h;
    uintptr_t after_x28 = 0;
    __asm__ volatile("mov %0, x28" : "=r"(after_x28));
    return (cur_x28 == expected_mem_base && after_x28 == expected_mem_base) ? 1u : 0u;
}
#endif

JNIEXPORT jstring JNICALL
Java_com_dw8recomp_MainActivity_nativeRunDeviceFactsProbe(
    JNIEnv *env,
    jobject thiz,
    jstring jOutJsonPath) {

    RegisterActivityRef(env, thiz);
    EnsureSurfaceLeaseInitialized();
    const std::string out_path = JStringToStd(env, jOutJsonPath);
    const std::string bid = ReadOwnBuildIdHex();

    int caller_x28_ok = 1;
#if defined(__aarch64__) && defined(DW8_LINK_RUNTIME)
    {
        if (g_dw8_mem_base == nullptr) {
            (void)X28Call(dw8_mem_init);
        }
        const uint64_t kSentinel = 0x5A5AA5A512345678ULL;
        uint64_t saved_x28 = 0;
        uint64_t post_x28 = 0;
        uintptr_t inner_ok = 0;
        void *mem_base = static_cast<void *>(g_dw8_mem_base);
        __asm__ volatile(
            "mov %[saved], x28\n"
            "mov x28, %[sent]\n"
            "mov x0, %[mb]\n"
            "mov x1, xzr\n"
            "mov x2, xzr\n"
            "mov x3, xzr\n"
            "mov x4, xzr\n"
            "mov x5, xzr\n"
            "mov x6, %[fn]\n"
            "mov x7, %[mb]\n"
            "bl dw8_x28_trampoline6\n"
            "mov %[res], x0\n"
            "mov %[post], x28\n"
            "mov x28, %[saved]\n"
            : [saved] "=&r"(saved_x28),
              [post]  "=&r"(post_x28),
              [res]   "=&r"(inner_ok)
            : [sent]  "r"(kSentinel),
              [mb]    "r"(reinterpret_cast<uintptr_t>(mem_base)),
              [fn]    "r"(reinterpret_cast<uintptr_t>(&probe_x28_trampoline_target))
            : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7",
              "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15",
              "x16", "x17", "x30", "cc", "memory");
        caller_x28_ok = (inner_ok == 1u && post_x28 == kSentinel) ? 1 : 0;
        DW8_JNI_LOGI("MicroProbe caller x28 trampoline check: ok=%d inner=%llu post=0x%llx",
                     caller_x28_ok,
                     static_cast<unsigned long long>(inner_ok),
                     static_cast<unsigned long long>(post_x28));
    }
#endif

#ifdef DW8_LINK_RUNTIME
    ANativeWindow *win = nullptr;
    uint32_t w = 0u, h = 0u;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        win = g_native_window;
        if (win) {
            ANativeWindow_acquire(win);
            int32_t nw = ANativeWindow_getWidth(win);
            int32_t nh = ANativeWindow_getHeight(win);
            w = (nw > 0) ? static_cast<uint32_t>(nw) : 0u;
            h = (nh > 0) ? static_cast<uint32_t>(nh) : 0u;
        }
    }

    int rc = 0;
#if defined(__aarch64__)
    rc = static_cast<int>(dw8_x28_trampoline6(
        reinterpret_cast<uintptr_t>(win),
        static_cast<uintptr_t>(w),
        static_cast<uintptr_t>(h),
        reinterpret_cast<uintptr_t>(bid.c_str()),
        static_cast<uintptr_t>(caller_x28_ok),
        reinterpret_cast<uintptr_t>(out_path.c_str()),
        reinterpret_cast<void *>(dw8_vk_run_device_facts_probe),
        static_cast<void *>(g_dw8_mem_base)));
#else
    rc = dw8_vk_run_device_facts_probe(win, w, h, bid.c_str(), caller_x28_ok, out_path.c_str());
#endif
    if (win) ANativeWindow_release(win);

    // Also mirror to internal diagnostics directory
    std::string diag_copy;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        if (!g_diag_dir.empty()) diag_copy = JoinPath(g_diag_dir, "device_facts.json");
    }
    if (rc == 0 && !diag_copy.empty() && diag_copy != out_path) {
        std::ifstream ifs(out_path, std::ios::binary);
        if (ifs.is_open()) {
            std::string body((std::istreambuf_iterator<char>(ifs)),
                             std::istreambuf_iterator<char>());
            (void)X28Call(dw8_atomic_write_file, diag_copy.c_str(), body.data(), body.size(),
                          DW8_ATOMIC_REGENERABLE_CACHE);
        }
    }

    std::ostringstream oss;
    oss << (rc == 0 ? "OK:" : "ERR:") << " rc=" << rc << " path=" << out_path
        << " x28_trampoline=" << caller_x28_ok;
    const std::string res = oss.str();
    DW8_JNI_LOGI("nativeRunDeviceFactsProbe -> %s", res.c_str());
    return env->NewStringUTF(res.c_str());
#else
    (void)out_path; (void)bid; (void)caller_x28_ok;
    return env->NewStringUTF("ERR: runtime disabled");
#endif
}

}  // extern "C"
