/*******************************************************************************
 * Copyright (C) 2018-2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

// OpenVinoImageInference: the OpenVINO implementation of InferenceBackend::ImageInference, created by the factory in
// image_inference.cpp. Start here.
//
// Set-up (the constructor, in openvino_image_inference.cpp), in this order:
//   1. PrepareModel()           ov::Model and config -> PreparedModel: reshape, layouts, pre-processing, batch size.
//   2. CreateRemoteContext()    GPU surface sharing only: OpenVINO context made from the pipeline's VA-API/D3D context.
//   3. CompileModelForDevice()  PreparedModel -> ov::CompiledModel on the device.
//   4. One InferSlot per request: an infer request plus the batch of frames being filled for it. A slot is empty (in
//      the InferSlotPool), being filled (current_slot_) or running inference.
//
// Words. frame: the pipeline's item that results belong to (IFrameBase: a full frame or one ROI), which is counted,
// batched and failed. image: its pixels. tensor: the data the model reads. inputs: all tensors a request takes.
//
// Run time. The class is implemented in three files: openvino_image_inference.cpp (set-up, completion callback, model
// queries), openvino_image_inference_batching.cpp (the life of a batch) and openvino_image_inference_inputs.cpp
// (preparing the request's input tensors for a frame, and giving a started batch's tensors to the request).
//   SubmitImage()        (batching) takes the current slot, or waits for an empty one; prepares the slot's input
//                        tensors for the frame (inputs): the image goes in by CPU pre-processing or with
//                        ImageToTensorConverter, which wraps the image memory without copying it; starts the request
//                        when the batch is full. A partly filled batch stays the current slot until Flush(), the batch
//                        timeout or StartPartialBatch() starts it; every start goes through LaunchCurrentSlot().
//   completion callback  (on an OpenVINO thread) passes the outputs and the frames on to the callback, then FreeSlot()
//                        returns the slot to the pool.
//   Flush(), Close()     (batching) start the partly filled batch and wait until no frame is in flight.
//   batch timeout        (batching) with batch-timeout > 0 and batch-size > 1, a thread starts the partly filled batch
//                        when its first frame has waited that long (BatchTimeoutLoop()).
//   StartPartialBatch()  (batching) starts the partly filled batch at the caller's request, without waiting.
//
// Modules. An arrow means "uses"; none of them includes this header.
//   openvino_config_helper.h              typed view of the string-keyed InferenceConfig
//   openvino_core.h                       the shared ov::Core and device queries
//   openvino_prepared_model.*             -> config_helper, core
//   openvino_model_compilation.*          -> prepared_model, config_helper, core
//   openvino_image_to_tensor_converter.*  -> core
//   infer_slot_pool.h                     the pool of empty slots; depends on nothing here
//   openvino_formatters.h, openvino_blob_wrapper.h   fmt formatters; ov::Tensor as InputBlob/OutputBlob
#pragma once

#include "inference_backend/image_inference.h"
#include "inference_backend/input_image_layer_descriptor.h"
#include "inference_backend/pre_proc.h"

#include <openvino/openvino.hpp>

#include <atomic>
#include <chrono>
#include <gst/gst.h>
#include <map>
#include <string>
#include <thread>

#include "config.h"
#include "infer_slot_pool.h"
#include "openvino_image_to_tensor_converter.h"
#include "openvino_prepared_model.h"

class OpenVinoImageInference : public InferenceBackend::ImageInference {
  public:
    OpenVinoImageInference(const InferenceBackend::InferenceConfig &config, InferenceBackend::Allocator *allocator,
                           dlstreamer::ContextPtr context, CallbackFunc callback, ErrorHandlingFunc error_handler,
                           InferenceBackend::MemoryType memory_type);

    ~OpenVinoImageInference();

    void SubmitImage(IFrameBase::Ptr frame,
                     const std::map<std::string, InferenceBackend::InputLayerDesc::Ptr> &input_preprocessors) override;

    const std::string &GetModelName() const override;

    size_t GetBatchSize() const override;
    int GetBatchTimeout() const;
    size_t GetNireq() const override;

    void GetModelImageInputInfo(size_t &width, size_t &height, size_t &batch_size, int &format,
                                int &memory_type) const override;

    std::map<std::string, std::vector<size_t>> GetModelInputsInfo() const override;
    std::map<std::string, std::vector<size_t>> GetModelOutputsInfo() const override;
    std::map<std::string, GstStructure *> GetModelInfoPostproc() const override;
    static std::map<std::string, GstStructure *>
    GetModelInfoPreproc(const std::string model_file, const gchar *pre_proc_config, const gchar *ov_extension_lib);

    static std::map<std::string, std::vector<size_t>> GetModelInputShapes(const std::string model_file,
                                                                          const gchar *ov_extension_lib);

    // True if the NPU plugin/driver can consume strided input tensors (NPU_ENABLE_STRIDES_FOR).
    static bool IsNpuStridedInputSupported();

    bool IsQueueFull() override;

    uint64_t GetPartialBatchId() override;
    void StartPartialBatch(uint64_t batch_id) override;

    void Flush() override;

    void Close() override;

  protected:
    struct InferSlot {
        ov::InferRequest infer_request;
        std::vector<IFrameBase::Ptr> buffers;
        // Per model input: the tensors that carry the batch's data for it. One per frame (wrapped images) or the
        // request's own batch tensor (CPU pre-processing).
        std::vector<ov::TensorVector> per_input_batches;

        void StartAsync() {
            return infer_request.start_async();
        }
    };

    void HandleError(InferSlot *inference_slot);
    void WorkingFunction(InferSlot *inference_slot);

    dlstreamer::ContextPtr context_;
    InferenceBackend::MemoryType memory_type_;
    CallbackFunc callback_;
    ErrorHandlingFunc handle_error_;

    std::string model_path_;
    InferenceBackend::OpenVino::PreparedModel prepared_model_;
    ov::CompiledModel compiled_model_;
    std::unique_ptr<InferenceBackend::OpenVino::ImageToTensorConverter> img_to_tensor_;

    std::string model_name_;
    std::string image_layer_;

    int batch_size_;
    int batch_timeout_;
    int nireq_;
    // All slots live here for as long as the object does; everything else only points to them.
    std::vector<std::unique_ptr<InferSlot>> inference_slots_;
    // Empty slots only. A slot being filled is current_slot_; a slot running inference is in neither.
    InferSlotPool<InferSlot *> free_slots_;
    // The slot that takes the next frame, null if none. Written under requests_mutex_; atomic so that IsQueueFull() can
    // read it without the lock.
    std::atomic<InferSlot *> current_slot_{nullptr};
    // Id of the batch in current_slot_ while it holds frames, 0 otherwise. Written under requests_mutex_; atomic so
    // that GetPartialBatchId() can read it without the lock, which SubmitImage() holds while waiting for a slot.
    std::atomic<uint64_t> partial_batch_id_{0};
    uint64_t last_batch_id_ = 0; // under requests_mutex_

    std::unique_ptr<InferenceBackend::ImagePreprocessor> pre_processor_;

    // Threading
    std::mutex requests_mutex_;
    std::atomic<unsigned int> frames_in_flight_;
    std::condition_variable frames_done_;

    // Batch timeout: BatchTimeoutLoop() runs in batch_timeout_thread_ and waits on batch_timeout_cv_ with
    // requests_mutex_. current_slot_started_ is when the first frame entered the current slot.
    std::thread batch_timeout_thread_;
    std::condition_variable batch_timeout_cv_;
    bool stop_batch_timeout_ = false;
    std::chrono::steady_clock::time_point current_slot_started_;

  private:
    bool BatchTimeoutEnabled() const {
        return batch_timeout_ > 0 && batch_size_ > 1;
    }
    // True if the backend converts images on the CPU into the request's tensor. Otherwise images are wrapped as tensors
    // as they are.
    bool UsesCpuPreProcessing() const {
        return pre_processor_ != nullptr;
    }
    // True for wrapped images with batching: each frame's image has a tensor of its own, which the request gets when
    // the batch is started. Otherwise images are written into the request's own batch tensor, or there is no batch.
    bool BatchesWrappedTensors() const {
        return batch_size_ > 1 && !UsesCpuPreProcessing();
    }
    void BatchTimeoutLoop();
    void StopBatchTimeoutThread();
    // Starts the current slot, full or not; fails its frames if that doesn't work. Needs requests_mutex_ locked, see
    // the definition for when it is released.
    bool LaunchCurrentSlot(std::unique_lock<std::mutex> &requests_lk);
    void FreeSlot(InferSlot *inference_slot);
    // Adds the OpenCV pre-processor when a frame's image is not contiguous, which the plugins handle slowly.
    void EnsureContiguousTensors(const InferenceBackend::ImagePtr image);
    void ConvertImageToTensor(InferSlot *inference_slot, IFrameBase &frame,
                              const std::map<std::string, InferenceBackend::InputLayerDesc::Ptr> &input_preprocessors);
    void WrapImageAsTensor(InferSlot *inference_slot, IFrameBase &frame);
    void PadInputBatches(InferSlot *inference_slot);
    void SetInputBatches(InferSlot *inference_slot);
    void PrepareInputTensors(InferSlot *inference_slot, IFrameBase &frame,
                             const std::map<std::string, InferenceBackend::InputLayerDesc::Ptr> &input_preprocessors);
    InferSlot *AcquireSlotForNextFrame();
    void AddFrameToSlot(InferSlot *inference_slot, IFrameBase::Ptr frame,
                        const std::map<std::string, InferenceBackend::InputLayerDesc::Ptr> &input_preprocessors);
    void SetCompletionCallback(InferSlot *inference_slot);
    // Fills the model inputs other than the image for the frame being submitted. Used by the models with
    // auxiliary inputs: faster-rcnn and mask-rcnn (image_info), license-plate-recognition-barrier-0001
    // (sequence_index), MonoDETR (calib, img_sizes).
    void FillAuxInputs(InferSlot *inference_slot,
                       const std::map<std::string, InferenceBackend::InputLayerDesc::Ptr> &input_preprocessors);
    // Changes the image already in the request's image tensor, e.g. face alignment for a classifier.
    void ModifyImageTensor(InferSlot *inference_slot,
                           const std::map<std::string, InferenceBackend::InputLayerDesc::Ptr> &input_preprocessors);
};
