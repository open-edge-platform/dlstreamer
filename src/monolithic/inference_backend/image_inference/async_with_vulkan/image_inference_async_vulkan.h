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
struct VulkanImage;

// pre-process-backend=vulkan: memory:VulkanImage NV12 frames are converted to the model input (RGBP / BGRP) by a
// compute shader on the decoder's Vulkan device and passed to OpenVINO as host tensors. Same model as the VA
// backend: the streaming thread submits without waiting, a thread-pool task waits for the dispatch and starts
// the inference.
class ImageInferenceAsyncVulkan : public ImageInference {
  public:
    ImageInferenceAsyncVulkan(const InferenceBackend::InferenceConfig &config, ImageInference::Ptr inference,
                              ErrorHandlingFunc error_handler);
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
    std::unique_ptr<ThreadPool> _thread_pool;

    VulkanPreproc &GetPreproc(const Image &src);
    void SubmitInference(VulkanImage *dst, IFrameBase::Ptr frame,
                         const std::map<std::string, InputLayerDesc::Ptr> &input_preprocessors);
};

} // namespace InferenceBackend
