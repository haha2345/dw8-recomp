#!/usr/bin/env bash
# tools/android/run_kotlin_jvm_tests.sh
#
# 100% offline Kotlin JVM unit test runner using local Java 21 + Gradle 8.7
# embedded K2JVMCompiler + Android SDK 36 android.jar.
# Zero Maven/Gradle/HTTPS downloads required.
set -euo pipefail

export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:${PATH}"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

JAVA_BIN="${JAVA_BIN:-/usr/lib/jvm/java-21-openjdk-amd64/bin/java}"
GRADLE_LIB="${GRADLE_LIB:-${HOME}/gradle-8.7/lib}"
ANDROID_JAR="${ANDROID_JAR:-${HOME}/android-sdk/platforms/android-36/android.jar}"
OUT_DIR="${DW8_KOTLIN_TEST_OUT:-${REPO_ROOT}/build/wave1_wpa3/kotlin_tests}"

if [[ ! -x "${JAVA_BIN}" ]]; then
    echo "[kotlin-jvm-tests] ERROR: Java binary not found: ${JAVA_BIN}" >&2
    exit 2
fi
if [[ ! -f "${GRADLE_LIB}/kotlin-compiler-embeddable-1.9.22.jar" ]]; then
    echo "[kotlin-jvm-tests] ERROR: Kotlin compiler JAR not found in ${GRADLE_LIB}" >&2
    exit 2
fi
if [[ ! -f "${ANDROID_JAR}" ]]; then
    echo "[kotlin-jvm-tests] ERROR: android.jar not found: ${ANDROID_JAR}" >&2
    exit 2
fi

KOTLINC_CP="${GRADLE_LIB}/*"
STDLIB_JAR="${GRADLE_LIB}/kotlin-stdlib-1.9.22.jar"
SRC_DIR="${REPO_ROOT}/android/app/src/main/java/com/dw8recomp"
TEST_DIR="${REPO_ROOT}/tests/kotlin"

SRC_FILES=()
# Always include AudioFocusController.kt and auto-detect other pure core modules if present
for candidate in \
    "${SRC_DIR}/AudioFocusController.kt" \
    "${SRC_DIR}/AtomicFileUtil.kt" \
    "${SRC_DIR}/SaveBackupManager.kt" \
    "${SRC_DIR}/DiagnosticsExporter.kt" \
    "${SRC_DIR}/DisplayModePolicy.kt" \
    "${SRC_DIR}/PowerPolicy.kt" \
    "${SRC_DIR}/TrimPolicy.kt" \
    "${SRC_DIR}/TouchLayoutMath.kt" \
    "${SRC_DIR}/RumbleRouter.kt"; do
    if [[ -f "${candidate}" ]]; then
        SRC_FILES+=("${candidate}")
    fi
done

TEST_FILES=()
while IFS= read -r tf; do
    TEST_FILES+=("${tf}")
done < <(find "${TEST_DIR}" -maxdepth 2 -name '*.kt' -type f | sort)

if [[ ${#SRC_FILES[@]} -eq 0 ]]; then
    echo "[kotlin-jvm-tests] ERROR: no Kotlin source modules found in ${SRC_DIR}" >&2
    exit 2
fi
if [[ ${#TEST_FILES[@]} -eq 0 ]]; then
    echo "[kotlin-jvm-tests] ERROR: no Kotlin test files found in ${TEST_DIR}" >&2
    exit 2
fi

rm -rf "${OUT_DIR}"
mkdir -p "${OUT_DIR}/classes"

echo "[kotlin-jvm-tests] Compiling ${#SRC_FILES[@]} module(s) + ${#TEST_FILES[@]} test file(s) offline..."
for f in "${SRC_FILES[@]}" "${TEST_FILES[@]}"; do
    echo "  + ${f#${REPO_ROOT}/}"
done

"${JAVA_BIN}" -cp "${KOTLINC_CP}" org.jetbrains.kotlin.cli.jvm.K2JVMCompiler \
    -no-stdlib \
    -jvm-target 17 \
    -cp "${STDLIB_JAR}:${ANDROID_JAR}" \
    -d "${OUT_DIR}/classes" \
    "${SRC_FILES[@]}" "${TEST_FILES[@]}"

echo "[kotlin-jvm-tests] Running JVM test suites..."
PASS_COUNT=0
for tf in "${TEST_FILES[@]}"; do
    base="$(basename "${tf}" .kt)"
    pkg="$(grep -E '^\s*package\s+' "${tf}" | head -n 1 | awk '{print $2}' || true)"
    main_cls="${base}Kt"
    if [[ -n "${pkg}" ]]; then
        main_cls="${pkg}.${main_cls}"
    fi
    echo "[kotlin-jvm-tests] -> ${main_cls}"
    "${JAVA_BIN}" -cp "${OUT_DIR}/classes:${STDLIB_JAR}:${ANDROID_JAR}" "${main_cls}"
    PASS_COUNT=$((PASS_COUNT + 1))
done

echo "[kotlin-jvm-tests] ALL PASS (${PASS_COUNT} suite(s), 100% offline)"
