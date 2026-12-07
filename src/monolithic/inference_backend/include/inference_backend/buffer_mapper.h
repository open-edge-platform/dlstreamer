/*******************************************************************************
 * Copyright (C) 2022-2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

#pragma once

#include "dlstreamer/gst/mappers/gst_to_cpu.h"
#ifndef _WIN32
#include "dlstreamer/gst/mappers/gst_to_dma.h"
#include "dlstreamer/gst/mappers/gst_to_vaapi.h"
#else
#include "dlstreamer/gst/mappers/gst_to_d3d11.h"
#include "dlstreamer/gst/mappers/gst_to_d3d12.h"
#endif
#include "inference_backend/image.h"

namespace InferenceBackend {

// This class is used as shim between dlstreamer::Frame and InferenceBackend::Image
// The whole mapping process is handled by dlstreamer::Mapper
class BufferToImageMapper final {
  public:
    BufferToImageMapper(InferenceBackend::MemoryType memory_type, const GstVideoInfo *video_info,
                        dlstreamer::MemoryMapperPtr mapper)
        : _memory_type(memory_type), _video_info(video_info), _mapper(mapper) {
    }
    ~BufferToImageMapper() = default;

    InferenceBackend::MemoryType memoryType() const {
        return _memory_type;
    }

    InferenceBackend::ImagePtr map(GstBuffer *gst_buffer, GstMapFlags flags) {
        if (_memory_type == MemoryType::VULKAN)
            return mapVulkan(gst_buffer);

        auto gbuffer = std::make_shared<dlstreamer::GSTFrame>(gst_buffer, _video_info);
        int mode = 0;
        if (flags & GST_MAP_READ)
            mode |= static_cast<int>(dlstreamer::AccessMode::Read);
        if (flags & GST_MAP_WRITE)
            mode |= static_cast<int>(dlstreamer::AccessMode::Write);

        dlstreamer::FramePtr buffer = _mapper->map(gbuffer, static_cast<dlstreamer::AccessMode>(mode));

        ImagePtr image;
        if (_memory_type == MemoryType::SYSTEM) {
            // For system memory, the buffer must remain mapped the lifetime of the image
            auto deleter = [buffer](Image *img) mutable {
                buffer.reset();
                delete img;
            };
            image = {new Image(), deleter};
        } else {
            // For VAAPI and DMA - we don't care because we only need handles.
            image = std::make_shared<Image>();
        }

        image->format = buffer->format();
        size_t size = 0;
        for (size_t i = 0; i < buffer->num_tensors(); i++) {
            auto tensor = buffer->tensor(i);
            auto &info = tensor->info();
            dlstreamer::ImageInfo image_info(info);
            if (_memory_type == MemoryType::SYSTEM || _memory_type == MemoryType::USM_DEVICE_POINTER)
                image->planes[i] = static_cast<uint8_t *>(tensor->data());
            else
                image->planes[i] = nullptr;
            image->offsets[i] = tensor->handle(dlstreamer::tensor::key::offset, 0);
            image->stride[i] = image_info.width_stride();
            size += info.nbytes();
        }
        auto tensor0 = buffer->tensor(0);
        auto info0 = tensor0->info();
        dlstreamer::ImageInfo image_info0(info0);
        image->width = image_info0.width();
        image->height = image_info0.height();
        image->size = size;
        image->type = _memory_type;
#ifndef _WIN32
        if (_memory_type == MemoryType::VAAPI) {
            image->va_surface_id = dlstreamer::ptr_cast<dlstreamer::VAAPITensor>(tensor0)->va_surface();
            image->va_display = tensor0->context()->handle(dlstreamer::VAAPIContext::key::va_display);
        };
        image->dma_fd = tensor0->handle(dlstreamer::tensor::key::dma_fd, 0);
        image->drm_format_modifier = static_cast<uint64_t>(tensor0->handle(dlstreamer::tensor::key::drm_modifier, 0));
#else
        if (_memory_type == MemoryType::D3D11) {
            auto d3d11_tensor = dlstreamer::ptr_cast<dlstreamer::D3D11Tensor>(tensor0);
            image->d3d11_texture = d3d11_tensor->d3d11_texture();
            image->d3d11_subresource_index = static_cast<uint32_t>(d3d11_tensor->subresource_index());
            // No context when the upstream device query failed: the consumer then takes the
            // device from the GstMemory.
            if (auto context = tensor0->context())
                image->gst_d3d11_device = context->handle(dlstreamer::D3D11Context::key::d3d11_device);
            image->gst_d3d11_memory =
                reinterpret_cast<void *>(d3d11_tensor->handle(dlstreamer::tensor::key::gst_memory, 0));
        } else if (_memory_type == MemoryType::D3D12) {
            auto d3d12_tensor = dlstreamer::ptr_cast<dlstreamer::D3D12Tensor>(tensor0);
            image->d3d12_resource = d3d12_tensor->d3d12_resource();
            image->d3d12_subresource_index = static_cast<uint32_t>(d3d12_tensor->subresource_index());
            image->gst_d3d12_memory =
                reinterpret_cast<void *>(d3d12_tensor->handle(dlstreamer::tensor::key::gst_memory, 0));
            if (auto context = tensor0->context()) // see the D3D11 case above
                image->gst_d3d12_device = context->handle(dlstreamer::D3D12Context::key::d3d12_device);
        }
#endif
        return image;
    }

  private:
    // The Vulkan backend reads the VkImage and the decoder's semaphore from the GstBuffer itself,
    // so the Image only keeps the buffer alive until pre-processing is done.
    InferenceBackend::ImagePtr mapVulkan(GstBuffer *gst_buffer) {
        gst_buffer_ref(gst_buffer);
        ImagePtr image(new Image(), [gst_buffer](Image *img) {
            gst_buffer_unref(gst_buffer);
            delete img;
        });
        image->type = MemoryType::VULKAN;
        image->format = FourCC::FOURCC_NV12;
        image->width = GST_VIDEO_INFO_WIDTH(_video_info);
        image->height = GST_VIDEO_INFO_HEIGHT(_video_info);
        image->gst_vulkan_buffer = gst_buffer;
        return image;
    }

    InferenceBackend::MemoryType _memory_type;
    const GstVideoInfo *_video_info;
    dlstreamer::MemoryMapperPtr _mapper;
};

} // namespace InferenceBackend

class BufferMapperFactory {
  public:
    // drm_modifier: DRM format modifier of DMA-BUF input, from the 'drm-format' field of DMA_DRM caps
    static dlstreamer::MemoryMapperPtr createMapper(InferenceBackend::MemoryType memory_type,
                                                    dlstreamer::ContextPtr output_context = nullptr,
                                                    [[maybe_unused]] uint64_t drm_modifier = 0) {
        switch (memory_type) {
        case InferenceBackend::MemoryType::SYSTEM:
            return std::make_shared<dlstreamer::MemoryMapperGSTToCPU>(nullptr, output_context);
#ifndef _WIN32
        case InferenceBackend::MemoryType::DMA_BUFFER:
            return std::make_shared<dlstreamer::MemoryMapperGSTToDMA>(nullptr, output_context, drm_modifier);
        case InferenceBackend::MemoryType::VAAPI:
            return std::make_shared<dlstreamer::MemoryMapperGSTToVAAPI>(nullptr, output_context);
        case InferenceBackend::MemoryType::USM_DEVICE_POINTER:
            throw std::runtime_error("Not impemented");
#else
        case InferenceBackend::MemoryType::D3D11:
            return std::make_shared<dlstreamer::MemoryMapperGSTToD3D11>(nullptr, output_context);
        case InferenceBackend::MemoryType::D3D12:
            return std::make_shared<dlstreamer::MemoryMapperGSTToD3D12>(nullptr, output_context);
#endif
        case InferenceBackend::MemoryType::VULKAN:
            return nullptr; // see BufferToImageMapper::mapVulkan
        case InferenceBackend::MemoryType::ANY:
        default:
            break;
        }
        throw std::runtime_error("MemoryType not specified");
    }

    static std::unique_ptr<InferenceBackend::BufferToImageMapper>
    createMapper(InferenceBackend::MemoryType output_type, const GstVideoInfo *intput_video_info,
                 dlstreamer::ContextPtr output_context = nullptr, uint64_t drm_modifier = 0) {
        dlstreamer::MemoryMapperPtr mapper = createMapper(output_type, output_context, drm_modifier);
        return std::unique_ptr<InferenceBackend::BufferToImageMapper>(
            new InferenceBackend::BufferToImageMapper(output_type, intput_video_info, mapper));
    }

    BufferMapperFactory() = delete;
};
