// android/app/src/main/cpp/jni_bridge.cpp
//
// JNI bridge between MainActivity.kt (Retroid Pocket 6 launcher UI) and the
// native ARM64 dw8-recomp runtime + rootless Turnip Vulkan loader.

#include "adreno_driver.h"

#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <jni.h>
#include <mutex>
#include <pthread.h>
#include <sstream>
#include <string>
#include <sys/resource.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

#ifdef DW8_LINK_RUNTIME
#include "dispatch.h"
#include "mem.h"
#include "pe_loader.h"
#include "win32_common.h"
#ifdef DW8_ENABLE_FAUDIO
#include "faudio_backend.h"
#endif
#ifdef DW8_ENABLE_SDL2
#ifndef SDL_MAIN_HANDLED
#define SDL_MAIN_HANDLED
#endif
#include <SDL_main.h>
#include "sdl_input_backend.h"
extern "C" {
void dw8_android_request_quit(void);
void dw8_android_set_gamepad_connected(int connected);
}
#endif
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

namespace {

std::mutex g_state_mutex;
std::mutex g_surface_mutex;
std::condition_variable g_surface_cv;
bool g_surface_ready = false;
bool g_stop_requested = false;
uint32_t g_active_presents = 0;
std::atomic<bool> g_game_running{false};
std::thread g_game_thread;
ANativeWindow *g_native_window = nullptr;
std::string g_last_status = "Idle (ready to configure)";
std::string g_game_data_dir;
std::string g_docs_dir;

std::string JStringToStd(JNIEnv *env, jstring jstr) {
    if (!jstr) {
        return {};
    }
    const char *chars = env->GetStringUTFChars(jstr, nullptr);
    if (!chars) {
        return {};
    }
    std::string result(chars);
    env->ReleaseStringUTFChars(jstr, chars);
    return result;
}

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

}  // namespace

extern "C" {

// 1. Initialize Mesa Turnip (via libadrenotools) or fallback to system Adreno Vulkan.
// Returns a human-readable status line describing the loaded Vulkan driver.
JNIEXPORT jstring JNICALL
Java_com_dw8recomp_MainActivity_nativeInitDriver(
    JNIEnv *env,
    jobject /*thiz*/,
    jstring jHookLibDir,
    jstring jInternalDataDir,
    jstring jCacheDir,
    jstring jDriverZipPath,
    jboolean jUseCustomDriver,
    jboolean jTurboClocks,
    jboolean jDisableTimelineSemaphores,
    jstring jTuDebug,
    jstring jDxvkHud) {

    dw8::android::AdrenoDriverConfig cfg;
    cfg.hook_lib_dir = JStringToStd(env, jHookLibDir);
    cfg.internal_data_dir = JStringToStd(env, jInternalDataDir);
    cfg.cache_dir = JStringToStd(env, jCacheDir);
    cfg.driver_zip_path = JStringToStd(env, jDriverZipPath);
    cfg.use_custom_driver = (jUseCustomDriver == JNI_TRUE);
    cfg.enable_turbo_clocks = (jTurboClocks == JNI_TRUE);
    cfg.disable_timeline_semaphores = (jDisableTimelineSemaphores == JNI_TRUE);
    cfg.tu_debug = JStringToStd(env, jTuDebug);
    cfg.dxvk_hud = JStringToStd(env, jDxvkHud);

    dw8::android::AdrenoDriverState st;
    const bool ok = dw8::android::LoadAdrenoVulkanDriver(cfg, &st);

    std::ostringstream oss;
    if (ok) {
        oss << (st.using_turnip ? "TURNIP_OK: " : "SYSTEM_VK: ")
            << st.meta.name;
        if (!st.meta.driver_version.empty()) {
            oss << " (" << st.meta.driver_version << ")";
        }
        if (st.turbo_enabled) {
            oss << " [TURBO]";
        }
        if (!st.last_error.empty() && !st.using_turnip) {
            oss << " [fallback: " << st.last_error << "]";
        }
    } else {
        oss << "DRIVER_ERR: " << st.last_error;
    }

    const std::string msg = oss.str();
    DW8_JNI_LOGI("nativeInitDriver -> %s", msg.c_str());
    SetStatus(msg);
    return env->NewStringUTF(msg.c_str());
}

// 2. Verify BYOG DW8XLCE asset directory (Launch.exe + LINKDATA.IDX + LINKDATA0..3.BIN + RES/).
// Returns "OK: ..." on success or "MISSING: ..." listing missing required files.
JNIEXPORT jstring JNICALL
Java_com_dw8recomp_MainActivity_nativeVerifyAssets(
    JNIEnv *env,
    jobject /*thiz*/,
    jstring jGameDir) {

    const std::string dir = JStringToStd(env, jGameDir);
    if (dir.empty() || !DirExists(dir)) {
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

// 3. Persist the 17 DW8 registry settings (docs/config_registry_spec.md) to
// <internalDataDir>/dw8_docs/dw8_config.ini for the Win32 ADVAPI32 registry shim.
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

    const std::string internal_dir = JStringToStd(env, jInternalDataDir);
    const std::string docs_dir = JoinPath(internal_dir, "dw8_docs");
    const std::string save_dir = JoinPath(docs_dir, "TecmoKoei/Shin Sangokumusou 7 TC/Savedata");
    if (!EnsureDir(save_dir)) {
        DW8_JNI_LOGE("Failed to create save/config directory: %s", save_dir.c_str());
        return JNI_FALSE;
    }

    const std::string ini_path = JoinPath(docs_dir, "dw8_config.ini");
    std::ofstream ofs(ini_path, std::ios::trunc);
    if (!ofs.is_open()) {
        DW8_JNI_LOGE("Failed to write %s", ini_path.c_str());
        return JNI_FALSE;
    }

    // Exact HKCU subkeys and REG_DWORD value names per docs/config_registry_spec.md
    ofs << "[Graphic Setting]\n"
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
    ofs.flush();

    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_docs_dir = docs_dir;
    }

    // Export DW8_DOCS_DIR for the Win32 SHELL32/ADVAPI32 shims
    setenv("DW8_DOCS_DIR", docs_dir.c_str(), 1);
    setenv("DW8_CONFIG_INI", ini_path.c_str(), 1);

    DW8_JNI_LOGI("Wrote DW8 config INI (%s): Res=%d Vsync=%d Preset=%d BGM=%d SE=%d Voice=%d",
                 ini_path.c_str(), resolution, vsync, settingPreset, bgmVolume, seVolume, voiceVolume);
    return ofs.good() ? JNI_TRUE : JNI_FALSE;
}

// Exported C accessors consumed by libdxvk_d3d9.so's Android WSI bridge and dxvk_backend.cpp
// so VkSurfaceKHR is created directly on MainActivity's SurfaceView ANativeWindow and Present()
// pauses safely without Use-After-Free when the handheld screen turns off or app backgrounds.
__attribute__((visibility("default")))
ANativeWindow *dw8_android_get_native_window(void) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    return g_native_window;
}

__attribute__((visibility("default")))
void dw8_android_get_window_size(uint32_t *out_w, uint32_t *out_h) {
    uint32_t w = 1920u;
    uint32_t h = 1080u;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        if (g_native_window) {
            const int32_t nw = ANativeWindow_getWidth(g_native_window);
            const int32_t nh = ANativeWindow_getHeight(g_native_window);
            if (nw > 0 && nh > 0) {
                w = static_cast<uint32_t>(nw);
                h = static_cast<uint32_t>(nh);
            }
        }
    }
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
}

__attribute__((visibility("default")))
int dw8_android_begin_present(void) {
    std::unique_lock<std::mutex> lk(g_surface_mutex);
    while (!g_surface_ready && !g_stop_requested &&
           g_game_running.load(std::memory_order_acquire)) {
        g_surface_cv.wait_for(lk, std::chrono::milliseconds(32));
    }
    if (!g_surface_ready || g_stop_requested) {
        return 0;
    }
    ++g_active_presents;
    return 1;
}

__attribute__((visibility("default")))
void dw8_android_end_present(void) {
    std::lock_guard<std::mutex> lk(g_surface_mutex);
    if (g_active_presents > 0 && --g_active_presents == 0) {
        g_surface_cv.notify_all();
    }
}

// 4. Attach/detach ANativeWindow from SurfaceView for Vulkan WSI presentation.
JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeSetSurface(
    JNIEnv *env,
    jobject /*thiz*/,
    jobject jSurface) {
    std::unique_lock<std::mutex> surf_lk(g_surface_mutex);
    g_surface_ready = false;
    // Drain any in-flight dev->Present() before releasing the underlying ANativeWindow
    g_surface_cv.wait(surf_lk, [] { return g_active_presents == 0; });

    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        if (g_native_window) {
            ANativeWindow_release(g_native_window);
            g_native_window = nullptr;
            DW8_JNI_LOGI("Detached ANativeWindow cleanly (surfaceDestroyed / backgrounded)");
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_SDL2)
            dw8_input_clear_injected();
#endif
        }
        if (jSurface) {
            g_native_window = ANativeWindow_fromSurface(env, jSurface);
            if (g_native_window) {
                g_surface_ready = true;
                DW8_JNI_LOGI("Attached ANativeWindow %dx%d",
                             ANativeWindow_getWidth(g_native_window),
                             ANativeWindow_getHeight(g_native_window));
            }
        }
    }

    surf_lk.unlock();
    g_surface_cv.notify_all();
}

// 5. Launch the native ARM64 recompiled game thread.
JNIEXPORT jboolean JNICALL
Java_com_dw8recomp_MainActivity_nativeStartGame(
    JNIEnv *env,
    jobject /*thiz*/,
    jstring jGameDir,
    jint jMaxFrames) {

    if (g_game_running.exchange(true)) {
        DW8_JNI_LOGW("nativeStartGame ignored: game thread already running");
        return JNI_FALSE;
    }
    StartStderrLogcatForwarder();

    const std::string game_dir = JStringToStd(env, jGameDir);
    if (g_game_thread.joinable()) {
        g_game_thread.join();
    }
    {
        std::lock_guard<std::mutex> surf_lk(g_surface_mutex);
        g_stop_requested = false;
    }

    // Configure SDL2 for direct Android AAudio playback without SDLActivity
    setenv("SDL_AUDIODRIVER", "aaudio", 1);
    // Multi-core DXVK + OpenMP tuning for Snapdragon 8 Gen 2 (respects any user override)
    setenv("DXVK_CONFIG", "dxvk.numCompilerThreads = 4; d3d9.deferSurfaceCreation = True", 0);
    setenv("DW8_VCOMP_THREADS", "4", 0);
#ifdef DW8_ENABLE_SDL2
    SDL_SetMainReady();
#endif

    g_game_thread = std::thread([game_dir, jMaxFrames]() {
        // Hint Android EAS to place the single-threaded game loop on the
        // Snapdragon 8 Gen 2 Cortex-X3 prime core (3.2 GHz) while DXVK CSMT,
        // shader compiler workers, FAudio AAudio, VCOMP workers, and KtglFsThread
        // run across the 4x A715/A710 + 3x A510 cores.
        (void)pthread_setname_np(pthread_self(), "DW8_Main");
        (void)setpriority(PRIO_PROCESS, 0, -4);

        DW8_JNI_LOGI("Game thread started (dir=%s, maxFrames=%d, vkHandle=%p, vkGetProc=%p, turnip=%d)",
                     game_dir.c_str(), jMaxFrames,
                     dw8::android::GetActiveVulkanHandle(),
                     dw8::android::GetActiveVkGetInstanceProcAddr(),
                     dw8_android_is_using_turnip());
        SetStatus("Running: initializing 4 GiB guest window...");

#ifdef DW8_LINK_RUNTIME
        if (dw8_mem_init() != 0) {
            DW8_JNI_LOGE("dw8_mem_init() failed");
            SetStatus("ERROR: Failed to reserve 4 GiB guest memory");
            g_game_running.store(false);
            return;
        }
        dw8_win32_set_game_dir(game_dir.c_str());
        dw8_win32_set_exe_path("C:\\DW8\\Launch.exe");
        if (jMaxFrames > 0) {
            dw8_d3d9_set_max_frames(static_cast<uint32_t>(jMaxFrames));
        }
        dw8_dispatch_init();
        dw8_register_all_shims();

        dw8_pe_info_t pe_info{};
        const std::string exe_path = JoinPath(game_dir, "Launch.exe");
        if (dw8_pe_load(exe_path.c_str(), &pe_info) != 0) {
            DW8_JNI_LOGE("dw8_pe_load(%s) failed", exe_path.c_str());
            SetStatus("ERROR: Failed to load Launch.exe");
            dw8_dispatch_shutdown();
            dw8_mem_shutdown();
            g_game_running.store(false);
            return;
        }

        DW8_JNI_LOGI("Loaded Launch.exe: entry=0x%08x imports=%u/%u lifted_funcs=%u",
                     pe_info.entry_point_va, pe_info.resolved_imports,
                     pe_info.total_imports, g_dw8_lifted_count);

        uint32_t stack_bottom = 0;
        const uint32_t stack_top = dw8_stack_alloc(DW8_MAIN_STACK_SIZE, &stack_bottom);
        const uint32_t tib_va = dw8_tib_alloc(1, stack_top, stack_bottom);

        CPU cpu{};
        cpu.esp = stack_top - 0x40u;
        cpu.ebp = cpu.esp;
        cpu.fs_base = tib_va;
        cpu.eip = pe_info.entry_point_va;
        push32(&cpu, 0x0EFFFFFEu);

        SetStatus("Running: executing lifted ARM64 Launch.exe...");
        dispatch(&cpu, pe_info.entry_point_va);

        dw8_d3d9_print_stats();
#ifdef DW8_ENABLE_FAUDIO
        dw8_faudio_shutdown();
#endif
#ifdef DW8_ENABLE_SDL2
        dw8_sdl_shutdown();
#endif
        dw8_dispatch_shutdown();
        dw8_mem_shutdown();
        SetStatus("Stopped cleanly");
#else
        DW8_JNI_LOGW("Built without DW8_LINK_RUNTIME; dry-run bring-up complete");
        SetStatus("Dry-run complete (DW8_LINK_RUNTIME=OFF)");
#endif
        g_game_running.store(false);
    });

    return JNI_TRUE;
}

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeStopGame(
    JNIEnv * /*env*/,
    jobject /*thiz*/) {
    {
        std::lock_guard<std::mutex> surf_lk(g_surface_mutex);
        g_stop_requested = true;
    }
    g_surface_cv.notify_all();
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_SDL2)
    dw8_android_request_quit();
#endif
    if (g_game_thread.joinable()) {
        g_game_thread.join();
    }
    g_game_running.store(false);
    SetStatus("Stopped");
}

// 6. Native gamepad & keyboard input passthrough from MainActivity.kt
JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeOnGamepadButton(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jint btnIdx,
    jboolean down) {
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_SDL2)
    dw8_input_inject_button(static_cast<int>(btnIdx), (down == JNI_TRUE) ? 1 : 0);
#endif
}

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeOnGamepadAxis(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jint axisIdx,
    jint value) {
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_SDL2)
    jint clamped = value;
    if (clamped < -32767) clamped = -32767;
    if (clamped > 32767) clamped = 32767;
    dw8_input_inject_axis(static_cast<int>(axisIdx), static_cast<int16_t>(clamped));
#endif
}

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeOnGamepadPov(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jint povHundredthsDeg) {
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_SDL2)
    dw8_input_inject_pov(static_cast<uint32_t>(povHundredthsDeg));
#endif
}

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeOnKey(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jint dikCode,
    jboolean down) {
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_SDL2)
    dw8_input_inject_key(static_cast<uint8_t>(dikCode & 0xFF), (down == JNI_TRUE) ? 1 : 0);
#endif
}

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeSetInputGamepadConnected(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jboolean connected) {
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_SDL2)
    dw8_android_set_gamepad_connected((connected == JNI_TRUE) ? 1 : 0);
#endif
}

JNIEXPORT jstring JNICALL
Java_com_dw8recomp_MainActivity_nativeGetRuntimeStatus(
    JNIEnv *env,
    jobject /*thiz*/) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    return env->NewStringUTF(g_last_status.c_str());
}

}  // extern "C"
