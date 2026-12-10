#!/bin/bash
# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OPENVINO_CONTRIB_URL="${OPENVINO_CONTRIB_URL:-https://github.com/openvinotoolkit/openvino_contrib.git}"
OPENVINO_CONTRIB_REF="${OPENVINO_CONTRIB_REF:-3484ce51aa75a9ecd58d983eb04ebc79204518ff}"
POINTPILLARS_MODULE="modules/3d/pointPillars"
# The checkpoint was removed in OPENVINO_CONTRIB_REF; take it from its parent.
CHECKPOINT_URL="https://raw.githubusercontent.com/openvinotoolkit/openvino_contrib/e6e0b9f918d4e4059dbb76ae35704c0c4bf7a117/${POINTPILLARS_MODULE}/pretrained/epoch_160.pth"
TORCH_VERSION="${TORCH_VERSION:-2.13.0}"
TORCH_INDEX_URL="${TORCH_INDEX_URL:-https://download.pytorch.org/whl/cpu}"

usage() {
  cat <<'EOF'
Usage:
  ./g3dinference_prepare_model.sh <openvino-version>

  openvino-version  Full OpenVINO version of the DL Streamer that runs the pipeline,
                    for example 2026.5.0.

Writes pointpillars_ov_model_<openvino-version>/ for g3dinference. See README.md.

Environment:
  POINTPILLARS_ROOT       Existing modules/3d/pointPillars directory instead of fetching openvino_contrib
  OPENVINO_CONTRIB_URL    Repository to fetch (default: openvinotoolkit/openvino_contrib)
  OPENVINO_CONTRIB_REF    Commit to check out (default: a fixed commit)
  PYTHON                  Python 3.11 or later for the virtual environment (default: python3)
  TORCH_VERSION           PyTorch version (default: 2.13.0)
  TORCH_INDEX_URL         PyTorch index (default: the CPU-only wheels)
  POINTPILLARS_MODEL_DIR  Output directory (default: pointpillars_ov_model_<openvino-version> next to this script)
EOF
}

log() {
  printf '[g3dinference-prepare-model] %s\n' "$*"
}

fail() {
  printf '[g3dinference-prepare-model] ERROR: %s\n' "$*" >&2
  exit 1
}

if [[ $# -ne 1 || "$1" == "-h" || "$1" == "--help" ]]; then
  usage
  [[ $# -eq 1 ]] && exit 0
  exit 1
fi
OV_VERSION="$1"
[[ "${OV_VERSION}" =~ ^[0-9]+\.[0-9]+\.[0-9]+(rc[0-9]+|\.dev[0-9]+)?$ ]] ||
  fail "Expected a full OpenVINO version such as 2026.5.0 or 2026.5.0.dev20261030, got: ${OV_VERSION}"
OUT_DIR="${POINTPILLARS_MODEL_DIR:-${SCRIPT_DIR}/pointpillars_ov_model_${OV_VERSION}}"

if [[ -f "${OUT_DIR}/pointpillars_ov_config.json" ]]; then
  log "${OUT_DIR} is already prepared; remove it to prepare it again"
  exit 0
fi
[[ ! -e "${OUT_DIR}" ]] || fail "${OUT_DIR} exists but is incomplete; remove it first"

PYTHON="${PYTHON:-python3}"
check_requirements() {
  local missing=()
  command -v git >/dev/null 2>&1 || missing+=(git)
  command -v curl >/dev/null 2>&1 || missing+=(curl)
  command -v c++ >/dev/null 2>&1 || missing+=(g++)
  "$PYTHON" -c 'import ensurepip, venv' 2>/dev/null || missing+=(python3-venv)
  if [[ ${#missing[@]} -gt 0 ]]; then
    fail "Missing packages; install them with: apt-get install ${missing[*]}"
  fi
  "$PYTHON" -c 'import sys; sys.exit(sys.version_info < (3, 11))' ||
    fail "$PYTHON is older than Python 3.11, which ov_export.py needs; set PYTHON"
}
check_requirements

mkdir -p "$(dirname "${OUT_DIR}")"
WORK_DIR="$(mktemp -d "$(dirname "${OUT_DIR}")/.pointpillars_ov_model.XXXXXX")"
trap 'rm -rf "${WORK_DIR}"' EXIT

# A sourced OpenVINO / DL Streamer environment would shadow the venv's openvino.
unset PYTHONPATH LD_LIBRARY_PATH

create_venv() {
  local venv="${WORK_DIR}/venv"
  log "Creating a Python virtual environment with openvino ${OV_VERSION} and torch ${TORCH_VERSION}"
  "$PYTHON" -m venv "${venv}"
  VENV_PYTHON="${venv}/bin/python"
  export PIP_NO_CACHE_DIR=1 PIP_DISABLE_PIP_VERSION_CHECK=1
  "${VENV_PYTHON}" -m pip install -q --index-url "${TORCH_INDEX_URL}" "torch==${TORCH_VERSION}" ||
    fail "Cannot install torch ${TORCH_VERSION} from ${TORCH_INDEX_URL}"
  "${VENV_PYTHON}" -m pip install -q "openvino==${OV_VERSION}" numpy cmake ninja ||
    fail "Cannot install openvino ${OV_VERSION}; is it a release published on PyPI?"
  PATH="${venv}/bin:${PATH}"
  OPENVINO_CMAKE_DIR="$("${VENV_PYTHON}" -c 'from openvino.utils import get_cmake_path; print(get_cmake_path(), end="")')"
  [[ -f "${OPENVINO_CMAKE_DIR}/OpenVINOConfig.cmake" ]] || fail "openvino ${OV_VERSION} has no CMake config to build the extension against"
}

resolve_pointpillars_root() {
  if [[ -n "${POINTPILLARS_ROOT:-}" ]]; then
    [[ -f "${POINTPILLARS_ROOT}/ov_export.py" && -f "${POINTPILLARS_ROOT}/ov_plugins/CMakeLists.txt" ]] ||
      fail "POINTPILLARS_ROOT has no ov_export.py and ov_plugins/: ${POINTPILLARS_ROOT}"
    cp -r "${POINTPILLARS_ROOT}" "${WORK_DIR}/pointPillars"
    rm -rf "${WORK_DIR}/pointPillars/ov_plugins/build"
    POINTPILLARS_ROOT="${WORK_DIR}/pointPillars"
    return
  fi
  local checkout="${WORK_DIR}/openvino_contrib"
  log "Fetching ${OPENVINO_CONTRIB_URL} (${OPENVINO_CONTRIB_REF})"
  git init -q "${checkout}"
  git -C "${checkout}" remote add origin "${OPENVINO_CONTRIB_URL}"
  git -C "${checkout}" sparse-checkout set "${POINTPILLARS_MODULE}"
  git -C "${checkout}" fetch -q --depth 1 --filter=blob:none origin "${OPENVINO_CONTRIB_REF}"
  git -C "${checkout}" checkout -q FETCH_HEAD
  POINTPILLARS_ROOT="${checkout}/${POINTPILLARS_MODULE}"
  [[ -f "${POINTPILLARS_ROOT}/ov_export.py" ]] ||
    fail "openvino_contrib ${OPENVINO_CONTRIB_REF} has no ${POINTPILLARS_MODULE}/ov_export.py"
}

build_extension() {
  local plugin_dir="${POINTPILLARS_ROOT}/ov_plugins"
  log "Building pp_extension"
  "${VENV_PYTHON}" "${POINTPILLARS_ROOT}/ov_export.py" --config-only --plugin-dir "${plugin_dir}" >/dev/null
  cmake -S "${plugin_dir}" -B "${plugin_dir}/build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_SKIP_RPATH=ON -DOpenVINO_DIR="${OPENVINO_CMAKE_DIR}" >/dev/null
  cmake --build "${plugin_dir}/build" --target pp_extension >/dev/null
  EXTENSION_LIB="${plugin_dir}/build/pp_extension.so"
  [[ -f "${EXTENSION_LIB}" ]] || fail "The build did not produce ${EXTENSION_LIB}"
}

prepare_checkpoint() {
  CHECKPOINT="${WORK_DIR}/pointpillars.pth"
  log "Downloading ${CHECKPOINT_URL}"
  curl -fL --retry 3 -o "${CHECKPOINT}" "${CHECKPOINT_URL}"
}

export_model() {
  EXPORT_DIR="${WORK_DIR}/export"
  log "Exporting the OpenVINO IR"
  "${VENV_PYTHON}" "${POINTPILLARS_ROOT}/ov_export.py" --embed-custom-ops --ckpt "${CHECKPOINT}" \
    --output-dir "${EXPORT_DIR}" --extension "${EXTENSION_LIB}" --plugin-dir "${POINTPILLARS_ROOT}/ov_plugins" >/dev/null
  [[ -f "${EXPORT_DIR}/pointpillars.xml" && -f "${EXPORT_DIR}/pointpillars.bin" ]] ||
    fail "Export did not produce pointpillars.xml/.bin"
}

assemble() {
  local stage="${WORK_DIR}/pointpillars_ov_model" gpu_src="${POINTPILLARS_ROOT}/ov_plugins/pp_gpu"
  mkdir -p "${stage}/gpu_kernels"

  cp "${EXPORT_DIR}/pointpillars.xml" "${EXPORT_DIR}/pointpillars.bin" "${EXTENSION_LIB}" "${stage}/"

  cp "${gpu_src}/pp_custom_gpu_kernels.xml" "${stage}/gpu_kernels/"
  local kernel
  while read -r kernel; do
    mkdir -p "${stage}/gpu_kernels/$(dirname "${kernel}")"
    cp "${gpu_src}/${kernel}" "${stage}/gpu_kernels/${kernel}"
  done < <(grep -o '<Source filename="[^"]*"' "${gpu_src}/pp_custom_gpu_kernels.xml" | cut -d'"' -f2 | sort -u)

  cat >"${stage}/pointpillars_ov_config.json" <<EOF
{
  "model": "pointpillars.xml",
  "extension_lib": "pp_extension.so",
  "gpu_kernels_config": "gpu_kernels/pp_custom_gpu_kernels.xml"
}
EOF
  mv "${stage}" "${OUT_DIR}"
}

create_venv
resolve_pointpillars_root
build_extension
prepare_checkpoint
export_model
assemble

log "Prepared ${OUT_DIR} for OpenVINO ${OV_VERSION}"
log "  config: ${OUT_DIR}/pointpillars_ov_config.json"
