#!/usr/bin/env bash
# tools/sim/run_y700_full_matrix.sh
#
# Entrypoint for the parallel Y700 Gen 5 (SM8850P / Adreno 840 Vulkan 1.4.295)
# simulation matrix (12 categories / 38 sub-scenarios, Wave 1 cold harvest ->
# cache merge -> Wave 2 warm zero-miss verification -> visual/audio/power audit).
#
# Usage:
#   ./tools/sim/run_y700_full_matrix.sh [--workers 6] [--dry-run] [--game-dir DIR]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
exec python3 "${SCRIPT_DIR}/run_y700_parallel_matrix.py" "$@"
