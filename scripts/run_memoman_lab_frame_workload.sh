#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
cd "$(dirname "$0")/.."
scripts/build_memoman_lab.sh
if [[ -n "${SEED:-}" ]]; then
  exec build/memoman-lab/memoman_lab_frame_workload --seed "$SEED" \
    --backend-order "${BACKEND_ORDER:-0}"
fi
exec build/memoman-lab/memoman_lab_frame_workload --backend-order "${BACKEND_ORDER:-0}"
