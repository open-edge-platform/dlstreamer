# ==============================================================================
# Copyright (C) 2018-2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================

set (TARGET_NAME "gstvideoanalytics")

find_package(PkgConfig REQUIRED)
pkg_check_modules(GSTREAMER gstreamer-1.0>=1.16 REQUIRED)

add_library(${TARGET_NAME} SHARED register_elements.cpp)
set_compile_flags(${TARGET_NAME})
if(WIN32)
    add_vs_version_resource(${TARGET_NAME})
endif()

if(ENABLE_GENAI)
    target_compile_definitions(${TARGET_NAME} PRIVATE ENABLE_GENAI)
endif()

if(UNIX)
    target_compile_options(${TARGET_NAME} PRIVATE -Wno-error=unused-variable -Wno-error=unused-parameter)
endif()

target_include_directories(${TARGET_NAME}
PRIVATE
    ${GSTREAMER_INCLUDE_DIRS}
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../inference_elements/vlm/gvagenai/
    ${CMAKE_CURRENT_SOURCE_DIR}/../elements/gvametaaggregate/
    ${CMAKE_CURRENT_SOURCE_DIR}/../elements/gvametaconvert/
    ${CMAKE_CURRENT_SOURCE_DIR}/../elements/gvatrack/
    ${CMAKE_CURRENT_SOURCE_DIR}/../elements/gvawatermark/
    ${CMAKE_CURRENT_SOURCE_DIR}/../elements/gvawatermark3d/
    ${CMAKE_CURRENT_SOURCE_DIR}/../elements/gvamotiondetect/
    ${CMAKE_CURRENT_SOURCE_DIR}/../elements/gvadeskew/
    ${CMAKE_CURRENT_SOURCE_DIR}/../elements/gvafpsthrottle/
    ${CMAKE_CURRENT_SOURCE_DIR}/../elements/gvaanalytics/
    ${CMAKE_CURRENT_SOURCE_DIR}/../elements/gvastreammux/
    ${CMAKE_CURRENT_SOURCE_DIR}/../elements/gvastreamdemux/
    ${CMAKE_CURRENT_SOURCE_DIR}/../elements/gvafpscounter/
    ${CMAKE_CURRENT_SOURCE_DIR}/../elements/gvaeventrecorder/
    ${CMAKE_CURRENT_SOURCE_DIR}/../elements/gvaframeselect/
    ${CMAKE_CURRENT_SOURCE_DIR}/../elements/gvaroiscale/
    ${CMAKE_CURRENT_SOURCE_DIR}/../elements/gvatagger/
)

target_link_libraries(${TARGET_NAME}
PRIVATE
    ${GSTREAMER_LIBRARIES}
    common
    elements
    inference_elements
    audio_inference_elements
    gvatrack
    dlstreamer_gst_meta
    gvastreammux
    gvastreamdemux
    gvafpscounter
    gvaeventrecorder
    gvaframeselect
    gvaroiscale
    gvatagger
)

if(ENABLE_GENAI)
    target_link_libraries(${TARGET_NAME} PRIVATE gvagenai)
endif()

dls_add_plugin(${TARGET_NAME})

install(TARGETS ${TARGET_NAME} DESTINATION ${DLSTREAMER_PLUGINS_INSTALL_PATH})
