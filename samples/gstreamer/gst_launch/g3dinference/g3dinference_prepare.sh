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
CHECKPOINT="${POINTPILLARS_CACHE_DIR}/checkpoint/pointpillars.pth"
DEFAULT_MODELS_PATH="${DLSTREAMER_ROOT}/../models"
MODELS_PATH="${MODELS_PATH:-${DEFAULT_MODELS_PATH}}"
POINTPILLARS_MODEL_DIR="${MODELS_PATH}/public/pointpillars/FP16"
POINTPILLARS_MODEL="${POINTPILLARS_MODEL_DIR}/pointpillars.xml"
OPENVINO_CONTRIB_URL="https://github.com/openvinotoolkit/openvino_contrib.git"
OPENVINO_CONTRIB_REVISION="3484ce51aa75a9ecd58d983eb04ebc79204518ff"
# The checkpoint and demo data were removed in OPENVINO_CONTRIB_REVISION; they come from its parent.
POINTPILLARS_ASSET_REVISION="e6e0b9f918d4e4059dbb76ae35704c0c4bf7a117"
POINTPILLARS_MODULE="modules/3d/pointPillars"
SAMPLE_FILES=("000002.bin" "000002.png" "000002.txt")

if [[ "${1:-}" == "-h" || "${1:-}" == "--help" ]]; then
  cat <<'EOF'
Usage:
  ./g3dinference_prepare.sh

This script prepares assets required by g3dinference:
  - sample point cloud data
  - pp_extension.so built from openvino_contrib PointPillars
  - the embedded PointPillars IR exported from the pretrained checkpoint
    into MODELS_PATH/public/pointpillars/FP16
  - pointpillars_ov_config.json with absolute paths

Environment:
  MODELS_PATH               Model root. Default: ../models next to the dlstreamer repo
  POINTPILLARS_ROOT         Existing modules/3d/pointPillars directory of an openvino_contrib
                            git checkout at revision 3484ce51aa75a9ecd58d983eb04ebc79204518ff
  POINTPILLARS_CACHE_DIR    Cache directory for data/config/checkpoint/source checkout
  PYTHON                    Python interpreter with openvino, numpy and torch installed
  OpenVINO_DIR              OpenVINO CMake directory, required when the openvino Python
                            package does not ship one (e.g. /opt/intel/openvino/runtime/cmake)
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

select_python() {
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
    if command -v "$candidate" >/dev/null 2>&1 && "$candidate" -c 'import numpy, openvino, torch' >/dev/null 2>&1; then
      PYTHON="$(command -v "$candidate")"
      return 0
    fi
  done

  fail "Unable to find a Python interpreter with openvino, numpy and torch installed. Install them with" \
    "'pip install openvino numpy' and 'pip install torch --index-url https://download.pytorch.org/whl/cpu', or set PYTHON."
}

resolve_pointpillars_root() {
  if [[ -n "${POINTPILLARS_ROOT:-}" ]]; then
    [[ -d "${POINTPILLARS_ROOT}" ]] || fail "POINTPILLARS_ROOT does not exist: ${POINTPILLARS_ROOT}"
    return 0
  fi

  local sibling_root="${DLSTREAMER_ROOT}/../openvino_contrib/${POINTPILLARS_MODULE}"
  if [[ -d "${sibling_root}" ]]; then
    POINTPILLARS_ROOT="${sibling_root}"
    return 0
  fi

  local sparse_root="${POINTPILLARS_CACHE_DIR}/openvino_contrib"
  if [[ ! -d "${sparse_root}/.git" ]]; then
    log "Cloning openvino_contrib PointPillars sources into ${sparse_root}"
    rm -rf "${sparse_root}"
    git clone --depth 1 --filter=blob:none --sparse --no-checkout "${OPENVINO_CONTRIB_URL}" "${sparse_root}"
    git -C "${sparse_root}" sparse-checkout set "${POINTPILLARS_MODULE}"
  fi

  if [[ "$(git -C "${sparse_root}" rev-parse HEAD 2>/dev/null)" != "${OPENVINO_CONTRIB_REVISION}" ]]; then
    log "Checking out openvino_contrib revision ${OPENVINO_CONTRIB_REVISION}"
    git -C "${sparse_root}" fetch --depth 1 origin "${OPENVINO_CONTRIB_REVISION}"
    git -C "${sparse_root}" checkout --detach "${OPENVINO_CONTRIB_REVISION}"
  fi

  POINTPILLARS_ROOT="${sparse_root}/${POINTPILLARS_MODULE}"
}

check_pointpillars_layout() {
  if [[ ! -f "${POINTPILLARS_ROOT}/ov_export.py" || ! -f "${POINTPILLARS_ROOT}/ov_plugins/CMakeLists.txt" ]]; then
    fail "${POINTPILLARS_ROOT} does not contain ov_export.py and ov_plugins/. g3dinference requires the" \
      "PointPillars layout from openvino_contrib revision ${OPENVINO_CONTRIB_REVISION}."
  fi
}

fetch_asset() {
  local module_path="$1"
  local destination="$2"
  local repo
  repo="$(git -C "${POINTPILLARS_ROOT}" rev-parse --show-toplevel 2>/dev/null)" ||
    fail "${POINTPILLARS_ROOT} is not inside a git checkout; cannot read ${module_path} from revision ${POINTPILLARS_ASSET_REVISION}"

  local object="${POINTPILLARS_ASSET_REVISION}:${POINTPILLARS_MODULE}/${module_path}"
  if ! git -C "${repo}" cat-file -e "${POINTPILLARS_ASSET_REVISION}^{commit}" 2>/dev/null; then
    log "Fetching openvino_contrib revision ${POINTPILLARS_ASSET_REVISION}"
    git -C "${repo}" fetch --depth 1 origin "${POINTPILLARS_ASSET_REVISION}"
  fi

  mkdir -p "$(dirname "${destination}")"
  git -C "${repo}" show "${object}" > "${destination}.tmp"
  mv "${destination}.tmp" "${destination}"
}

ensure_sample_data() {
  local file_name
  for file_name in "${SAMPLE_FILES[@]}"; do
    if [[ ! -f "${DATA_DIR}/${file_name}" ]]; then
      log "Fetching sample ${file_name}"
      fetch_asset "pointpillars/dataset/demo_data/test/${file_name}" "${DATA_DIR}/${file_name}"
    fi
  done
}

ensure_checkpoint() {
  if [[ ! -f "${CHECKPOINT}" ]]; then
    log "Fetching pretrained checkpoint epoch_160.pth"
    fetch_asset "pretrained/epoch_160.pth" "${CHECKPOINT}"
  fi
}

resolve_openvino_cmake_dir() {
  if [[ -z "${OpenVINO_DIR:-}" ]]; then
    OpenVINO_DIR="$("${PYTHON}" -c 'import openvino, os; print(os.path.join(os.path.dirname(openvino.__file__), "cmake"))')"
  fi

  [[ -f "${OpenVINO_DIR}/OpenVINOConfig.cmake" ]] ||
    fail "OpenVINOConfig.cmake not found in ${OpenVINO_DIR}. Set OpenVINO_DIR to the CMake directory of the" \
      "OpenVINO used by DL Streamer, e.g. /opt/intel/openvino/runtime/cmake."
}

build_extension() {
  local plugin_dir="${POINTPILLARS_ROOT}/ov_plugins"
  EXTENSION_LIB="${plugin_dir}/build/pp_extension.so"
  GPU_KERNELS_CONFIG="${plugin_dir}/pp_gpu/pp_custom_gpu_kernels.xml"

  if [[ ! -f "${EXTENSION_LIB}" ]]; then
    resolve_openvino_cmake_dir
    log "Building pp_extension.so against ${OpenVINO_DIR}"
    "${PYTHON}" "${POINTPILLARS_ROOT}/ov_export.py" --config-only --plugin-dir "${plugin_dir}"
    cmake -S "${plugin_dir}" -B "${plugin_dir}/build" -DCMAKE_BUILD_TYPE=Release -DOpenVINO_DIR="${OpenVINO_DIR}"
    cmake --build "${plugin_dir}/build" --target pp_extension --parallel "$(nproc)"
  fi

  [[ -f "${EXTENSION_LIB}" ]] || fail "Expected extension library was not produced: ${EXTENSION_LIB}"
  [[ -f "${GPU_KERNELS_CONFIG}" ]] || fail "GPU kernel config was not generated: ${GPU_KERNELS_CONFIG}"
}

export_model() {
  if [[ ! -f "${POINTPILLARS_MODEL}" ]]; then
    log "Exporting embedded PointPillars model to ${POINTPILLARS_MODEL_DIR}"
    "${PYTHON}" "${POINTPILLARS_ROOT}/ov_export.py" --embed-custom-ops --ckpt "${CHECKPOINT}" \
      --output-dir "${POINTPILLARS_MODEL_DIR}" --extension "${EXTENSION_LIB}" --plugin-dir "${POINTPILLARS_ROOT}/ov_plugins"
    rm -f "${POINTPILLARS_MODEL_DIR}/bench_gpu_config.json"
  fi

  [[ -f "${POINTPILLARS_MODEL}" ]] || fail "Expected model was not produced: ${POINTPILLARS_MODEL}"
}

write_config() {
  mkdir -p "${CONFIG_DIR}"
  local pointpillars_config="${CONFIG_DIR}/pointpillars_ov_config.json"

  cat > "${pointpillars_config}" <<EOF
{
  "model": "${POINTPILLARS_MODEL}",
  "extension_lib": "${EXTENSION_LIB}",
  "gpu_kernels_config": "${GPU_KERNELS_CONFIG}"
}
EOF

  log "Prepared PointPillars assets"
  log "  data: ${DATA_DIR}/000002.bin"
  log "  model: ${POINTPILLARS_MODEL}"
  log "  extension: ${EXTENSION_LIB}"
  log "  config: ${pointpillars_config}"
}

require_command git
require_command cmake
require_command make
require_command c++

select_python
resolve_pointpillars_root
check_pointpillars_layout
ensure_sample_data
ensure_checkpoint
build_extension
export_model
write_config
