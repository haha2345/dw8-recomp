#!/usr/bin/env bash
# tests/acceptance/run_acceptance.sh
#
# Real empirical baseline & memory/ABI acceptance runner for dw8-recomp.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

OVERALL_RC=0

echo "[1/3] Running documentation & anti-entropy budget gate..."
python3 "${REPO_ROOT}/tools/docs/check_docs_links.py" --self-test || OVERALL_RC=1
python3 "${REPO_ROOT}/tools/docs/check_docs_links.py" || OVERALL_RC=1

echo "[2/3] Building host runtime & test_challenger_abi_mem..."
bash "${REPO_ROOT}/host_pc/build_host.sh" || OVERALL_RC=1
make -C "${SCRIPT_DIR}" clean all || OVERALL_RC=1
"${REPO_ROOT}/build/acceptance/test_challenger_abi_mem" || OVERALL_RC=1

echo "[3/3] Running golden PSNR self-test..."
python3 "${SCRIPT_DIR}/verify_golden_psnr.py" --self-test || OVERALL_RC=1

if [[ "${OVERALL_RC}" -eq 0 ]]; then
    echo "=== ACCEPTANCE SUITE PASSED ==="
else
    echo "=== ACCEPTANCE SUITE FAILED ===" >&2
fi
exit "${OVERALL_RC}"
