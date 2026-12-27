#!/usr/bin/env bash
# tools/android/build_sdl2_arm64.sh
#
# Cross-compiles SDL2 (third_party/SDL2) for Android arm64-v8a (android-29)
# targeting Lenovo Legion Y700 Gen 5 (SM8850P / Oryon 2+6 / Adreno 840) using Android NDK 28.2.13676358.
#
# Output prefix:
#   build/android_arm64/sdl2/
#     lib/libSDL2.so
#     lib/libSDL2.a
#     lib/pkgconfig/sdl2.pc
#     include/SDL2/SDL.h ...
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

SDK_HOME="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/android-sdk}}"
if [[ -n "${ANDROID_NDK_HOME:-}" && -d "${ANDROID_NDK_HOME}" ]]; then
    NDK_HOME="${ANDROID_NDK_HOME}"
elif [[ -d "${SDK_HOME}/ndk/28.2.13676358" ]]; then
    NDK_HOME="${SDK_HOME}/ndk/28.2.13676358"
else
    NDK_HOME="/opt/android-ndk/current"
fi
if [[ ! -f "$NDK_HOME/source.properties" ]] || ! grep -q "28.2.13676358" "$NDK_HOME/source.properties"; then
    echo "[ERR] Expected Android NDK 28.2.13676358 at $NDK_HOME"
    exit 1
fi
TOOLCHAIN_CMAKE="$NDK_HOME/build/cmake/android.toolchain.cmake"
READELF_BIN="$NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-readelf"

SDL2_SRC="$REPO_ROOT/third_party/SDL2"
BUILD_DIR="$REPO_ROOT/build/android_arm64/sdl2_build"
INSTALL_PREFIX="$REPO_ROOT/build/android_arm64/sdl2"
JOBS="${DW8_JOBS:-16}"

if [[ ! -f "$TOOLCHAIN_CMAKE" ]]; then
    echo "[ERR] Android NDK toolchain not found: $TOOLCHAIN_CMAKE"
    echo "      Run tools/android/setup_android_ndk.sh first."
    exit 1
fi

if [[ ! -f "$SDL2_SRC/CMakeLists.txt" ]]; then
    echo "[ERR] SDL2 source not found at: $SDL2_SRC"
    echo "      Clone via: git clone --depth 1 --branch release-2.30.11 https://github.com/libsdl-org/SDL.git third_party/SDL2"
    exit 1
fi

echo "=== Cross-Compiling SDL2 for Android arm64-v8a (android-29) ==="
echo "NDK:     $NDK_HOME"
echo "Source:  $SDL2_SRC"
echo "Build:   $BUILD_DIR"
echo "Install: $INSTALL_PREFIX"
echo ""

# Idempotently patch third_party/SDL2/src/core/android/SDL_android.c so AAudio
# playback via FAudio works cleanly without org.libsdl.app.SDLActivity / SDLAudioManager.
python3 - "$SDL2_SRC/src/core/android/SDL_android.c" <<'PY'
import sys
from pathlib import Path

path = Path(sys.argv[1])
raw = path.read_bytes()
nl = "\r\n" if b"\r\n" in raw else "\n"
text = raw.decode("utf-8").replace("\r\n", "\n")

MARKER = "/* DW8_ANDROID_NO_SDLACTIVITY_PATCH */"

def apply_hunk(src: str, name: str, old: str, new: str) -> str:
    if new in src:
        return src
    if old not in src:
        raise RuntimeError(f"Failed to locate patch hunk '{name}' in {path}")
    return src.replace(old, new, 1)

# 1. Ensure mThreadKey is initialized via pthread_once even when SDLActivity.nativeSetupJNI() is never called
text = apply_hunk(
    text,
    "forward_decl_create_key_once",
    "/* Set local storage value */\nstatic int Android_JNI_SetEnv(JNIEnv *env)",
    f"{MARKER}\nstatic void Android_JNI_CreateKey_once(void);\n\n/* Set local storage value */\nstatic int Android_JNI_SetEnv(JNIEnv *env)",
)

text = apply_hunk(
    text,
    "get_env_create_key",
    """JNIEnv *Android_JNI_GetEnv(void)
{
    /* Get JNIEnv from the Thread local storage */
    JNIEnv *env = pthread_getspecific(mThreadKey);""",
    """JNIEnv *Android_JNI_GetEnv(void)
{
    /* Get JNIEnv from the Thread local storage */
    Android_JNI_CreateKey_once();
    JNIEnv *env = pthread_getspecific(mThreadKey);""",
)

text = apply_hunk(
    text,
    "setup_thread_create_key",
    """int Android_JNI_SetupThread(void)
{
    JNIEnv *env;
    int status;

    /* There should be a JVM */""",
    """int Android_JNI_SetupThread(void)
{
    JNIEnv *env;
    int status;

    Android_JNI_CreateKey_once();

    /* There should be a JVM */""",
)

# 2. Clear pending ClassNotFoundException in register_methods() & create mThreadKey in JNI_OnLoad()
text = apply_hunk(
    text,
    "register_methods_and_jni_onload",
    """static void register_methods(JNIEnv *env, const char *classname, JNINativeMethod *methods, int nb)
{
    jclass clazz = (*env)->FindClass(env, classname);
    if (!clazz || (*env)->RegisterNatives(env, clazz, methods, nb) < 0) {
        __android_log_print(ANDROID_LOG_ERROR, "SDL", "Failed to register methods of %s", classname);
        return;
    }
}

/* Library init */
JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved)
{
    JNIEnv *env = NULL;

    mJavaVM = vm;""",
    """static void register_methods(JNIEnv *env, const char *classname, JNINativeMethod *methods, int nb)
{
    jclass clazz = (*env)->FindClass(env, classname);
    if (!clazz || (*env)->RegisterNatives(env, clazz, methods, nb) < 0) {
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
        }
        __android_log_print(ANDROID_LOG_WARN, "SDL", "Skipping optional JNI registration for %s", classname);
        return;
    }
}

/* Library init */
JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved)
{
    JNIEnv *env = NULL;

    mJavaVM = vm;
    Android_JNI_CreateKey_once();""",
)

# 3. Guard Android_JNI_GetAudioDevices() and register default AAudio output device ("0") when SDLAudioManager is absent
text = apply_hunk(
    text,
    "get_audio_devices_guard",
    """static void Android_JNI_GetAudioDevices(int *devices, int *length, int max_len, int is_input)
{
    JNIEnv *env = Android_JNI_GetEnv();
    jintArray result;

    if (is_input) {
        result = (*env)->CallStaticObjectMethod(env, mAudioManagerClass, midGetAudioInputDevices);
    } else {
        result = (*env)->CallStaticObjectMethod(env, mAudioManagerClass, midGetAudioOutputDevices);
    }

    *length = (*env)->GetArrayLength(env, result);

    *length = SDL_min(*length, max_len);

    (*env)->GetIntArrayRegion(env, result, 0, *length, devices);
}""",
    """static void Android_JNI_GetAudioDevices(int *devices, int *length, int max_len, int is_input)
{
    JNIEnv *env;
    jmethodID mid = is_input ? midGetAudioInputDevices : midGetAudioOutputDevices;
    jintArray result;

    *length = 0;
    if (!mAudioManagerClass || !mid) {
        return;
    }
    env = Android_JNI_GetEnv();
    if (!env) {
        return;
    }

    result = (*env)->CallStaticObjectMethod(env, mAudioManagerClass, mid);
    if (!result) {
        return;
    }

    *length = (*env)->GetArrayLength(env, result);

    *length = SDL_min(*length, max_len);

    (*env)->GetIntArrayRegion(env, result, 0, *length, devices);
    (*env)->DeleteLocalRef(env, result);
}""",
)

text = apply_hunk(
    text,
    "detect_devices_default_output",
    """    for (int i = 0; i < outputs_length; ++i) {
        int device_id = outputs[i];
        char device_name[64];
        SDL_snprintf(device_name, sizeof(device_name), "%d", device_id);
        SDL_Log("Adding output device with name %s", device_name);
        SDL_AddAudioDevice(SDL_FALSE, SDL_strdup(device_name), NULL, (void *)((size_t)device_id + 1));
    }
}""",
    """    for (int i = 0; i < outputs_length; ++i) {
        int device_id = outputs[i];
        char device_name[64];
        SDL_snprintf(device_name, sizeof(device_name), "%d", device_id);
        SDL_Log("Adding output device with name %s", device_name);
        SDL_AddAudioDevice(SDL_FALSE, SDL_strdup(device_name), NULL, (void *)((size_t)device_id + 1));
    }

    if (outputs_length == 0 && !mAudioManagerClass) {
        /* Register default output ("0" = AAUDIO_UNSPECIFIED) for direct AAudio without SDLAudioManager */
        SDL_AddAudioDevice(SDL_FALSE, "0", NULL, (void *)((size_t)1));
    }
}""",
)

# 4. Guard Android_JNI_AudioSetThreadPriority() against NULL env / mAudioManagerClass / midAudioSetThreadPriority
text = apply_hunk(
    text,
    "audio_set_thread_priority_guard",
    """void Android_JNI_AudioSetThreadPriority(int iscapture, int device_id)
{
    JNIEnv *env = Android_JNI_GetEnv();
    (*env)->CallStaticVoidMethod(env, mAudioManagerClass, midAudioSetThreadPriority, iscapture, device_id);
}""",
    """void Android_JNI_AudioSetThreadPriority(int iscapture, int device_id)
{
    JNIEnv *env;
    if (!mAudioManagerClass || !midAudioSetThreadPriority) {
        return;
    }
    env = Android_JNI_GetEnv();
    if (!env) {
        return;
    }
    (*env)->CallStaticVoidMethod(env, mAudioManagerClass, midAudioSetThreadPriority, iscapture, device_id);
}""",
)

# 5. Guard Android_JNI_RequestPermission() defensively (capture path)
text = apply_hunk(
    text,
    "request_permission_guard",
    """SDL_bool Android_JNI_RequestPermission(const char *permission)
{
    JNIEnv *env = Android_JNI_GetEnv();
    jstring jpermission;
    const int requestCode = 1;""",
    """SDL_bool Android_JNI_RequestPermission(const char *permission)
{
    JNIEnv *env;
    jstring jpermission;
    const int requestCode = 1;

    if (!mActivityClass || !midRequestPermission) {
        return SDL_FALSE;
    }
    env = Android_JNI_GetEnv();
    if (!env) {
        return SDL_FALSE;
    }""",
)

out_bytes = text.replace("\n", nl).encode("utf-8")
if out_bytes != raw:
    path.write_bytes(out_bytes)
    print(f"[patch] Applied Android no-SDLActivity AAudio guards to {path}")
else:
    print(f"[patch] Android no-SDLActivity AAudio guards already present in {path}")
PY

# Idempotently patch AAudio disconnect recovery, low-latency game usage & SDL_AudioStream resampling
python3 - "$SDL2_SRC/src/audio/aaudio/SDL_aaudio.h" "$SDL2_SRC/src/audio/aaudio/SDL_aaudio.c" "$SDL2_SRC/src/audio/aaudio/SDL_aaudiofuncs.h" <<'PY'
import sys
from pathlib import Path

def apply_hunk(path: Path, src: str, name: str, old: str, new: str) -> str:
    if new in src:
        return src
    if old not in src:
        raise RuntimeError(f"Failed to locate patch hunk '{name}' in {path}")
    return src.replace(old, new, 1)

h_path = Path(sys.argv[1])
h_raw = h_path.read_bytes()
h_nl = "\r\n" if b"\r\n" in h_raw else "\n"
h_text = h_raw.decode("utf-8").replace("\r\n", "\n")

h_text = apply_hunk(
    h_path, h_text, "aaudio_header_fields",
    """    int frame_size;
    int devid;
};""",
    """    int frame_size;
    int hw_frame_size;
    int devid;
    int needs_recover;
    SDL_AudioStream *resample_stream;
    Uint8 *resample_buf;
    int resample_buf_cap;
};""",
)

h_out = h_text.replace("\n", h_nl).encode("utf-8")
if h_out != h_raw:
    h_path.write_bytes(h_out)
    print(f"[patch] Applied AAudio reconnect fields to {h_path}")

c_path = Path(sys.argv[2])
c_raw = c_path.read_bytes()
c_nl = "\r\n" if b"\r\n" in c_raw else "\n"
c_text = c_raw.decode("utf-8").replace("\r\n", "\n")

c_text = apply_hunk(
    c_path, c_text, "aaudio_low_latency_game_mode",
    """    {
        const aaudio_format_t format = (this->spec.format == AUDIO_S16SYS) ? AAUDIO_FORMAT_PCM_I16 : AAUDIO_FORMAT_PCM_FLOAT;
        ctx.AAudioStreamBuilder_setFormat(ctx.builder, format);
    }

    ctx.AAudioStreamBuilder_setErrorCallback(ctx.builder, aaudio_errorCallback, private);""",
    """    {
        const aaudio_format_t format = (this->spec.format == AUDIO_S16SYS) ? AAUDIO_FORMAT_PCM_I16 : AAUDIO_FORMAT_PCM_FLOAT;
        ctx.AAudioStreamBuilder_setFormat(ctx.builder, format);
    }

    if (!iscapture) {
        ctx.AAudioStreamBuilder_setPerformanceMode(ctx.builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
        ctx.AAudioStreamBuilder_setUsage(ctx.builder, AAUDIO_USAGE_GAME);
    }

    ctx.AAudioStreamBuilder_setErrorCallback(ctx.builder, aaudio_errorCallback, private);""",
)

c_text = apply_hunk(
    c_path, c_text, "aaudio_error_callback",
    """void aaudio_errorCallback(AAudioStream *stream, void *userData, aaudio_result_t error)
{
    LOGI("SDL aaudio_errorCallback: %d - %s", error, ctx.AAudio_convertResultToText(error));
}""",
    """void aaudio_errorCallback(AAudioStream *stream, void *userData, aaudio_result_t error)
{
    struct SDL_PrivateAudioData *private = (struct SDL_PrivateAudioData *)userData;
    (void)stream;
    LOGI("SDL aaudio_errorCallback: %d - %s", error, ctx.AAudio_convertResultToText(error));
    if (private && (error == AAUDIO_ERROR_DISCONNECTED ||
                    error == AAUDIO_ERROR_NO_SERVICE ||
                    error == AAUDIO_ERROR_INVALID_STATE)) {
        __atomic_store_n(&private->needs_recover, 1, __ATOMIC_RELEASE);
    }
}""",
)

c_text = apply_hunk(
    c_path, c_text, "aaudio_open_hw_frame_size",
    """    private->frame_size = this->spec.channels * (SDL_AUDIO_BITSIZE(this->spec.format) / 8);

    res = ctx.AAudioStream_requestStart(private->stream);""",
    """    private->frame_size = this->spec.channels * (SDL_AUDIO_BITSIZE(this->spec.format) / 8);
    private->hw_frame_size = private->frame_size;

    res = ctx.AAudioStream_requestStart(private->stream);""",
)

c_text = apply_hunk(
    c_path, c_text, "aaudio_close_free_resample",
    """static void aaudio_CloseDevice(_THIS)
{
    struct SDL_PrivateAudioData *private = this->hidden;
    aaudio_result_t res;
    LOGI(__func__);

    if (private->stream) {""",
    """static void aaudio_CloseDevice(_THIS)
{
    struct SDL_PrivateAudioData *private = this->hidden;
    aaudio_result_t res;
    LOGI(__func__);

    if (private->resample_stream) {
        SDL_FreeAudioStream(private->resample_stream);
        private->resample_stream = NULL;
    }
    if (private->resample_buf) {
        SDL_free(private->resample_buf);
        private->resample_buf = NULL;
        private->resample_buf_cap = 0;
    }

    if (private->stream) {""",
)

c_text = apply_hunk(
    c_path, c_text, "aaudio_rebuild_resample",
    """    {
        const aaudio_format_t fmt = ctx.AAudioStream_getFormat(hidden->stream);
        SDL_AudioFormat sdlfmt = (SDL_AudioFormat) 0;
        if (fmt == AAUDIO_FORMAT_PCM_I16) {
            sdlfmt = AUDIO_S16SYS;
        } else if (fmt == AAUDIO_FORMAT_PCM_FLOAT) {
            sdlfmt = AUDIO_F32SYS;
        }

        /* We handle this better in SDL3, but this _needs_ to match the previous stream for SDL2. */
        if ( (device->spec.freq != ctx.AAudioStream_getSampleRate(hidden->stream)) ||
             (device->spec.channels != ctx.AAudioStream_getChannelCount(hidden->stream)) ||
             (device->spec.format != sdlfmt) ) {
            LOGI("Didn't get an identical spec from AAudioStream during reopen!");
            ctx.AAudioStream_close(hidden->stream);
            hidden->stream = NULL;
            return SDL_SetError("Didn't get an identical spec from AAudioStream during reopen!");
        }
    }""",
    """    {
        const aaudio_format_t fmt = ctx.AAudioStream_getFormat(hidden->stream);
        const int hw_freq = ctx.AAudioStream_getSampleRate(hidden->stream);
        const int hw_ch = ctx.AAudioStream_getChannelCount(hidden->stream);
        SDL_AudioFormat sdlfmt = (SDL_AudioFormat) 0;
        if (fmt == AAUDIO_FORMAT_PCM_I16) {
            sdlfmt = AUDIO_S16SYS;
        } else if (fmt == AAUDIO_FORMAT_PCM_FLOAT) {
            sdlfmt = AUDIO_F32SYS;
        }
        if (sdlfmt == (SDL_AudioFormat) 0) {
            sdlfmt = device->spec.format;
        }

        if (hidden->resample_stream) {
            SDL_FreeAudioStream(hidden->resample_stream);
            hidden->resample_stream = NULL;
        }

        if ( (device->spec.freq != hw_freq) ||
             (device->spec.channels != hw_ch) ||
             (device->spec.format != sdlfmt) ) {
            LOGI("AAudio reopen spec changed (%uHz %uch -> %dHz %dch); enabling SDL_AudioStream resampler",
                 device->spec.freq, device->spec.channels, hw_freq, hw_ch);
            hidden->resample_stream = SDL_NewAudioStream(
                device->spec.format, device->spec.channels, device->spec.freq,
                sdlfmt, (Uint8)hw_ch, hw_freq);
            if (!hidden->resample_stream) {
                ctx.AAudioStream_close(hidden->stream);
                hidden->stream = NULL;
                return -1;
            }
            hidden->hw_frame_size = hw_ch * (SDL_AUDIO_BITSIZE(sdlfmt) / 8);
        } else {
            hidden->hw_frame_size = hidden->frame_size;
        }
    }""",
)

c_text = apply_hunk(
    c_path, c_text, "aaudio_recover_reset_devid",
    """static int RecoverAAudioDevice(SDL_AudioDevice *device)
{
    struct SDL_PrivateAudioData *hidden = device->hidden;
    AAudioStream *stream = hidden->stream;

    /* attempt to build a new stream, in case there's a new default device. */
    hidden->stream = NULL;
    ctx.AAudioStream_requestStop(stream);
    ctx.AAudioStream_close(stream);

    if (RebuildAAudioStream(device) < 0) {
        return -1;  // oh well, we tried.
    }

    return 0;
}


static void aaudio_PlayDevice(_THIS)
{
    struct SDL_PrivateAudioData *private = this->hidden;
    aaudio_result_t res;
    int64_t timeoutNanoseconds = 1 * 1000 * 1000; /* 8 ms */
    res = ctx.AAudioStream_write(private->stream, private->mixbuf, private->mixlen / private->frame_size, timeoutNanoseconds);
    if (res < 0) {
        LOGI("%s : %s", __func__, ctx.AAudio_convertResultToText(res));
        if (RecoverAAudioDevice(this) < 0) {
            return;  /* oh well, we went down hard. */
        }
    } else {
        LOGI("SDL AAudio play: %d frames, wanted:%d frames", (int)res, private->mixlen / private->frame_size);
    }""",
    """static int RecoverAAudioDevice(SDL_AudioDevice *device)
{
    struct SDL_PrivateAudioData *hidden = device->hidden;
    AAudioStream *stream = hidden->stream;

    /* Reset devid=0 (AAUDIO_UNSPECIFIED) so unplugged wired/BT headphones route to current default */
    hidden->stream = NULL;
    hidden->devid = 0;
    __atomic_store_n(&hidden->needs_recover, 0, __ATOMIC_RELEASE);
    if (stream) {
        ctx.AAudioStream_requestStop(stream);
        ctx.AAudioStream_close(stream);
    }

    if (RebuildAAudioStream(device) < 0) {
        return -1;  // oh well, we tried.
    }

    return 0;
}


static void aaudio_PlayDevice(_THIS)
{
    struct SDL_PrivateAudioData *private = this->hidden;
    aaudio_result_t res = 0;
    int64_t timeoutNanoseconds = 1 * 1000 * 1000; /* 8 ms */

    if (__atomic_exchange_n(&private->needs_recover, 0, __ATOMIC_ACQ_REL) != 0 || !private->stream) {
        if (RecoverAAudioDevice(this) < 0) {
            return;
        }
    }

    if (private->resample_stream && private->hw_frame_size > 0) {
        SDL_AudioStreamPut(private->resample_stream, private->mixbuf, private->mixlen);
        int avail = SDL_AudioStreamAvailable(private->resample_stream);
        if (avail >= private->hw_frame_size) {
            if (avail > private->resample_buf_cap) {
                Uint8 *nb = (Uint8 *)SDL_realloc(private->resample_buf, (size_t)avail);
                if (!nb) {
                    return;
                }
                private->resample_buf = nb;
                private->resample_buf_cap = avail;
            }
            int got = SDL_AudioStreamGet(private->resample_stream, private->resample_buf, avail);
            if (got >= private->hw_frame_size) {
                res = ctx.AAudioStream_write(private->stream, private->resample_buf,
                                             got / private->hw_frame_size, timeoutNanoseconds);
            }
        }
    } else {
        res = ctx.AAudioStream_write(private->stream, private->mixbuf,
                                     private->mixlen / private->frame_size, timeoutNanoseconds);
    }
    if (res < 0) {
        LOGI("%s : %s", __func__, ctx.AAudio_convertResultToText(res));
        if (RecoverAAudioDevice(this) < 0) {
            return;  /* oh well, we went down hard. */
        }
    } else {
        LOGI("SDL AAudio play: %d frames, wanted:%d frames", (int)res, private->mixlen / private->frame_size);
    }""",
)

c_text = apply_hunk(
    c_path, c_text, "aaudio_resume_flag_recover",
    """        if (private->stream) {
            aaudio_result_t res = ctx.AAudioStream_requestStart(private->stream);
            if (res != AAUDIO_OK) {
                LOGI("SDL Failed AAudioStream_requestStart %d", res);
                SDL_SetError("%s : %s", __func__, ctx.AAudio_convertResultToText(res));
            }
        }
        SDL_UnlockMutex(audioDevice->mixer_lock);""",
    """        if (private->stream) {
            aaudio_result_t res = ctx.AAudioStream_requestStart(private->stream);
            if (res != AAUDIO_OK) {
                LOGI("SDL Failed AAudioStream_requestStart %d", res);
                SDL_SetError("%s : %s", __func__, ctx.AAudio_convertResultToText(res));
                __atomic_store_n(&private->needs_recover, 1, __ATOMIC_RELEASE);
            }
        }
        SDL_UnlockMutex(audioDevice->mixer_lock);""",
)

c_out = c_text.replace("\n", c_nl).encode("utf-8")
if c_out != c_raw:
    c_path.write_bytes(c_out)
    print(f"[patch] Applied AAudio disconnect recovery & resampling patch to {c_path}")
else:
    print(f"[patch] AAudio disconnect recovery patch already present in {c_path}")

f_path = Path(sys.argv[3])
f_raw = f_path.read_bytes()
f_nl = "\r\n" if b"\r\n" in f_raw else "\n"
f_text = f_raw.decode("utf-8").replace("\r\n", "\n")

f_text = apply_hunk(
    f_path, f_text, "aaudio_funcs_perf_and_usage",
    """SDL_PROC_UNUSED(void, AAudioStreamBuilder_setPerformanceMode, (AAudioStreamBuilder * builder, aaudio_performance_mode_t mode))
SDL_PROC_UNUSED(void, AAudioStreamBuilder_setUsage, (AAudioStreamBuilder * builder, aaudio_usage_t usage))""",
    """SDL_PROC(void, AAudioStreamBuilder_setPerformanceMode, (AAudioStreamBuilder * builder, aaudio_performance_mode_t mode))
SDL_PROC(void, AAudioStreamBuilder_setUsage, (AAudioStreamBuilder * builder, aaudio_usage_t usage))""",
)

f_out = f_text.replace("\n", f_nl).encode("utf-8")
if f_out != f_raw:
    f_path.write_bytes(f_out)
    print(f"[patch] Enabled AAudio performanceMode/usage bindings in {f_path}")
PY

rm -rf "$BUILD_DIR" "$INSTALL_PREFIX"
mkdir -p "$BUILD_DIR" "$INSTALL_PREFIX"

cmake -G Ninja \
    -S "$SDL2_SRC" \
    -B "$BUILD_DIR" \
    -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN_CMAKE" \
    -DANDROID_ABI=arm64-v8a \
    -DANDROID_PLATFORM=android-29 \
    -DANDROID_STL=c++_shared \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$INSTALL_PREFIX" \
    -DCMAKE_C_FLAGS="-O3 -march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4" \
    -DSDL_SHARED=ON \
    -DSDL_STATIC=ON \
    -DSDL_TEST=OFF \
    -DSDL_AUDIO=ON \
    -DSDL_VULKAN=ON \
    -DSDL_AAUDIO=ON \
    -DSDL_OPENSLES=ON \
    -DSDL_JOYSTICK=ON \
    -DSDL_HIDAPI=ON \
    -DSDL_DISABLE_INSTALL_DOCS=ON

cmake --build "$BUILD_DIR" -j "$JOBS"
cmake --install "$BUILD_DIR"

# Verify libSDL2.so (handle symlinked soname if any) and libSDL2.a
SDL2_SO="$(readlink -f "$INSTALL_PREFIX/lib/libSDL2.so")"
SDL2_A="$INSTALL_PREFIX/lib/libSDL2.a"
SDL2_PC="$INSTALL_PREFIX/lib/pkgconfig/sdl2.pc"

if [[ ! -f "$SDL2_SO" || ! -f "$SDL2_A" || ! -f "$SDL2_PC" ]]; then
    echo "[ERR] Expected SDL2 install artifacts missing in $INSTALL_PREFIX/lib"
    ls -la "$INSTALL_PREFIX/lib" "$INSTALL_PREFIX/lib/pkgconfig" || true
    exit 1
fi

# Ensure pkg-config returns clean -lSDL2 (strip -lSDL2main so shared libraries like dxvk-native don't pull SDL_main)
if grep -q -- '-lSDL2main' "$SDL2_PC"; then
    sed -i 's/-lSDL2main[[:space:]]*//g' "$SDL2_PC"
fi

echo ""
echo "=== Verifying ARM64 ELF Headers ==="
"$READELF_BIN" -h "$SDL2_SO" | grep -E "Class:|Type:|Machine:"
SO_ARCH="$("$READELF_BIN" -h "$SDL2_SO" | grep -c "Machine:.*AArch64" || true)"
if [[ "$SO_ARCH" -ne 1 ]]; then
    echo "[ERR] libSDL2.so is not AArch64!"
    exit 1
fi

A_ARCH_COUNT="$("$READELF_BIN" -h "$SDL2_A" | grep -c "Machine:.*AArch64" || true)"
A_NON_ARCH="$("$READELF_BIN" -h "$SDL2_A" | grep "Machine:" | grep -cv "AArch64" || true)"
if [[ "$A_ARCH_COUNT" -eq 0 || "$A_NON_ARCH" -ne 0 ]]; then
    echo "[ERR] libSDL2.a ELF verification failed (AArch64=$A_ARCH_COUNT, non-AArch64=$A_NON_ARCH)"
    exit 1
fi

echo ""
echo "=== Verifying pkg-config (sdl2) ==="
PKG_CONFIG_LIBDIR="$INSTALL_PREFIX/lib/pkgconfig" pkg-config --modversion sdl2
PKG_CONFIG_LIBDIR="$INSTALL_PREFIX/lib/pkgconfig" pkg-config --cflags --libs sdl2

echo ""
echo "=== Running ARM64 ISA Gate (Zero SVE/MOPS/CSSC) ==="
DW8_REQUIRE_NDK_28=1 ANDROID_NDK_HOME="$NDK_HOME" bash "$SCRIPT_DIR/check_arm64_isa.sh" "$SDL2_SO" "$SDL2_A"

echo ""
echo "[OK] SDL2 Android arm64-v8a build succeeded:"
ls -lh "$SDL2_SO" "$SDL2_A" "$SDL2_PC"
echo "     libSDL2.a AArch64 objects: $A_ARCH_COUNT"
