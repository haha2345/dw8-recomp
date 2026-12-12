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
#include <csetjmp>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fstream>
#include <jni.h>
#include <mutex>
#include <pthread.h>
#include <sstream>
#include <string>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>
#include <vector>

#ifdef DW8_LINK_RUNTIME
#include "dispatch.h"
#include "mem.h"
#include "pe_loader.h"
#include "rp6_glyphs.h"
#include "win32_common.h"
#ifdef DW8_ENABLE_DXVK_NATIVE
#include "dxvk_backend.h"
#endif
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
std::string g_last_status = "Idle (ready to configure)";
std::string g_game_data_dir;
std::string g_docs_dir;

// JVM + Activity callback state for haptic rumble forwarding
JavaVM *g_jvm = nullptr;
std::mutex g_jni_cb_mutex;
jobject g_activity_ref = nullptr;
jmethodID g_mid_on_rumble = nullptr;

// Optional Android 11+ ANativeWindow_setFrameRate & Android 12+ ADPF (resolved via dlsym)
using PfnSetFrameRate = int32_t (*)(ANativeWindow *, float, int8_t);
struct APerformanceHintManager;
struct APerformanceHintSession;
using PfnAdpfGetManager = APerformanceHintManager *(*)(void);
using PfnAdpfCreateSession = APerformanceHintSession *(*)(
    APerformanceHintManager *, const int32_t *, size_t, int64_t);
using PfnAdpfUpdateTarget = int (*)(APerformanceHintSession *, int64_t);
using PfnAdpfReportActual = int (*)(APerformanceHintSession *, int64_t);
using PfnAdpfCloseSession = void (*)(APerformanceHintSession *);

struct AdpfRuntime {
    std::once_flag init_once;
    PfnAdpfGetManager get_manager = nullptr;
    PfnAdpfCreateSession create_session = nullptr;
    PfnAdpfUpdateTarget update_target = nullptr;
    PfnAdpfReportActual report_actual = nullptr;
    PfnAdpfCloseSession close_session = nullptr;
    PfnSetFrameRate set_frame_rate = nullptr;
    std::mutex session_mtx;
    APerformanceHintSession *session = nullptr;
    int64_t target_ns = 12000000LL;
} g_adpf;

std::atomic<int64_t>  g_last_frame_end_ns{0};
std::atomic<int64_t>  g_frame_work_start_ns{0};
std::atomic<int32_t>  g_main_tid{0};
std::atomic<bool>     g_main_thread_promoted{false};
std::atomic<bool>     g_adpf_includes_vcomp{false};
std::atomic<bool>     g_affinity_needs_refresh{false};
std::atomic<uint32_t> g_present_tick_counter{0};

int64_t MonotonicNowNs() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
}

void InitAndroidPerfSymbolsOnce() {
    std::call_once(g_adpf.init_once, []() {
        void *lib = dlopen("libandroid.so", RTLD_NOLOAD | RTLD_LAZY);
        if (!lib) {
            lib = dlopen("libandroid.so", RTLD_LAZY);
        }
        if (!lib) return;
        g_adpf.set_frame_rate = reinterpret_cast<PfnSetFrameRate>(
            dlsym(lib, "ANativeWindow_setFrameRate"));
        g_adpf.get_manager = reinterpret_cast<PfnAdpfGetManager>(
            dlsym(lib, "APerformanceHint_getManager"));
        g_adpf.create_session = reinterpret_cast<PfnAdpfCreateSession>(
            dlsym(lib, "APerformanceHint_createSession"));
        g_adpf.update_target = reinterpret_cast<PfnAdpfUpdateTarget>(
            dlsym(lib, "APerformanceHint_updateTargetWorkDuration"));
        g_adpf.report_actual = reinterpret_cast<PfnAdpfReportActual>(
            dlsym(lib, "APerformanceHint_reportActualWorkDuration"));
        g_adpf.close_session = reinterpret_cast<PfnAdpfCloseSession>(
            dlsym(lib, "APerformanceHint_closeSession"));
    });
}

void ApplyNativeWindowFrameRate(ANativeWindow *win) {
    if (!win) return;
    InitAndroidPerfSymbolsOnce();
    if (!g_adpf.set_frame_rate) return;
    const float hz = (g_configured_vsync.load(std::memory_order_acquire) == 2) ? 30.0f : 60.0f;
    // ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT = 0
    (void)g_adpf.set_frame_rate(win, hz, 0);
}

void AdpfCreateForCurrentThread(int64_t target_ns) {
    InitAndroidPerfSymbolsOnce();
    if (!g_adpf.get_manager || !g_adpf.create_session) return;
    if (g_gpu_power_mode.load(std::memory_order_acquire) == 1) {
        return; // Balanced mode leaves EAS unboosted
    }
    APerformanceHintManager *mgr = g_adpf.get_manager();
    if (!mgr) return;
    const int32_t tid = static_cast<int32_t>(gettid());
    g_main_tid.store(tid, std::memory_order_release);
    APerformanceHintSession *sess = g_adpf.create_session(mgr, &tid, 1, target_ns);
    if (sess) {
        std::lock_guard<std::mutex> lk(g_adpf.session_mtx);
        if (g_adpf.session && g_adpf.close_session) {
            g_adpf.close_session(g_adpf.session);
        }
        g_adpf.session = sess;
        g_adpf.target_ns = target_ns;
        DW8_JNI_LOGI("ADPF PerformanceHintSession created (tid=%d, target=%.2f ms)",
                     tid, static_cast<double>(target_ns) / 1e6);
    }
}

void AdpfUpgradeSessionWithWorkers(const int32_t *worker_tids, int worker_cnt) {
    if (!worker_tids || worker_cnt <= 0) return;
    InitAndroidPerfSymbolsOnce();
    if (!g_adpf.get_manager || !g_adpf.create_session) return;
    if (g_gpu_power_mode.load(std::memory_order_acquire) == 1) return;
    const int32_t main_tid = g_main_tid.load(std::memory_order_acquire);
    if (main_tid <= 0) return;
    APerformanceHintManager *mgr = g_adpf.get_manager();
    if (!mgr) return;

    int32_t tids[16];
    int n = 0;
    tids[n++] = main_tid;
    for (int i = 0; i < worker_cnt && n < 16; ++i) {
        if (worker_tids[i] > 0 && worker_tids[i] != main_tid) {
            tids[n++] = worker_tids[i];
        }
    }
    if (n <= 1) return;

    int64_t target_ns = 12000000LL;
    {
        std::lock_guard<std::mutex> lk(g_adpf.session_mtx);
        target_ns = g_adpf.target_ns;
    }
    APerformanceHintSession *sess = g_adpf.create_session(mgr, tids, static_cast<size_t>(n), target_ns);
    if (sess) {
        std::lock_guard<std::mutex> lk(g_adpf.session_mtx);
        if (g_adpf.session && g_adpf.close_session) {
            g_adpf.close_session(g_adpf.session);
        }
        g_adpf.session = sess;
        DW8_JNI_LOGI("ADPF session upgraded to %d threads (main=%d + %d VCOMP workers, target=%.2f ms)",
                     n, main_tid, n - 1, static_cast<double>(target_ns) / 1e6);
    }
}

void AdpfReportFrameDuration(int64_t actual_ns) {
    if (!g_adpf.report_actual || actual_ns <= 0) return;
    std::lock_guard<std::mutex> lk(g_adpf.session_mtx);
    if (g_adpf.session) {
        g_adpf.report_actual(g_adpf.session, actual_ns);
    }
}

void AdpfCloseSession() {
    std::lock_guard<std::mutex> lk(g_adpf.session_mtx);
    if (g_adpf.session && g_adpf.close_session) {
        g_adpf.close_session(g_adpf.session);
    }
    g_adpf.session = nullptr;
}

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

#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_SDL2)
struct RumbleDispatchQueue {
    std::mutex mtx;
    std::condition_variable cv;
    bool thread_started = false;
    uint64_t seq = 0;
    int pad_idx = 0;
    uint16_t low_freq = 0;
    uint16_t high_freq = 0;
    uint32_t duration_ms = 0;
} g_rumble_q;

void RumbleWorkerLoop() {
    (void)pthread_setname_np(pthread_self(), "DW8_Rumble");
    dw8_cpu_pin_background_thread();

    JNIEnv *env = nullptr;
    bool attached = false;
    uint64_t last_seq = 0;

    for (;;) {
        int pad_idx = 0;
        uint16_t low_freq = 0;
        uint16_t high_freq = 0;
        uint32_t duration_ms = 0;
        {
            std::unique_lock<std::mutex> lk(g_rumble_q.mtx);
            g_rumble_q.cv.wait(lk, [last_seq]() { return g_rumble_q.seq != last_seq; });
            last_seq = g_rumble_q.seq;
            pad_idx = g_rumble_q.pad_idx;
            low_freq = g_rumble_q.low_freq;
            high_freq = g_rumble_q.high_freq;
            duration_ms = g_rumble_q.duration_ms;
        }

        if (!g_rumble_enabled.load(std::memory_order_acquire)) {
            continue;
        }
        JavaVM *jvm = g_jvm;
        if (!jvm) continue;

        jobject act = nullptr;
        jmethodID mid = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_jni_cb_mutex);
            act = g_activity_ref;
            mid = g_mid_on_rumble;
        }
        if (!act || !mid) continue;

        if (!env) {
            const jint rc = jvm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6);
            if (rc == JNI_EDETACHED) {
                JavaVMAttachArgs args{};
                args.version = JNI_VERSION_1_6;
                args.name = const_cast<char *>("DW8_Rumble");
                args.group = nullptr;
                if (jvm->AttachCurrentThread(&env, &args) == JNI_OK && env) {
                    attached = true;
                } else {
                    env = nullptr;
                }
            } else if (rc != JNI_OK) {
                env = nullptr;
            }
        }
        if (!env) continue;

        env->CallVoidMethod(
            act, mid,
            static_cast<jint>(pad_idx),
            static_cast<jint>(low_freq),
            static_cast<jint>(high_freq),
            static_cast<jint>(duration_ms));
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
    }
    (void)attached;
}

void AndroidRumbleCallback(int pad_idx, uint16_t low_freq, uint16_t high_freq, uint32_t duration_ms) {
    if (!g_rumble_enabled.load(std::memory_order_acquire)) {
        return;
    }
    if (!g_jvm) return;
    std::lock_guard<std::mutex> lk(g_rumble_q.mtx);
    if (!g_rumble_q.thread_started) {
        g_rumble_q.thread_started = true;
        std::thread(RumbleWorkerLoop).detach();
    }
    g_rumble_q.pad_idx = pad_idx;
    g_rumble_q.low_freq = low_freq;
    g_rumble_q.high_freq = high_freq;
    g_rumble_q.duration_ms = duration_ms;
    ++g_rumble_q.seq;
    g_rumble_q.cv.notify_one();
}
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
#ifdef DW8_LINK_RUNTIME
        dw8_cpu_pin_background_thread();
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
        default: return "retro";
    }
}

void ApplyGlyphLayoutSetting(int layout) {
    if (layout < 0 || layout > 2) layout = 0;
    g_glyph_layout.store(layout, std::memory_order_release);
    setenv("DW8_RP6_GLYPH_LAYOUT", GlyphLayoutEnvName(layout), 1);
#ifdef DW8_LINK_RUNTIME
    dw8_rp6_set_glyph_layout(layout);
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

}  // namespace

extern "C" {

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void * /*reserved*/) {
    g_jvm = vm;
    return JNI_VERSION_1_6;
}

// 1. Initialize Mesa Turnip (via libadrenotools) or fallback to system Adreno Vulkan.
JNIEXPORT jstring JNICALL
Java_com_dw8recomp_MainActivity_nativeInitDriver(
    JNIEnv *env,
    jobject thiz,
    jstring jHookLibDir,
    jstring jInternalDataDir,
    jstring jCacheDir,
    jstring jDriverZipPath,
    jboolean jUseCustomDriver,
    jint jGpuPowerMode,
    jstring jTuDebug,
    jstring jDxvkHud) {

    RegisterActivityRef(env, thiz);

    if (g_game_running.load(std::memory_order_acquire)) {
        const std::string err = "DRIVER_ERR: Cannot re-init Vulkan driver while game is running";
        DW8_JNI_LOGW("%s", err.c_str());
        return env->NewStringUTF(err.c_str());
    }

    const int power_mode = (jGpuPowerMode < 0 || jGpuPowerMode > 2) ? 0 : static_cast<int>(jGpuPowerMode);
    g_gpu_power_mode.store(power_mode, std::memory_order_release);

    dw8::android::AdrenoDriverConfig cfg;
    cfg.hook_lib_dir = JStringToStd(env, jHookLibDir);
    cfg.internal_data_dir = JStringToStd(env, jInternalDataDir);
    cfg.cache_dir = JStringToStd(env, jCacheDir);
    cfg.driver_zip_path = JStringToStd(env, jDriverZipPath);
    cfg.use_custom_driver = (jUseCustomDriver == JNI_TRUE);
    cfg.gpu_power_mode = power_mode;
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
        } else if (power_mode == 0) {
            oss << " [AUTO]";
        } else if (power_mode == 1) {
            oss << " [BALANCED]";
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

// Inspect DLC (.dpk + loose) and cutscene (M*.bin SD / H*.bin HD / .wmv) content status.
JNIEXPORT jstring JNICALL
Java_com_dw8recomp_MainActivity_nativeInspectContent(
    JNIEnv *env,
    jobject /*thiz*/,
    jstring jGameDir) {

    const std::string dir = JStringToStd(env, jGameDir);
    if (dir.empty() || !DirExists(dir)) {
        return env->NewStringUTF("Content: directory not found");
    }

    ContentScanStats st = InspectGameContentDir(dir);
#ifdef DW8_LINK_RUNTIME
    int dpk_parts = 0, dpk_entries = 0;
    if (g_game_running.load(std::memory_order_acquire) &&
        dw8_vfs_get_dpk_stats(&dpk_parts, &dpk_entries) && dpk_parts > 0) {
        st.dpk_parts = dpk_parts;
        st.dpk_entries = static_cast<uint64_t>(dpk_entries);
    }
#endif

#ifdef DW8_ENABLE_FFMPEG
    const char *ffmpeg_str = "ON";
#else
    const char *ffmpeg_str = "OFF";
#endif

    std::ostringstream oss;
    oss << "DLC: " << st.dpk_parts << " .dpk (" << st.dpk_entries << " packed)"
        << " + " << st.loose_dlc_files << " loose"
        << " | Movies: " << st.sd_movie_files << " SD (M*.bin), "
        << st.hd_movie_files << " HD (H*.bin), "
        << st.wmv_files << " .wmv [FFmpeg: " << ffmpeg_str << "]"
        << " | BGM: " << st.bgm_files;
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
    const std::string tmp_path = ini_path + ".tmp";
    std::ofstream ofs(tmp_path, std::ios::trunc);
    if (!ofs.is_open()) {
        DW8_JNI_LOGE("Failed to write %s", tmp_path.c_str());
        return JNI_FALSE;
    }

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
    const bool write_ok = ofs.good();
    ofs.close();
    if (!write_ok || rename(tmp_path.c_str(), ini_path.c_str()) != 0) {
        unlink(tmp_path.c_str());
        DW8_JNI_LOGE("Failed to finalize %s", ini_path.c_str());
        return JNI_FALSE;
    }

    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_docs_dir = docs_dir;
    }

    setenv("DW8_DOCS_DIR", docs_dir.c_str(), 1);
    setenv("DW8_CONFIG_INI", ini_path.c_str(), 1);
#ifdef DW8_LINK_RUNTIME
    dw8_reg_reload_config_ini();
#endif

    DW8_JNI_LOGI("Wrote DW8 config INI (%s): Res=%d Vsync=%d Filter=%d Preset=%d Char=%d Fog=%d LOD=%d Tex=%d Shadow=%d Shader=%d Post=%d Movie=%d",
                 ini_path.c_str(), resolution, vsync, filter, settingPreset,
                 characterDensity, fog, lod, textureQuality, shadowQuality, shaderQuality, postEffect, movieMode);
    return JNI_TRUE;
}

// Exported C accessors consumed by libdxvk_d3d9.so's Android WSI bridge and dxvk_backend.cpp.
__attribute__((visibility("default")))
ANativeWindow *dw8_android_get_native_window(void) {
    if (!g_surface_alive.load(std::memory_order_acquire)) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(g_state_mutex);
    return g_native_window;
}

__attribute__((visibility("default")))
void dw8_android_get_window_size(uint32_t *out_w, uint32_t *out_h) {
    uint32_t w = 1920u;
    uint32_t h = 1080u;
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
        if (dw8_win32_is_shutting_down()) {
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
        dw8_cpu_pin_main_thread();
        g_main_tid.store(static_cast<int32_t>(gettid()), std::memory_order_release);
    } else {
        const bool force = g_affinity_needs_refresh.exchange(false, std::memory_order_acq_rel);
        const uint32_t tick = g_present_tick_counter.fetch_add(1u, std::memory_order_relaxed);
        // Check every 10 frames (~167ms) so kernel core_ctl hotplug resets return DW8_Main to CPU 7 quickly.
        const uint32_t period = 10u;
        if (force || (tick % period) == 0u) {
            dw8_cpu_refresh_main_affinity(force ? 1 : 0);
            if (!g_adpf_includes_vcomp.load(std::memory_order_acquire)) {
                int32_t wtids[8] = {};
                const int wcnt = dw8_vcomp_get_worker_tids(wtids, 8);
                if (wcnt > 0 && !g_adpf_includes_vcomp.exchange(true, std::memory_order_acq_rel)) {
                    AdpfUpgradeSessionWithWorkers(wtids, wcnt);
                }
            }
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
    int64_t report_ns = (delta > work_ns) ? delta : work_ns;
#ifdef DW8_LINK_RUNTIME
    if (!dw8_cpu_is_main_on_prime() && report_ns > 0 && report_ns < 24000000LL) {
        report_ns = 24000000LL;
    }
#endif
    if (report_ns > 0 && report_ns < 100000000LL) {
        AdpfReportFrameDuration(report_ns);
    }
}

// 4. Attach/detach ANativeWindow from SurfaceView for Vulkan WSI presentation.
JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeSetSurface(
    JNIEnv *env,
    jobject thiz,
    jobject jSurface) {

    RegisterActivityRef(env, thiz);

    // Clear g_surface_alive IMMEDIATELY so dw8GetAndroidNativeWindow() returns nullptr
    // inside dw8AcquireNextImageAndroid() right away before the drain wait!
    std::unique_lock<std::mutex> surf_lk(g_surface_mutex);
    g_surface_alive.store(false, std::memory_order_release);
    g_surface_ready = false;
    g_surface_generation.fetch_add(1u, std::memory_order_acq_rel);
    g_surface_cv.notify_all();

    const bool drained = g_surface_cv.wait_for(
        surf_lk, std::chrono::milliseconds(1500),
        [] { return g_active_presents == 0; });
    if (!drained) {
        DW8_JNI_LOGW("nativeSetSurface: timed out waiting 1500ms for %u active present(s)",
                     g_active_presents);
    }
    surf_lk.unlock();

    ANativeWindow *old_win = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        old_win = g_native_window;
        g_native_window = nullptr;
    }

    if (old_win) {
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_DXVK_NATIVE)
        dw8_dxvk_wait_idle_for_surface_loss();
#endif
        ANativeWindow_release(old_win);
        DW8_JNI_LOGI("Detached ANativeWindow cleanly (surfaceDestroyed / backgrounded)");
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_SDL2)
        dw8_input_clear_injected();
#endif
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_FAUDIO)
        if (!jSurface) {
            dw8_faudio_set_paused(1);
        }
#endif
    }

    uint32_t notify_gen = g_surface_generation.load(std::memory_order_acquire);
    if (jSurface) {
        ANativeWindow *new_win = ANativeWindow_fromSurface(env, jSurface);
        if (new_win) {
            ApplyNativeWindowFrameRate(new_win);
        }
        std::unique_lock<std::mutex> lk2(g_surface_mutex);
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_native_window = new_win;
        if (g_native_window) {
            g_surface_alive.store(true, std::memory_order_release);
            g_surface_ready = true;
            notify_gen = g_surface_generation.fetch_add(1u, std::memory_order_acq_rel) + 1u;
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_FAUDIO)
            if (!g_app_paused.load(std::memory_order_acquire)) {
                dw8_faudio_set_paused(0);
            }
#endif
            DW8_JNI_LOGI("Attached ANativeWindow %dx%d (gen=%u)",
                         ANativeWindow_getWidth(g_native_window),
                         ANativeWindow_getHeight(g_native_window),
                         notify_gen);
        }
    }
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_DXVK_NATIVE)
    dw8_dxvk_notify_surface_changed(notify_gen);
#endif
    g_surface_cv.notify_all();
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
    const bool running = g_game_running.load(std::memory_order_acquire);
    dw8::android::SetGpuTurboEnabled(!paused && running &&
                                     g_gpu_power_mode.load(std::memory_order_acquire) != 1);

#ifdef DW8_LINK_RUNTIME
    dw8_win32_set_app_paused(paused ? 1 : 0);
#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_set_paused(paused ? 1 : 0);
#endif
#ifdef DW8_ENABLE_SDL2
    if (paused) {
        dw8_input_clear_injected();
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

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeSetRumbleEnabled(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jboolean enabled) {
    g_rumble_enabled.store(enabled == JNI_TRUE, std::memory_order_release);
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
    g_main_thread_promoted.store(false, std::memory_order_release);
    g_adpf_includes_vcomp.store(false, std::memory_order_release);
    g_affinity_needs_refresh.store(false, std::memory_order_release);
    g_present_tick_counter.store(0u, std::memory_order_release);

    const int vsync = g_configured_vsync.load(std::memory_order_acquire);
    const int max_fps = (vsync == 2) ? 30 : 60;
    const std::string dxvk_cfg =
        "dxvk.numCompilerThreads = 3; dxvk.enableGraphicsPipelineLibrary = False; "
        "d3d9.deferSurfaceCreation = True; "
        "dxvk.maxMemoryBudget = 3072; d3d9.maxAvailableMemory = 2048; "
        "dxvk.maxFrameRate = " + std::to_string(max_fps);

    setenv("SDL_AUDIODRIVER", "aaudio", 1);
    setenv("DXVK_CONFIG", dxvk_cfg.c_str(), 1);
    setenv("DW8_VCOMP_THREADS", "4", 0);
    ApplyGlyphLayoutSetting(g_glyph_layout.load(std::memory_order_acquire));

#ifdef DW8_ENABLE_SDL2
    SDL_SetMainReady();
#endif

    const int64_t adpf_target_ns = (vsync == 2) ? 28000000LL : 12000000LL;
    dw8::android::SetGpuTurboEnabled(g_gpu_power_mode.load(std::memory_order_acquire) != 1);

    g_game_thread = std::thread([game_dir, jMaxFrames, adpf_target_ns]() {
        (void)pthread_setname_np(pthread_self(), "DW8_Init");
        (void)setpriority(PRIO_PROCESS, 0, -4);
#ifdef DW8_LINK_RUNTIME
        dw8_cpu_pin_main_perf_cluster();
#endif
        AdpfCreateForCurrentThread(adpf_target_ns);

        DW8_JNI_LOGI("Game thread started (dir=%s, maxFrames=%d, vkHandle=%p, vkGetProc=%p, turnip=%d, glyph=%d)",
                     game_dir.c_str(), jMaxFrames,
                     dw8::android::GetActiveVulkanHandle(),
                     dw8::android::GetActiveVkGetInstanceProcAddr(),
                     dw8_android_is_using_turnip(),
                     g_glyph_layout.load(std::memory_order_acquire));
        SetStatus("Running: initializing 4 GiB guest window...");

#ifdef DW8_LINK_RUNTIME
        if (dw8_mem_init() != 0) {
            DW8_JNI_LOGE("dw8_mem_init() failed");
            SetStatus("ERROR: Failed to reserve 4 GiB guest memory");
            AdpfCloseSession();
            g_game_running.store(false, std::memory_order_release);
            g_stop_cv.notify_all();
            return;
        }
        dw8_win32_set_app_paused(0);
        dw8_win32_set_game_dir(game_dir.c_str());
        dw8_win32_set_exe_path("C:\\DW8\\Launch.exe");
        if (jMaxFrames > 0) {
            dw8_d3d9_set_max_frames(static_cast<uint32_t>(jMaxFrames));
        }
        dw8_dispatch_init();
        dw8_register_all_shims();
        dw8_rp6_set_glyph_layout(g_glyph_layout.load(std::memory_order_acquire));
#ifdef DW8_ENABLE_SDL2
        dw8_input_set_rumble_callback(AndroidRumbleCallback);
#endif
        dw8::android::MarkVulkanInUseByDxvk();

        dw8_pe_info_t pe_info{};
        const std::string exe_path = JoinPath(game_dir, "Launch.exe");
        if (dw8_pe_load(exe_path.c_str(), &pe_info) != 0) {
            DW8_JNI_LOGE("dw8_pe_load(%s) failed", exe_path.c_str());
            SetStatus("ERROR: Failed to load Launch.exe");
            dw8_dispatch_shutdown();
            dw8_mem_shutdown();
            AdpfCloseSession();
            g_game_running.store(false, std::memory_order_release);
            g_stop_cv.notify_all();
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
        jmp_buf exit_jb;
        dw8_win32_set_main_exit_jmpbuf(&exit_jb, 1);
        if (setjmp(exit_jb) == 0) {
            dispatch(&cpu, pe_info.entry_point_va);
        } else {
            DW8_JNI_LOGI("Game thread returned gracefully via ExitProcess longjmp");
        }
        dw8_win32_set_main_exit_jmpbuf(nullptr, 0);

        dw8_win32_request_process_exit(0);
        dw8_d3d9_print_stats();
        dw8_dshow_shutdown();
        dw8_xaudio2_shutdown();
#ifdef DW8_ENABLE_FAUDIO
        dw8_faudio_shutdown();
#endif
        dw8_d3d9_shutdown();
        dw8_dinput8_shutdown();
#ifdef DW8_ENABLE_SDL2
        dw8_input_set_rumble_callback(nullptr);
        dw8_sdl_shutdown();
#endif
        dw8_vcomp_shutdown();
        dw8_win32_shutdown();
        dw8_dispatch_shutdown();
        dw8_mem_shutdown();
        SetStatus("Stopped cleanly");
#else
        DW8_JNI_LOGW("Built without DW8_LINK_RUNTIME; dry-run bring-up complete");
        SetStatus("Dry-run complete (DW8_LINK_RUNTIME=OFF)");
#endif
        AdpfCloseSession();
        dw8::android::SetGpuTurboEnabled(false);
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
    dw8_win32_set_app_paused(0);
#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_set_paused(0);
#endif
#ifdef DW8_ENABLE_SDL2
    dw8_android_request_quit();
#endif
#endif

    if (!g_game_running.load(std::memory_order_acquire)) {
        if (g_game_thread.joinable()) {
            g_game_thread.join();
        }
        SetStatus("Stopped");
        return;
    }

    SetStatus("Stopping (flushing saves & caches)...");
    if (jWaitForJoin == JNI_TRUE) {
        // Wait up to 1000ms for WM_QUIT clean return, then escalate to Win32 exit & join up to 2500ms.
        {
            std::unique_lock<std::mutex> lk(g_surface_mutex);
            g_stop_cv.wait_for(lk, std::chrono::milliseconds(1000),
                               [] { return !g_game_running.load(std::memory_order_acquire); });
        }
#ifdef DW8_LINK_RUNTIME
        if (g_game_running.load(std::memory_order_acquire)) {
            dw8_win32_request_process_exit(0);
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
                dw8_win32_request_process_exit(0);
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

// 6. Native gamepad & keyboard input passthrough from MainActivity.kt (Contract B: 2P + normalized float axes)
JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeOnPadButton(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jint padIdx,
    jint btnIdx,
    jboolean down) {
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_SDL2)
    dw8_input_inject_pad_button(static_cast<int>(padIdx), static_cast<int>(btnIdx),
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
    dw8_input_inject_pad_axis(static_cast<int>(padIdx), static_cast<int>(axisIdx), clamped);
#endif
}

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeOnPadPov(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jint padIdx,
    jint povHundredthsDeg) {
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_SDL2)
    dw8_input_inject_pad_pov(static_cast<int>(padIdx), static_cast<int>(povHundredthsDeg));
#endif
}

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeSetPadConnected(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jint padIdx,
    jboolean connected) {
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_SDL2)
    dw8_input_set_pad_connected(static_cast<int>(padIdx), (connected == JNI_TRUE) ? 1 : 0);
#endif
}

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeOnGamepadButton(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jint btnIdx,
    jboolean down) {
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_SDL2)
    dw8_input_inject_pad_button(0, static_cast<int>(btnIdx), (down == JNI_TRUE) ? 1 : 0);
#endif
}

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeOnGamepadAxis(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jint axisIdx,
    jint value) {
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_SDL2)
    float f = static_cast<float>(value) / 32767.0f;
    if (f < -1.0f) f = -1.0f;
    if (f > 1.0f) f = 1.0f;
    dw8_input_inject_pad_axis(0, static_cast<int>(axisIdx), f);
#endif
}

JNIEXPORT void JNICALL
Java_com_dw8recomp_MainActivity_nativeOnGamepadPov(
    JNIEnv * /*env*/,
    jobject /*thiz*/,
    jint povHundredthsDeg) {
#if defined(DW8_LINK_RUNTIME) && defined(DW8_ENABLE_SDL2)
    dw8_input_inject_pad_pov(0, static_cast<int>(povHundredthsDeg));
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
    dw8_input_set_pad_connected(0, (connected == JNI_TRUE) ? 1 : 0);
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
