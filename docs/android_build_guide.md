# Android ARM64 & Adreno 740 Build Guide (Retroid Pocket 6)

Target handheld: **Retroid Pocket 6**
- **SoC**: Qualcomm Snapdragon 8 Gen 2 (Kryo ARM64: Cortex-X3 + Cortex-A715/A710 + Cortex-A510)
- **GPU**: Qualcomm **Adreno 740** (Vulkan 1.3+ / Mesa Turnip Vulkan 1.4 via `bylaws/libadrenotools`)
- **ABI / API**: `arm64-v8a` only, `minSdk = 29` (Android 10+, memfd support for `libadrenotools`), `targetSdk = 34`
- **Compiler ISA target**: `-O2 -march=armv8.2-a+crypto+fp16`
- **Thermal / Input**: Active fan cooling (supports KGSL turbo clocks via `adrenotools_set_turbo(true)`), native physical gamepad, landscape 1080p display.

---

## 1. Prerequisites & Android NDK r27c / SDK 34 Installation (WSL2)

### Fast Download Tip (Windows Host + WSL2 NAT)
Because WSL2 NAT does not inherit Windows localhost proxy settings, large downloads inside WSL2 can be slow (~180 KB/s), whereas Windows PowerShell `curl.exe` / `git` downloads at 6–15 MB/s. Download archives via Windows PowerShell into `third_party/` (gitignored), then run the WSL2 scripts:

```powershell
# PowerShell (Windows host) — NDK r27c, SDK 34 tools, SDL2 2.30.11
$tp = "d:\BaiduNetdiskDownload\wushuang7\dw8-recomp\third_party"
curl.exe -fL -C - --retry 3 -o "$tp\android-ndk-r27c-linux.zip" "https://dl.google.com/android/repository/android-ndk-r27c-linux.zip"
curl.exe -fL -C - --retry 3 -o "$tp\commandlinetools-linux-11076708_latest.zip" "https://dl.google.com/android/repository/commandlinetools-linux-11076708_latest.zip"
curl.exe -fL -C - --retry 3 -o "$tp\platform-34-ext7_r03.zip" "https://dl.google.com/android/repository/platform-34-ext7_r03.zip"
curl.exe -fL -C - --retry 3 -o "$tp\build-tools_r34-linux.zip" "https://dl.google.com/android/repository/build-tools_r34-linux.zip"
curl.exe -fL -C - --retry 3 -o "$tp\gradle-8.7-bin.zip" "https://services.gradle.org/distributions/gradle-8.7-bin.zip"
git clone --depth 1 --branch release-2.30.11 https://github.com/libsdl-org/SDL.git "$tp\SDL2"
```

### Install NDK r27c into WSL2 `/opt/android-ndk/current`

```bash
# Inside WSL2
sudo tools/android/setup_android_ndk.sh
```

Verified workstation toolchain:
- **NDK Release**: `r27c` (`Pkg.Revision = 27.2.12479018`) at `/opt/android-ndk/android-ndk-r27c` (`/opt/android-ndk/current`)
- **Compiler**: `aarch64-linux-android29-clang` — Android LLVM/Clang `18.0.3` (`Target: aarch64-unknown-linux-android29`)
- **Android SDK**: `$HOME/android-sdk` (`platforms/android-34`, `build-tools/34.0.0`, `cmdline-tools/latest`, `ndk/27.2.12479018`)
- **JDK / Kotlin**: OpenJDK 21 (`/usr/lib/jvm/java-21-openjdk-amd64`), Kotlin `1.9.22` (`$HOME/gradle-8.7/lib/kotlin-compiler-embeddable-1.9.22.jar`)

---

## 2. `bylaws/libadrenotools` & Mesa Turnip Driver Inventory

### Rootless Driver Loader (`libadrenotools`)
Cloned recursively (including `lib/linkernsbypass`) into `third_party/libadrenotools` (gitignored):

```powershell
git clone --recursive --depth 1 https://github.com/bylaws/libadrenotools.git third_party/libadrenotools
```

### Verified Adreno 740 Mesa Turnip Releases (`K11MCH1/AdrenoToolsDrivers`)
Reproducible fetch & SHA-256 verification script: [fetch_turnip_drivers.sh](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/fetch_turnip_drivers.sh) (downloads into gitignored `android/drivers/`).

| Role | Release Tag | Archive Filename | Size (Bytes) | Vulkan Version | ICD `.so` (`meta.json`) | SHA-256 |
| :--- | :--- | :--- | ---: | :--- | :--- | :--- |
| **Stable v25.x Baseline** | `v25.3.0-rc.11` | `Turnip_v25.3.0_R11.zip` | `3,365,701` | Vulkan 1.4.328 | `vulkan.ad07xx.so` | `0452bdd5e966ca94b58ba7c489db3648df6715d862e38cfa939ec62625293b40` |
| **Latest v26.x (Adreno 740)** | `v26.0.0-rc08` | `Turnip_v26.0.0_R8.zip` | `3,478,359` | Vulkan 1.4.335 | `vulkan.ad07xx.so` | `e634db0f929e2205e95511c769071817d0390180ec72c8e690bc76375e813715` |

### How `libadrenotools` Turnip Connects to `dxvk-native` on Android
1. `MainActivity.kt` invokes `nativeInitDriver(...)` -> `LoadAdrenoVulkanDriver(...)` in [adreno_driver.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/cpp/adreno_driver.cpp), which extracts the chosen Turnip `.zip` into app-private `<filesDir>/turnip_driver/` and opens it inside an isolated Android linker namespace via `adrenotools_open_libvulkan(...)` (with automatic fallback to system `libvulkan.so`).
2. `adreno_driver.cpp` caches `dlsym(vk_handle, "vkGetInstanceProcAddr")` and exports C symbols from `libdw8recomp.so`:
   - `dw8_android_get_vk_instance_proc_addr()`
   - `dw8_android_get_vulkan_handle()`
   - `dw8_android_is_using_turnip()`
3. [jni_bridge.cpp](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/cpp/jni_bridge.cpp) exports `dw8_android_get_native_window()` returning the active `ANativeWindow*` attached from `MainActivity`'s `SurfaceView`.
4. [apply_dxvk_android_patch.py](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/tools/android/apply_dxvk_android_patch.py) applies minimal `#if defined(__ANDROID__)`-only hooks to `third_party/dxvk` so `libdxvk_d3d9.so`:
   - Resolves `dw8_android_get_vk_instance_proc_addr` via `dlsym(RTLD_DEFAULT, ...)` before falling back to `libvulkan.so` (avoiding premature `dlclose` of the Turnip handle).
   - Loads `libSDL2.so` (Android SONAME) instead of `libSDL2-2.0.so.0`.
   - Returns `{ "VK_KHR_surface", "VK_KHR_android_surface" }` directly without calling `SDL_Vulkan_LoadLibrary(nullptr)` (which would open system `libvulkan.so`).
   - Creates `VkSurfaceKHR` via Turnip's `vkCreateAndroidSurfaceKHR` on `dw8_android_get_native_window()`.

---

## 3. Phase 5 Full-Stack ARM64 Cross-Compilation Pipeline

Run the reproducible scripts in order inside WSL2 (all target `aarch64-linux-android29`, `-O2 -march=armv8.2-a+crypto+fp16`):

```bash
# 1. Cross-compile SDL2 2.30.11 (Vulkan, AAudio, OpenSLES, Joystick, HIDAPI) -> build/android_arm64/sdl2/
tools/android/build_sdl2_arm64.sh

# 2. Cross-compile FAudio static PIC library (NEON SIMD) -> build/android_arm64/faudio/libFAudio.a
tools/android/build_faudio_arm64.sh

# 3. Cross-compile dxvk-native D3D9-only -> build/android_arm64/dxvk/lib/libdxvk_d3d9.so
tools/android/build_dxvk_arm64.sh

# 4. Cross-compile all 31,709 lifted DW8 functions -> build/android_arm64/libdw8_lifted_arm64.a
tools/android/build_android_arm64.sh

# 5. Build full-backend libdw8recomp.so + package & sign debug APK -> build/android_arm64/dw8-recomp-rp6-debug.apk
tools/android/build_apk.sh
```

### Verified Phase 5 ARM64 Build Artifacts

| Artifact | Path (`build/android_arm64/...`) | Format / Arch | Verified Size | Key Verification |
| :--- | :--- | :--- | ---: | :--- |
| **SDL2 (Shared)** | `sdl2/lib/libSDL2.so` | `ELF64 DYN AArch64` | `5,868,208` B (5.60 MiB) | `SONAME: libSDL2.so`, OpenSLES + AAudio + Vulkan + GameController |
| **SDL2 (Static)** | `sdl2/lib/libSDL2.a` | `ar` (185 AArch64 objs) | `11,636,804` B (11.10 MiB) | `sdl2.pc` verified (`2.30.11`) |
| **FAudio (Static)** | `faudio/libFAudio.a` | `ar` (22 AArch64 objs) | `1,421,030` B (1.36 MiB) | **7 NEON SIMD symbols** (`HAVE_NEON_INTRINSICS=1`) |
| **dxvk-native D3D9** | `dxvk/lib/libdxvk_d3d9.so` | `ELF64 DYN AArch64` | `6,550,384` B (6.25 MiB) | Exports `Direct3DCreate9` & `Direct3DCreate9Ex`; Turnip + Android WSI hooks |
| **Lifted DW8 Archive** | `libdw8_lifted_arm64.a` | `ar` (75 AArch64 objs) | `61,270,534` B (58.43 MiB) | All 31,709 lifted functions (`0` errors, `0` warnings) |
| **Runtime Archive** | `cmake_arm64/libdw8_runtime.a` | `ar` (AArch64) | `3,298,312` B (3.15 MiB) | Includes `dxvk_backend.cpp`, `faudio_backend.c`, `sdl_input_backend.c` |
| **Main JNI Library** | `cmake_arm64/libdw8recomp.so` | `ELF64 DYN AArch64` | `56,654,256` B (54.03 MiB) | Links lifted + runtime + FAudio + `libadrenotools` + `DT_NEEDED: libdxvk_d3d9.so, libSDL2.so` |
| **Turnip Hook Libs** | `cmake_arm64/libadrenotools/src/hook/*.so` | `ELF64 DYN AArch64` | 4 libs (~223 KiB total) | `libhook_impl.so`, `libmain_hook.so`, `libgsl_alloc_hook.so`, `libfile_redirect_hook.so` |
| **Debug APK** | `dw8-recomp-rp6-debug.apk` | Signed APK (v3) | `24,617,973` B (23.48 MiB) | Verified via `unzip -l`, `aapt2 dump badging`, and `apksigner verify --verbose` |

---

## 4. APK Packaging & Android Studio / Gradle Compatibility

### Standalone Offline SDK APK Build (`tools/android/build_apk.sh`)
`MainActivity.kt` uses pure Android framework APIs (`android.app.Activity` + `android:Theme.Material.NoActionBar.Fullscreen`) with zero external AndroidX runtime dependencies. `tools/android/build_apk.sh` runs offline in ~30 seconds using Android SDK 34 (`aapt2`, `d8 --min-api 29`, `zipalign -p 4`, `apksigner`) + Kotlin JVM compiler, packaging:
- `AndroidManifest.xml` (`package="com.dw8recomp"`, `minSdkVersion=29`, `targetSdkVersion=34`, `android:extractNativeLibs="true"`)
- `resources.arsc` (stored uncompressed for Android 11+ compatibility)
- `classes.dex` (`MainActivity` + `kotlin-stdlib`)
- All 8 `lib/arm64-v8a/*.so` libraries:
  `libdw8recomp.so`, `libdxvk_d3d9.so`, `libSDL2.so`, `libc++_shared.so`, `libhook_impl.so`, `libmain_hook.so`, `libgsl_alloc_hook.so`, `libfile_redirect_hook.so`

### Android Studio / Gradle Build
You can also open `android/` directly in Android Studio (AGP `8.5.2`, Kotlin `1.9.25`, NDK `r27c` / `27.2.12479018`). [CMakeLists.txt](file:///d:/BaiduNetdiskDownload/wushuang7/dw8-recomp/android/app/src/main/cpp/CMakeLists.txt) auto-detects `build/android_arm64/{sdl2,faudio,dxvk}` and stages `libSDL2.so` + `libdxvk_d3d9.so` into the CMake output directory alongside `libdw8recomp.so`.

### Critical `libadrenotools` Packaging & Runtime Invariants
- **`packaging.jniLibs.useLegacyPackaging = true`** in `android/app/build.gradle.kts` and **`android:extractNativeLibs="true"`** in `AndroidManifest.xml` are **mandatory**: `libadrenotools` loads `libhook_impl.so` and `libmain_hook.so` from `applicationInfo.nativeLibraryDir` using an isolated Android linker namespace.
- **Internal Storage Only for Extracted Driver `.so`**: `adreno_driver.cpp` extracts the selected Turnip `.zip` into `<filesDir>/turnip_driver/` (e.g. `/data/user/0/com.dw8recomp/files/turnip_driver/`), never `/sdcard`, because Android SELinux blocks `dlopen` from external storage.
- **Trailing Slash Normalization**: `libadrenotools` concatenates `customDriverDir + customDriverName` directly; `adreno_driver.cpp` guarantees trailing `/` on both `hookLibDir` and `customDriverDir`.

---

## 5. Deploying & Testing on Retroid Pocket 6 (`adb`)

When your Retroid Pocket 6 arrives, enable **Developer Options -> USB Debugging** and connect via USB-C:

### 1. Install the Verified Debug APK
```bash
adb devices
adb install -r build/android_arm64/dw8-recomp-rp6-debug.apk
```

### 2. Push BYOG DW8XLCE Game Assets & Turnip Drivers
```bash
# Push your legally owned DW8XLCE PC game files to /storage/emulated/0/DW8
adb shell mkdir -p /storage/emulated/0/DW8/drivers
adb push /path/to/DW8/Launch.exe     /storage/emulated/0/DW8/
adb push /path/to/DW8/LINKDATA.IDX   /storage/emulated/0/DW8/
adb push /path/to/DW8/LINKDATA0.BIN  /storage/emulated/0/DW8/
adb push /path/to/DW8/LINKDATA1.BIN  /storage/emulated/0/DW8/
adb push /path/to/DW8/LINKDATA2.BIN  /storage/emulated/0/DW8/
adb push /path/to/DW8/LINKDATA3.BIN  /storage/emulated/0/DW8/
adb push /path/to/DW8/RES            /storage/emulated/0/DW8/RES
adb push /path/to/DW8/movie          /storage/emulated/0/DW8/movie

# Push the two verified Adreno 740 Turnip driver archives
adb push android/drivers/Turnip_v25.3.0_R11.zip /storage/emulated/0/DW8/drivers/
adb push android/drivers/Turnip_v26.0.0_R8.zip  /storage/emulated/0/DW8/drivers/
```

### 3. Grant All-Files Storage Permission (Optional CLI Shortcut)
```bash
adb shell appops set --uid com.dw8recomp MANAGE_EXTERNAL_STORAGE allow
```

### 4. Monitor Native Logs via `adb logcat`
```bash
adb logcat -c
adb logcat -s DW8Adreno:V DW8JNI:V AndroidRuntime:E libc:F
```

### 5. Recommended Retroid Pocket 6 Starting Settings
- **Driver**: `Turnip v26.0.0-R8` (switch to `Turnip v25.3.0-R11` if testing shader regression)
- **KGSL Turbo Clocks**: Enabled (RP6 active fan handles sustained Adreno 740 clocks cleanly)
- **Resolution**: `9: 1920x1080 (16:9 RP6 Native)` (or `3: 1280x720` for lower power draw)
- **Vsync**: `1: 60 FPS`
- **Preset (`Setting`)**: `2: High` (or `1: Medium` for dense musou crowds during early DXVK bring-up)
- **Troubleshooting Env Vars** (selectable directly in `MainActivity.kt`):
  - If tile/binning artifacts occur in D3D9 render targets: set `TU_DEBUG=sysmem` (or `TU_DEBUG=gmem`)
  - If Vulkan semaphore hangs occur under DXVK-Native: enable `DXVK_DISABLE_TIMELINE_SEMAPHORES=1`
  - For live frametime/GPU profiling: set `DXVK_HUD=fps,frametimes,gpuload`
