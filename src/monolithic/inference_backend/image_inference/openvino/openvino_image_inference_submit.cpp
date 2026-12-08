/*******************************************************************************
 * Copyright (C) 2018-2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

// OpenVinoImageInference::SubmitImage and what it needs: taking a free infer request, putting the frame into its input
// tensor (CPU pre-processing by the backend, or zero-copy when the frame needs none), and starting the request once
// the batch is full. See LaunchCurrentSlot() in openvino_image_inference.cpp for how a partly filled batch is started.

#include "openvino_image_inference.h"

#include "openvino_blob_wrapper.h"

#include "inference_backend/logger.h"
#include "safe_arithmetic.hpp"

#include <cassert>
#include <stdexcept>

using namespace InferenceBackend;
using namespace InferenceBackend::OpenVino;

namespace {

const InputImageLayerDesc::Ptr
GetImagePreProcInfo(const std::map<std::string, InferenceBackend::InputLayerDesc::Ptr> &input_preprocessors) {
    const auto image_it = input_preprocessors.find("image");
    if (image_it != input_preprocessors.cend()) {
        const auto description = image_it->second;
        if (description) {
            return description->input_image_preroc_params;
        }
    }

    return nullptr;
}

Image FillImage(ov::Tensor &tensor, size_t bindex) {
    Image image = Image();
    const auto &dims = tensor.get_shape();
    if (dims.size() < 4)
        throw std::runtime_error("Unsupported layout: dims size less than 4");
    if (dims.size() < 2 || dims[1] > 4)
        throw std::runtime_error("Unsupported layout: NCHW is expected");
    image.width = safe_convert<uint32_t>(dims[3]);
    image.height = safe_convert<uint32_t>(dims[2]);
    if (bindex >= dims[0]) {
        throw std::out_of_range("Image index is out of range in batch blob");
    }
    auto elem_type = tensor.get_element_type();
    size_t plane_size = safe_mul(size_t(safe_mul(image.width, image.height)), elem_type.size());
    size_t buffer_offset = safe_mul(safe_mul(bindex, plane_size), dims[1]);

    image.planes[0] = static_cast<uint8_t *>(tensor.data()) + buffer_offset;
    image.planes[1] = image.planes[0] + plane_size;
    image.planes[2] = image.planes[1] + plane_size;
    image.planes[3] = nullptr;

    image.stride[0] = image.width;
    image.stride[1] = image.width;
    image.stride[2] = image.width;
    image.stride[3] = 0;
    return image;
}

Image MapOvTensorToImg(ov::Tensor &tensor, size_t batch_index) {
    ITT_TASK(__FUNCTION__);
    assert(tensor);

    Image image = FillImage(tensor, batch_index);
    switch (tensor.get_element_type()) {
    case ov::element::f32:
        image.format = FourCC::FOURCC_RGBP_F32;
        break;
    case ov::element::u8:
        image.format = FourCC::FOURCC_RGBP;
        break;
    default:
        throw std::runtime_error("Unsupported precision");
    }
    return image;
}

} // namespace

// Pre-processes the frame with the backend's CPU pre-processor into its batch index of the request's input tensor.
// Used when IsZeroCopy() is false.
void OpenVinoImageInference::PutImageCpuPreProcessed(const std::string &input_name, InferSlot *inference_slot,
                                                     const Image &src_img,
                                                     const InputImageLayerDesc::Ptr &pre_proc_info,
                                                     const ImageTransformationParams::Ptr out_transform_info) {
    ITT_TASK(__FUNCTION__);
    assert(inference_slot);

    // FIXME: single input
    if (inference_slot->in_tensors.front().empty()) {
        inference_slot->in_tensors.front().push_back(inference_slot->infer_request.get_tensor(input_name));
    }
    const size_t batch_index = inference_slot->buffers.size();
    Image dst_img = MapOvTensorToImg(inference_slot->in_tensors.front().front(), batch_index);
    if (src_img.planes[0] != dst_img.planes[0]) { // only convert if different buffers
        try {
            pre_processor_->Convert(src_img, dst_img, pre_proc_info, out_transform_info);
        } catch (const std::exception &e) {
            std::throw_with_nested(std::runtime_error("Failed while software frame preprocessing"));
        }
    }
}

// Passes the frame's memory to the request as an input tensor, without converting or copying it (IsZeroCopy()).
// With batching, each frame adds its tensor to the slot's list, and the full list is given to the request with
// set_input_tensors() when it reaches batch_size; LaunchCurrentSlot() pads and sets a batch that never fills.
// The VA-API and D3D wrappers have already resized the frame and recorded that in its ImageTransformationParams.
void OpenVinoImageInference::PutImageZeroCopy(const std::string &input_name, InferSlot *inference_slot,
                                              const Image &src_img, size_t batch_size) {
    ITT_TASK(__FUNCTION__);

    auto ov_tensor = img_to_tensor_->ImageToTensors(src_img);

    if (batch_size > 1) {
        if (ov_tensor.size() != inference_slot->in_tensors.size())
            throw std::runtime_error("PutImageZeroCopy - unexpected number of tensors!");
        size_t input_idx = 0;
        for (auto &t : ov_tensor) {
            inference_slot->in_tensors[input_idx].emplace_back(std::move(t));
            input_idx++;
        }

        if (inference_slot->in_tensors.front().size() == batch_size) {
            // FIXME: input name ?
            for (size_t i = 0; i < inference_slot->in_tensors.size(); i++) {
                // FIXME: move?
                inference_slot->infer_request.set_input_tensors(i, inference_slot->in_tensors[i]);
            }
        }
    } else {
        if (ov_tensor.size() == 1) {
            inference_slot->infer_request.set_tensor(input_name, ov_tensor.front());
        } else {
            // FIXME
            for (size_t i = 0; i < ov_tensor.size(); i++) {
                inference_slot->infer_request.set_input_tensor(i, ov_tensor[i]);
            }
        }
    }
}

void OpenVinoImageInference::EnsureContiguousTensors(const InferenceBackend::ImagePtr image) {
    if (!IsZeroCopy() || image == nullptr)
        return;

    // VA pre-processing can leave strided frames, which the plugins handle slowly: add the OpenCV pre-processor to
    // make them contiguous.
    if ((memory_type_ == MemoryType::SYSTEM) &&
        ((image->format == FourCC::FOURCC_RGBP) || (image->format == FourCC::FOURCC_BGRP))) {

        if (!isImageContiguous(*image)) {
            GVA_WARNING("Force OPENCV preprocessor to convert non-contiguous tensors into contiguous memory location");
            pre_processor_.reset(
                InferenceBackend::ImagePreprocessor::Create(InferenceBackend::ImagePreprocessorType::OPENCV, ""));
        }
    }
}

// Fills the model inputs other than the image for the frame being submitted. Used by the models with auxiliary
// inputs: faster-rcnn and mask-rcnn (image_info), license-plate-recognition-barrier-0001 (sequence_index), MonoDETR
// (calib, img_sizes).
void OpenVinoImageInference::FillAuxInputs(InferSlot *inference_slot,
                                           const std::map<std::string, InputLayerDesc::Ptr> &input_preprocessors) {
    ITT_TASK(__FUNCTION__);
    assert(inference_slot && "Infer slot is null");

    const bool single_input = prepared_model_.model->inputs().size() == 1;

    for (const auto &preprocessor : input_preprocessors) {
        if (preprocessor.second == nullptr || preprocessor.first == KEY_image)
            continue;

        auto input_tensor = std::make_shared<OpenvinoInputTensor>(
            single_input ? inference_slot->infer_request.get_input_tensor()
                         : inference_slot->infer_request.get_tensor(preprocessor.second->name));
        preprocessor.second->preprocessor(input_tensor);
    }
}

// Changes the frame already in the request's image tensor, e.g. face alignment for a classifier. Only for CPU
// pre-processed frames: zero-copy frames are not in the request's tensor, so there is nothing to change.
void OpenVinoImageInference::ModifyImageTensor(InferSlot *inference_slot,
                                               const std::map<std::string, InputLayerDesc::Ptr> &input_preprocessors) {
    ITT_TASK(__FUNCTION__);
    assert(inference_slot && "Infer slot is null");

    const auto it = input_preprocessors.find(KEY_image);
    if (it == input_preprocessors.cend() || it->second == nullptr)
        return;

    const size_t batch_index = inference_slot->buffers.size();
    auto input_tensor = std::make_shared<OpenvinoInputTensor>(inference_slot->in_tensors.front().front(), batch_index);
    it->second->preprocessor(input_tensor);
}

// Holds requests_mutex_ for the whole call, including the wait in Acquire() and the pre-processing. FreeSlot() and the
// completion callback never take it, so a waiting submitter cannot block them. Close() closes the pool before it takes
// the mutex, which wakes a waiting submitter.
void OpenVinoImageInference::SubmitImage(
    IFrameBase::Ptr frame, const std::map<std::string, InferenceBackend::InputLayerDesc::Ptr> &input_preprocessors) {
    ITT_TASK(__FUNCTION__);

    if (!frame)
        throw std::invalid_argument("Invalid frame provided");

    std::unique_lock<std::mutex> lk(requests_mutex_);
    ++frames_in_flight_;
    InferSlot *inference_slot = current_slot_;
    if (!inference_slot) {
        auto acquired = free_slots_.Acquire();
        if (!acquired) {
            --frames_in_flight_;
            throw std::runtime_error("Inference is closed, cannot submit an image");
        }
        inference_slot = *acquired;
        current_slot_ = inference_slot;
    }

    // A partial batch already holds earlier frames: remember the sizes so that a failure rolls back only what this
    // frame added.
    const size_t prev_buffers = inference_slot->buffers.size();
    std::vector<size_t> prev_tensors;
    for (const auto &in_vec : inference_slot->in_tensors)
        prev_tensors.push_back(in_vec.size());

    try {
        EnsureContiguousTensors(frame->GetImage());
        if (!IsZeroCopy()) {
            // The model-proc's resize, crop, padding and color space for the image input; null if it has none.
            const auto pre_proc_info = GetImagePreProcInfo(input_preprocessors);
            // Filled by the pre-processor with the resize, crop and padding it did, for mapping results to the frame.
            const auto out_transform_info = frame->GetImageTransformationParams();
            PutImageCpuPreProcessed(image_layer_, inference_slot, *frame->GetImage(), pre_proc_info, out_transform_info);
            ModifyImageTensor(inference_slot, input_preprocessors);
        } else {
            PutImageZeroCopy(image_layer_, inference_slot, *frame->GetImage(), safe_convert<size_t>(batch_size_));
        }

        FillAuxInputs(inference_slot, input_preprocessors);

        inference_slot->buffers.push_back(frame);
        if (inference_slot->buffers.size() == 1 && BatchTimeoutEnabled()) {
            current_slot_started_ = std::chrono::steady_clock::now();
            batch_timeout_cv_.notify_one();
        }
    } catch (const std::exception &e) {
        GVA_ERROR("Pre-processing has failed: %s", e.what());
        // The slot stays the current one, holding only the frames that were there before this one. Drop this frame
        // from the in-flight count, otherwise a later Flush() waits for it forever.
        inference_slot->buffers.resize(prev_buffers);
        for (size_t i = 0; i < prev_tensors.size(); i++)
            inference_slot->in_tensors[i].resize(prev_tensors[i]);
        --frames_in_flight_;
        frames_done_.notify_all();
        std::throw_with_nested(std::runtime_error("Pre-processing was failed."));
    }

    try {
        // start inference asynchronously if enough buffers for batching
        if (inference_slot->buffers.size() >= safe_convert<size_t>(batch_size_)) {
            current_slot_ = nullptr;
            inference_slot->StartAsync();
        }
    } catch (const std::exception &e) {
        // The slot holds the whole batch now: fail all of its frames, as Flush() and the completion callback do.
        // Not rethrown, so the caller does not report this frame twice.
        GVA_ERROR("Inference async start has failed: %s", e.what());
        // handle_error_ pushes the frames downstream, which can block: don't hold requests_mutex_ over it, as the
        // completion callback doesn't. The slot is ours until FreeSlot.
        lk.unlock();
        handle_error_(inference_slot->buffers);
        FreeSlot(inference_slot);
    }
}
