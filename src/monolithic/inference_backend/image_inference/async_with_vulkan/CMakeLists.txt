# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================

set (TARGET_NAME "image_inference_async_vulkan")

find_package(OpenCL REQUIRED)

# Shaders are compiled to SPIR-V at build time and embedded as a C array initializer.
set(SHADER_SRC ${CMAKE_CURRENT_SOURCE_DIR}/shaders/nv12_to_rgbp.comp)
set(SHADER_INC ${CMAKE_CURRENT_BINARY_DIR}/nv12_to_rgbp.spv.inc)
add_custom_command(
    OUTPUT ${SHADER_INC}
    COMMAND ${GLSLC_EXECUTABLE} --target-env=vulkan1.2 -O -mfmt=c -o ${SHADER_INC} ${SHADER_SRC}
    DEPENDS ${SHADER_SRC}
    COMMENT "Compiling Vulkan shader nv12_to_rgbp.comp"
)

set(MAIN_SRC
    ${CMAKE_CURRENT_SOURCE_DIR}/image_inference_async_vulkan.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/vulkan_preproc.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/vulkan_surface_sharing.cpp
    ${SHADER_INC}
)

add_library(${TARGET_NAME} STATIC ${MAIN_SRC})
set_compile_flags(${TARGET_NAME})

# The inference elements include the GStreamer Vulkan headers too, to answer the Vulkan device context query.
target_include_directories(${TARGET_NAME}
PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${GSTVULKAN_INCLUDE_DIRS}
PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR}
)

target_link_directories(${TARGET_NAME} PUBLIC ${GSTVULKAN_LIBRARY_DIRS})

target_link_libraries(${TARGET_NAME}
PUBLIC
    ${GSTVULKAN_LIBRARIES}
PRIVATE
    logger
    utils
    image_inference_async
    OpenCL::OpenCL
    ${CMAKE_THREAD_LIBS_INIT}
)

if(${ENABLE_ITT})
    target_link_libraries(${TARGET_NAME} PRIVATE ittnotify)
endif()
