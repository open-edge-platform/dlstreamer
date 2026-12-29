#!/bin/bash
# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT_DIR="${POINTPILLARS_DATA_DIR:-${SCRIPT_DIR}/pointpillars_demo_data}"
# The demo data was removed in openvino_contrib 3484ce51; take it from its parent.
DATA_URL="https://raw.githubusercontent.com/openvinotoolkit/openvino_contrib/e6e0b9f918d4e4059dbb76ae35704c0c4bf7a117/modules/3d/pointPillars/pointpillars/dataset/demo_data/test"
FILES=(000002.bin 000002.png 000002.txt)

if [[ "${1:-}" == "-h" || "${1:-}" == "--help" ]]; then
  cat <<'EOF'
Usage:
  ./g3dinference_prepare_data.sh

Downloads the KITTI demo frame 000002.{bin,png,txt} into pointpillars_demo_data/. See README.md.

Environment:
  POINTPILLARS_DATA_DIR  Output directory (default: pointpillars_demo_data next to this script)
EOF
  exit 0
fi

log() {
  printf '[g3dinference-prepare-data] %s\n' "$*"
}

fail() {
  printf '[g3dinference-prepare-data] ERROR: %s\n' "$*" >&2
  exit 1
}

if [[ -d "${OUT_DIR}" && -n "$(ls -A "${OUT_DIR}")" ]]; then
  log "${OUT_DIR} is already prepared; remove it to prepare it again"
  exit 0
fi

command -v curl >/dev/null 2>&1 || fail "Required command not found: curl"

mkdir -p "$(dirname "${OUT_DIR}")"
WORK_DIR="$(mktemp -d "$(dirname "${OUT_DIR}")/.pointpillars_demo_data.XXXXXX")"
trap 'rm -rf "${WORK_DIR}"' EXIT

mkdir "${WORK_DIR}/data"
for file in "${FILES[@]}"; do
  log "Downloading ${file}"
  curl -fL --retry 3 -o "${WORK_DIR}/data/${file}" "${DATA_URL}/${file}"
done
rmdir "${OUT_DIR}" 2>/dev/null || true
mv "${WORK_DIR}/data" "${OUT_DIR}"

log "Prepared ${OUT_DIR}"
