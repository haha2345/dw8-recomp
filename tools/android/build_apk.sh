#!/usr/bin/env bash
# tools/android/build_apk.sh
#
# End-to-end reproducible Android ARM64 debug APK builder for dw8-recomp
# (Retroid Pocket 6: Snapdragon 8 Gen 2 / Adreno 740 / arm64-v8a / API 29+).
#
# Pipeline (100% offline once SDK 34 + NDK r27c + Kotlin compiler JAR are installed):
#   1. Ensures ARM64 SDL2, FAudio, dxvk-native, and libdw8_lifted_arm64.a exist.
#   2. Builds full-backend libdw8recomp.so + 4 libadrenotools hook .so libraries via NDK CMake+Ninja.
#   3. Compiles Android resources & AndroidManifest.xml via aapt2 (build-tools 34.0.0).
#   4. Compiles MainActivity.kt via Kotlin JVM compiler (K2JVMCompiler) against android-34/android.jar.
#   5. Dexes app bytecode + kotlin-stdlib via d8 (--min-api 29) -> classes.dex.
#   6. Packages classes.dex + all 8 arm64-v8a .so libs, runs zipalign -p 4, signs via apksigner.
#   7. Verifies APK structure (unzip -l), manifest badging (aapt2), and signatures (apksigner verify).
#
# Output:
#   build/android_arm64/dw8-recomp-rp6.apk (when DW8_BUILD_TYPE=release, default)
#   build/android_arm64/dw8-recomp-rp6-debug.apk (alias/debug)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

NDK_HOME="${ANDROID_NDK_HOME:-/opt/android-ndk/current}"
SDK_HOME="${ANDROID_HOME:-$HOME/android-sdk}"
GRADLE_HOME="${GRADLE_HOME:-$HOME/gradle-8.7}"

if [[ -d /usr/lib/jvm/java-21-openjdk-amd64 ]]; then
    export JAVA_HOME="${JAVA_HOME_21:-/usr/lib/jvm/java-21-openjdk-amd64}"
fi
export ANDROID_HOME="$SDK_HOME"
export ANDROID_SDK_ROOT="$SDK_HOME"
export PATH="$JAVA_HOME/bin:$SDK_HOME/build-tools/34.0.0:$PATH"

BUILD_TOOLS="$SDK_HOME/build-tools/34.0.0"
ANDROID_JAR="$SDK_HOME/platforms/android-34/android.jar"
AAPT2="$BUILD_TOOLS/aapt2"
D8="$BUILD_TOOLS/d8"
ZIPALIGN="$BUILD_TOOLS/zipalign"
APKSIGNER="$BUILD_TOOLS/apksigner"

KOTLIN_COMPILER_JAR="$(ls "$GRADLE_HOME"/lib/kotlin-compiler-embeddable-*.jar 2>/dev/null | head -n 1 || true)"
KOTLIN_STDLIB_JAR="$(ls "$GRADLE_HOME"/lib/kotlin-stdlib-*.jar 2>/dev/null | grep -v -E 'jdk7|jdk8' | head -n 1 || true)"

BUILD_ROOT="$REPO_ROOT/build/android_arm64"
CMAKE_DIR="$BUILD_ROOT/cmake_arm64"
APK_WORK="$BUILD_ROOT/apk_work"
BUILD_TYPE="${DW8_BUILD_TYPE:-release}"
ENABLE_THINLTO="${DW8_ENABLE_THINLTO:-1}"
if [[ "$BUILD_TYPE" == "release" ]]; then
    OUT_APK="$BUILD_ROOT/dw8-recomp-rp6.apk"
    CMAKE_BUILD_TYPE="Release"
else
    OUT_APK="$BUILD_ROOT/dw8-recomp-rp6-debug.apk"
    CMAKE_BUILD_TYPE="RelWithDebInfo"
fi
JOBS="${DW8_JOBS:-16}"

for req in "$AAPT2" "$D8" "$ZIPALIGN" "$APKSIGNER" "$ANDROID_JAR"; do
    if [[ ! -e "$req" ]]; then
        echo "[ERR] Required Android SDK tool/file missing: $req"
        exit 1
    fi
done
if [[ -z "$KOTLIN_COMPILER_JAR" || -z "$KOTLIN_STDLIB_JAR" ]]; then
    echo "[ERR] Kotlin compiler / stdlib JARs not found under $GRADLE_HOME/lib"
    exit 1
fi

echo "=== dw8-recomp Android ARM64 Full-Stack APK Build ==="
echo "JAVA_HOME:    $JAVA_HOME"
echo "ANDROID_HOME: $SDK_HOME"
echo "NDK_HOME:     $NDK_HOME"
echo "Kotlin JAR:   $(basename "$KOTLIN_COMPILER_JAR")"
echo ""

# 1. Ensure prebuilt ARM64 dependencies exist
if [[ ! -f "$BUILD_ROOT/sdl2/lib/libSDL2.so" ]]; then
    "$SCRIPT_DIR/build_sdl2_arm64.sh"
fi
if [[ ! -f "$BUILD_ROOT/faudio/libFAudio.a" ]]; then
    "$SCRIPT_DIR/build_faudio_arm64.sh"
fi
if [[ ! -f "$BUILD_ROOT/dxvk/lib/libdxvk_d3d9.so" ]]; then
    "$SCRIPT_DIR/build_dxvk_arm64.sh"
fi
if [[ ! -f "$BUILD_ROOT/libdw8_lifted_arm64.a" ]]; then
    "$SCRIPT_DIR/build_android_arm64.sh"
fi
if [[ ! -f "$BUILD_ROOT/ffmpeg/lib/libavcodec.a" ]]; then
    "$SCRIPT_DIR/build_ffmpeg_arm64.sh"
fi

# 2. Build full-backend libdw8recomp.so + 4 libadrenotools hook .so libraries
echo "[1/6] Building full-backend libdw8recomp.so (DXVK-Native + FAudio + SDL2 + FFmpeg + libadrenotools, type=$CMAKE_BUILD_TYPE, thinlto=$ENABLE_THINLTO)..."
cmake -G Ninja \
    -S "$REPO_ROOT/android/app/src/main/cpp" \
    -B "$CMAKE_DIR" \
    -DCMAKE_TOOLCHAIN_FILE="$NDK_HOME/build/cmake/android.toolchain.cmake" \
    -DCMAKE_BUILD_TYPE="$CMAKE_BUILD_TYPE" \
    -DANDROID_ABI=arm64-v8a \
    -DANDROID_PLATFORM=android-29 \
    -DANDROID_STL=c++_shared \
    -DDW8_LINK_RUNTIME=ON \
    -DDW8_LINK_LIFTED_ARCHIVE=ON \
    -DDW8_ENABLE_SDL2=ON \
    -DDW8_ENABLE_FAUDIO=ON \
    -DDW8_ENABLE_DXVK_NATIVE=ON \
    -DDW8_ENABLE_FFMPEG=ON \
    -DDW8_ENABLE_THINLTO="$ENABLE_THINLTO"

cmake --build "$CMAKE_DIR" -j "$JOBS"

# 3. Compile Android resources and link manifest via aapt2
echo "[2/6] Compiling resources & AndroidManifest.xml with aapt2..."
rm -rf "$APK_WORK"
mkdir -p "$APK_WORK/res_flat" "$APK_WORK/gen_java" "$APK_WORK/classes" "$APK_WORK/dex" "$APK_WORK/stage/lib/arm64-v8a"

# Stage AndroidManifest.xml with explicit package="com.dw8recomp" for standalone aapt2 link
python3 - "$REPO_ROOT/android/app/src/main/AndroidManifest.xml" "$APK_WORK/AndroidManifest.xml" <<'PY'
import sys
from pathlib import Path
src, dst = Path(sys.argv[1]), Path(sys.argv[2])
text = src.read_text(encoding="utf-8")
if 'package="' not in text:
    text = text.replace('<manifest ', '<manifest package="com.dw8recomp" ', 1)
dst.write_text(text, encoding="utf-8")
PY

"$AAPT2" compile --dir "$REPO_ROOT/android/app/src/main/res" -o "$APK_WORK/res_flat/resources.zip"
"$AAPT2" link \
    -I "$ANDROID_JAR" \
    --manifest "$APK_WORK/AndroidManifest.xml" \
    --min-sdk-version 29 \
    --target-sdk-version 34 \
    --version-code 1 \
    --version-name "0.2.0-rp6" \
    --java "$APK_WORK/gen_java" \
    --auto-add-overlay \
    -o "$APK_WORK/base.apk" \
    "$APK_WORK/res_flat/resources.zip"

# 4. Compile R.java (javac) and MainActivity.kt (Kotlin JVM compiler)
echo "[3/6] Compiling MainActivity.kt (Kotlin -> JVM 17 bytecode)..."
R_FILES="$(find "$APK_WORK/gen_java" -name '*.java' || true)"
if [[ -n "$R_FILES" ]]; then
    javac --release 17 -classpath "$ANDROID_JAR" -d "$APK_WORK/classes" $R_FILES
fi

"$JAVA_HOME/bin/java" -Xmx2048m \
    -cp "$GRADLE_HOME/lib/*" \
    org.jetbrains.kotlin.cli.jvm.K2JVMCompiler \
    -no-stdlib \
    -jvm-target 17 \
    -classpath "$ANDROID_JAR:$KOTLIN_STDLIB_JAR:$APK_WORK/classes" \
    -d "$APK_WORK/classes" \
    "$REPO_ROOT/android/app/src/main/java/com/dw8recomp/MainActivity.kt"

# 5. Dex compiled classes + kotlin-stdlib via d8
echo "[4/6] Dexing app classes + kotlin-stdlib with d8 (--min-api 29)..."
CLASS_FILES=()
while IFS= read -r -d '' f; do
    CLASS_FILES+=("$f")
done < <(find "$APK_WORK/classes" -name '*.class' -print0)

if [[ "$BUILD_TYPE" == "release" ]]; then
    "$D8" --release --min-api 29 \
        --lib "$ANDROID_JAR" \
        --output "$APK_WORK/dex" \
        "${CLASS_FILES[@]}" \
        "$KOTLIN_STDLIB_JAR"
else
    "$D8" --debug --min-api 29 \
        --lib "$ANDROID_JAR" \
        --output "$APK_WORK/dex" \
        "${CLASS_FILES[@]}" \
        "$KOTLIN_STDLIB_JAR"
fi

# 6. Package classes.dex + all 8 arm64-v8a .so libs, zipalign, and sign
echo "[5/6] Packaging 8 arm64-v8a shared libraries + classes.dex, zipaligning, and signing..."
LIBCPP_SHARED="$NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so"
ABI_DIR="$APK_WORK/stage/lib/arm64-v8a"

cp -f "$CMAKE_DIR/libdw8recomp.so"                                  "$ABI_DIR/"
cp -f "$BUILD_ROOT/dxvk/lib/libdxvk_d3d9.so"                        "$ABI_DIR/"
cp -f "$BUILD_ROOT/sdl2/lib/libSDL2.so"                             "$ABI_DIR/"
cp -f "$LIBCPP_SHARED"                                              "$ABI_DIR/"
cp -f "$CMAKE_DIR/libadrenotools/src/hook/libhook_impl.so"          "$ABI_DIR/"
cp -f "$CMAKE_DIR/libadrenotools/src/hook/libmain_hook.so"          "$ABI_DIR/"
cp -f "$CMAKE_DIR/libadrenotools/src/hook/libgsl_alloc_hook.so"     "$ABI_DIR/"
cp -f "$CMAKE_DIR/libadrenotools/src/hook/libfile_redirect_hook.so" "$ABI_DIR/"

STRIP_BIN="$NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip"
if [[ "$BUILD_TYPE" == "release" && -x "$STRIP_BIN" ]]; then
    echo "    Stripping unneeded symbols from arm64-v8a .so libs..."
    "$STRIP_BIN" --strip-unneeded "$ABI_DIR"/*.so
fi

python3 - "$APK_WORK/base.apk" "$APK_WORK/dex" "$ABI_DIR" "$REPO_ROOT/android/drivers" "$APK_WORK/unaligned.apk" <<'PY'
import sys, zipfile
from pathlib import Path

base_apk    = Path(sys.argv[1])
dex_dir     = Path(sys.argv[2])
abi_dir     = Path(sys.argv[3])
drivers_dir = Path(sys.argv[4])
out_apk     = Path(sys.argv[5])

with zipfile.ZipFile(base_apk, "r") as zin, \
     zipfile.ZipFile(out_apk, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zout:
    for item in zin.infolist():
        data = zin.read(item.filename)
        # Preserve uncompressed storage for resources.arsc (required on Android 11+ / R+)
        if item.filename == "resources.arsc":
            zi = zipfile.ZipInfo(item.filename)
            zi.compress_type = zipfile.ZIP_STORED
            zout.writestr(zi, data)
        else:
            zout.writestr(item, data)

    for dex in sorted(dex_dir.glob("*.dex")):
        zout.write(dex, dex.name, compress_type=zipfile.ZIP_DEFLATED)

    # android:extractNativeLibs="true" is set for libadrenotools nativeLibraryDir hooks,
    # so compressed arm64-v8a .so libs are cleanly extracted at install time.
    for so in sorted(abi_dir.glob("*.so")):
        zout.write(so, f"lib/arm64-v8a/{so.name}", compress_type=zipfile.ZIP_DEFLATED)

    # Bundle pre-verified Adreno 740 Mesa Turnip driver zips into assets/drivers/
    # (stored uncompressed since they are already zip archives).
    if drivers_dir.is_dir():
        for drv_zip in sorted(drivers_dir.glob("*.zip")):
            zout.write(drv_zip, f"assets/drivers/{drv_zip.name}", compress_type=zipfile.ZIP_STORED)
PY

"$ZIPALIGN" -f -p 4 "$APK_WORK/unaligned.apk" "$APK_WORK/aligned.apk"

if [[ "$BUILD_TYPE" == "release" ]]; then
    KEYSTORE="${DW8_KEYSTORE_PATH:-$REPO_ROOT/android/keystore/dw8_rp6_release.jks}"
    KEY_ALIAS="${DW8_KEY_ALIAS:-dw8rp6}"
    KEYSTORE_PASS="${DW8_KEYSTORE_PASS:-dw8recomp_rp6_release}"
    KEY_PASS="${DW8_KEY_PASS:-$KEYSTORE_PASS}"
    mkdir -p "$(dirname "$KEYSTORE")"
    if [[ ! -f "$KEYSTORE" ]]; then
        echo "    Generating persistent release keystore at $KEYSTORE..."
        "$JAVA_HOME/bin/keytool" -genkeypair -v \
            -keystore "$KEYSTORE" \
            -storepass "$KEYSTORE_PASS" \
            -alias "$KEY_ALIAS" \
            -keypass "$KEY_PASS" \
            -keyalg RSA \
            -keysize 2048 \
            -validity 10000 \
            -dname "CN=DW8-Recomp RP6,O=DW8Recomp,C=US"
    fi
else
    KEYSTORE="$HOME/.android/debug.keystore"
    KEY_ALIAS="androiddebugkey"
    KEYSTORE_PASS="android"
    KEY_PASS="android"
    mkdir -p "$(dirname "$KEYSTORE")"
    if [[ ! -f "$KEYSTORE" ]]; then
        "$JAVA_HOME/bin/keytool" -genkeypair -v \
            -keystore "$KEYSTORE" \
            -storepass "$KEYSTORE_PASS" \
            -alias "$KEY_ALIAS" \
            -keypass "$KEY_PASS" \
            -keyalg RSA \
            -keysize 2048 \
            -validity 10000 \
            -dname "CN=DW8-Recomp Debug,O=Android,C=US"
    fi
fi

"$APKSIGNER" sign \
    --ks "$KEYSTORE" \
    --ks-key-alias "$KEY_ALIAS" \
    --ks-pass "pass:$KEYSTORE_PASS" \
    --key-pass "pass:$KEY_PASS" \
    --v1-signing-enabled true \
    --v2-signing-enabled true \
    --v3-signing-enabled true \
    --out "$OUT_APK" \
    "$APK_WORK/aligned.apk"

# 7. Verify APK contents and signatures
echo ""
echo "[6/6] Verifying $OUT_APK..."
REQUIRED_ENTRIES=(
    "AndroidManifest.xml"
    "classes.dex"
    "lib/arm64-v8a/libdw8recomp.so"
    "lib/arm64-v8a/libdxvk_d3d9.so"
    "lib/arm64-v8a/libSDL2.so"
    "lib/arm64-v8a/libc++_shared.so"
    "lib/arm64-v8a/libhook_impl.so"
    "lib/arm64-v8a/libmain_hook.so"
    "lib/arm64-v8a/libgsl_alloc_hook.so"
    "lib/arm64-v8a/libfile_redirect_hook.so"
    "assets/drivers/Turnip_v25.3.0_R11.zip"
    "assets/drivers/Turnip_v26.0.0_R8.zip"
)

APK_LIST="$(unzip -l "$OUT_APK")"
for entry in "${REQUIRED_ENTRIES[@]}"; do
    if ! printf '%s\n' "$APK_LIST" | grep -q "[[:space:]]${entry}$"; then
        echo "[ERR] Missing expected APK entry: $entry"
        exit 1
    fi
done

echo "--- Verified APK core & native entries ---"
printf '%s\n' "$APK_LIST" | grep -E "AndroidManifest\.xml|resources\.arsc|classes[0-9]*\.dex|lib/arm64-v8a/|assets/drivers/"

echo ""
echo "--- aapt2 dump badging ---"
BADGING="$("$AAPT2" dump badging "$OUT_APK")"
printf '%s\n' "$BADGING" | head -n 15

echo ""
echo "--- apksigner verify ---"
"$APKSIGNER" verify --verbose "$OUT_APK"

echo ""
if [[ "$BUILD_TYPE" == "release" ]]; then
    cp -f "$OUT_APK" "$BUILD_ROOT/dw8-recomp-rp6-debug.apk"
    echo "[OK] Built and verified installable release APK:"
else
    echo "[OK] Built and verified installable debug APK:"
fi
ls -lh "$OUT_APK"
stat -c "     Exact size: %s bytes" "$OUT_APK"
