/*******************************************************************************
 * Copyright (C) 2018-2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

// OpenVinoImageInference: the request's input tensors. PrepareInputTensors() prepares them for a frame, called by
// AddFrameToSlot() in openvino_image_inference_batching.cpp: the frame's image goes in by CPU pre-processing by the
// backend, or is wrapped as a tensor as it is, and the other model inputs are filled from the model-proc. When a batch
// of wrapped images is started, PadInputBatches() and SetInputBatches() give their tensors to the request.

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

// Pre-processes the frame's image using the backend's CPU pre-processor and stores the result in the request's image
// tensor, at the frame's index in the batch. Used when UsesCpuPreProcessing() is true.
void OpenVinoImageInference::ConvertImageToTensor(
    InferSlot *inference_slot, IFrameBase &frame,
    const std::map<std::string, InputLayerDesc::Ptr> &input_preprocessors) {
    ITT_TASK(__FUNCTION__);
    assert(inference_slot);

    // FIXME: single input
    if (inference_slot->per_input_batches.front().empty()) {
        inference_slot->per_input_batches.front().push_back(inference_slot->infer_request.get_tensor(image_layer_));
    }
    const size_t batch_index = inference_slot->buffers.size();
    Image dst_img = MapOvTensorToImg(inference_slot->per_input_batches.front().front(), batch_index);
    const Image &src_img = *frame.GetImage();
    if (src_img.planes[0] != dst_img.planes[0]) { // only convert if different buffers
        try {
            // The model-proc's resize, crop, padding and color space go in (if it has any); the resize, crop and
            // padding done are recorded in the frame, for mapping results back to it.
            pre_processor_->Convert(src_img, dst_img, GetImagePreProcInfo(input_preprocessors),
                                    frame.GetImageTransformationParams());
        } catch (const std::exception &e) {
            std::throw_with_nested(std::runtime_error("Failed while software frame preprocessing"));
        }
    }
}

// Wraps the frame's image memory as an input tensor, without converting it. Used when UsesCpuPreProcessing() is false.
// With batching, each frame adds its tensor to the slot's list. The request takes the whole batch in one
// set_input_tensors() call (exactly batch_size tensors, replacing any earlier list), so SetInputBatches() makes that
// call when the batch is started, after PadInputBatches() if it is partial.
// The VA-API and D3D wrappers have already resized the image and recorded that in the frame's
// ImageTransformationParams.
void OpenVinoImageInference::WrapImageAsTensor(InferSlot *inference_slot, IFrameBase &frame) {
    ITT_TASK(__FUNCTION__);

    auto ov_tensor = img_to_tensor_->ImageToTensors(*frame.GetImage());

    if (BatchesWrappedTensors()) {
        if (ov_tensor.size() != inference_slot->per_input_batches.size())
            throw std::runtime_error("WrapImageAsTensor - unexpected number of tensors!");
        size_t input_idx = 0;
        for (auto &t : ov_tensor) {
            inference_slot->per_input_batches[input_idx].emplace_back(std::move(t));
            input_idx++;
        }
    } else {
        if (ov_tensor.size() == 1) {
            inference_slot->infer_request.set_tensor(image_layer_, ov_tensor.front());
        } else {
            // FIXME
            for (size_t i = 0; i < ov_tensor.size(); i++) {
                inference_slot->infer_request.set_input_tensor(i, ov_tensor[i]);
            }
        }
    }
}

// Pads each input's batch up to batch_size with its last tensor, for a batch that never filled: set_input_tensors needs
// batch_size tensors per input. The results for the padding are dropped. Only with BatchesWrappedTensors().
void OpenVinoImageInference::PadInputBatches(InferSlot *inference_slot) {
    for (auto &input_batch : inference_slot->per_input_batches) {
        for (int i = input_batch.size(); i < batch_size_; i++)
            input_batch.push_back(input_batch.back());
    }
}

// Gives the request the image tensors that WrapImageAsTensor() collected, one batch per input. Only with
// BatchesWrappedTensors(): with batch size 1 WrapImageAsTensor() sets the tensor itself, and with CPU pre-processing
// images are written into the request's own batch tensor.
void OpenVinoImageInference::SetInputBatches(InferSlot *inference_slot) {
    size_t input_idx = 0;
    for (auto &input_batch : inference_slot->per_input_batches) {
        // FIXME: input name ?
        // FIXME: move?
        inference_slot->infer_request.set_input_tensors(input_idx, input_batch);
        input_idx++;
    }
}

void OpenVinoImageInference::EnsureContiguousTensors(const InferenceBackend::ImagePtr image) {
    if (UsesCpuPreProcessing() || image == nullptr)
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

// Changes the image already in the request's image tensor, e.g. face alignment for a classifier. Only for CPU
// pre-processed images: wrapped ones are not in the request's tensor, so there is nothing to change.
void OpenVinoImageInference::ModifyImageTensor(InferSlot *inference_slot,
                                               const std::map<std::string, InputLayerDesc::Ptr> &input_preprocessors) {
    ITT_TASK(__FUNCTION__);
    assert(inference_slot && "Infer slot is null");

    const auto it = input_preprocessors.find(KEY_image);
    if (it == input_preprocessors.cend() || it->second == nullptr)
        return;

    const size_t batch_index = inference_slot->buffers.size();
    auto input_tensor =
        std::make_shared<OpenvinoInputTensor>(inference_slot->per_input_batches.front().front(), batch_index);
    it->second->preprocessor(input_tensor);
}

// Prepares the request's input tensors for the frame: its image, CPU pre-processed into the request's image tensor or
// wrapped as a tensor as it is, then the auxiliary inputs. The first step of adding a frame to a batch, before it is
// counted there.
void OpenVinoImageInference::PrepareInputTensors(
    InferSlot *inference_slot, IFrameBase &frame,
    const std::map<std::string, InputLayerDesc::Ptr> &input_preprocessors) {
    // Must come first: it can add the pre-processor, which UsesCpuPreProcessing() depends on.
    EnsureContiguousTensors(frame.GetImage());

    if (UsesCpuPreProcessing()) {
        ConvertImageToTensor(inference_slot, frame, input_preprocessors);
        ModifyImageTensor(inference_slot, input_preprocessors);
    } else {
        WrapImageAsTensor(inference_slot, frame);
    }
    FillAuxInputs(inference_slot, input_preprocessors);
}
