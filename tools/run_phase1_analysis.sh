#!/usr/bin/env bash
set -euo pipefail

REPO_DIR="/mnt/d/BaiduNetdiskDownload/wushuang7/dw8-recomp"
GAME_DIR="/mnt/d/BaiduNetdiskDownload/wushuang7/DW8"
GHIDRA_PROJ="/tmp/dw8_ghidra_proj"
OUT_DIR="$REPO_DIR/analysis"

export GHIDRA_INSTALL_DIR=/opt/ghidra/current
export JAVA_HOME=/usr/lib/jvm/java-25-openjdk-amd64
export PATH="$JAVA_HOME/bin:$GHIDRA_INSTALL_DIR/support:$PATH"

echo "=== [1/4] Ensuring Python venv with capstone + pefile ==="
if [[ ! -d /opt/dw8-venv ]]; then
    python3 -m venv /opt/dw8-venv
    /opt/dw8-venv/bin/pip install -q --upgrade pip capstone pefile
fi

echo "=== [2/4] Verifying DW8 assets (BYOG check) ==="
/opt/dw8-venv/bin/python "$REPO_DIR/tools/asset_check/verify_dw8_assets.py" "$GAME_DIR"

echo "=== [3/4] Running Ghidra Headless analysis on Launch.exe ==="
mkdir -p "$GHIDRA_PROJ" "$OUT_DIR"
if [[ -d "$GHIDRA_PROJ/dw8.rep" ]]; then
    echo "Reusing existing Ghidra project at $GHIDRA_PROJ/dw8.gpr"
    "$GHIDRA_INSTALL_DIR/support/analyzeHeadless" "$GHIDRA_PROJ" dw8 \
        -process Launch.exe \
        -noanalysis \
        -scriptPath "$REPO_DIR/tools" \
        -postScript GhidraExportDW8.java "$OUT_DIR"
else
    "$GHIDRA_INSTALL_DIR/support/analyzeHeadless" "$GHIDRA_PROJ" dw8 \
        -import "$GAME_DIR/Launch.exe" \
        -scriptPath "$REPO_DIR/tools" \
        -postScript GhidraExportDW8.java "$OUT_DIR"
fi

echo "=== [4/4] Running pcrecomp lift32_cpu.py PoC on Launch.exe ==="
mkdir -p "$REPO_DIR/generated"
/opt/dw8-venv/bin/python "$REPO_DIR/third_party/pcrecomp/tools/lift/lift32_cpu.py" \
    "$GAME_DIR/Launch.exe" \
    "$OUT_DIR/Launch_funcs.txt" \
    "$REPO_DIR/generated/dw8_lifted_poc.c" 2>&1 | tee "$OUT_DIR/lift_poc_log.txt" || true

echo "=== Summary ==="
if [[ -f "$REPO_DIR/generated/dw8_lifted_poc.c" ]]; then
    wc -l "$REPO_DIR/generated/dw8_lifted_poc.c"
    echo "RECOMP_TODO / UNIMPL count:"
    grep -c -E "TODO|UNIMPL|unsupported" "$REPO_DIR/generated/dw8_lifted_poc.c" || true
fi
