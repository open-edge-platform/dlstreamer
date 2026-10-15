# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================
#
# Findrealsense2.cmake - Find Intel RealSense SDK 2.0 on Windows
#
# The pre-built SDK installer ships headers, an import library and the DLL but
# no CMake package config, so this module locates them directly. It is put on
# CMAKE_MODULE_PATH only for Windows builds (see gvarealsense/CMakeLists.txt);
# Linux keeps using the package config installed by librealsense.
#
# Accepts hint:
#   -DREALSENSE_SDK_DIR="C:/path/to/RealSense SDK 2.0"
# or environment variable REALSENSE_SDK_DIR.
#
# Produces:
#   realsense2_FOUND        - TRUE if headers and library were found
#   realsense2_INCLUDE_DIR  - path to include directory
#   realsense2_LIBRARY      - path to import library (.lib)
#   realsense2_DLL          - path to runtime DLL (may be empty)
#   realsense2              - IMPORTED target for target_link_libraries()

include(FindPackageHandleStandardArgs)

set(_RS2_PF86 "ProgramFiles(x86)")
set(_RS2_SEARCH_PATHS)
foreach(_RS2_DIR IN ITEMS
        "${REALSENSE_SDK_DIR}"
        "$ENV{REALSENSE_SDK_DIR}"
        "$ENV{USERPROFILE}/Documents/RealSense SDK 2.0"
        "$ENV{${_RS2_PF86}}/Intel RealSense SDK 2.0"
        "$ENV{ProgramFiles}/Intel RealSense SDK 2.0")
    if(_RS2_DIR)
        file(TO_CMAKE_PATH "${_RS2_DIR}" _RS2_DIR)
        list(APPEND _RS2_SEARCH_PATHS "${_RS2_DIR}")
    endif()
endforeach()

find_path(realsense2_INCLUDE_DIR
    NAMES librealsense2/rs.hpp
    PATHS ${_RS2_SEARCH_PATHS}
    PATH_SUFFIXES include
)

find_library(realsense2_LIBRARY
    NAMES realsense2
    PATHS ${_RS2_SEARCH_PATHS}
    PATH_SUFFIXES lib/x64 lib
)

find_file(realsense2_DLL
    NAMES realsense2.dll
    PATHS ${_RS2_SEARCH_PATHS}
    PATH_SUFFIXES bin/x64 bin
)

mark_as_advanced(realsense2_INCLUDE_DIR realsense2_LIBRARY realsense2_DLL)

find_package_handle_standard_args(realsense2
    REQUIRED_VARS realsense2_LIBRARY realsense2_INCLUDE_DIR
)

if(realsense2_FOUND AND NOT TARGET realsense2)
    if(realsense2_DLL)
        add_library(realsense2 SHARED IMPORTED)
        set_target_properties(realsense2 PROPERTIES
            IMPORTED_IMPLIB "${realsense2_LIBRARY}"
            IMPORTED_LOCATION "${realsense2_DLL}"
        )
    else()
        message(WARNING "realsense2.dll not found under ${_RS2_SEARCH_PATHS}; it will not be copied next to the plugin")
        add_library(realsense2 UNKNOWN IMPORTED)
        set_target_properties(realsense2 PROPERTIES
            IMPORTED_LOCATION "${realsense2_LIBRARY}"
        )
    endif()
    set_target_properties(realsense2 PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${realsense2_INCLUDE_DIR}"
    )
endif()

unset(_RS2_PF86)
unset(_RS2_DIR)
unset(_RS2_SEARCH_PATHS)
