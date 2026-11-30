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
POINTPILLARS_MODEL_FILES=(
  "pointpillars_ov_nn.bin"
  "pointpillars_ov_nn.xml"
  "pointpillars_ov_pillar_layer.xml"
  "pointpillars_ov_postproc.xml"
)

if [[ "${1:-}" == "-h" || "${1:-}" == "--help" ]]; then
  cat <<'EOF'
Usage:
  ./g3dinference_prepare.sh

This script prepares assets required by g3dinference:
  - sample point cloud data
  - libov_pointpillars_extensions.so
  - pointpillars_ov_config.json with absolute paths

The PointPillars IR files (pointpillars_ov_pillar_layer.xml, pointpillars_ov_nn.xml,
pointpillars_ov_postproc.xml and pointpillars_ov_nn.bin) and the sources (ov_extensions/, demo_data/)
are not downloaded; they must already be present under MODELS_PATH/public/pointpillars:
  FP16/             IR files
  ov_extensions/    extension sources with build.sh
  demo_data/        000002.bin, 000002.png, 000002.txt

Environment:
  MODELS_PATH               Model root. Default: ../models next to the dlstreamer repo
  POINTPILLARS_ROOT         Directory with ov_extensions/ and demo_data/. Default: MODELS_PATH/public/pointpillars
  POINTPILLARS_MODEL_DIR    Directory with the IR files. Default: MODELS_PATH/public/pointpillars/FP16
  POINTPILLARS_CACHE_DIR    Cache directory for data/config
  PYTHON                    Preferred Python interpreter with openvino installed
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

require_command() {
  command -v "$1" >/dev/null 2>&1 || fail "Required command not found: $1"
}

select_python_with_openvino() {
  local candidates=()

  if [[ -n "${PYTHON:-}" ]]; then
    candidates+=("${PYTHON}")
  fi

  candidates+=(
    "${DLSTREAMER_ROOT}/../.venv/bin/python"
    "${HOME}/.virtualenvs/dlstreamer/bin/python"
    "python3"
    "python"
  )

  local candidate
  for candidate in "${candidates[@]}"; do
    if command -v "$candidate" >/dev/null 2>&1; then
      if "$candidate" -c 'import openvino' >/dev/null 2>&1; then
        printf '%s\n' "$candidate"
        return 0
      fi
    elif [[ -x "$candidate" ]]; then
      if "$candidate" -c 'import openvino' >/dev/null 2>&1; then
        printf '%s\n' "$candidate"
        return 0
      fi
    fi
  done

  fail "Unable to find a Python interpreter with the openvino package installed"
}

resolve_pointpillars_root() {
  POINTPILLARS_ROOT="${POINTPILLARS_ROOT:-${MODELS_PATH}/public/pointpillars}"
  [[ -d "${POINTPILLARS_ROOT}" ]] ||
    fail "PointPillars sources not found: ${POINTPILLARS_ROOT}. Provide ov_extensions/ and demo_data/ there or set POINTPILLARS_ROOT."
}

ensure_sample_data() {
  mkdir -p "${DATA_DIR}"

  local demo_dir="${POINTPILLARS_ROOT}/demo_data"
  local sample_path="${demo_dir}/000002.bin"
  [[ -f "${sample_path}" ]] || fail "PointPillars sample point cloud not found: ${sample_path}"

  log "Copying sample data from ${demo_dir}"
  cp -f "${demo_dir}"/* "${DATA_DIR}/"
}

check_model_files() {
  local file_name
  for file_name in "${POINTPILLARS_MODEL_FILES[@]}"; do
    [[ -f "${POINTPILLARS_MODEL_DIR}/${file_name}" ]] ||
      fail "PointPillars model file not found: ${POINTPILLARS_MODEL_DIR}/${file_name}. Place the PointPillars IR files in ${POINTPILLARS_MODEL_DIR}."
  done
}

build_extension() {
  local python_with_openvino
  python_with_openvino="$(select_python_with_openvino)"
  export PATH="$(dirname "${python_with_openvino}"):${PATH}"

  local ext_build_script="${POINTPILLARS_ROOT}/ov_extensions/build.sh"
  local ext_library="${POINTPILLARS_ROOT}/ov_extensions/build/libov_pointpillars_extensions.so"

  [[ -f "${ext_build_script}" ]] || fail "PointPillars extension build script not found: ${ext_build_script}"

  if [[ ! -f "${ext_library}" ]]; then
    log "Building PointPillars OpenVINO extension via ${ext_build_script}"
    bash "${ext_build_script}" 
  fi

  [[ -f "${ext_library}" ]] || fail "Expected extension library was not produced: ${ext_library}"
}

write_config() {
  mkdir -p "${CONFIG_DIR}"
  local pointpillars_config="${CONFIG_DIR}/pointpillars_ov_config.json"
  local pointpillars_extension_lib="${POINTPILLARS_ROOT}/ov_extensions/build/libov_pointpillars_extensions.so"

  cat > "${pointpillars_config}" <<EOF
{
  "voxel_params": {
    "voxel_size": [0.16, 0.16, 4],
    "point_cloud_range": [0, -39.68, -3, 69.12, 39.68, 1],
    "max_num_points": 32,
    "max_voxels": 16000
  },
  "extension_lib": "${pointpillars_extension_lib}",
  "voxel_model": "${POINTPILLARS_MODEL_DIR}/pointpillars_ov_pillar_layer.xml",
  "nn_model": "${POINTPILLARS_MODEL_DIR}/pointpillars_ov_nn.xml",
  "postproc_model": "${POINTPILLARS_MODEL_DIR}/pointpillars_ov_postproc.xml"
}
EOF

  log "Prepared PointPillars assets"
  log "  data: ${DATA_DIR}/000002.bin"
  log "  models: ${POINTPILLARS_MODEL_DIR}"
  log "  extension: ${pointpillars_extension_lib}"
  log "  config: ${pointpillars_config}"
}

require_command cmake
require_command make
require_command c++

check_model_files
resolve_pointpillars_root
ensure_sample_data
build_extension
write_config