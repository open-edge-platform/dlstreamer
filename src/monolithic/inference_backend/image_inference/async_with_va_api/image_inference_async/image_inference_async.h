/*******************************************************************************
 * Copyright (C) 2018-2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

#pragma once

#include "config.h"

#include "thread_pool.h"

#include "inference_backend/image_inference.h"
#include "inference_backend/logger.h"
#include "inference_backend/pre_proc.h"

#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>

namespace InferenceBackend {

class VaApiConverter;
class VaApiImagePool;
class VaApiImage;
class VaApiContext;

class ImageInferenceAsync : public ImageInference {
  public:
    constexpr static size_t DEFAULT_THREAD_POOL_SIZE = 5;

    ImageInferenceAsync(const InferenceBackend::InferenceConfig &config, dlstreamer::ContextPtr vadpy_context,
                        ImageInference::Ptr inference, ErrorHandlingFunc error_handler);

    ~ImageInferenceAsync() override;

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

    uint64_t GetPartialBatchId() override;
    void StartPartialBatch(uint64_t batch_id) override;

    void Flush() override;

    void Close() override;

    std::shared_ptr<StallMonitor> GetStallMonitor() override {
        return _stall_monitor;
    }

  private:
    // vaapi image processing
    std::unique_ptr<VaApiContext> _va_context;
    std::unique_ptr<VaApiConverter> _va_converter;
    std::shared_ptr<VaApiImagePool> _va_image_pool;
    // The monitor of the backend, or the pool's own when the backend has none; the element's pushes go here.
    std::shared_ptr<StallMonitor> _stall_monitor;

    ImageInference::Ptr _inference;
    ErrorHandlingFunc _error_handler;
    std::atomic<bool> _destroying{false};

    std::unique_ptr<ThreadPool> _thread_pool;
    // Pre-processing tasks that have started and not returned, their error handler included. The pool stops waiting
    // for a task as soon as its image is back in the pool, which can be before the task has reported a failed frame
    // to the element; Flush() waits for these, so that the element is not stopped under a report.
    std::mutex _tasks_mutex;
    std::condition_variable _tasks_done;
    unsigned _tasks_in_progress = 0;

    void SubmitInference(VaApiImage *va_api_image, IFrameBase::Ptr frame,
                         const std::map<std::string, InputLayerDesc::Ptr> &input_preprocessors);
};

} // namespace InferenceBackend
