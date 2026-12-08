# Android ARM64 & Adreno 740 Build Guide (Retroid Pocket 6)

Target handheld: **Retroid Pocket 6**
- **SoC**: Qualcomm Snapdragon 8 Gen 2 (Kryo ARM64: Cortex-X3 + Cortex-A715/A710 + Cortex-A510)
- **GPU**: Qualcomm **Adreno 740** (Vulkan 1.3+ / Mesa Turnip Vulkan 1.4 via `bylaws/libadrenotools`)
- **ABI / API**: `arm64-v8a` only, `minSdk = 29` (Android 10+, memfd support for `libadrenotools`), `targetSdk = 34`
- **Compiler ISA target**: `-O2 -march=armv8.2-a+crypto+fp16`
- **Thermal / Input**: Active fan cooling (supports KGSL turbo clocks via `adrenotools_set_turbo(true)`), native physical gamepad, landscape 1080p display.

---

## 1. Prerequisites & Android NDK r27c Installation (WSL2)

### Fast Download Tip (Windows Host + WSL2 NAT)
Because WSL2 NAT does not inherit Windows localhost proxy settings, large downloads inside WSL2 can be slow (~180 KB/s), whereas Windows PowerShell `curl.exe` downloads at 3–12 MB/s. Download archives via Windows PowerShell into `third_party/` (gitignored), then run the WSL2 scripts:

```powershell
# PowerShell (Windows host)
curl.exe -L -C - --retry 3 `
  -o d:\BaiduNetdiskDownload\wushuang7\dw8-recomp\third_party\android-ndk-r27c-linux.zip `
  "https://dl.google.com/android/repository/android-ndk-r27c-linux.zip"
```

### Install NDK r27c into WSL2 `/opt/android-ndk/current`

```bash
# Inside WSL2
sudo tools/android/setup_android_ndk.sh
```

Verified installation on this workstation:
- **NDK Release**: `r27c` (`Pkg.Revision = 27.2.12479018`)
- **Install Path**: `/opt/android-ndk/android-ndk-r27c` (symlinked at `/opt/android-ndk/current`)
- **Profile Hook**: `/etc/profile.d/android-ndk.sh` (`ANDROID_NDK_HOME`, `ANDROID_NDK_ROOT`, toolchain `PATH`)
- **Compiler**: `aarch64-linux-android29-clang` — Android LLVM/Clang `18.0.3` (`Target: aarch64-unknown-linux-android29`)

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

> [!NOTE]
> Both K11MCH1 Adreno 740 packages name their Vulkan ICD `vulkan.ad07xx.so` inside `meta.json` (`"libraryName": "vulkan.ad07xx.so"`). `adreno_driver.cpp` parses `meta.json` automatically via NDK `zlib` and falls back to `libvulkan_freedreno.so` / `vulkan.ad07xx.so` / any `*.so` entry if a custom `.zip` omits `meta.json`.

---

## 3. ARM64 Cross-Compilation & Verification Benchmarks

### Step A: Cross-Compile All 31,709 Lifted Functions (`libdw8_lifted_arm64.a`)
Requires `generated/chunks/` (produced locally from your legally owned `Launch.exe` via `tools/lift/build_lifted.sh`):

```bash
# Inside WSL2 (16 parallel jobs, -O2 -march=armv8.2-a+crypto+fp16)
tools/android/build_android_arm64.sh
```

**Measured Workstation Benchmark (16 threads, WSL2 x86_64 host -> `aarch64-linux-android29`)**:

| Metric | Measured Result |
| :--- | :--- |
| Source files compiled | **75 / 75** (`dw8_chunk_000.c`..`dw8_chunk_073.c` + `dw8_lifted_table.c`, covering all **31,709** lifted functions) |
| Compiler flags | `-O2 -std=c11 -march=armv8.2-a+crypto+fp16 -Iruntime/core -Wno-unused-label -Wno-unused-variable -Wno-parentheses-equality` |
| Compile wall time (16 jobs) | **91.43 s** (`91,427 ms`) |
| Total time (compile + `llvm-ar` + `llvm-readelf`) | **92.73 s** (`92,732 ms`) |
| Errors / Warnings | **0 errors, 0 warnings** |
| Output archive | `build/android_arm64/libdw8_lifted_arm64.a` — **61,270,534 bytes (58.43 MiB)** |
| `llvm-readelf -h` verification | **75 / 75** verified `ELF64` / `Machine: AArch64` |

### Step B: Cross-Compile Full Android Native JNI Library & `libadrenotools` Hooks
You can verify the complete Android CMake native build directly from WSL2 without Android Studio:

```bash
REPO=/mnt/d/BaiduNetdiskDownload/wushuang7/dw8-recomp
NDK=/opt/android-ndk/current
BDIR=$REPO/build/android_arm64/cmake_arm64

cmake -G Ninja \
  -S "$REPO/android/app/src/main/cpp" \
  -B "$BDIR" \
  -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-29 \
  -DANDROID_STL=c++_shared \
  -DDW8_LINK_RUNTIME=ON \
  -DDW8_LINK_LIFTED_ARCHIVE=ON

cmake --build "$BDIR" -j 16
```

**Verified Native ARM64 Build Artifacts (`build/android_arm64/cmake_arm64/`)**:
- `libdw8recomp.so`: **55,144,240 bytes (52.59 MiB)** — `ELF64`, `DYN`, `Machine: AArch64`, **0 errors, 0 warnings**
  - Links `libdw8_lifted_arm64.a` (`g_dw8_lifted_funcs`, `g_dw8_lifted_count`), `libdw8_runtime.a` (1.1 MiB, all 14 runtime C/C++ shims), `libadrenotools.a` (301 KiB), `adreno_driver.cpp`, and `jni_bridge.cpp`.
  - Exports all 7 JNI methods (`nativeInitDriver`, `nativeVerifyAssets`, `nativeApplyConfig`, `nativeSetSurface`, `nativeStartGame`, `nativeStopGame`, `nativeGetRuntimeStatus`).
  - `NEEDED` libraries: strictly standard NDK API 29 libraries (`libandroid.so`, `liblog.so`, `libvulkan.so`, `libz.so`, `libdl.so`, `libm.so`, `libc++_shared.so`, `libc.so`).
- `libadrenotools` hook shared libraries (automatically packaged into `nativeLibraryDir` by Gradle):
  - `libhook_impl.so` (196 KiB)
  - `libmain_hook.so` (8.1 KiB)
  - `libgsl_alloc_hook.so` (7.8 KiB)
  - `libfile_redirect_hook.so` (6.7 KiB)

---

## 4. Android Studio / Gradle APK Build

1. Ensure `build/android_arm64/libdw8_lifted_arm64.a` has been generated via `tools/android/build_android_arm64.sh` and `third_party/libadrenotools` is cloned.
2. Open `android/` in Android Studio (AGP `8.5.2`, Kotlin `1.9.25`, CMake `3.22.1`, NDK `r27c` / `27.2.12479018`), or build from CLI once Android SDK + Gradle wrapper are configured:
   ```bash
   cd android
   ./gradlew assembleDebug    # or assembleRelease
   ```
3. Output APK: `android/app/build/outputs/apk/debug/app-debug.apk`.

### Critical `libadrenotools` Packaging & Runtime Invariants
- **`packaging.jniLibs.useLegacyPackaging = true`** in `android/app/build.gradle.kts` and **`android:extractNativeLibs="true"`** in `AndroidManifest.xml` are **mandatory**: `libadrenotools` loads `libhook_impl.so` and `libmain_hook.so` from `applicationInfo.nativeLibraryDir` using an isolated Android linker namespace.
- **Internal Storage Only for Extracted Driver `.so`**: `adreno_driver.cpp` extracts the selected Turnip `.zip` into `<filesDir>/turnip_driver/` (e.g. `/data/user/0/com.dw8recomp/files/turnip_driver/`), never `/sdcard`, because Android SELinux blocks `dlopen` from external storage.
- **Trailing Slash Normalization**: `libadrenotools` concatenates `customDriverDir + customDriverName` directly; `adreno_driver.cpp` guarantees trailing `/` on both `hookLibDir` and `customDriverDir`.
- **Phase 4 Graphics & Audio Switches**: `android/app/src/main/cpp/CMakeLists.txt` exposes `-DDW8_ENABLE_DXVK_NATIVE=ON` and `-DDW8_ENABLE_FAUDIO=ON` ready for Phase 4 DXVK-Native D3D9-over-Vulkan and FAudio XAudio2 integration.

---

## 5. Deploying & Testing on Retroid Pocket 6 (`adb`)

When your Retroid Pocket 6 arrives, enable **Developer Options → USB Debugging** and connect via USB-C:

### 1. Install the APK
```bash
adb devices
adb install -r android/app/build/outputs/apk/debug/app-debug.apk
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
- **Preset (`Setting`)**: `2: High` (or `1: Medium` for dense musou crowds during early Phase 4 DXVK bring-up)
- **Troubleshooting Env Vars** (selectable directly in `MainActivity.kt`):
  - If tile/binning artifacts occur in D3D9 render targets: set `TU_DEBUG=sysmem` (or `TU_DEBUG=gmem`)
  - If Vulkan semaphore hangs occur under DXVK-Native: enable `DXVK_DISABLE_TIMELINE_SEMAPHORES=1`
  - For live frametime/GPU profiling: set `DXVK_HUD=fps,frametimes,gpuload`
