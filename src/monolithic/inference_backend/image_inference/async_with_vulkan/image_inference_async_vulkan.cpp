/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

#include "image_inference_async_vulkan.h"

#include "inference_backend/input_image_layer_descriptor.h"
#include "inference_backend/logger.h"
#include "thread_pool.h"
#include "vulkan_preproc.h"
#include "vulkan_surface_sharing.h"

#include <algorithm>
#include <stdexcept>
#include <string>

using namespace InferenceBackend;

namespace {

constexpr size_t DEFAULT_THREAD_POOL_SIZE = 5;

const InputImageLayerDesc::Ptr
getImagePreProcInfo(const std::map<std::string, InferenceBackend::InputLayerDesc::Ptr> &input_preprocessors) {
    const auto image_it = input_preprocessors.find("image");
    if (image_it != input_preprocessors.cend() && image_it->second)
        return image_it->second->input_image_preroc_params;
    return nullptr;
}

// nullptr if the frames' device can't share its outputs with OpenVINO's OpenCL context
std::shared_ptr<VulkanSurfaceSharing> CreateSurfaceSharing(GstVulkanDevice *device, void *cl_context) {
    try {
        std::string reason;
        if (!VulkanPreproc::CanExportDmaBuf(device, reason))
            throw std::runtime_error(reason);
        auto sharing = std::make_shared<VulkanSurfaceSharing>(cl_context);
        uint8_t uuid[VK_UUID_SIZE];
        VulkanPreproc::GetDeviceUUID(device, uuid);
        if (!sharing->IsSameDevice(uuid))
            throw std::runtime_error("the frames and the OpenVINO device are not on the same GPU");
        return sharing;
    } catch (const std::exception &e) {
        GVA_WARNING("'pre-process-backend=vulkan-surface-sharing' not available: %s. Falling back to the host "
                    "output of 'pre-process-backend=vulkan'",
                    e.what());
        return nullptr;
    }
}

} // namespace

ImageInferenceAsyncVulkan::ImageInferenceAsyncVulkan(const InferenceBackend::InferenceConfig &config,
                                                     ImageInference::Ptr inference, ErrorHandlingFunc error_handler,
                                                     void *cl_context, bool npu_dmabuf)
    : _inference(std::move(inference)), _error_handler(std::move(error_handler)), _cl_context(cl_context),
      _npu_dmabuf(npu_dmabuf) {
    if (!_inference)
        throw std::invalid_argument("Invalid inference object.");

    size_t thread_pool_size = DEFAULT_THREAD_POOL_SIZE;
    const auto &pre_process_config = config.at(KEY_PRE_PROCESSOR);
    auto it = pre_process_config.find(KEY_VAAPI_THREAD_POOL_SIZE);
    if (it != pre_process_config.end())
        thread_pool_size = std::stoull(it->second);
    _thread_pool.reset(new ThreadPool(thread_pool_size));
    _pool_size = std::max(_inference->GetBatchSize() * _inference->GetNireq(), thread_pool_size);
}

ImageInferenceAsyncVulkan::~ImageInferenceAsyncVulkan() {
    _thread_pool.reset();
    try {
        // In-flight requests release their output images into _preproc
        _inference->Flush();
    } catch (const std::exception &e) {
        GVA_ERROR("Vulkan pre-processing: flush on teardown failed: %s", e.what());
    }
}

VulkanPreproc &ImageInferenceAsyncVulkan::GetPreproc(const Image &src) {
    GstBuffer *buffer = static_cast<GstBuffer *>(src.gst_vulkan_buffer);
    GstMemory *mem = buffer && gst_buffer_n_memory(buffer) ? gst_buffer_peek_memory(buffer, 0) : nullptr;
    if (!mem || !gst_is_vulkan_image_memory(mem))
        throw std::invalid_argument("Vulkan pre-processing: expected a VulkanImage frame");
    GstVulkanDevice *device = reinterpret_cast<GstVulkanImageMemory *>(mem)->device;

    std::lock_guard<std::mutex> lock(_preproc_mutex);
    if (!_preproc) {
        size_t width = 0, height = 0, batch_size = 0;
        int format = 0, memory_type = 0;
        _inference->GetModelImageInputInfo(width, height, batch_size, format, memory_type);
        if (_cl_context)
            _sharing = CreateSurfaceSharing(device, _cl_context);
        if (_sharing) {
            try {
                _preproc = std::make_shared<VulkanPreproc>(device, static_cast<uint32_t>(width),
                                                           static_cast<uint32_t>(height), format, _pool_size, true);
                GVA_INFO("Vulkan pre-processing: outputs shared with OpenVINO through OpenCL");
            } catch (const std::exception &e) {
                GVA_WARNING("'pre-process-backend=vulkan-surface-sharing' not available: %s. Falling back to the "
                            "host output of 'pre-process-backend=vulkan'",
                            e.what());
                _sharing.reset();
            }
        }
        if (!_preproc && _npu_dmabuf) {
            try {
                _preproc = std::make_shared<VulkanPreproc>(device, static_cast<uint32_t>(width),
                                                           static_cast<uint32_t>(height), format, _pool_size, true);
                _npu_export = true;
                GVA_INFO("Vulkan pre-processing: outputs passed to the NPU as DMA-BUFs");
            } catch (const std::exception &e) {
                GVA_WARNING("NPU zero-copy not available: %s. Falling back to the host output of "
                            "'pre-process-backend=vulkan'",
                            e.what());
            }
        }
        if (!_preproc)
            _preproc = std::make_shared<VulkanPreproc>(device, static_cast<uint32_t>(width),
                                                       static_cast<uint32_t>(height), format, _pool_size);
    } else if (_preproc->Device() != device) {
        throw std::invalid_argument("Vulkan pre-processing: all frames must come from the same Vulkan device");
    }
    return *_preproc;
}

void ImageInferenceAsyncVulkan::SubmitInference(VulkanImage *dst, IFrameBase::Ptr frame,
                                                const std::map<std::string, InputLayerDesc::Ptr> &input_preprocessors) {
    std::shared_ptr<VulkanPreproc> preproc = _preproc;
    std::shared_ptr<VulkanSurfaceSharing> sharing = _sharing;
    try {
        std::unique_ptr<Image> image;
        if (sharing) {
            preproc->Wait(*dst);
            image = std::make_unique<Image>();
            image->type = MemoryType::VULKAN;
            image->gst_vulkan_buffer = nullptr;
            image->format = preproc->Fourcc();
            image->width = preproc->Width();
            image->height = preproc->Height();
            image->size = static_cast<uint32_t>(preproc->OutputSize());
            // Called by OpenVINO with the OpenCL context of its remote context
            image->create_cl_buffer = [preproc, sharing, dst](void *cl_context) -> void * {
                if (cl_context != sharing->Context())
                    throw std::runtime_error("Vulkan surface sharing: OpenVINO uses another OpenCL context");
                return sharing->CopyOutput(
                    dst, [&preproc, dst]() { return preproc->ExportDmaBuf(*dst); }, preproc->OutputSize());
            };
        } else if (_npu_export) {
            preproc->Wait(*dst);
            image = std::make_unique<Image>();
            image->type = MemoryType::DMA_BUFFER;
            image->dma_fd = preproc->DmaBufFd(*dst);
            image->format = preproc->Fourcc();
            image->width = preproc->Width();
            image->height = preproc->Height();
            image->size = static_cast<uint32_t>(preproc->OutputSize());
            // Rows and planes are tightly packed: no padded pitch, unlike the VA DMA-BUF
            for (uint32_t i = 0; i < 3; i++) {
                image->stride[i] = preproc->Width();
                image->offsets[i] = i * preproc->Width() * preproc->Height();
            }
        } else {
            image = std::make_unique<Image>(preproc->Map(*dst));
        }
        // Replaces the source image, which releases the input frame
        frame->SetImage(std::shared_ptr<Image>(image.release(), [preproc, dst](Image *img) {
            delete img;
            preproc->ReleaseBuffer(dst);
        }));
    } catch (const std::exception &e) {
        preproc->ReleaseBuffer(dst);
        GVA_ERROR("Vulkan pre-processing failed: %s", e.what());
        if (_error_handler)
            _error_handler({frame});
        return;
    }

    // The frame never reaches an infer request on failure: report it, so the element still pushes its buffer.
    try {
        _inference->SubmitImage(frame, input_preprocessors);
    } catch (const std::exception &e) {
        GVA_ERROR("Vulkan pre-processing: OpenVINO SubmitImage failed: %s", e.what());
        if (_error_handler)
            _error_handler({frame});
    }
}

void ImageInferenceAsyncVulkan::SubmitImage(IFrameBase::Ptr frame,
                                            const std::map<std::string, InputLayerDesc::Ptr> &input_preprocessors) {
    if (!frame || !frame->GetImage())
        throw std::invalid_argument("Vulkan pre-processing: frame has no image");

    const Image &src = *frame->GetImage();
    VulkanPreproc &preproc = GetPreproc(src);
    VulkanImage *dst = preproc.AcquireBuffer();
    try {
        preproc.Convert(src, *dst, getImagePreProcInfo(input_preprocessors), frame->GetImageTransformationParams());
    } catch (const std::exception &) {
        preproc.ReleaseBuffer(dst);
        std::throw_with_nested(std::runtime_error("Unable to convert image using Vulkan"));
    }

    dst->sync = _thread_pool->schedule([this, dst, f = std::move(frame), input_preprocessors]() {
        SubmitInference(dst, f, input_preprocessors);
    });
}

const std::string &ImageInferenceAsyncVulkan::GetModelName() const {
    return _inference->GetModelName();
}

size_t ImageInferenceAsyncVulkan::GetBatchSize() const {
    return _inference->GetBatchSize();
}

size_t ImageInferenceAsyncVulkan::GetNireq() const {
    return _inference->GetNireq();
}

void ImageInferenceAsyncVulkan::GetModelImageInputInfo(size_t &width, size_t &height, size_t &batch_size,
                                                       int &format, int &memory_type) const {
    _inference->GetModelImageInputInfo(width, height, batch_size, format, memory_type);
}

std::map<std::string, std::vector<size_t>> ImageInferenceAsyncVulkan::GetModelInputsInfo() const {
    return _inference->GetModelInputsInfo();
}

std::map<std::string, std::vector<size_t>> ImageInferenceAsyncVulkan::GetModelOutputsInfo() const {
    return _inference->GetModelOutputsInfo();
}

std::map<std::string, GstStructure *> ImageInferenceAsyncVulkan::GetModelInfoPostproc() const {
    return _inference->GetModelInfoPostproc();
}

bool ImageInferenceAsyncVulkan::IsQueueFull() {
    return _inference->IsQueueFull();
}

void ImageInferenceAsyncVulkan::Flush() {
    std::shared_ptr<VulkanPreproc> preproc;
    {
        std::lock_guard<std::mutex> lock(_preproc_mutex);
        preproc = _preproc;
    }
    if (preproc)
        preproc->Flush();
    _inference->Flush();
}

void ImageInferenceAsyncVulkan::Close() {
    _inference->Close();
}
