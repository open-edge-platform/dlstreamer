/*******************************************************************************
 * Copyright (C) 2018-2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

// Wraps the memory of an InferenceBackend::Image as ov::Tensor(s) without copying it, so it can be set as model input.
// Covers the formats the backend feeds to a model (RGBP/BGRP, BGRX family, NV12, I420) and the two zero-copy paths:
// DMA-BUF imported into the NPU, and GPU surfaces shared with the GPU (VA surfaces, D3D textures).

#pragma once

#include "inference_backend/image.h"

#include <openvino/openvino.hpp>
#include <openvino/runtime/intel_npu/level_zero/level_zero.hpp>

#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

// Only declared here: dlstreamer/openvino/context.h needs OpenCL headers, which the targets that include this header
// do not have (Windows).
namespace dlstreamer {
class OpenVINOContext;
}

namespace InferenceBackend {
namespace OpenVino {

class ImageToTensorConverter {
  public:
    // gpu_context is only used for images that are GPU surfaces (VA surfaces, D3D textures); it may be null otherwise.
    explicit ImageToTensorConverter(std::shared_ptr<dlstreamer::OpenVINOContext> gpu_context);

    // One tensor per model input plane: 1 for packed and planar RGB, 2 for NV12 (Y, UV), 3 for I420 (Y, U, V).
    // The tensors reference the image memory, so the image must outlive them.
    std::vector<ov::Tensor> ImageToTensors(const Image &image);

  private:
    static bool ImageHasRoi(const Image &image);
    static size_t GetChannelsNum(int format);

    ov::Tensor ImageRgbpToTensor(const Image &image);
    ov::Tensor ImageRgbpDmabufToNpuTensor(const Image &image);
    ov::Tensor ImageRgbpClBufferToTensor(const Image &image);
    ov::Tensor ImageBgrxToTensor(const Image &image);
    std::vector<ov::Tensor> ImageNv12ToTensor(const Image &image);
    std::vector<ov::Tensor> ImageNv12SurfaceToTensor(const Image &image);
    std::vector<ov::Tensor> ImageD3dBgrxSurfaceToTensor(const Image &image);
    ov::Tensor ImageD3d12RgbpToNpuTensor(const Image &image);
    std::vector<ov::Tensor> ImageI420ToTensor(const Image &image) const;

    std::shared_ptr<dlstreamer::OpenVINOContext> gpu_context_;

    // Persistent NPU Level Zero context and per-DMA-BUF-fd remote tensor cache for the
    // VAAPI_SYSTEM zero-copy path (avoids re-creating a context and re-importing the fd
    // on every inference, which leaks NPU imports and stalls inference over time).
    std::unique_ptr<ov::intel_npu::level_zero::ZeroContext> npu_context_;
    std::unordered_map<int, ov::Tensor> npu_dmabuf_tensor_cache_;
    std::mutex npu_dmabuf_cache_mutex_;
    // Same for the D3D12 surface sharing path on NPU: remote tensors per D3D12 cross-adapter heap
    // NT handle. The producer owns the handles and keeps them open as long as it feeds this converter.
    std::unordered_map<void *, ov::Tensor> npu_d3d12_tensor_cache_;

    // Fix for https://github.com/open-edge-platform/dlstreamer/issues/1240: GPU remote tensors of the VA surfaces
    // shared with the GPU (VAAPI_SURFACE_SHARING path), cached per surface for the lifetime of this converter.
    // The surfaces are the VaApiImagePool buffers, which outlive the converter (see ImageNv12SurfaceToTensor).
    struct VaSurfaceKey {
        void *va_display;
        uint32_t va_surface_id;
        uint32_t width;
        uint32_t height;
        bool operator==(const VaSurfaceKey &o) const {
            return va_display == o.va_display && va_surface_id == o.va_surface_id && width == o.width &&
                   height == o.height;
        }
    };
    struct VaSurfaceKeyHash {
        size_t operator()(const VaSurfaceKey &k) const {
            size_t h = std::hash<void *>{}(k.va_display);
            h ^= std::hash<uint64_t>{}((uint64_t(k.va_surface_id) << 32) ^ (uint64_t(k.width) << 16) ^ k.height) +
                 0x9e3779b9 + (h << 6) + (h >> 2);
            return h;
        }
    };
    std::unordered_map<VaSurfaceKey, std::vector<ov::Tensor>, VaSurfaceKeyHash> va_surface_tensor_cache_;
    std::mutex va_surface_tensor_cache_mutex_;
};

} // namespace OpenVino
} // namespace InferenceBackend
