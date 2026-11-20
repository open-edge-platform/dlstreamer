/*******************************************************************************
 * Copyright (C) 2025-2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

#include "d3d11_converter.h"

#include "dlstreamer/d3d11/device_lock.h"
#include "inference_backend/gst_colorimetry.h"
#include "inference_backend/logger.h"
#include "inference_backend/pre_proc.h"
#include "safe_arithmetic.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <string>

using namespace InferenceBackend;

namespace {

GstVideoFormat DXGIFormatToGst(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_NV12:
        return GST_VIDEO_FORMAT_NV12;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
        return GST_VIDEO_FORMAT_BGRA;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
        return GST_VIDEO_FORMAT_RGBA;
    case DXGI_FORMAT_B8G8R8X8_UNORM:
        return GST_VIDEO_FORMAT_BGRx;
    default:
        return GST_VIDEO_FORMAT_UNKNOWN;
    }
}

// GstD3D11Converter "border-color" is ARGB with 16 bits per channel.
uint64_t MakeBorderColor(uint8_t r, uint8_t g, uint8_t b) {
    auto expand = [](uint8_t v) { return static_cast<uint64_t>(v) * 257u; };
    return (0xffffULL << 48) | (expand(r) << 32) | (expand(g) << 16) | expand(b);
}

} // namespace

D3D11Converter::D3D11Converter(GstD3D11Device *device, uint32_t src_width, uint32_t src_height, DXGI_FORMAT src_format,
                               uint32_t dst_width, uint32_t dst_height, DXGI_FORMAT dst_format,
                               const YuvColorimetry &src_colorimetry)
    : _device(device), _src_width(src_width), _src_height(src_height), _dst_width(dst_width), _dst_height(dst_height),
      _src_format(src_format) {

    if (!device)
        throw std::invalid_argument("D3D11Converter: device is null");

    GstVideoFormat gst_src_fmt = DXGIFormatToGst(src_format);
    GstVideoFormat gst_dst_fmt = DXGIFormatToGst(dst_format);

    if (gst_src_fmt == GST_VIDEO_FORMAT_UNKNOWN || gst_dst_fmt == GST_VIDEO_FORMAT_UNKNOWN)
        throw std::invalid_argument("D3D11Converter: unsupported format");

    GstVideoInfo in_info, out_info;
    gst_video_info_set_format(&in_info, gst_src_fmt, src_width, src_height);
    SetYuvColorimetry(in_info, src_colorimetry);
    gst_video_info_set_format(&out_info, gst_dst_fmt, dst_width, dst_height);

    // Prefer the shader backend; the video processor is kept only as a fallback for inputs
    // without a shader resource view. The video processor stalls when the source rect changes
    // between calls (per-ROI inference): each blit then serializes with the GPU work in flight,
    // which made per-ROI classification ~4x slower than with the shader backend.
    GstStructure *config = gst_structure_new(
        "converter-config", GST_D3D11_CONVERTER_OPT_BACKEND, GST_TYPE_D3D11_CONVERTER_BACKEND,
        static_cast<guint>(GST_D3D11_CONVERTER_BACKEND_SHADER | GST_D3D11_CONVERTER_BACKEND_VIDEO_PROCESSOR), nullptr);

    _converter = gst_d3d11_converter_new(_device, &in_info, &out_info, config);
    if (!_converter)
        throw std::runtime_error("D3D11Converter: Failed to create GstD3D11Converter");

    // Enable fill-border for padding support
    g_object_set(_converter, "fill-border", TRUE, nullptr);

    std::string src_colors;
    if (GST_VIDEO_INFO_IS_YUV(&in_info)) {
        const YuvColorimetry colorimetry = YuvColorimetryFromVideoInfo(in_info);
        src_colors =
            std::string(", ") + colorimetry.MatrixName() + (colorimetry.full_range ? " full" : " limited") + " range";
    }
    GVA_INFO("D3D11Converter created: %ux%u (fmt=%u%s) -> %ux%u (fmt=%u)", src_width, src_height, src_format,
             src_colors.c_str(), dst_width, dst_height, dst_format);
}

D3D11Converter::~D3D11Converter() {
    if (_srv_fallback_buf) {
        gst_buffer_unref(_srv_fallback_buf);
        _srv_fallback_buf = nullptr;
    }
    if (_converter) {
        gst_object_unref(_converter);
        _converter = nullptr;
    }
}

void D3D11Converter::SetupPreprocessing(const InputImageLayerDesc::Ptr &pre_proc_info,
                                        const ImageTransformationParams::Ptr &image_transform_info, uint32_t src_rect_x,
                                        uint32_t src_rect_y, uint32_t src_rect_w, uint32_t src_rect_h) {
    uint16_t src_rect_width = safe_convert<uint16_t>(src_rect_w);
    uint16_t src_rect_height = safe_convert<uint16_t>(src_rect_h);

    // Padding preparations
    uint16_t padding_x = 0;
    uint16_t padding_y = 0;
    uint64_t background_color = MakeBorderColor(0, 0, 0);
    if (pre_proc_info->doNeedPadding() && (!image_transform_info || !image_transform_info->WasPadding())) {
        const auto &padding = pre_proc_info->getPadding();
        padding_x = safe_convert<uint16_t>(padding.stride_x);
        padding_y = safe_convert<uint16_t>(padding.stride_y);
        const auto &fill_value = padding.fill_value;
        background_color =
            MakeBorderColor(static_cast<uint8_t>(fill_value.at(0)), static_cast<uint8_t>(fill_value.at(1)),
                            static_cast<uint8_t>(fill_value.at(2)));
    }

    if (padding_x * 2 > _dst_width || padding_y * 2 > _dst_height)
        throw std::out_of_range("Invalid padding in relation to size");

    uint16_t input_width_except_padding = _dst_width - (padding_x * 2);
    uint16_t input_height_except_padding = _dst_height - (padding_y * 2);

    uint16_t dst_region_width = src_rect_width;
    uint16_t dst_region_height = src_rect_height;

    // Resize preparations
    // Central-resize crops the source directly, so the regular resize step must not run before it
    const bool central_resize =
        pre_proc_info->doNeedCrop() && pre_proc_info->getCropType() == InputImageLayerDesc::Crop::CENTRAL_RESIZE;
    double resize_scale_param_x = 1;
    double resize_scale_param_y = 1;
    if (!central_resize && pre_proc_info->doNeedResize() &&
        (src_rect_width != input_width_except_padding || src_rect_height != input_height_except_padding)) {
        if (pre_proc_info->isAspectRatioMultipleOfResize()) {
            throw std::runtime_error("Aspect-ratio-multiple-of resize is supported only by the OpenCV preprocessor");
        }
        double additional_crop_scale_param = 1;
        if (pre_proc_info->doNeedCrop() && pre_proc_info->doNeedResize())
            additional_crop_scale_param = 1.125;

        if (src_rect_width)
            resize_scale_param_x = safe_convert<double>(input_width_except_padding) / src_rect_width;
        if (src_rect_height)
            resize_scale_param_y = safe_convert<double>(input_height_except_padding) / src_rect_height;

        const auto resize_type = pre_proc_info->getResizeType();
        if (resize_type == InputImageLayerDesc::Resize::ASPECT_RATIO ||
            resize_type == InputImageLayerDesc::Resize::ASPECT_RATIO_PAD)
            resize_scale_param_x = resize_scale_param_y = (std::min)(resize_scale_param_x, resize_scale_param_y);

        resize_scale_param_x *= additional_crop_scale_param;
        resize_scale_param_y *= additional_crop_scale_param;

        dst_region_width = safe_convert<uint16_t>(src_rect_width * resize_scale_param_x + 0.5);
        dst_region_height = safe_convert<uint16_t>(src_rect_height * resize_scale_param_y + 0.5);

        if (image_transform_info)
            image_transform_info->ResizeHasDone(resize_scale_param_x, resize_scale_param_y);
    }

    // Crop preparations
    if (pre_proc_info->doNeedCrop() &&
        (dst_region_width != input_width_except_padding || dst_region_height != input_height_except_padding)) {
        uint16_t cropped_border_x = 0;
        uint16_t cropped_border_y = 0;

        if (dst_region_width > input_width_except_padding)
            cropped_border_x = dst_region_width - input_width_except_padding;
        if (dst_region_height > input_height_except_padding)
            cropped_border_y = dst_region_height - input_height_except_padding;

        uint16_t cropped_width = dst_region_width - cropped_border_x;
        uint16_t cropped_height = dst_region_height - cropped_border_y;

        if (central_resize) {
            // Center-crop within the source region (ROI or full frame)
            const auto crop = InputImageLayerDesc::CalculateCentralResizeCrop(
                src_rect_width, src_rect_height, input_width_except_padding, input_height_except_padding);

            src_rect_x += safe_convert<uint32_t>(crop.x);
            src_rect_y += safe_convert<uint32_t>(crop.y);
            src_rect_w = safe_convert<uint32_t>(crop.width);
            src_rect_h = safe_convert<uint32_t>(crop.height);

            dst_region_width = input_width_except_padding;
            dst_region_height = input_height_except_padding;

            if (image_transform_info)
                image_transform_info->CropThenResizeHasDone(
                    crop.x, crop.y, safe_convert<double>(input_width_except_padding) / crop.width,
                    safe_convert<double>(input_height_except_padding) / crop.height);
        } else {
            switch (pre_proc_info->getCropType()) {
            case InputImageLayerDesc::Crop::CENTRAL:
                cropped_border_x /= 2;
                cropped_border_y /= 2;
                break;
            case InputImageLayerDesc::Crop::TOP_LEFT:
                cropped_border_x = 0;
                cropped_border_y = 0;
                break;
            case InputImageLayerDesc::Crop::TOP_RIGHT:
                cropped_border_y = 0;
                break;
            case InputImageLayerDesc::Crop::BOTTOM_LEFT:
                cropped_border_x = 0;
                break;
            case InputImageLayerDesc::Crop::BOTTOM_RIGHT:
                break;
            default:
                throw std::runtime_error("Unknown crop format.");
            }

            dst_region_width = cropped_width;
            dst_region_height = cropped_height;

            if (image_transform_info)
                image_transform_info->CropHasDone(cropped_border_x, cropped_border_y);

            // Apply crop to source rectangle (reverse scale for source coordinates)
            uint16_t src_crop_x = safe_convert<uint16_t>(safe_convert<double>(cropped_border_x) / resize_scale_param_x);
            uint16_t src_crop_y = safe_convert<uint16_t>(safe_convert<double>(cropped_border_y) / resize_scale_param_y);
            uint16_t src_crop_w = safe_convert<uint16_t>(safe_convert<double>(cropped_width) / resize_scale_param_x);
            uint16_t src_crop_h = safe_convert<uint16_t>(safe_convert<double>(cropped_height) / resize_scale_param_y);

            src_rect_x += src_crop_x;
            src_rect_y += src_crop_y;
            src_rect_w = src_crop_w;
            src_rect_h = src_crop_h;
        }
    }

    // Compute final destination rect: centered, the rest is padding. Aspect-ratio-pad (Model API's "fit_to_window")
    // places it at the top-left corner instead, padded at the bottom and right, as the OpenCV pre-processing does.
    int dest_x = 0;
    int dest_y = 0;
    if (pre_proc_info->getResizeType() != InputImageLayerDesc::Resize::ASPECT_RATIO_PAD) {
        dest_x = (_dst_width - dst_region_width) / 2;
        dest_y = (_dst_height - dst_region_height) / 2;
    }

    if (image_transform_info)
        image_transform_info->PaddingHasDone(dest_x, dest_y);

    // Apply to GstD3D11Converter properties
    g_object_set(_converter, "src-x", static_cast<gint>(src_rect_x), "src-y", static_cast<gint>(src_rect_y),
                 "src-width", static_cast<gint>(src_rect_w), "src-height", static_cast<gint>(src_rect_h), "dest-x",
                 static_cast<gint>(dest_x), "dest-y", static_cast<gint>(dest_y), "dest-width",
                 static_cast<gint>(dst_region_width), "dest-height", static_cast<gint>(dst_region_height),
                 "border-color", background_color, nullptr);
}

// The shader backend samples the source through a shader resource view, but decoder DPB
// textures (e.g. from d3d11h264dec) are often created without D3D11_BIND_SHADER_RESOURCE.
// GstD3D11Converter would then fall back to the video processor, so copy the frame's array
// slice into an SRV-capable texture instead. The copy is a plain GPU copy of one frame.
GstBuffer *D3D11Converter::PrepareShaderInput(GstBuffer *src_buffer) {
    GstMemory *mem = gst_buffer_peek_memory(src_buffer, 0);
    if (!mem || !gst_is_d3d11_memory(mem))
        return src_buffer;
    auto *src_dmem = GST_D3D11_MEMORY_CAST(mem);
    if (gst_d3d11_memory_get_shader_resource_view_size(src_dmem) > 0)
        return src_buffer;

    D3D11_TEXTURE2D_DESC src_desc;
    if (!gst_d3d11_memory_get_texture_desc(src_dmem, &src_desc))
        throw std::runtime_error("D3D11Converter: failed to get source texture desc");

    if (_srv_fallback_buf) {
        D3D11_TEXTURE2D_DESC fb_desc;
        gst_d3d11_memory_get_texture_desc(GST_D3D11_MEMORY_CAST(gst_buffer_peek_memory(_srv_fallback_buf, 0)),
                                          &fb_desc);
        if (fb_desc.Width != src_desc.Width || fb_desc.Height != src_desc.Height || fb_desc.Format != src_desc.Format) {
            gst_buffer_unref(_srv_fallback_buf);
            _srv_fallback_buf = nullptr;
        }
    }
    if (!_srv_fallback_buf) {
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = src_desc.Width;
        desc.Height = src_desc.Height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = src_desc.Format;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        GstMemory *fb_mem = gst_d3d11_allocator_alloc(nullptr, _device, &desc);
        if (!fb_mem)
            throw std::runtime_error("D3D11Converter: failed to allocate shader input texture");
        _srv_fallback_buf = gst_buffer_new();
        gst_buffer_append_memory(_srv_fallback_buf, fb_mem);
        GVA_INFO("D3D11Converter: source texture has no shader resource view, copying to %ux%u texture", src_desc.Width,
                 src_desc.Height);
    }

    GstMemory *fb_mem = gst_buffer_peek_memory(_srv_fallback_buf, 0);
    GstMapInfo src_map, dst_map;
    if (!gst_memory_map(mem, &src_map, static_cast<GstMapFlags>(GST_MAP_READ | GST_MAP_D3D11)))
        throw std::runtime_error("D3D11Converter: failed to map source texture");
    if (!gst_memory_map(fb_mem, &dst_map, static_cast<GstMapFlags>(GST_MAP_WRITE | GST_MAP_D3D11))) {
        gst_memory_unmap(mem, &src_map);
        throw std::runtime_error("D3D11Converter: failed to map shader input texture");
    }
    {
        dlstreamer::D3D11DeviceLock lock(_device);
        gst_d3d11_device_get_device_context_handle(_device)->CopySubresourceRegion(
            reinterpret_cast<ID3D11Resource *>(dst_map.data), 0, 0, 0, 0,
            reinterpret_cast<ID3D11Resource *>(src_map.data), gst_d3d11_memory_get_subresource_index(src_dmem),
            nullptr);
    }
    gst_memory_unmap(fb_mem, &dst_map);
    gst_memory_unmap(mem, &src_map);
    return _srv_fallback_buf;
}

void D3D11Converter::Convert(GstBuffer *src_buffer, GstBuffer *dst_buffer,
                             const InputImageLayerDesc::Ptr &pre_proc_info,
                             const ImageTransformationParams::Ptr &image_transform_info,
                             const Rectangle<uint32_t> &roi) {
    if (!src_buffer || !dst_buffer)
        throw std::invalid_argument("D3D11Converter::Convert: null buffer");

    // Source rect = logical frame size; decoder DPB textures are padded to the codec
    // macroblock alignment (e.g. 360 -> 368 rows), so the texture desc must not be used.
    uint32_t src_rect_x = 0;
    uint32_t src_rect_y = 0;
    uint32_t src_rect_w = _src_width;
    uint32_t src_rect_h = _src_height;

    if (roi.width > 0 && roi.height > 0) {
        // Clamp to the frame: ROI coordinates come from detection metadata and may be
        // rounded outside the frame by a pixel.
        src_rect_x = (std::min)(roi.x, _src_width);
        src_rect_y = (std::min)(roi.y, _src_height);
        src_rect_w = (std::min)(roi.width, _src_width - src_rect_x);
        src_rect_h = (std::min)(roi.height, _src_height - src_rect_y);
    }

    if (src_rect_w == 0 || src_rect_h == 0)
        throw std::runtime_error("D3D11Converter::Convert: empty source region");

    if (pre_proc_info && pre_proc_info->isDefined()) {
        SetupPreprocessing(pre_proc_info, image_transform_info, src_rect_x, src_rect_y, src_rect_w, src_rect_h);
    } else {
        // Simple resize: source region (ROI or full surface) to full destination
        g_object_set(_converter, "src-x", static_cast<gint>(src_rect_x), "src-y", static_cast<gint>(src_rect_y),
                     "src-width", static_cast<gint>(src_rect_w), "src-height", static_cast<gint>(src_rect_h), "dest-x",
                     0, "dest-y", 0, "dest-width", static_cast<gint>(_dst_width), "dest-height",
                     static_cast<gint>(_dst_height), nullptr);
    }

    // GstD3D11Converter handles device locking internally
    if (!gst_d3d11_converter_convert_buffer(_converter, PrepareShaderInput(src_buffer), dst_buffer)) {
        throw std::runtime_error("D3D11Converter::Convert: gst_d3d11_converter_convert_buffer failed");
    }
}
