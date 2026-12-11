#!/bin/bash
# ==============================================================================
# Copyright (C) 2025-2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================

# Ubuntu 24.04, DL Streamer built from source in $DLS_WORK_DIR/dlstreamer
# Override the working dir with: DLS_WORK_DIR=/path/to/dir source setup_dls_env_vk.sh
export DLS_WORK_DIR="${DLS_WORK_DIR:-$HOME/dls-dev}"
export LIBVA_DRIVER_NAME=iHD
export LIBVA_DRIVERS_PATH="/usr/lib/x86_64-linux-gnu/dri"
export GST_VA_ALL_DRIVERS="1"
export GST_PLUGIN_PATH="$DLS_WORK_DIR/dlstreamer/build/intel64/Release/lib:$DLS_WORK_DIR/dlstreamer/build/deps/gstreamer-bin/lib/gstreamer-1.0:$GST_PLUGIN_PATH"
export LD_LIBRARY_PATH="$DLS_WORK_DIR/dlstreamer/build/intel64/Release/lib:$DLS_WORK_DIR/dlstreamer/build/deps/gstreamer-bin/lib:$DLS_WORK_DIR/dlstreamer/build/deps/opencv-bin/lib:$DLS_WORK_DIR/dlstreamer/build/deps/rdkafka-bin/lib:$LD_LIBRARY_PATH"
export PATH="$DLS_WORK_DIR/dlstreamer/build/intel64/Release/bin:$DLS_WORK_DIR/dlstreamer/build/deps/gstreamer-bin/bin:$DLS_WORK_DIR/dlstreamer/build/deps/opencv-bin/bin:$HOME/.local/bin:$HOME/python3venv/bin:$PATH"
export PKG_CONFIG_PATH="$DLS_WORK_DIR/dlstreamer/build/intel64/Release/lib/pkgconfig:$DLS_WORK_DIR/dlstreamer/build/deps/gstreamer-bin/lib/pkgconfig:$PKG_CONFIG_PATH"
export GST_PLUGIN_FEATURE_RANK=${GST_PLUGIN_FEATURE_RANK},ximagesink:MAX
export GI_TYPELIB_PATH="$DLS_WORK_DIR/dlstreamer/build/deps/gstreamer-bin/lib/girepository-1.0:/usr/lib/x86_64-linux-gnu/girepository-1.0"
export PYTHONPATH="$DLS_WORK_DIR/dlstreamer/build/deps/gstreamer-bin/lib/python3/dist-packages:$HOME/dlstreamer/python:$PYTHONPATH"
export ANV_DEBUG=video-decode
