/*******************************************************************************
 * Copyright (C) 2022-2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

#pragma once

#ifdef __cplusplus

#include "inference_backend/buffer_mapper.h"

#include "common/post_processor.h"

#include <memory>

// Channel (GvaBaseInference) specific information. Contains C++ objects
struct GvaBaseInferencePrivate {
    // Decoder VA display, if present
    dlstreamer::ContextPtr va_display;
    // Decoder D3D11Device, if present
    dlstreamer::ContextPtr d3d11_device;
    // Decoder D3D12Device, if present
    dlstreamer::ContextPtr d3d12_device;

    std::unique_ptr<InferenceBackend::BufferToImageMapper> buffer_mapper;
    // DRM format modifier of DMA-BUF input (from DMA_DRM caps), 0 (linear) otherwise
    uint64_t drm_modifier = 0;

    // Owner of the post-processor. GvaBaseInference::post_proc points to it. It is replaced when caps are renegotiated,
    // frames that are still being processed keep the one they started with until they are done.
    // Guarded by the object lock of the element.
    std::shared_ptr<post_processing::PostProcessor> post_proc;

    // Frames skipped because their decoded surface could not be synchronised (see InferenceImpl::SubmitImages): in a
    // row, and in total for rate-limiting the warnings. Touched only by the streaming thread; reset at stop().
    unsigned consecutive_frame_sync_failures = 0;
    unsigned frame_sync_failures = 0;
};

#endif // __cplusplus
