/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

#pragma once

#include "inference_backend/image_inference.h"

#include <map>
#include <memory>
#include <mutex>

class ThreadPool;

namespace InferenceBackend {

class VulkanPreproc;
class VulkanSurfaceSharing;
struct VulkanImage;

// pre-process-backend=vulkan: memory:VulkanImage NV12 frames are converted to the model input (RGBP / BGRP) by a
// compute shader on the decoder's Vulkan device and passed to OpenVINO as host tensors. Same model as the VA
// backend: the streaming thread submits without waiting, a thread-pool task waits for the dispatch and starts
// the inference.
// pre-process-backend=vulkan-surface-sharing: same, but the outputs stay on the GPU and are passed to OpenVINO as
// OpenCL buffers (VulkanSurfaceSharing). Falls back to the host output if the frames' device cannot share them.
class ImageInferenceAsyncVulkan : public ImageInference {
  public:
    // cl_context: OpenCL context of OpenVINO's remote context for vulkan-surface-sharing, nullptr for vulkan.
    // npu_dmabuf: the outputs are passed to the NPU as DMA-BUFs (OpenVINO configured with MemoryType::DMA_BUFFER).
    ImageInferenceAsyncVulkan(const InferenceBackend::InferenceConfig &config, ImageInference::Ptr inference,
                              ErrorHandlingFunc error_handler, void *cl_context = nullptr, bool npu_dmabuf = false);
    ~ImageInferenceAsyncVulkan() override;

    void SubmitImage(IFrameBase::Ptr frame,
                     const std::map<std::string, InputLayerDesc::Ptr> &input_preprocessors) override;

    const std::string &GetModelName() const override;
    size_t GetBatchSize() const override;
    size_t GetNireq() const override;
    void GetModelImageInputInfo(size_t &width, size_t &height, size_t &batch_size, int &format,
                                int &memory_type) const override;
    std::map<std::string, std::vector<size_t>> GetModelInputsInfo() const override;
    std::map<std::string, std::vector<size_t>> GetModelOutputsInfo() const override;
    std::map<std::string, GstStructure *> GetModelInfoPostproc() const override;
    bool IsQueueFull() override;
    void Flush() override;
    void Close() override;

  private:
    ImageInference::Ptr _inference;
    ErrorHandlingFunc _error_handler;
    size_t _pool_size = 0;
    // Created on the first frame: the Vulkan device comes from the frames. Shared with the output images,
    // which return their buffer to it when the inference releases them.
    std::shared_ptr<VulkanPreproc> _preproc;
    std::mutex _preproc_mutex;
    void *_cl_context = nullptr;
    // Set on the first frame if the outputs are shared with OpenVINO, see GetPreproc()
    std::shared_ptr<VulkanSurfaceSharing> _sharing;
    bool _npu_dmabuf = false;
    // Set on the first frame if the outputs are exported as DMA-BUFs for the NPU, see GetPreproc()
    bool _npu_export = false;
    std::unique_ptr<ThreadPool> _thread_pool;

    VulkanPreproc &GetPreproc(const Image &src);
    void SubmitInference(VulkanImage *dst, IFrameBase::Ptr frame,
                         const std::map<std::string, InputLayerDesc::Ptr> &input_preprocessors);
};

} // namespace InferenceBackend
