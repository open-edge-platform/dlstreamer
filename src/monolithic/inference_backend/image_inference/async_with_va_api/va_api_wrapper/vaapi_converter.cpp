/*******************************************************************************
 * Copyright (C) 2018-2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

#include "vaapi_converter.h"

#include "inference_backend/image_inference.h"
#include "inference_backend/pre_proc.h"
#include "safe_arithmetic.hpp"
#include "utils.h"

#include <drm/drm_fourcc.h>

#include <va/va_drmcommon.h>

#include <cstring>
#include <stdexcept>
#include <string>
#include <unistd.h>

using namespace InferenceBackend;

namespace {

// Use of this function has a higher priority, but there is a bug in the driver that does not yet allow it to be used
/*VASurfaceID ConvertVASurfaceFromDifferentDriverContext2(VaDpyWrapper display1, VASurfaceID surface1,
                                                        VaDpyWrapper display2, int rt_format, uint64_t &drm_fd_out) {
    VADRMPRIMESurfaceDescriptor drm_descriptor = VADRMPRIMESurfaceDescriptor();
    VA_CALL(display1.drvVtable().vaSyncSurface(display1.drvCtx(), surface1));
    VA_CALL(display1.drvVtable().vaExportSurfaceHandle(display1.drvCtx(), surface1,
                                                       VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                                       VA_EXPORT_SURFACE_READ_ONLY, &drm_descriptor));

    if (drm_descriptor.num_objects != 1)
        throw std::invalid_argument("Unexpected objects number");
    auto object = drm_descriptor.objects[0];
    drm_fd_out = object.fd;
    VASurfaceAttrib attribs[2] = {};
    attribs[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attribs[0].type = VASurfaceAttribMemoryType;
    attribs[0].value.type = VAGenericValueTypeInteger;
    attribs[0].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;

    attribs[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attribs[1].type = VASurfaceAttribExternalBufferDescriptor;
    attribs[1].value.type = VAGenericValueTypePointer;
    attribs[1].value.value.p = &drm_descriptor;

    VASurfaceID surface2 = VA_INVALID_SURFACE;
    VA_CALL(display2.drvVtable().vaCreateSurfaces2(display2.drvCtx(), rt_format, drm_descriptor.width,
                                                   drm_descriptor.height, &surface2, 1, attribs, 2));
    return surface2;
}*/

VASurfaceID ConvertVASurfaceFromDifferentDriverContext(VaDpyWrapper src_display, VASurfaceID src_surface,
                                                       VaDpyWrapper dst_display, int rt_format, uint64_t &drm_fd_out) {

    VADRMPRIMESurfaceDescriptor drm_descriptor = VADRMPRIMESurfaceDescriptor();
    {
        ITT_TASK("vaSyncSurface");
        const VAStatus status = src_display.drvVtable().vaSyncSurface(src_display.drvCtx(), src_surface);
        if (status == VA_STATUS_ERROR_DECODING_ERROR)
            throw FrameSyncError("the decoder flagged surface " + std::to_string(src_surface) +
                                     " as corrupted (vaSyncSurface sts=" + std::to_string(status) + " " +
                                     status_to_string(status) + ")",
                                 status);
        if (status == VA_STATUS_ERROR_OPERATION_FAILED)
            throw FrameSyncError("vaSyncSurface on the decoded surface " + std::to_string(src_surface) +
                                     " failed (sts=" + std::to_string(status) + " " + status_to_string(status) + ")",
                                 status);
        if (status != VA_STATUS_SUCCESS)
            throw std::runtime_error("vaSyncSurface failed, sts=" + std::to_string(status) + " " +
                                     status_to_string(status));
    }
    VA_CALL(src_display.drvVtable().vaExportSurfaceHandle(src_display.drvCtx(), src_surface,
                                                          VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                                          VA_EXPORT_SURFACE_READ_ONLY, &drm_descriptor));

    VASurfaceAttribExternalBuffers external = VASurfaceAttribExternalBuffers();
    external.width = drm_descriptor.width;
    external.height = drm_descriptor.height;
    external.pixel_format = drm_descriptor.fourcc;

    if (drm_descriptor.num_objects != 1)
        throw std::invalid_argument("Unexpected objects number");
    auto object = drm_descriptor.objects[0];
    external.num_buffers = 1;
    uint64_t drm_fd = object.fd;
    drm_fd_out = drm_fd;
    external.buffers = &drm_fd;
    external.data_size = object.size;
    external.flags = object.drm_format_modifier == DRM_FORMAT_MOD_LINEAR ? 0 : VA_SURFACE_EXTBUF_DESC_ENABLE_TILING;
    uint32_t k = 0;
    for (uint32_t i = 0; i < drm_descriptor.num_layers; i++) {
        for (uint32_t j = 0; j < drm_descriptor.layers[i].num_planes; j++) {
            external.pitches[k] = drm_descriptor.layers[i].pitch[j];
            external.offsets[k] = drm_descriptor.layers[i].offset[j];
            ++k;
        }
    }
    external.num_planes = k;

    VASurfaceAttrib attribs[2] = {};
    attribs[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attribs[0].type = VASurfaceAttribMemoryType;
    attribs[0].value.type = VAGenericValueTypeInteger;
    attribs[0].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME;

    attribs[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attribs[1].type = VASurfaceAttribExternalBufferDescriptor;
    attribs[1].value.type = VAGenericValueTypePointer;
    attribs[1].value.value.p = &external;

    VASurfaceID dst_surface = VA_INVALID_SURFACE;
    VA_CALL(dst_display.drvVtable().vaCreateSurfaces2(dst_display.drvCtx(), rt_format, drm_descriptor.width,
                                                      drm_descriptor.height, &dst_surface, 1, attribs, 2));
    return dst_surface;
}

// DRM fourcc of the layer of a DMA-BUF holding an image of this format
uint32_t DrmFormat(int fourcc) {
    switch (fourcc) {
    case FOURCC_NV12:
        return DRM_FORMAT_NV12;
    case FOURCC_I420:
        return DRM_FORMAT_YUV420;
    case FOURCC_BGRX:
        return DRM_FORMAT_XRGB8888;
    case FOURCC_BGRA:
        return DRM_FORMAT_ARGB8888;
    case FOURCC_RGBX:
        return DRM_FORMAT_XBGR8888;
    case FOURCC_RGBA:
        return DRM_FORMAT_ABGR8888;
    default:
        throw std::invalid_argument("Unsupported DMA-BUF image format");
    }
}

VASurfaceID ConvertDMABuf(VaDpyWrapper display, const Image &src, int rt_format) {
    if (src.type != MemoryType::DMA_BUFFER) {
        throw std::runtime_error("MemoryType=DMA_BUFFER expected");
    }

    // DRM_PRIME_2 passes the DRM format modifier: the DMA-BUFs of VA surfaces are usually tiled, and importing them
    // as linear reads every pixel from the wrong place. All planes are in one object and one layer.
    VADRMPRIMESurfaceDescriptor desc = VADRMPRIMESurfaceDescriptor();
    desc.fourcc = safe_convert<uint32_t>(src.format);
    desc.width = src.width;
    desc.height = src.height;
    desc.num_objects = 1;
    desc.objects[0].fd = src.dma_fd;
    // The size of the DMA-BUF itself: the planes of a VA surface take more than the sum of the plane sizes
    const off_t dma_buf_size = src.dma_fd >= 0 ? lseek(src.dma_fd, 0, SEEK_END) : -1;
    if (dma_buf_size > 0)
        lseek(src.dma_fd, 0, SEEK_SET);
    desc.objects[0].size = safe_convert<uint32_t>(dma_buf_size > 0 ? static_cast<size_t>(dma_buf_size) : src.size);
    desc.objects[0].drm_format_modifier = src.drm_format_modifier;
    desc.num_layers = 1;
    desc.layers[0].drm_format = DrmFormat(src.format);
    desc.layers[0].num_planes = Utils::GetPlanesCount(src.format);
    for (uint32_t i = 0; i < desc.layers[0].num_planes; i++) {
        desc.layers[0].object_index[i] = 0;
        desc.layers[0].offset[i] = src.offsets[i];
        desc.layers[0].pitch[i] = src.stride[i];
    }

    VASurfaceAttrib attribs[2] = {};
    attribs[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attribs[0].type = VASurfaceAttribMemoryType;
    attribs[0].value.type = VAGenericValueTypeInteger;
    attribs[0].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;

    attribs[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attribs[1].type = VASurfaceAttribExternalBufferDescriptor;
    attribs[1].value.type = VAGenericValueTypePointer;
    attribs[1].value.value.p = &desc;

    VASurfaceID va_surface_id;
    VA_CALL(display.drvVtable().vaCreateSurfaces2(display.drvCtx(), safe_convert<uint32_t>(rt_format), src.width,
                                                  src.height, &va_surface_id, 1, attribs, 2))

    return va_surface_id;
}

/* static VASurfaceID CreateVASurfaceFromAlignedBuffer(VADisplay dpy, Image &src) {
    if (src.type != InferenceBackend::MemoryType::SYSTEM) {
        throw std::runtime_error("MemoryType=SYSTEM expected");
    }

    VASurfaceAttribExternalBuffers external{};
    external.pixel_format = src.format;
    external.width = src.width;
    external.height = src.height;
    uintptr_t buffers[1] = {(uintptr_t)src.planes[0]};
    external.num_buffers = 1;
    external.buffers = buffers;
    external.flags = VA_SURFACE_ATTRIB_MEM_TYPE_USER_PTR;
    external.num_planes = GetPlanesCount(src.format);
    for (uint32_t i = 0; i < external.num_planes; i++) {
        external.pitches[i] = src.stride[i];
        external.offsets[i] = src.planes[i] - src.planes[0];
        external.data_size += src.stride[i] * src.height;
    }

    VASurfaceAttrib attribs[2]{};
    attribs[0].type = (VASurfaceAttribType)VASurfaceAttribMemoryType;
    attribs[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attribs[0].value.type = VAGenericValueTypeInteger;
    attribs[0].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_USER_PTR;

    attribs[1].type = (VASurfaceAttribType)VASurfaceAttribExternalBufferDescriptor;
    attribs[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attribs[1].value.type = VAGenericValueTypePointer;
    attribs[1].value.value.p = (void *)&external;

    VASurfaceID va_surface_id;
    VA_CALL(vaCreateSurfaces(dpy, FourCc2RTFormat(src.format), src.width, src.height, &va_surface_id, 1, attribs,
2))

    return va_surface_id;
}*/

} // anonymous namespace

VaApiConverter::VaApiConverter(VaApiContext *context) : _context(context) {
    if (!context)
        throw std::runtime_error("VaApiContext is null. VaConverter requires not nullptr context.");
}

void VaApiConverter::SetupPipelineRegionsWithCustomParams(const InputImageLayerDesc::Ptr &pre_proc_info,
                                                          uint16_t src_width, uint16_t src_height, uint16_t dst_width,
                                                          uint16_t dst_height, VARectangle &src_surface_region,
                                                          VARectangle &dst_surface_region,
                                                          VAProcPipelineParameterBuffer &pipeline_param,
                                                          const ImageTransformationParams::Ptr &image_transform_info) {
    // Padding preparations
    uint16_t padding_x = 0;
    uint16_t padding_y = 0;
    uint32_t background_color = 0xff000000;
    if (pre_proc_info->doNeedPadding() && (!image_transform_info || !image_transform_info->WasPadding())) {
        const auto &padding = pre_proc_info->getPadding();
        padding_x = safe_convert<uint16_t>(padding.stride_x);
        padding_y = safe_convert<uint16_t>(padding.stride_y);
        const auto &fill_value = padding.fill_value;
        background_color |=
            static_cast<uint32_t>(fill_value.at(0) * pow(2, 16) + fill_value.at(1) * pow(2, 8) + fill_value.at(2));
    }

    dst_surface_region.x = safe_convert<int16_t>(padding_x);
    dst_surface_region.y = safe_convert<int16_t>(padding_y);

    if (padding_x * 2 > dst_width || padding_y * 2 > dst_height) {
        throw std::out_of_range("Invalid padding in relation to size");
    }

    uint16_t input_width_except_padding = dst_width - (padding_x * 2);
    uint16_t input_height_except_padding = dst_height - (padding_y * 2);

    // Resize preparations
    // Central-resize crops the source directly, so the regular resize step must not run before it
    const bool central_resize =
        pre_proc_info->doNeedCrop() && pre_proc_info->getCropType() == InputImageLayerDesc::Crop::CENTRAL_RESIZE;
    double resize_scale_param_x = 1;
    double resize_scale_param_y = 1;
    if (!central_resize && pre_proc_info->doNeedResize() &&
        (src_surface_region.width != input_width_except_padding ||
         src_surface_region.height != input_height_except_padding)) {
        if (pre_proc_info->isAspectRatioMultipleOfResize()) {
            throw std::runtime_error("Aspect-ratio-multiple-of resize is supported only by the OpenCV preprocessor");
        }
        double additional_crop_scale_param = 1;
        if (pre_proc_info->doNeedCrop() && pre_proc_info->doNeedResize()) {
            additional_crop_scale_param = 1.125;
        }

        if (src_surface_region.width)
            resize_scale_param_x = safe_convert<double>(input_width_except_padding) / src_surface_region.width;

        if (src_surface_region.height)
            resize_scale_param_y = safe_convert<double>(input_height_except_padding) / src_surface_region.height;

        if (pre_proc_info->getResizeType() == InputImageLayerDesc::Resize::ASPECT_RATIO) {
            resize_scale_param_x = resize_scale_param_y = std::min(resize_scale_param_x, resize_scale_param_y);
        }

        resize_scale_param_x *= additional_crop_scale_param;
        resize_scale_param_y *= additional_crop_scale_param;

        // Resize in future pipeline
        dst_surface_region.width = safe_convert<uint16_t>(src_surface_region.width * resize_scale_param_x + 0.5);
        dst_surface_region.height = safe_convert<uint16_t>(src_surface_region.height * resize_scale_param_y + 0.5);

        if (image_transform_info)
            image_transform_info->ResizeHasDone(resize_scale_param_x, resize_scale_param_y);
    }

    // Crop preparations
    if (pre_proc_info->doNeedCrop() && (dst_surface_region.width != input_width_except_padding ||
                                        dst_surface_region.height != input_height_except_padding)) {
        uint16_t cropped_border_x = 0;
        uint16_t cropped_border_y = 0;

        if (dst_surface_region.width > input_width_except_padding)
            cropped_border_x = dst_surface_region.width - input_width_except_padding;
        if (dst_surface_region.height > input_height_except_padding)
            cropped_border_y = dst_surface_region.height - input_height_except_padding;

        uint16_t cropped_width = dst_surface_region.width - cropped_border_x;
        uint16_t cropped_height = dst_surface_region.height - cropped_border_y;

        if (central_resize) {
            // Center-crop within the current source region (ROI); an empty region means the full frame
            if (src_surface_region.width == 0 || src_surface_region.height == 0) {
                src_surface_region.x = 0;
                src_surface_region.y = 0;
                src_surface_region.width = src_width;
                src_surface_region.height = src_height;
            }
            const auto crop = InputImageLayerDesc::CalculateCentralResizeCrop(
                src_surface_region.width, src_surface_region.height, input_width_except_padding,
                input_height_except_padding);

            src_surface_region.x = safe_convert<int16_t>(src_surface_region.x + crop.x);
            src_surface_region.y = safe_convert<int16_t>(src_surface_region.y + crop.y);
            src_surface_region.width = safe_convert<uint16_t>(crop.width);
            src_surface_region.height = safe_convert<uint16_t>(crop.height);
            pipeline_param.surface_region = &src_surface_region;

            dst_surface_region.width = input_width_except_padding;
            dst_surface_region.height = input_height_except_padding;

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

            // Should have this size after src_crop & src_resize
            dst_surface_region.width = cropped_width;
            dst_surface_region.height = cropped_height;

            if (image_transform_info)
                image_transform_info->CropHasDone(cropped_border_x, cropped_border_y);

            cropped_border_x = safe_convert<uint16_t>(safe_convert<double>(cropped_border_x) / resize_scale_param_x);
            cropped_border_y = safe_convert<uint16_t>(safe_convert<double>(cropped_border_y) / resize_scale_param_y);
            cropped_width = safe_convert<uint16_t>(safe_convert<double>(cropped_width) / resize_scale_param_x);
            cropped_height = safe_convert<uint16_t>(safe_convert<double>(cropped_height) / resize_scale_param_y);

            // Actualy we crop src before resize to get 1 preproc pipeline instead 2 (src->dst_resized + dst_resized ->
            // cropped)
            src_surface_region.x += cropped_border_x;
            src_surface_region.y += cropped_border_y;
            src_surface_region.width = cropped_width;
            src_surface_region.height = cropped_height;
        }
    }

    // Add padding for The padding and padding from aspect-ratio resize
    dst_surface_region.x = (dst_width - dst_surface_region.width) / 2;
    dst_surface_region.y = (dst_height - dst_surface_region.height) / 2;

    if (image_transform_info)
        image_transform_info->PaddingHasDone(safe_convert<size_t>(dst_surface_region.x),
                                             safe_convert<size_t>(dst_surface_region.y));

    pipeline_param.output_region = &dst_surface_region;
    pipeline_param.output_background_color = background_color;
}

void VaApiConverter::Convert(const Image &src, VaApiImage &va_api_dst, const InputImageLayerDesc::Ptr &pre_proc_info,
                             const ImageTransformationParams::Ptr &image_transform_info) {

    VASurfaceID src_surface = VA_INVALID_SURFACE;
    Image &dst = va_api_dst.image;

    uint64_t fd = 0;
    bool owns_src_surface = false;
    if (src.type == MemoryType::VAAPI) {
        if (src.va_display != dst.va_display) {
            src_surface =
                ConvertVASurfaceFromDifferentDriverContext(VaDpyWrapper::fromHandle(src.va_display), src.va_surface_id,
                                                           _context->Display(), _context->RTFormat(), fd);
            owns_src_surface = true;
        } else {
            src_surface = src.va_surface_id;
        }
    } else if (src.type == MemoryType::DMA_BUFFER) {
        src_surface = ConvertDMABuf(_context->Display(), src, _context->RTFormat());
        owns_src_surface = true;
    } else {
        throw std::runtime_error("VaApiConverter::Convert: unsupported MemoryType.");
    }

    VAProcPipelineParameterBuffer pipeline_param;
    std::memset(&pipeline_param, 0, sizeof(pipeline_param));

    pipeline_param.surface = src_surface;

    // Scale and csc mode
    pipeline_param.filter_flags = va_api_dst.scaling_flags;

    // Set the pipeline_flags respectively along with filter_flags
    pipeline_param.pipeline_flags = 0;
    if (pipeline_param.filter_flags == VA_FILTER_SCALING_FAST) {
        pipeline_param.pipeline_flags = VA_PROC_PIPELINE_FAST;
    }

    // Crop ROI
    VARectangle src_surface_region = {.x = safe_convert<int16_t>(src.rect.x),
                                      .y = safe_convert<int16_t>(src.rect.y),
                                      .width = safe_convert<uint16_t>(src.rect.width),
                                      .height = safe_convert<uint16_t>(src.rect.height)};
    if (src_surface_region.width > 0 && src_surface_region.height > 0)
        pipeline_param.surface_region = &src_surface_region;

    // Resize to this Rect
    VARectangle dst_surface_region = {.x = static_cast<int16_t>(0),
                                      .y = static_cast<int16_t>(0),
                                      .width = src_surface_region.width,
                                      .height = src_surface_region.height};

    if (pre_proc_info && pre_proc_info->isDefined()) {
        SetupPipelineRegionsWithCustomParams(pre_proc_info, safe_convert<uint16_t>(src.width),
                                             safe_convert<uint16_t>(src.height), safe_convert<uint16_t>(dst.width),
                                             safe_convert<uint16_t>(dst.height), src_surface_region, dst_surface_region,
                                             pipeline_param, image_transform_info);

    } else {
        // Just a resize in that case
        dst_surface_region = {.x = static_cast<int16_t>(0),
                              .y = static_cast<int16_t>(0),
                              .width = safe_convert<uint16_t>(dst.width),
                              .height = safe_convert<uint16_t>(dst.height)};

        pipeline_param.output_region = &dst_surface_region;
    }

    // execute pre-proc pipeline
    auto context = _context->Display().drvCtx();
    VABufferID pipeline_param_buf_id = VA_INVALID_ID;
    VA_CALL(_context->Display().drvVtable().vaCreateBuffer(context, _context->Id(), VAProcPipelineParameterBufferType,
                                                           sizeof(pipeline_param), 1, &pipeline_param,
                                                           &pipeline_param_buf_id));

    {
        // One picture sequence at a time on this converter's VA context. The lock used to be process-wide (crashes
        // were seen on media driver 21.x), which made every element wait for the VPP of every other element: on
        // small ROIs vaEndPicture blocks for ~0.4 ms, so pipelines with several models on many ROIs were capped.
        std::lock_guard<std::mutex> lock(_convert_mutex);
        VA_CALL(_context->Display().drvVtable().vaBeginPicture(context, _context->Id(), dst.va_surface_id));
        VA_CALL(_context->Display().drvVtable().vaRenderPicture(context, _context->Id(), &pipeline_param_buf_id, 1));
        VA_CALL(_context->Display().drvVtable().vaEndPicture(context, _context->Id()));
    }

    VA_CALL(_context->Display().drvVtable().vaDestroyBuffer(context, pipeline_param_buf_id));

    if (owns_src_surface)
        VA_CALL(_context->Display().drvVtable().vaDestroySurfaces(context, &src_surface, 1));

    if (src.type == MemoryType::VAAPI && owns_src_surface)
        if (close(fd) == -1)
            throw std::runtime_error("VaApiConverter::Convert: close fd failed.");
}
