# ==============================================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================================

set(TARGET_NAME "test_stall_monitor")

project(${TARGET_NAME})

set(TEST_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/test_stall_monitor.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/test_infer_slot_pool.cpp
)
if(${ENABLE_VAAPI} AND NOT WIN32)
    list(APPEND TEST_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/test_thread_pool.cpp)
endif()

add_executable(${TARGET_NAME} ${TEST_SOURCES})

target_link_libraries(${TARGET_NAME}
PRIVATE
    gtest
    inference_backend
    logger
    ${CMAKE_THREAD_LIBS_INIT}
)
target_include_directories(${TARGET_NAME}
PRIVATE
    ${CMAKE_SOURCE_DIR}/src/monolithic/inference_backend/image_inference/openvino
)
if(${ENABLE_VAAPI} AND NOT WIN32)
    target_link_libraries(${TARGET_NAME} PRIVATE image_inference_async)
endif()

add_test(NAME ${TARGET_NAME} COMMAND ${TARGET_NAME})
