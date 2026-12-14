#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
cd "$(dirname "$0")/.."
scripts/build_memoman_lab.sh
exec build/memoman-lab/memoman_lab
