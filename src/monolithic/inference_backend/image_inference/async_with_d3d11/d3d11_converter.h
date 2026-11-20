/*******************************************************************************
 * Copyright (C) 2025-2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

#pragma once

#include "inference_backend/image.h"
#include "inference_backend/input_image_layer_descriptor.h"

#include <memory>

#include <gst/d3d11/gstd3d11.h>

namespace InferenceBackend {

class D3D11Converter {
  public:
    // src_colorimetry: of a YUV source, from its caps. Unknown, GStreamer's default for the frame size applies.
    D3D11Converter(GstD3D11Device *device, uint32_t src_width, uint32_t src_height, DXGI_FORMAT src_format,
                   uint32_t dst_width, uint32_t dst_height, DXGI_FORMAT dst_format,
                   const YuvColorimetry &src_colorimetry = {});
    ~D3D11Converter();

    D3D11Converter(const D3D11Converter &) = delete;
    D3D11Converter &operator=(const D3D11Converter &) = delete;

    // roi selects the source sub-rectangle to preprocess. A zero-sized roi means "use the
    // whole surface" (full-frame inference).
    void Convert(GstBuffer *src_buffer, GstBuffer *dst_buffer, const InputImageLayerDesc::Ptr &pre_proc_info = nullptr,
                 const ImageTransformationParams::Ptr &image_transform_info = nullptr,
                 const Rectangle<uint32_t> &roi = {});

  private:
    GstD3D11Device *_device;
    GstD3D11Converter *_converter = nullptr;
    // SRV-capable copy of the source, for inputs the shader backend cannot sample directly.
    GstBuffer *_srv_fallback_buf = nullptr;
    uint32_t _src_width, _src_height;
    uint32_t _dst_width, _dst_height;
    DXGI_FORMAT _src_format;

    GstBuffer *PrepareShaderInput(GstBuffer *src_buffer);

    void SetupPreprocessing(const InputImageLayerDesc::Ptr &pre_proc_info,
                            const ImageTransformationParams::Ptr &image_transform_info, uint32_t src_rect_x,
                            uint32_t src_rect_y, uint32_t src_rect_w, uint32_t src_rect_h);
};

} // namespace InferenceBackend
