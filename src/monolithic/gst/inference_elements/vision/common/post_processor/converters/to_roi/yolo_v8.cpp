/*******************************************************************************
 * Copyright (C) 2024-2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

#include "yolo_v8.h"

#include "copy_blob_to_gststruct.h"
#include "inference_backend/image_inference.h"
#include "inference_backend/logger.h"
#include "inference_backend/pp_timing.h"
#include "safe_arithmetic.hpp"

#include <dlstreamer/gst/metadata/gstanalyticskeypointdescriptor.h>
#include <dlstreamer/gst/videoanalytics/tensor.h>
#include <gst/gst.h>

#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace post_processing;

namespace {
__attribute__((target("avx2"), optimize("O3"))) void ArgmaxRows(const float *__restrict data, size_t n,
                                                                   size_t first_row, size_t num_rows,
                                                                   float *__restrict b, int32_t *__restrict l) {
    for (size_t i = 0; i < n; ++i) {
        b[i] = data[first_row * n + i];
        l[i] = 0;
    }
    for (size_t c = 1; c < num_rows; ++c) {
        const float *__restrict row = data + (first_row + c) * n;
        const int32_t ci = static_cast<int32_t>(c);
        for (size_t i = 0; i < n; ++i) {
            const bool gt = row[i] > b[i];
            b[i] = gt ? row[i] : b[i];
            l[i] = gt ? ci : l[i];
        }
    }
}
} // namespace

void YOLOv8Converter::parseOutputBlob(const float *data, const std::vector<size_t> &dims,
                                      std::vector<DetectedObject> &objects, bool oob) const {

    size_t dims_size = dims.size();
    size_t input_width = getModelInputImageInfo().width;
    size_t input_height = getModelInputImageInfo().height;

    if (dims_size < BlobToROIConverter::min_dims_size)
        throw std::invalid_argument("Output blob dimensions size " + std::to_string(dims_size) +
                                    " is not supported (less than " +
                                    std::to_string(BlobToROIConverter::min_dims_size) + ").");

    size_t object_size = dims[dims_size - 2];
    size_t max_proposal_count = dims[dims_size - 1];

    // LOCAL MEASUREMENT ONLY (PR #1298 evaluation, T5): scan the [fields, proposals] layout row by row
    static const bool fast_scan = getenv("DLS_PP_FASTSCAN") && std::string(getenv("DLS_PP_FASTSCAN")) == "1";
    // LOCAL MEASUREMENT ONLY (A0): [B, 6, N] = box, best score, best class id from the graph
    static const bool a0 = getenv("DLS_PP_A0") && (std::string(getenv("DLS_PP_A0")) == "1" || std::string(getenv("DLS_PP_A0")) == "2");
    if (a0 && !oob && object_size == 6) {
        pp_timing::Scope t_scan(pp_timing::SCAN);
        const size_t n = max_proposal_count;
        for (size_t i = 0; i < n; ++i) {
            const double score = data[4 * n + i];
            if (score > confidence_threshold) {
                const size_t id = static_cast<size_t>(data[5 * n + i]);
                objects.push_back(DetectedObject(data[YOLOV8_OFFSET_X * n + i], data[YOLOV8_OFFSET_Y * n + i],
                                                 data[YOLOV8_OFFSET_W * n + i], data[YOLOV8_OFFSET_H * n + i], 0,
                                                 score, id, BlobToMetaConverter::getLabelByLabelId(id),
                                                 1.0f / input_width, 1.0f / input_height, true));
            }
        }
        return;
    }
    if (fast_scan) {
        pp_timing::Scope t_scan(pp_timing::SCAN);
        const size_t n = max_proposal_count;
        const size_t num_cls = object_size - YOLOV8_OFFSET_CS - (oob ? 1 : 0);
        thread_local std::vector<float> best;
        thread_local std::vector<int32_t> label;
        best.resize(n);
        label.resize(n);
        float *b = best.data();
        int32_t *l = label.data();
        ArgmaxRows(data, n, YOLOV8_OFFSET_CS, num_cls, b, l);
        for (size_t i = 0; i < n; ++i) {
            const double score = b[i];
            if (score > confidence_threshold) {
                const float r = oob ? data[(object_size - 1) * n + i] : 0;
                objects.push_back(DetectedObject(data[YOLOV8_OFFSET_X * n + i], data[YOLOV8_OFFSET_Y * n + i],
                                                 data[YOLOV8_OFFSET_W * n + i], data[YOLOV8_OFFSET_H * n + i], r,
                                                 score, l[i], BlobToMetaConverter::getLabelByLabelId(l[i]),
                                                 1.0f / input_width, 1.0f / input_height, true));
            }
        }
        return;
    }

    // transpose
    cv::Mat outputs(object_size, max_proposal_count, CV_32F, (float *)data);
    {
        pp_timing::Scope t(pp_timing::TRANSPOSE);
        cv::transpose(outputs, outputs);
    }
    float *output_data = (float *)outputs.data;

    pp_timing::Scope t_scan(pp_timing::SCAN);
    for (size_t i = 0; i < max_proposal_count; ++i) {
        float *classes_scores = output_data + YOLOV8_OFFSET_CS;
        cv::Mat scores(1, object_size - YOLOV8_OFFSET_CS - (oob ? 1 : 0), CV_32FC1, classes_scores);
        cv::Point class_id;
        double maxClassScore;
        cv::minMaxLoc(scores, 0, &maxClassScore, 0, &class_id);
        if (maxClassScore > confidence_threshold) {

            float x = output_data[YOLOV8_OFFSET_X];
            float y = output_data[YOLOV8_OFFSET_Y];
            float w = output_data[YOLOV8_OFFSET_W];
            float h = output_data[YOLOV8_OFFSET_H];
            float r = oob ? output_data[object_size - 1] : 0;
            objects.push_back(DetectedObject(x, y, w, h, r, maxClassScore, class_id.x,
                                             BlobToMetaConverter::getLabelByLabelId(class_id.x), 1.0f / input_width,
                                             1.0f / input_height, true));
        }
        output_data += object_size;
    }
}

TensorsTable YOLOv8Converter::convert(const OutputBlobs &output_blobs) {
    ITT_TASK(__FUNCTION__);
    pp_timing::Scope t_yolo(pp_timing::YOLO);
    auto store = [this](DetectedObjectsTable &table) {
        uint64_t n = 0;
        for (const auto &objects : table)
            n += objects.size();
        pp_timing::AddCandidates(n);
        pp_timing::Scope t(pp_timing::STORE);
        return storeObjects(table);
    };
    try {
        const auto &model_input_image_info = getModelInputImageInfo();
        size_t batch_size = model_input_image_info.batch_size;

        DetectedObjectsTable objects_table(batch_size);

        // PROTOTYPE (gpu_post_process): output [B, 4 + classes, proposals] reduced on the device when the blob
        // supports it (DLS_GPU_POSTPROC=1); same objects in the same order as parseOutputBlob
        if (output_blobs.size() == 1 && output_blobs.begin()->second) {
            const auto &blob = output_blobs.begin()->second;
            const auto &dims = blob->GetDims();
            if (dims.size() >= BlobToROIConverter::min_dims_size &&
                dims[dims.size() - 2] > static_cast<size_t>(YOLOV8_OFFSET_CS)) {
                const size_t object_size = dims[dims.size() - 2];
                const size_t proposals = dims[dims.size() - 1];
                InferenceBackend::DenseFilterDesc desc;
                desc.num_proposals = static_cast<int>(proposals);
                desc.stride_field = static_cast<int>(proposals);
                desc.stride_box = 1;
                desc.box_offset = YOLOV8_OFFSET_X;
                desc.cls_offset = YOLOV8_OFFSET_CS;
                desc.num_classes = static_cast<int>(object_size) - YOLOV8_OFFSET_CS;
                desc.obj_offset = -1;
                desc.threshold = confidence_threshold;
                std::vector<std::vector<InferenceBackend::DenseCandidate>> candidates;
                bool filtered;
                {
                    pp_timing::Scope t(pp_timing::FILTER);
                    filtered = blob->FilterDense(desc, batch_size, candidates);
                }
                if (filtered) {
                    const size_t input_width = model_input_image_info.width;
                    const size_t input_height = model_input_image_info.height;
                    for (size_t b = 0; b < batch_size; ++b)
                        for (const auto &c : candidates[b])
                            objects_table[b].push_back(DetectedObject(c.x, c.y, c.w, c.h, 0, c.score,
                                                                      static_cast<size_t>(c.label),
                                                                      BlobToMetaConverter::getLabelByLabelId(c.label),
                                                                      1.0f / input_width, 1.0f / input_height, true));
                    return store(objects_table);
                }
            }
        }

        for (size_t batch_number = 0; batch_number < batch_size; ++batch_number) {
            auto &objects = objects_table[batch_number];

            for (const auto &blob_iter : output_blobs) {
                const InferenceBackend::OutputBlob::Ptr &blob = blob_iter.second;
                if (not blob)
                    throw std::invalid_argument("Output blob is nullptr.");

                size_t unbatched_size = blob->GetSize() / batch_size;
                parseOutputBlob(reinterpret_cast<const float *>(blob->GetData()) + unbatched_size * batch_number,
                                blob->GetDims(), objects, false);
            }
        }

        return store(objects_table);
    } catch (const std::exception &e) {
        std::throw_with_nested(std::runtime_error("Failed to do YoloV8 post-processing."));
    }
    return TensorsTable{};
}

TensorsTable YOLOv8ObbConverter::convert(const OutputBlobs &output_blobs) {
    ITT_TASK(__FUNCTION__);
    try {
        const auto &model_input_image_info = getModelInputImageInfo();
        size_t batch_size = model_input_image_info.batch_size;

        DetectedObjectsTable objects_table(batch_size);

        for (size_t batch_number = 0; batch_number < batch_size; ++batch_number) {
            auto &objects = objects_table[batch_number];

            for (const auto &blob_iter : output_blobs) {
                const InferenceBackend::OutputBlob::Ptr &blob = blob_iter.second;
                if (not blob)
                    throw std::invalid_argument("Output blob is nullptr.");

                size_t unbatched_size = blob->GetSize() / batch_size;
                parseOutputBlob(reinterpret_cast<const float *>(blob->GetData()) + unbatched_size * batch_number,
                                blob->GetDims(), objects, true);
            }
        }

        return storeObjects(objects_table);
    } catch (const std::exception &e) {
        std::throw_with_nested(std::runtime_error("Failed to do YoloV8-OBB post-processing."));
    }
    return TensorsTable{};
}

TensorsTable YOLOv8PoseConverter::convert(const OutputBlobs &output_blobs) {
    ITT_TASK(__FUNCTION__);
    try {
        const auto &model_input_image_info = getModelInputImageInfo();
        size_t batch_size = model_input_image_info.batch_size;

        DetectedObjectsTable objects_table(batch_size);

        for (size_t batch_number = 0; batch_number < batch_size; ++batch_number) {
            auto &objects = objects_table[batch_number];

            for (const auto &blob_iter : output_blobs) {
                const InferenceBackend::OutputBlob::Ptr &blob = blob_iter.second;
                if (not blob)
                    throw std::invalid_argument("Output blob is nullptr.");

                size_t unbatched_size = blob->GetSize() / batch_size;
                parseOutputBlob(reinterpret_cast<const float *>(blob->GetData()) + unbatched_size * batch_number,
                                blob->GetDims(), objects);
            }
        }

        return storeObjects(objects_table);
    } catch (const std::exception &e) {
        std::throw_with_nested(std::runtime_error("Failed to do YoloV8 post-processing."));
    }
    return TensorsTable{};
}

static const GstAnalyticsKeypointDescriptor *coco17_descriptor =
    gst_analytics_keypoint_descriptor_lookup(GST_ANALYTICS_KEYPOINT_BODY_POSE_COCO_17);

void YOLOv8PoseConverter::parseOutputBlob(const float *data, const std::vector<size_t> &dims,
                                          std::vector<DetectedObject> &objects) const {
    size_t boxes_dims_size = dims.size();
    size_t input_width = getModelInputImageInfo().width;
    size_t input_height = getModelInputImageInfo().height;

    if (boxes_dims_size < BlobToROIConverter::min_dims_size)
        throw std::invalid_argument("Output blob dimensions size " + std::to_string(boxes_dims_size) +
                                    " is not supported (less than " +
                                    std::to_string(BlobToROIConverter::min_dims_size) + ").");

    size_t object_size = dims[boxes_dims_size - 2];
    size_t max_proposal_count = dims[boxes_dims_size - 1];
    size_t keypoint_count = (object_size - YOLOV8_OFFSET_CS - 1) / 3;

    // Transpose objects
    cv::Mat outputs(object_size, max_proposal_count, CV_32F, (float *)data);
    cv::transpose(outputs, outputs);
    float *output_data = (float *)outputs.data;

    for (size_t i = 0; i < max_proposal_count; ++i) {
        float confidence = output_data[YOLOV8_OFFSET_CS];
        if (confidence > confidence_threshold) {

            // coordinates are relative to bounding box center
            float w = output_data[YOLOV8_OFFSET_W];
            float h = output_data[YOLOV8_OFFSET_H];
            float x = output_data[YOLOV8_OFFSET_X] - w / 2;
            float y = output_data[YOLOV8_OFFSET_Y] - h / 2;

            auto detected_object =
                DetectedObject(x, y, w, h, 0, confidence, 0, BlobToMetaConverter::getLabelByLabelId(0),
                               1.0f / input_width, 1.0f / input_height, false);

            // create relative keypoint positions within bounding box
            cv::Mat positions(keypoint_count, 2, CV_32F);
            std::vector<float> confidences(keypoint_count, 0.0f);
            for (size_t k = 0; k < keypoint_count; k++) {
                float position_x = output_data[YOLOV8_OFFSET_CS + 1 + k * 3 + 0];
                float position_y = output_data[YOLOV8_OFFSET_CS + 1 + k * 3 + 1];
                positions.at<float>(k, 0) = (position_x - x) / w;
                positions.at<float>(k, 1) = (position_y - y) / h;
                confidences[k] = output_data[YOLOV8_OFFSET_CS + 1 + k * 3 + 2];
            }

            // create tensor with keypoints
            GstStructure *gst_structure = gst_structure_copy(getModelProcOutputInfo().get());
            GVA::Tensor tensor(gst_structure);

            tensor.set_name(GVA::GST_ANALYTICS_KEYPOINTS_2_TENSOR);
            tensor.set_type(GVA::GST_ANALYTICS_KEYPOINTS_2_TENSOR);
            tensor.set_format(coco17_descriptor->semantic_tag);

            // set tensor data (positions)
            tensor.set_dims({static_cast<uint32_t>(keypoint_count), 2});
            tensor.set_data(reinterpret_cast<const void *>(positions.data), keypoint_count * 2 * sizeof(float));
            tensor.set_precision(GVA::Tensor::Precision::FP32);

            // set additional tensor properties as vectors: confidence, point names and point connections
            tensor.set_vector<float>("confidence", confidences);

            std::vector<std::string> names(coco17_descriptor->point_names,
                                           coco17_descriptor->point_names + coco17_descriptor->point_count);
            std::vector<uint32_t> connections(coco17_descriptor->skeleton_connections,
                                              coco17_descriptor->skeleton_connections +
                                                  coco17_descriptor->skeleton_connection_count * 2);
            tensor.set_vector<std::string>("point_names", names);
            tensor.set_vector<uint32_t>("point_connections", connections);

            detected_object.tensors.push_back(tensor.gst_structure());
            objects.push_back(detected_object);
        }
        output_data += object_size;

        // Future optimization: generate masks after running NMS algorithm on detected objects
    }
}

void YOLOv8SegConverter::parseOutputBlob(const float *boxes_data, const std::vector<size_t> &boxes_dims,
                                         const float *masks_data, const std::vector<size_t> &masks_dims,
                                         std::vector<DetectedObject> &objects) const {
    size_t boxes_dims_size = boxes_dims.size();
    size_t masks_dims_size = masks_dims.size();
    size_t input_width = getModelInputImageInfo().width;
    size_t input_height = getModelInputImageInfo().height;

    if (boxes_dims_size < BlobToROIConverter::min_dims_size)
        throw std::invalid_argument("Output blob dimensions size " + std::to_string(boxes_dims_size) +
                                    " is not supported (less than " +
                                    std::to_string(BlobToROIConverter::min_dims_size) + ").");

    size_t object_size = boxes_dims[boxes_dims_size - 2];
    size_t max_proposal_count = boxes_dims[boxes_dims_size - 1];
    size_t mask_count = masks_dims[masks_dims_size - 3];
    size_t class_count = object_size - mask_count - YOLOV8_OFFSET_CS;
    size_t mask_height = masks_dims[masks_dims_size - 2];
    size_t mask_width = masks_dims[masks_dims_size - 1];

    // Transpose objects
    cv::Mat outputs(object_size, max_proposal_count, CV_32F, (float *)boxes_data);
    cv::transpose(outputs, outputs);
    float *output_data = (float *)outputs.data;

    // Map masks
    cv::Mat masks(mask_count, mask_width * mask_height, CV_32F, (float *)masks_data);

    for (size_t i = 0; i < max_proposal_count; ++i) {
        cv::Mat class_scores(1, class_count, CV_32F, output_data + YOLOV8_OFFSET_CS);
        cv::Mat mask_scores(1, mask_count, CV_32F, output_data + YOLOV8_OFFSET_CS + class_count);
        cv::Point class_id;
        double max_class_score;
        cv::minMaxLoc(class_scores, 0, &max_class_score, 0, &class_id);
        if (max_class_score > confidence_threshold) {

            // coordinates are relative to bounding box center
            float w = output_data[YOLOV8_OFFSET_W];
            float h = output_data[YOLOV8_OFFSET_H];
            float x = output_data[YOLOV8_OFFSET_X] - w / 2;
            float y = output_data[YOLOV8_OFFSET_Y] - h / 2;

            auto detected_object = DetectedObject(x, y, w, h, 0, max_class_score, class_id.x,
                                                  BlobToMetaConverter::getLabelByLabelId(class_id.x),
                                                  1.0f / input_width, 1.0f / input_height, false);

            // compose mask for detected bounding box
            cv::Mat composed_mask = mask_scores * masks;
            composed_mask = composed_mask.reshape(1, mask_height);

            // crop composed mask to fit into object bounding box
            cv::Mat cropped_mask;
            int cx = std::max(int(x * mask_width / input_width), int(0));
            int cy = std::max(int(y * mask_height / input_height), int(0));
            int cw = std::min(int(w * mask_width / input_width), int(mask_width - cx));
            int ch = std::min(int(h * mask_height / input_height), int(mask_height - cy));
            composed_mask(cv::Rect(cx, cy, cw, ch)).copyTo(cropped_mask);

            // apply sigmoid activation
            cropped_mask.forEach<float>([](float &element, const int position[]) -> void {
                (void)position;
                element = 1 / (1 + std::exp(-element));
            });

            // create segmentation mask tensor
            GstStructure *gst_structure = gst_structure_copy(getModelProcOutputInfo().get());
            GVA::Tensor tensor(gst_structure);
            tensor.set_name("mask_yolov8");
            tensor.set_format(GVA::TENSOR_FORMAT_INSTANCE_SEGMENTATION);
            tensor.set_type(GVA::GST_ANALYTICS_SEGMENTATION_2_TENSOR);

            // set tensor data
            tensor.set_dims({safe_convert<uint32_t>(cropped_mask.cols), safe_convert<uint32_t>(cropped_mask.rows)});
            tensor.set_precision(GVA::Tensor::Precision::FP32);
            tensor.set_data(reinterpret_cast<const void *>(cropped_mask.data),
                            cropped_mask.rows * cropped_mask.cols * sizeof(float));

            // add tensor to the list of detected objects
            detected_object.tensors.push_back(tensor.gst_structure());
            objects.push_back(detected_object);
        }
        output_data += object_size;

        // Future optimization: generate masks after running NMS algorithm on detected objects
    }
}

TensorsTable YOLOv8SegConverter::convert(const OutputBlobs &output_blobs) {
    ITT_TASK(__FUNCTION__);
    try {
        const auto &model_input_image_info = getModelInputImageInfo();
        size_t batch_size = model_input_image_info.batch_size;

        InferenceBackend::OutputBlob::Ptr boxes_blob = nullptr;
        InferenceBackend::OutputBlob::Ptr masks_blob = nullptr;

        for (const auto &blob_iter : output_blobs) {
            const InferenceBackend::OutputBlob::Ptr blob = blob_iter.second;
            std::vector<size_t> dims = blob->GetDims();
            // mask blob has shape: [batch, mask_count, height/4, width/4]
            if ((dims.size() == 4) && (dims[0] == batch_size) && (dims[2] == getModelInputImageInfo().height / 4) &&
                (dims[3] == getModelInputImageInfo().width / 4)) {
                masks_blob = InferenceBackend::OutputBlob::Ptr(blob);
            }
            // boxes blob has shape: [batch, 5 + class_count + mask_count, num_boxes]
            if ((dims.size() == 3) && (dims[0] == batch_size)) {
                boxes_blob = InferenceBackend::OutputBlob::Ptr(blob);
            }
        }

        if (boxes_blob == nullptr || masks_blob == nullptr) {
            std::throw_with_nested(std::runtime_error("Failed to intentify output blobs for yolo8-seg converter."));
        }

        DetectedObjectsTable objects_table(batch_size);

        for (size_t batch_number = 0; batch_number < batch_size; ++batch_number) {
            auto &objects = objects_table[batch_number];

            size_t boxes_unbatched_size = boxes_blob->GetSize() / batch_size;
            size_t masks_unbatched_size = masks_blob->GetSize() / batch_size;
            parseOutputBlob(
                reinterpret_cast<const float *>(boxes_blob->GetData()) + boxes_unbatched_size * batch_number,
                boxes_blob->GetDims(),
                reinterpret_cast<const float *>(masks_blob->GetData()) + masks_unbatched_size * batch_number,
                masks_blob->GetDims(), objects);
        }

        return storeObjects(objects_table);
    } catch (const std::exception &e) {
        std::throw_with_nested(std::runtime_error("Failed to do YoloV8-SEG post-processing."));
    }
    return TensorsTable{};
}