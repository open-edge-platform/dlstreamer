/*******************************************************************************
 * Copyright (C) 2018-2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

// OpenVinoImageInference: the life of a batch. A batch is the frames of one InferSlot; the slot being filled is
// current_slot_.
//
//   SubmitImage()         adds a frame to the current slot, and starts the slot once its batch is full.
//   LaunchCurrentSlot()   starts the current slot, full or not: the only place a batch is started. A partly filled
//                         batch is started by Flush() (EOS, flush-stop, caps change, stop, Close), by the batch
//                         timeout (BatchTimeoutLoop()) or at the caller's request (StartPartialBatch()).
//                         PadInputBatches() (inputs file) pads it when images are wrapped as tensors.
//   FreeSlot()            returns a slot to the pool after its inference, or after a failed start.
//
// Preparing the request's input tensors for a frame is in openvino_image_inference_inputs.cpp.

#include "openvino_image_inference.h"

#include "inference_backend/logger.h"
#include "safe_arithmetic.hpp"

#include <chrono>
#include <mutex>
#include <stdexcept>

using namespace InferenceBackend;

// The slot that takes the next frame: the current one, or an empty one once a request is free. Needs requests_mutex_.
OpenVinoImageInference::InferSlot *OpenVinoImageInference::AcquireSlotForNextFrame() {
    if (InferSlot *current = current_slot_)
        return current;

    auto acquired = free_slots_.Acquire();
    if (!acquired) {
        if (free_slots_.IsClosed())
            throw std::runtime_error("Inference is closed, cannot submit an image");
        throw std::runtime_error("No inference request became free in " +
                                 std::to_string(free_slots_.kAcquireTimeout.count()) +
                                 " s: the inference requests of this model instance are not completing");
    }
    current_slot_ = *acquired;
    return *acquired;
}

// Makes the frame a member of the slot's batch: prepares its input tensors, then stores it, counts it as in flight and,
// if it is the batch's first frame, gives the batch its id and starts the batch-timeout clock. If the preparation
// fails, the slot is left as it was, holding only the earlier frames, so it stays the current one. Needs
// requests_mutex_.
void OpenVinoImageInference::AddFrameToSlot(InferSlot *inference_slot, IFrameBase::Ptr frame,
                                            const std::map<std::string, InputLayerDesc::Ptr> &input_preprocessors) {
    // A partial batch already holds the tensors of earlier frames: remember how many, to drop only this frame's.
    std::vector<size_t> tensor_counts;
    for (const auto &input_batch : inference_slot->per_input_batches)
        tensor_counts.push_back(input_batch.size());

    try {
        PrepareInputTensors(inference_slot, *frame, input_preprocessors);
    } catch (const std::exception &e) {
        GVA_ERROR("Pre-processing has failed: %s", e.what());
        for (size_t i = 0; i < tensor_counts.size(); i++)
            inference_slot->per_input_batches[i].resize(tensor_counts[i]);
        std::throw_with_nested(std::runtime_error("Pre-processing was failed."));
    }

    // The frame counts as in flight only from here: it takes its index in the batch, so the code above uses the
    // number of frames before it.
    inference_slot->buffers.push_back(frame);
    ++frames_in_flight_;
    if (inference_slot->buffers.size() == 1) {
        if (batch_size_ > 1)
            partial_batch_id_ = ++last_batch_id_;
        if (BatchTimeoutEnabled()) {
            current_slot_started_ = std::chrono::steady_clock::now();
            batch_timeout_cv_.notify_one();
        }
    }
}

// Queues the frame for inference: it joins the current batch (a new one if there is none), which is started once it
// is full. A partly filled batch is not started here: it stays the current slot until Flush(), the batch timeout or
// StartPartialBatch() starts it, see LaunchCurrentSlot().
//
// Holds requests_mutex_ for the whole call, including the wait in Acquire() and the pre-processing, except while a
// batch that can't start is failed (see LaunchCurrentSlot()). FreeSlot() and the completion callback never take it, so
// a waiting submitter cannot block them. Close() closes the pool before it takes the mutex, which wakes a waiting
// submitter.
void OpenVinoImageInference::SubmitImage(
    IFrameBase::Ptr frame, const std::map<std::string, InferenceBackend::InputLayerDesc::Ptr> &input_preprocessors) {
    ITT_TASK(__FUNCTION__);

    if (!frame)
        throw std::invalid_argument("Invalid frame provided");

    std::unique_lock<std::mutex> lk(requests_mutex_);
    InferSlot *inference_slot = AcquireSlotForNextFrame();
    AddFrameToSlot(inference_slot, frame, input_preprocessors);

    const bool batch_is_full = inference_slot->buffers.size() >= safe_convert<size_t>(batch_size_);
    if (batch_is_full)
        LaunchCurrentSlot(lk); // doesn't throw if the start fails, so the caller does not report this frame twice
}

// Starts the current slot, whether its batch is full or not. A slot without frames goes back to the pool. If the start
// fails, the slot's frames are failed, which needs requests_lk released: handle_error_ pushes the frames downstream,
// which can block, and the completion callback doesn't hold requests_mutex_ over it either. The caller gets requests_lk
// back locked. Returns true if it was released, so frames can have been submitted in the meantime.
bool OpenVinoImageInference::LaunchCurrentSlot(std::unique_lock<std::mutex> &requests_lk) {
    InferSlot *inference_slot = current_slot_.exchange(nullptr);
    partial_batch_id_ = 0;
    if (!inference_slot)
        return false;
    if (inference_slot->buffers.empty()) {
        free_slots_.Release(inference_slot);
        return false;
    }

    try {
        if (BatchesWrappedTensors()) {
            PadInputBatches(inference_slot);
            SetInputBatches(inference_slot);
        }
        inference_slot->StartAsync();
        return false;
    } catch (const std::exception &e) {
        GVA_ERROR("Inference async start has failed: %s", e.what());
    }

    // The slot is ours until FreeSlot.
    requests_lk.unlock();
    handle_error_(inference_slot->buffers);
    FreeSlot(inference_slot);
    requests_lk.lock();
    return true;
}

uint64_t OpenVinoImageInference::GetPartialBatchId() {
    return partial_batch_id_;
}

// Starts the partly filled batch if it is still the one with batch_id, so that a caller that saw an earlier batch
// cannot start a newer one. Does not wait for the inference.
void OpenVinoImageInference::StartPartialBatch(uint64_t batch_id) {
    ITT_TASK(__FUNCTION__);
    std::unique_lock<std::mutex> lk(requests_mutex_);
    if (batch_id == 0 || partial_batch_id_ != batch_id)
        return; // started meanwhile: it filled up, or Flush() or the batch timeout started it
    LaunchCurrentSlot(lk);
}

void OpenVinoImageInference::BatchTimeoutLoop() {
    const auto timeout = std::chrono::milliseconds(batch_timeout_);
    std::unique_lock<std::mutex> lk(requests_mutex_);
    while (!stop_batch_timeout_) {
        const InferSlot *inference_slot = current_slot_;
        if (!inference_slot || inference_slot->buffers.empty()) {
            batch_timeout_cv_.wait(lk);
            continue;
        }

        const auto deadline = current_slot_started_ + timeout;
        if (std::chrono::steady_clock::now() < deadline) {
            batch_timeout_cv_.wait_until(lk, deadline);
            continue;
        }

        GVA_DEBUG("batch-timeout: starting a batch of %zu of %d frames", inference_slot->buffers.size(), batch_size_);
        // An exception leaving this thread would terminate the process, unlike on the streaming thread.
        try {
            LaunchCurrentSlot(lk);
        } catch (const std::exception &e) {
            GVA_ERROR("batch-timeout: starting a batch has failed: %s", e.what());
        }
        // LaunchCurrentSlot releases the lock while failing a batch, so it can be unlocked if that threw.
        if (!lk.owns_lock())
            lk.lock();
    }
}

void OpenVinoImageInference::StopBatchTimeoutThread() {
    {
        std::lock_guard<std::mutex> lk(requests_mutex_);
        stop_batch_timeout_ = true;
    }
    batch_timeout_cv_.notify_all();
    if (batch_timeout_thread_.joinable())
        batch_timeout_thread_.join();
}

void OpenVinoImageInference::Flush() {
    ITT_TASK(__FUNCTION__);

    // Flush can be executed by several threads for one InferenceImpl instance, so it must be synchronous.
    std::unique_lock<std::mutex> requests_lk(requests_mutex_);

    // Only for the wait below: requests_mutex_ stays held, so no frame is submitted while flushing.
    std::mutex wait_mutex;
    std::unique_lock<std::mutex> wait_lk(wait_mutex);

    // Starting can fail and release requests_mutex_ for a moment, so frames can have been submitted since: start them
    // too, otherwise the wait below never ends.
    while (LaunchCurrentSlot(requests_lk)) {
    }

    // Bounded: a request that never completes would otherwise hang the pipeline in its state change (and the process
    // on exit) after the error it caused has already been reported.
    constexpr std::chrono::seconds kFlushTimeout{30};
    const auto deadline = std::chrono::steady_clock::now() + kFlushTimeout;
    while (frames_in_flight_ != 0) {
        // Nobody takes wait_mutex, so a notify can be missed: the timeout makes the loop check again.
        frames_done_.wait_for(wait_lk, std::chrono::seconds(1), [this] { return frames_in_flight_ == 0; });
        if (frames_in_flight_ != 0 && std::chrono::steady_clock::now() >= deadline) {
            GVA_ERROR("Flush: %u frame(s) still in flight after %ld s, giving up waiting for the inference requests",
                      static_cast<unsigned>(frames_in_flight_), static_cast<long>(kFlushTimeout.count()));
            break;
        }
    }
}

void OpenVinoImageInference::Close() {
    // Wake a thread that waits in SubmitImage for a free request, so it does not block the Flush below.
    free_slots_.Close();
    StopBatchTimeoutThread();
    Flush();
    for (auto &inference_slot : inference_slots_) {
        inference_slot->infer_request.set_callback([](std::exception_ptr) {});
    }
}

void OpenVinoImageInference::FreeSlot(InferSlot *inference_slot) {
    const size_t frame_count = inference_slot->buffers.size();
    inference_slot->buffers.clear();
    for (auto &input_batch : inference_slot->per_input_batches) {
        input_batch.clear();
    }
    free_slots_.Release(inference_slot);
    frames_in_flight_ -= frame_count;
    frames_done_.notify_all();
}

bool OpenVinoImageInference::IsQueueFull() {
    return !current_slot_ && !free_slots_.HasFree();
}
