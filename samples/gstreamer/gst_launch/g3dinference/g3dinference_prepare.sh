#!/bin/bash
# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DLSTREAMER_ROOT="$(cd "${SCRIPT_DIR}/../../../.." && pwd)"
POINTPILLARS_CACHE_DIR="${POINTPILLARS_CACHE_DIR:-${SCRIPT_DIR}/.pointpillars}"
DATA_DIR="${POINTPILLARS_CACHE_DIR}/data"
CONFIG_DIR="${POINTPILLARS_CACHE_DIR}/config"
DEFAULT_MODELS_PATH="${DLSTREAMER_ROOT}/../models"
MODELS_PATH="${MODELS_PATH:-${DEFAULT_MODELS_PATH}}"
POINTPILLARS_MODEL_DIR="${POINTPILLARS_MODEL_DIR:-${MODELS_PATH}/public/pointpillars/FP16}"
POINTPILLARS_EXTENSION_LIB="${POINTPILLARS_EXTENSION_LIB:-}"
POINTPILLARS_DATA_DIR="${POINTPILLARS_DATA_DIR:-}"
POINTPILLARS_MODEL_FILES=(
  "pointpillars_ov_nn.bin"
  "pointpillars_ov_nn.xml"
  "pointpillars_ov_pillar_layer.xml"
  "pointpillars_ov_postproc.xml"
)

if [[ "${1:-}" == "-h" || "${1:-}" == "--help" ]]; then
  cat <<'EOF'
Usage:
  POINTPILLARS_EXTENSION_LIB=/path/to/libov_pointpillars_extensions.so ./g3dinference_prepare.sh

This script writes the pointpillars_ov_config.json used by g3dinference from PointPillars
assets you provide. It does not download or build anything.

Environment:
  POINTPILLARS_EXTENSION_LIB  Required. Path to libov_pointpillars_extensions.so
  POINTPILLARS_MODEL_DIR      Directory with pointpillars_ov_pillar_layer.xml, pointpillars_ov_nn.xml,
                              pointpillars_ov_nn.bin and pointpillars_ov_postproc.xml.
                              Default: MODELS_PATH/public/pointpillars/FP16
  POINTPILLARS_DATA_DIR       Optional. Directory with the sample frame (000002.bin, and 000002.png and
                              000002.txt for the g3dobjectfuser sample); its files are copied to the cache
  MODELS_PATH                 Model root. Default: ../models next to the dlstreamer repo
  POINTPILLARS_CACHE_DIR      Output directory for the config and the copied sample data
EOF
  exit 0
fi

log() {
  printf '[g3dinference-prepare] %s\n' "$*"
}

fail() {
  printf '[g3dinference-prepare] ERROR: %s\n' "$*" >&2
  exit 1
}

check_model_files() {
  local file_name
  for file_name in "${POINTPILLARS_MODEL_FILES[@]}"; do
    [[ -f "${POINTPILLARS_MODEL_DIR}/${file_name}" ]] ||
      fail "PointPillars model file not found: ${POINTPILLARS_MODEL_DIR}/${file_name}. Set POINTPILLARS_MODEL_DIR to the directory with the PointPillars IR files."
  done
  POINTPILLARS_MODEL_DIR="$(realpath "${POINTPILLARS_MODEL_DIR}")"
}

check_extension_lib() {
  [[ -n "${POINTPILLARS_EXTENSION_LIB}" ]] ||
    fail "POINTPILLARS_EXTENSION_LIB is not set. Set it to the path of libov_pointpillars_extensions.so."
  [[ -f "${POINTPILLARS_EXTENSION_LIB}" ]] ||
    fail "PointPillars extension library not found: ${POINTPILLARS_EXTENSION_LIB}"
  POINTPILLARS_EXTENSION_LIB="$(realpath "${POINTPILLARS_EXTENSION_LIB}")"
}

copy_sample_data() {
  [[ -n "${POINTPILLARS_DATA_DIR}" ]] || return 0
  [[ -d "${POINTPILLARS_DATA_DIR}" ]] || fail "PointPillars sample data directory not found: ${POINTPILLARS_DATA_DIR}"

  mkdir -p "${DATA_DIR}"
  log "Copying sample data from ${POINTPILLARS_DATA_DIR}"
  cp -f "${POINTPILLARS_DATA_DIR}"/* "${DATA_DIR}/"
}

write_config() {
  mkdir -p "${CONFIG_DIR}"
  local pointpillars_config="${CONFIG_DIR}/pointpillars_ov_config.json"

  cat > "${pointpillars_config}" <<EOF
{
  "voxel_params": {
    "voxel_size": [0.16, 0.16, 4],
    "point_cloud_range": [0, -39.68, -3, 69.12, 39.68, 1],
    "max_num_points": 32,
    "max_voxels": 16000
  },
  "extension_lib": "${POINTPILLARS_EXTENSION_LIB}",
  "voxel_model": "${POINTPILLARS_MODEL_DIR}/pointpillars_ov_pillar_layer.xml",
  "nn_model": "${POINTPILLARS_MODEL_DIR}/pointpillars_ov_nn.xml",
  "postproc_model": "${POINTPILLARS_MODEL_DIR}/pointpillars_ov_postproc.xml"
}
EOF

  log "Prepared PointPillars config"
  log "  models: ${POINTPILLARS_MODEL_DIR}"
  log "  extension: ${POINTPILLARS_EXTENSION_LIB}"
  log "  config: ${pointpillars_config}"
  if [[ -n "${POINTPILLARS_DATA_DIR}" ]]; then
    log "  data: ${DATA_DIR}"
  fi
}

check_model_files
check_extension_lib
copy_sample_data
write_config