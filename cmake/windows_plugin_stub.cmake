# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================

# DLL planting protection for GStreamer plugin DLLs on Windows, see src/utils/plugin_stub/win_plugin_stub.c.
#
# dls_add_plugin(<target>) renames the plugin DLL to <output name>_impl.dll (it stays in the bin
# directory, next to its dependencies) and adds <target>_stub: a loader plugin named
# <output name>.dll in the DLS_PLUGIN_STUB_SUBDIR subdirectory of bin, which removes the current
# directory from the DLL search order and then loads the implementation. The plugin sources are
# unchanged: the stub forwards to the implementation's GST_PLUGIN_DEFINE descriptor.
#
# GST_PLUGIN_PATH must point at the stub directory only: the plugin scanner calls LoadLibraryW on
# every DLL it finds in GST_PLUGIN_PATH, so a DLL there must not have dependencies that can be
# picked up from the current directory.
#
# On other platforms dls_add_plugin() does nothing.
set(DLS_PLUGIN_STUB_SUBDIR "gstreamer-1.0")

function(dls_add_plugin TARGET_NAME)
    if(NOT WIN32)
        return()
    endif()

    get_target_property(OUTPUT_NAME ${TARGET_NAME} OUTPUT_NAME)
    if(NOT OUTPUT_NAME)
        set(OUTPUT_NAME ${TARGET_NAME})
    endif()
    set(IMPL_NAME "${OUTPUT_NAME}_impl")

    # Plugin name as GStreamer derives it from the file name (extract_symname() in gstplugin.c);
    # the stub exports gst_plugin_<name>_get_desc().
    string(REGEX REPLACE "^(libgst|lib|gst)" "" PLUGIN_NAME "${OUTPUT_NAME}")
    string(REPLACE "-" "_" PLUGIN_NAME "${PLUGIN_NAME}")

    set_target_properties(${TARGET_NAME} PROPERTIES OUTPUT_NAME ${IMPL_NAME})

    find_package(PkgConfig REQUIRED)
    pkg_check_modules(DLS_STUB_GST REQUIRED gstreamer-1.0)

    set(STUB ${TARGET_NAME}_stub)
    add_library(${STUB} SHARED "${CMAKE_SOURCE_DIR}/src/utils/plugin_stub/win_plugin_stub.c")
    target_compile_definitions(${STUB} PRIVATE
        DLS_STUB_PLUGIN_NAME=${PLUGIN_NAME}
        DLS_STUB_IMPL_DLL="${IMPL_NAME}.dll"
    )
    target_include_directories(${STUB} PRIVATE ${DLS_STUB_GST_INCLUDE_DIRS})
    target_link_directories(${STUB} PRIVATE ${DLS_STUB_GST_LIBRARY_DIRS})
    target_link_libraries(${STUB} PRIVATE ${DLS_STUB_GST_LIBRARIES})
    # Static CRT: a vcruntime140.dll import would itself be resolved from the current directory
    # on systems without the VC++ redistributable in System32.
    set_target_properties(${STUB} PROPERTIES
        OUTPUT_NAME ${OUTPUT_NAME}
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
    foreach(CONFIG ${CMAKE_CONFIGURATION_TYPES})
        string(TOUPPER ${CONFIG} CONFIG_UPPER)
        get_target_property(RUNTIME_DIR ${TARGET_NAME} RUNTIME_OUTPUT_DIRECTORY_${CONFIG_UPPER})
        if(NOT RUNTIME_DIR)
            set(RUNTIME_DIR "${CMAKE_RUNTIME_OUTPUT_DIRECTORY_${CONFIG_UPPER}}")
        endif()
        set_target_properties(${STUB} PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY_${CONFIG_UPPER} "${RUNTIME_DIR}/${DLS_PLUGIN_STUB_SUBDIR}")
    endforeach()
    add_vs_version_resource(${STUB} "${PRODUCT_NAME} ${TARGET_NAME} plugin loader")
    # Building the plugin target builds its stub, so existing build commands keep producing both.
    add_dependencies(${TARGET_NAME} ${STUB})
endfunction()
