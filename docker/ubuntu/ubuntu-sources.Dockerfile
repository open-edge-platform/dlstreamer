# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================
# Compact source archive image for third-party components used by the DL
# Streamer Ubuntu runtime Dockerfiles. Contains source archives only; it does
# not contain DL Streamer itself, build outputs, Git history, or transitive apt
# dependency closure.
#
# Build once for each runtime OS:
#   --build-arg UBUNTU_VERSION=22.04 (default NPU_DRIVER_VERSION=v1.26.0)
#   --build-arg UBUNTU_VERSION=24.04 (default NPU_DRIVER_VERSION=v1.39.1)
#   --build-arg UBUNTU_VERSION=26.04 (default NPU_DRIVER_VERSION=v1.39.1)

ARG DOCKER_REGISTRY=
ARG UBUNTU_VERSION=24.04
FROM ${DOCKER_REGISTRY}ubuntu:${UBUNTU_VERSION} AS sources

ARG DEBIAN_FRONTEND=noninteractive
ARG UBUNTU_VERSION=24.04
ARG GST_VERSION=1.28.8
ARG OPENCV_VERSION=5.1.0
ARG REALSENSE_VERSION=v2.59.2
ARG KAFKA_VERSION=2.13.2
ARG OPENVINO_VERSION=2026.5.0
ARG OPENVINO_GENAI_VERSION=2026.5.0.0
ARG NPU_DRIVER_VERSION=

SHELL ["/bin/bash", "-euo", "pipefail", "-c"]

# hadolint ignore=DL3008
RUN apt-get update && \
    apt-get install -y --no-install-recommends ca-certificates curl dpkg-dev gnupg python3 && \
    rm -rf /var/lib/apt/lists/*

WORKDIR /sources
RUN mkdir -p /sources/upstream /sources/apt /sources/pypi /sources/manifests

# Download compact, versioned source archives instead of full Git clones. This
# keeps the image free of repository history and extracted duplicate trees.
WORKDIR /sources/upstream
RUN <<'BASH'
set -euo pipefail
fetch() {
    local name="$1" url="$2"
    curl -fsSL --retry 3 "$url" -o "$name"
    sha256sum "$name" >> /sources/manifests/upstream-sha256.txt
}

# Components explicitly built from source by ubuntu22.Dockerfile/ubuntu24.Dockerfile/ubuntu26.Dockerfile.
fetch "opencv-${OPENCV_VERSION}.zip" "https://github.com/opencv/opencv/archive/refs/tags/${OPENCV_VERSION}.zip"
fetch "opencv_contrib-${OPENCV_VERSION}.zip" "https://github.com/opencv/opencv_contrib/archive/refs/tags/${OPENCV_VERSION}.zip"
fetch "gstreamer-${GST_VERSION}.tar.xz" "https://gstreamer.freedesktop.org/src/gstreamer/gstreamer-${GST_VERSION}.tar.xz"
fetch "gst-plugins-rs-${GST_VERSION}.tar.gz" "https://gitlab.freedesktop.org/gstreamer/gst-plugins-rs/-/archive/gstreamer-${GST_VERSION}/gst-plugins-rs-gstreamer-${GST_VERSION}.tar.gz"
fetch "librdkafka-${KAFKA_VERSION}.tar.gz" "https://github.com/edenhill/librdkafka/archive/refs/tags/v${KAFKA_VERSION}.tar.gz"
fetch "librealsense-${REALSENSE_VERSION}.tar.gz" "https://github.com/IntelRealSense/librealsense/archive/refs/tags/${REALSENSE_VERSION}.tar.gz"

# Source archives for vendor runtimes installed by the runtime Dockerfiles.
fetch "openvino-${OPENVINO_VERSION}.tar.gz" "https://github.com/openvinotoolkit/openvino/archive/refs/tags/${OPENVINO_VERSION}.tar.gz"
fetch "openvino-genai-${OPENVINO_GENAI_VERSION}.tar.gz" "https://github.com/openvinotoolkit/openvino.genai/archive/refs/tags/${OPENVINO_GENAI_VERSION}.tar.gz"
fetch "pyzbar-v0.1.9.tar.gz" "https://github.com/NaturalHistoryMuseum/pyzbar/archive/refs/tags/v0.1.9.tar.gz"
if [[ -z "${NPU_DRIVER_VERSION:-}" ]]; then
    if [[ "${UBUNTU_VERSION}" == "22.04" ]]; then NPU_DRIVER_VERSION=v1.26.0; else NPU_DRIVER_VERSION=v1.39.1; fi
fi
fetch "linux-npu-driver-${NPU_DRIVER_VERSION}.tar.gz" "https://github.com/intel/linux-npu-driver/archive/refs/tags/${NPU_DRIVER_VERSION}.tar.gz"

if [[ "${UBUNTU_VERSION}" == "22.04" ]]; then
    # 22.04 installs GPU user-space components from repositories.intel.com, which
    # (like the PPA below) does not publish deb-src, hence the explicit fetch.
    COMPUTE_RUNTIME_VERSION=25.18.33578.15
    MEDIA_DRIVER_VERSION=intel-media-25.2.4
    LEVEL_ZERO_VERSION=v1.21.9
    LIBVA_UTILS_VERSION=2.22.0
    GMM_VERSION=intel-gmmlib-22.7.2
    IGC_VERSION=v2.11.12
elif [[ "${UBUNTU_VERSION}" == "24.04" || "${UBUNTU_VERSION}" == "26.04" ]]; then
    # 24.04/26.04 install GPU user-space components from the kobuk-team/intel-graphics
    # PPA instead; that PPA does not publish deb-src either, hence the explicit fetch.
    COMPUTE_RUNTIME_VERSION=26.31.39395.13
    MEDIA_DRIVER_VERSION=intel-media-26.3.2
    LEVEL_ZERO_VERSION=v1.32.0
    LEVEL_ZERO_NPU_OVERRIDE_VERSION=v1.34.0
    LIBVA_UTILS_VERSION=2.24.0
    LIBVA_VERSION=2.24.1
    GMM_VERSION=intel-gmmlib-22.10.0
    IGC_VERSION=v2.40.13
    IGSC_VERSION=V1.2.0
    LIBVPL_VERSION=v2.16.0
    LIBVPL_TOOLS_VERSION=v1.5.0
    VPL_GPU_RT_VERSION=intel-onevpl-26.3.2
    # Closest publicly tagged release to the 1.14.188 packaged version; the PPA
    # build does not correspond to a dedicated upstream Git tag.
    METRICS_DISCOVERY_VERSION=1.14.186
else
    echo "Unsupported UBUNTU_VERSION=${UBUNTU_VERSION}; use 22.04, 24.04 or 26.04" >&2
    exit 1
fi
fetch "compute-runtime-${COMPUTE_RUNTIME_VERSION}.tar.gz" "https://github.com/intel/compute-runtime/archive/refs/tags/${COMPUTE_RUNTIME_VERSION}.tar.gz"
fetch "media-driver-${MEDIA_DRIVER_VERSION}.tar.gz" "https://github.com/intel/media-driver/archive/refs/tags/${MEDIA_DRIVER_VERSION}.tar.gz"
fetch "level-zero-${LEVEL_ZERO_VERSION}.tar.gz" "https://github.com/oneapi-src/level-zero/archive/refs/tags/${LEVEL_ZERO_VERSION}.tar.gz"
fetch "gmmlib-${GMM_VERSION}.tar.gz" "https://github.com/intel/gmmlib/archive/refs/tags/${GMM_VERSION}.tar.gz"
fetch "intel-graphics-compiler-${IGC_VERSION}.tar.gz" "https://github.com/intel/intel-graphics-compiler/archive/refs/tags/${IGC_VERSION}.tar.gz"
fetch "libva-utils-${LIBVA_UTILS_VERSION}.tar.gz" "https://github.com/intel/libva-utils/archive/refs/tags/${LIBVA_UTILS_VERSION}.tar.gz"
if [[ "${UBUNTU_VERSION}" != "22.04" ]]; then
    fetch "level-zero-npu-override-${LEVEL_ZERO_NPU_OVERRIDE_VERSION}.tar.gz" "https://github.com/oneapi-src/level-zero/archive/refs/tags/${LEVEL_ZERO_NPU_OVERRIDE_VERSION}.tar.gz"
    fetch "libva-${LIBVA_VERSION}.tar.gz" "https://github.com/intel/libva/archive/refs/tags/${LIBVA_VERSION}.tar.gz"
    fetch "igsc-${IGSC_VERSION}.tar.gz" "https://github.com/intel/igsc/archive/refs/tags/${IGSC_VERSION}.tar.gz"
    fetch "libvpl-${LIBVPL_VERSION}.tar.gz" "https://github.com/intel/libvpl/archive/refs/tags/${LIBVPL_VERSION}.tar.gz"
    fetch "vpl-gpu-rt-${VPL_GPU_RT_VERSION}.tar.gz" "https://github.com/intel/vpl-gpu-rt/archive/refs/tags/${VPL_GPU_RT_VERSION}.tar.gz"
    fetch "libvpl-tools-${LIBVPL_TOOLS_VERSION}.tar.gz" "https://github.com/intel/libvpl-tools/archive/refs/tags/${LIBVPL_TOOLS_VERSION}.tar.gz"
    fetch "metrics-discovery-${METRICS_DISCOVERY_VERSION}.tar.gz" "https://github.com/intel/metrics-discovery/archive/refs/tags/${METRICS_DISCOVERY_VERSION}.tar.gz"
fi
BASH

# Fetch source archives for packages directly requested by the runtime Dockerfiles.
# This intentionally omits Depends/Pre-Depends expansion: the Ubuntu recursive
# source closure adds several gigabytes and is not a third-party component list.
WORKDIR /sources/apt
RUN <<'BASH'
set -euo pipefail
if [[ "${UBUNTU_VERSION}" == "24.04" || "${UBUNTU_VERSION}" == "26.04" ]]; then
    sed -i -E 's/^(Types:[[:space:]]*)deb([[:space:]]*)$/\1deb deb-src/' /etc/apt/sources.list.d/ubuntu.sources
elif [[ "${UBUNTU_VERSION}" == "22.04" ]]; then
    sed -i -E '/^[[:space:]]*deb[[:space:]]/ {p; s/^[[:space:]]*deb[[:space:]]/deb-src /;}' /etc/apt/sources.list
else
    echo "Unsupported UBUNTU_VERSION=${UBUNTU_VERSION}; use 22.04, 24.04 or 26.04" >&2
    exit 1
fi
apt-get update
cat > /tmp/direct-packages.txt <<'PACKAGES'
libtbb12 clinfo libze-intel-gpu1 libze1 intel-media-va-driver-non-free intel-opencl-icd
libmfx-gen1.2 libvpl2 libvpl-tools intel-metrics-discovery intel-gsc va-driver-all libva-glx2 vainfo
xz-utils python3-pip python3-gi gcc-multilib libglib2.0-dev flex bison autoconf automake libtool libogg-dev make g++ libva-dev yasm libglx-dev libdrm-dev python-gi-dev python3-dev unzip libgflags-dev libgirepository1.0-dev libgirepository-2.0-dev libx265-dev libx264-dev libde265-dev gudev-1.0 libgudev-1.0-dev libusb-1.0 nasm python3-venv libcairo2-dev libxt-dev libgles2-mesa-dev wayland-protocols libcurl4-openssl-dev libssh2-1-dev cmake git valgrind numactl libvpx-dev libopus-dev libsrtp2-dev libxv-dev linux-libc-dev libpmix2 libpmix2t64 libhwloc15 libhwloc-plugins libxcb1-dev libx11-xcb-dev ffmpeg libpaho-mqtt-dev libpostproc-dev libavfilter-dev libavdevice-dev libswscale-dev libswresample-dev libavutil-dev libavformat-dev libavcodec-dev libxml2-dev libsoup-3.0-0 ocl-icd-opencl-dev libssl-dev libusb-1.0-0-dev libudev-dev pkg-config libgtk-3-dev gobject-introspection gcc ninja-build jq
PACKAGES
tr '[:space:]' '\n' < /tmp/direct-packages.txt | sed '/^$/d' | sort -u > /tmp/direct-packages-sorted.txt
: > /sources/manifests/apt-sources.tsv
: > /sources/manifests/apt-sources-unavailable.tsv
while read -r package; do
    version="$(apt-cache policy "$package" | awk '/Candidate:/ {print $2; exit}')"
    [[ -n "$version" && "$version" != '(none)' ]] || continue
    fields="$(apt-cache show "$package=$version" | awk -F': ' '$1 == "Source" {source=$2} $1 == "Version" {version=$2} END {print source "\t" version}')"
    source_field="${fields%%$'\t'*}"
    source_name="${source_field%% *}"
    source_version="$(printf '%s\n' "$source_field" | sed -n 's/.*(\([^)]*\)).*/\1/p')"
    [[ -n "$source_version" ]] || source_version="${fields#*$'\t'}"
    [[ -n "$source_name" ]] || source_name="$package"
    if awk -F'\t' -v name="$source_name" -v version="$source_version" '$3 == name && $4 == version {found=1} END {exit !found}' /sources/manifests/apt-sources.tsv; then
        continue
    fi
    if apt-get source --download-only "${source_name}=${source_version}"; then
        printf '%s\t%s\t%s\t%s\n' "$package" "$version" "$source_name" "$source_version" >> /sources/manifests/apt-sources.tsv
    else
        printf '%s\t%s\t%s\t%s\n' "$package" "$version" "$source_name" "$source_version" >> /sources/manifests/apt-sources-unavailable.tsv
    fi
done < /tmp/direct-packages-sorted.txt
rm -rf /var/lib/apt/lists/*
BASH

# Collect only explicitly pinned Python source distributions. No resolver closure,
# wheels, venv, or duplicate extracted trees are kept in the final image.
RUN <<'BASH'
set -euo pipefail
cat > /tmp/python-sources.txt <<'PACKAGES'
pip==26.1.2
meson==1.4.1
meson==1.6.1
ninja==1.11.1.1
numpy==2.2.0
tabulate==0.9.0
tqdm==4.67.1
junit-xml==1.9
defusedxml==0.7.1
opencv-python==4.11.0.86
XlsxWriter==3.2.0
zxing-cpp==2.2.0
pyzbar==0.1.9
six==1.16.0
pycairo==1.26.0
PyGObject==3.50.0
PyGObject==3.56.2
setuptools==84.1.0
pytest==8.3.3
pluggy==1.5.0
exceptiongroup==1.2.2
iniconfig==2.0.0
typing-extensions==4.15.0
openvino==2026.5.0
sshkeyboard==2.3.1
prometheus-client==0.25.0
requests==2.34.2
wheel==0.46.2
packaging==24.2
onvif-zeep==0.2.12
PACKAGES
python3 - <<'PY'
import hashlib
import json
import pathlib
import urllib.error
import urllib.request

out = pathlib.Path('/sources/pypi')
manifest = []
for entry in pathlib.Path('/tmp/python-sources.txt').read_text().splitlines():
    if not entry:
        continue
    name, version = entry.split('==', 1)
    try:
        with urllib.request.urlopen(f'https://pypi.org/pypi/{name}/{version}/json') as response:
            package = json.load(response)
    except (urllib.error.URLError, urllib.error.HTTPError) as exc:
        manifest.append({'package': name, 'version': version, 'status': f'metadata unavailable: {exc}'})
        continue
    sdists = [item for item in package['urls'] if item['packagetype'] == 'sdist']
    if not sdists:
        manifest.append({'package': name, 'version': version, 'status': 'no sdist published'})
        continue
    item = sdists[0]
    target = out / item['filename']
    try:
        with urllib.request.urlopen(item['url']) as response, target.open('wb') as stream:
            digest = hashlib.sha256()
            while chunk := response.read(1024 * 1024):
                stream.write(chunk)
                digest.update(chunk)
    except (urllib.error.URLError, urllib.error.HTTPError) as exc:
        manifest.append({'package': name, 'version': version, 'status': f'download failed: {exc}'})
        continue
    if digest.hexdigest() != item['digests']['sha256']:
        raise SystemExit(f"SHA256 mismatch for {item['filename']}")
    manifest.append({'package': name, 'version': version, 'filename': item['filename'], 'sha256': digest.hexdigest(), 'status': 'downloaded'})
pathlib.Path('/sources/manifests/pypi-sources.json').write_text(json.dumps(manifest, indent=2) + '\n')
PY
printf '%s\n' \
    "Source archives for third-party components used by DL Streamer Ubuntu ${UBUNTU_VERSION} runtime image." \
    'No DL Streamer source, Git history, build output, Cargo vendor tree, or recursive Ubuntu apt dependency sources are included.' \
    'Upstream archive hashes: /sources/manifests/upstream-sha256.txt' \
    'Direct Ubuntu source-package map: /sources/manifests/apt-sources.tsv' \
    'Python sdist availability and hashes: /sources/manifests/pypi-sources.json' \
    'Ubuntu apt sources are limited to explicitly requested packages; transitive Depends/Pre-Depends are intentionally excluded.' \
    > /sources/README.txt
BASH

WORKDIR /sources
CMD ["/bin/bash"]
