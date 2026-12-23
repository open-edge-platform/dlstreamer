/*******************************************************************************
 * Copyright (C) 2018-2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

#include "jsonconverter.h"
#include "gva_utils.h"
#include "video_frame.h"
#include <utils.h>

#ifdef AUDIO
#include "audioconverter.h"
#endif
#include "convert_tensor.h"
#include "g3d_lidar_meta.h"
#include "g3d_radarprocess_meta.h"
#include "gva_json_meta.h"
#include "gva_tensor_meta.h"

#include <dlstreamer/gst/metadata/camera_3d_od_mtd.h>
#include <dlstreamer/gst/metadata/g3d_od_mtd.h>
#include <dlstreamer/gst/metadata/gstanalyticskeypointdescriptor.h>
#include <gst/analytics/analytics.h>
#include <gst/analytics/gstanalyticsbatchmeta.h>
#include <gst/analytics/gstanalyticsclassificationmtd.h>
#include <gst/analytics/gstanalyticsgroupmtd.h>
#include <gst/analytics/gstanalyticskeypointmtd.h>
#include <gst/analytics/gstanalyticsobjecttrackingmtd.h>
#include <gst/rtp/rtp.h>
#include <nlohmann/json.hpp>

#include <iomanip>
#include <iostream>

using json = nlohmann::json;

GST_DEBUG_CATEGORY_STATIC(gst_json_converter_debug);
#define GST_CAT_DEFAULT gst_json_converter_debug

namespace {

#define TIMESTAMP_LENGTH_BEFORE_MICROSECONDS 23
#define TIMESTAMP_OFFSET_POSITION 26
#define MICROSECONDS_TO_REMOVE 3

// Function to cut part of a string
gchar *cut_microseconds(const gchar *input) {
    if (input == NULL)
        return NULL;

    // Calculate the length of the new string
    size_t new_length = strlen(input) - MICROSECONDS_TO_REMOVE;

    // Allocate memory for the new string
    gchar *new_string = (gchar *)g_malloc(new_length + 1);
    if (new_string == NULL)
        return NULL;

    // Copy the part before the microseconds
    strncpy(new_string, input,
            TIMESTAMP_LENGTH_BEFORE_MICROSECONDS); // Copy up to the first three digits of the microseconds
    new_string[TIMESTAMP_LENGTH_BEFORE_MICROSECONDS] = '\0';

    // Append the time zone offset
    strcat(new_string, input + TIMESTAMP_OFFSET_POSITION);

    return new_string;
}

/**
 * @return JSON object which contains parameters such as resolution, timestamp, source and tags.
 */
json get_frame_data(GstGvaMetaConvert *converter, GstBuffer *buffer) {
    assert(converter && buffer && "Expected valid pointers GstGvaMetaConvert and GstBuffer");

    json res = json::object();
    GstSegment converter_segment = converter->base_gvametaconvert.segment;
    GstClockTime timestamp = gst_segment_to_stream_time(&converter_segment, GST_FORMAT_TIME, buffer->pts);

    GstVideoTimeCodeMeta *tc_meta = gst_buffer_get_video_time_code_meta(buffer);

    if (converter->info)
        res["resolution"] = json::object({{"width", converter->info->width}, {"height", converter->info->height}});
    if (converter->source)
        res["source"] = converter->source;
    if (timestamp != G_MAXUINT64)
        res["timestamp"] = timestamp;
    if (converter->tags && json::accept(converter->tags))
        res["tags"] = json::parse(converter->tags);
    if (tc_meta) {
        GstVideoTimeCode *vtc = gst_video_time_code_copy(&tc_meta->tc);
        GDateTime *frame_date_time = gst_video_time_code_to_date_time(vtc);

        // Format the datetime to ISO string with milliseconds
        gchar *iso_string = NULL;
        gchar *iso_string_millisec = NULL;
        GDateTime *utc_datetime = NULL;

        if (converter->timestamp_utc) {
            utc_datetime = g_date_time_to_utc(frame_date_time); // Convert the GDateTime object to UTC
            if (!utc_datetime)
                GST_WARNING("Failed to convert datetime to UTC");
            else {
                g_date_time_unref(frame_date_time);
                frame_date_time = utc_datetime;
                // UTC mode: add 'Z' at the end
                iso_string = g_date_time_format(frame_date_time, "%Y-%m-%dT%H:%M:%S.%fZ");
            }
        } else
            // Non-UTC mode: include offset from UTC
            iso_string = g_date_time_format(frame_date_time, "%Y-%m-%dT%H:%M:%S.%f:%z");

        if (iso_string == NULL)
            GST_WARNING("Failed to format the datetime to ISO string");
        else {

            if (!(converter->timestamp_microseconds)) {
                iso_string_millisec = cut_microseconds(iso_string);
                g_free(iso_string);
                iso_string = iso_string_millisec;
            }

            // Store the formatted timestamp in the result
            res["system_timestamp"] = iso_string;

            // Free the allocated resources
            g_free(iso_string);
        }

        if (frame_date_time)
            g_date_time_unref(frame_date_time);

        if (vtc)
            gst_video_time_code_free(vtc);
    }

    if (converter->timestamp_rtp) {
        json rtp_info = json::object();
        bool has_rtp_info = false;

        // Extract absolute sender NTP time from GstReferenceTimestampMeta if available.
        // Requires rtspsrc with add-reference-timestamp-meta=true.
        GstCaps *ntp_caps = gst_caps_new_empty_simple("timestamp/x-ntp");
        GstReferenceTimestampMeta *ref_meta = gst_buffer_get_reference_timestamp_meta(buffer, ntp_caps);
        gst_caps_unref(ntp_caps);

        if (ref_meta && GST_CLOCK_TIME_IS_VALID(ref_meta->timestamp)) {
            // NTP epoch is 1900-01-01, Unix epoch is 1970-01-01 (offset = 2208988800 seconds)
            constexpr guint64 NTP_UNIX_OFFSET_NS = G_GUINT64_CONSTANT(2208988800) * GST_SECOND;
            if (ref_meta->timestamp >= NTP_UNIX_OFFSET_NS) {
                guint64 unix_ns = ref_meta->timestamp - NTP_UNIX_OFFSET_NS;
                rtp_info["sender_ntp_unix_timestamp_ns"] = unix_ns;
                has_rtp_info = true;
            }
        }

        if (has_rtp_info)
            res["rtp"] = rtp_info;
    }
    return res;
}

/**
 * @return JSON array which contains ROIs attributes and their detection results.
 * Also contains ROIs classification results if any.
 */
/* Convert the GstAnalyticsODMtd-based detections (and their linked tracking /
 * keypoint / zone metadata) on @buffer to a JSON array. @video_info describes
 * the frame geometry; pass converter->info for the primary stream, or a
 * per-buffer GstVideoInfo when iterating batched streams. */
json convert_roi_detection(GstGvaMetaConvert *converter, GstBuffer *buffer, GstVideoInfo *video_info) {
    assert(converter && buffer && video_info && "Expected valid pointers GstGvaMetaConvert, GstBuffer, GstVideoInfo");

    json res = json::array();
    GVA::VideoFrame video_frame(buffer, video_info);
    for (GVA::RegionOfInterest &roi : video_frame.regions()) {
        gint id = roi.object_id();

        json jobject = json::object();

        if (converter->add_tensor_data) {
            jobject["tensors"] = json::array();
        }

        auto rect = roi.rect();

        jobject.push_back({"x", rect.x});
        jobject.push_back({"y", rect.y});
        jobject.push_back({"w", rect.w});
        jobject.push_back({"h", rect.h});
        jobject.push_back({"region_id", roi.region_id()});

        gint parent_id = roi.parent_id();
        if (parent_id >= 0) {
            jobject.push_back({"parent_id", parent_id});
        }

        if (id != 0)
            jobject.push_back({"id", id});

        const std::string roi_type = roi.label();

        if (!roi_type.empty()) {
            jobject.push_back({"roi_type", roi_type});
        }
        for (GList *l = roi.get_params(); l; l = g_list_next(l)) {

            GstStructure *s = GST_STRUCTURE(l->data);
            const gchar *s_name = gst_structure_get_name(s);
            if (strcmp(s_name, "detection") == 0) {
                double xminval;
                double xmaxval;
                double yminval;
                double ymaxval;
                double confidence;
                int label_id;
                if (gst_structure_get(s, "x_min", G_TYPE_DOUBLE, &xminval, "x_max", G_TYPE_DOUBLE, &xmaxval, "y_min",
                                      G_TYPE_DOUBLE, &yminval, "y_max", G_TYPE_DOUBLE, &ymaxval, NULL)) {
                    json detection = json::object(
                        {{"bounding_box",
                          {{"x_min", xminval}, {"x_max", xmaxval}, {"y_min", yminval}, {"y_max", ymaxval}}}});

                    if (gst_structure_get(s, "confidence", G_TYPE_DOUBLE, &confidence, NULL)) {
                        detection.push_back({"confidence", confidence});
                    }

                    if (gst_structure_get(s, "label_id", G_TYPE_INT, &label_id, NULL)) {
                        detection.push_back({"label_id", label_id});
                    }

                    const std::string label = roi.label();

                    if (!label.empty()) {
                        detection.push_back({"label", label});
                    }
                    jobject.push_back(json::object_t::value_type("detection", detection));

                    // Handle extra_params_json if present
                    if (gst_structure_has_field(s, "extra_params_json")) {
                        const GValue *val = gst_structure_get_value(s, "extra_params_json");
                        if (G_VALUE_HOLDS_STRING(val)) {
                            const gchar *json_str = g_value_get_string(val);
                            if (json_str && strlen(json_str) > 0) {
                                try {
                                    jobject.push_back(
                                        json::object_t::value_type("extra_params", nlohmann::json::parse(json_str)));
                                } catch (const std::exception &e) {
                                    GST_WARNING("Failed to parse extra_params_json: %s", e.what());
                                    // Do not add the field if parsing fails
                                }
                            }
                        }
                    }
                }
            } else {
                char *label;
                char *model_name;
                if (gst_structure_get(s, "label", G_TYPE_STRING, &label, "model_name", G_TYPE_STRING, &model_name,
                                      NULL)) {
                    double confidence;
                    int label_id;
                    const gchar *attribute_name = gst_structure_has_field(s, "attribute_name")
                                                      ? gst_structure_get_string(s, "attribute_name")
                                                      : s_name;
                    json classification = json::object({{"label", label}, {"model", {{"name", model_name}}}});

                    if (gst_structure_get(s, "confidence", G_TYPE_DOUBLE, &confidence, NULL)) {
                        classification.push_back({"confidence", confidence});
                    }

                    if (gst_structure_get(s, "label_id", G_TYPE_INT, &label_id, NULL)) {
                        classification.push_back({"label_id", label_id});
                    }

                    jobject.push_back(json::object_t::value_type(attribute_name, classification));
                    g_free(label);
                    g_free(model_name);
                }
            }
            if (converter->add_tensor_data) {
                GVA::Tensor s_tensor = GVA::Tensor((GstStructure *)l->data);
                // Skip legacy keypoint/segmentation/raw tensors — replaced by analytics-sourced ones below
                if (s_tensor.type() != GVA::GST_ANALYTICS_KEYPOINTS_2_TENSOR &&
                    s_tensor.type() != GVA::GST_ANALYTICS_SEGMENTATION_2_TENSOR &&
                    s_tensor.type() != GVA::GST_ANALYTICS_TENSOR_2_TENSOR) {
                    jobject["tensors"].push_back(convert_tensor(s_tensor));
                }
            }
        }

        // Add analytics-sourced keypoint/segmentation/raw tensors to "tensors" array (replacing legacy tensor)
        if (converter->add_tensor_data) {
            for (const auto &tensor : roi.tensors()) {
                if (tensor.type() == GVA::GST_ANALYTICS_KEYPOINTS_2_TENSOR ||
                    tensor.type() == GVA::GST_ANALYTICS_SEGMENTATION_2_TENSOR ||
                    tensor.type() == GVA::GST_ANALYTICS_TENSOR_2_TENSOR) {
                    jobject["tensors"].push_back(convert_tensor(tensor));
                }
            }
        }

        // Add zone violations and tripwire crossings for this object
        auto zones = roi.zone_violations();
        if (!zones.empty()) {
            jobject["zone_violations"] = zones;
        }

        auto tripwires = roi.tripwire_crossings();
        if (!tripwires.empty()) {
            json jtripwires = json::array();
            for (const auto &crossing : tripwires) {
                json jcrossing = json::object();
                jcrossing["tripwire_id"] = crossing.tripwire_id;
                jcrossing["direction"] = crossing.direction;
                jtripwires.push_back(jcrossing);
            }
            jobject["tripwire_crossings"] = jtripwires;
        }

        auto dwell_times = roi.dwell_times();
        if (!dwell_times.empty()) {
            json jdwell_times = json::array();
            for (const auto &dwell : dwell_times) {
                json jdwell = json::object();
                jdwell["zone_id"] = dwell.zone_id;
                jdwell["dwell_time_sec"] = dwell.dwell_time_sec;
                jdwell["first_seen_timestamp_sec"] = dwell.first_seen_timestamp_sec;
                jdwell_times.push_back(jdwell);
            }
            jobject["dwell_times"] = jdwell_times;
        }

        if (!jobject.empty()) {
            res.push_back(jobject);
        }
    }
    return res;
}

/**
 * @return JSON array which contains raw tensor metas from frame.
 */
json convert_frame_tensors(GstGvaMetaConvert *converter, GstBuffer *buffer) {
    assert(converter && buffer && "Expected valid pointers GstGvaMetaConvert and GstBuffer");

    GVA::VideoFrame video_frame(buffer, converter->info);
    const std::vector<GVA::Tensor> tensors = video_frame.tensors();
    json array = json::array();
    for (auto &tensor : video_frame.tensors()) {
        if (tensor.type() != GVA::GST_ANALYTICS_CLS_2_TENSOR) {
            array.push_back(convert_tensor(tensor));
        }
    }
    return array;
}

/**
 * @return JSON object which contains full-frame attributes and full-frame classification results from frame.
 */
json convert_frame_classification(GstGvaMetaConvert *converter, GstBuffer *buffer) {
    assert(converter && buffer && "Expected valid pointers GstGvaMetaConvert and GstBuffer");

    GVA::VideoFrame video_frame(buffer, converter->info);
    const std::vector<GVA::Tensor> tensors = video_frame.tensors();
    if (tensors.empty())
        return json{};

    json jobject = json::object();
    if (converter->add_tensor_data) {
        jobject["tensors"] = json::array();
    }
    jobject.push_back({"x", 0});
    jobject.push_back({"y", 0});
    jobject.push_back({"w", converter->info->width});
    jobject.push_back({"h", converter->info->height});

    for (GVA::Tensor &tensor : video_frame.tensors()) {
        if (tensor.has_field("label") || tensor.has_field("label_id")) {
            std::string label = tensor.label();
            std::string model_name = tensor.model_name();
            json classification = json::object({});
            if (!label.empty()) {
                classification.push_back(json::object_t::value_type("label", label));
            }
            if (!model_name.empty()) {
                classification.push_back(json::object_t::value_type("model", {{"name", model_name}}));
            }
            std::string attribute_name;
            if (tensor.has_field("semantic_tag")) {
                std::string tag = tensor.get_string("semantic_tag");
                if (!tag.empty())
                    attribute_name = "classification/" + tag;
            }
            if (attribute_name.empty())
                attribute_name =
                    tensor.has_field("attribute_name") ? tensor.get_string("attribute_name") : tensor.name();

            if (tensor.has_field("confidence")) {
                classification.push_back(json::object_t::value_type("confidence", tensor.confidence()));
            }
            if (tensor.has_field("label_id")) {
                classification.push_back(json::object_t::value_type("label_id", tensor.get_int("label_id")));
            }

            jobject.push_back(json::object_t::value_type(attribute_name, classification));
        }
        // TODO: If we later suppress duplicate raw tensors for interpreted classifications, that logic must be scoped
        // to an explicit backward-compatible contract rather than all tensors with classification-style metadata.
        // Current behavior intentionally preserves the historical JSON payload for non-depth pipelines.
        if (converter->add_tensor_data) {
            jobject["tensors"].push_back(convert_tensor(tensor));
        }
    }
    return jobject;
}

/**
 * @return JSON array which contains audio transcription classification metadata from buffer.
 * This function specifically filters for transcription metadata from gvaaudiotranscribe element.
 * It only processes classification metadata that:
 * 1. Is not related to specific ROIs (not part of object detection)
 * 2. Has a classification descriptor indicating it originates from gvaaudiotranscribe
 * This function should only be called from the audio processing path.
 */
json convert_audio_transcription_classification(GstGvaMetaConvert *converter, GstBuffer *buffer) {
    assert(converter && buffer && "Expected valid pointers GstGvaMetaConvert and GstBuffer");

    json res = json::array();

    // Get analytics relation metadata
    GstAnalyticsRelationMeta *relation_meta = gst_buffer_get_analytics_relation_meta(buffer);
    if (!relation_meta) {
        return res; // No analytics metadata
    }

    // Helper lambda to check if a classification metadata is related to a transcription descriptor
    auto is_transcription_metadata = [&](GstAnalyticsMtd mtd) -> bool {
        // Check if this metadata has a RELATE_TO relationship with a transcription descriptor
        gpointer state = nullptr;
        GstAnalyticsClsMtd related_cls_mtd;

        while (gst_analytics_relation_meta_get_direct_related(relation_meta, mtd.id, GST_ANALYTICS_REL_TYPE_RELATE_TO,
                                                              gst_analytics_cls_mtd_get_mtd_type(), &state,
                                                              &related_cls_mtd)) {
            gsize length = gst_analytics_cls_mtd_get_length(&related_cls_mtd);

            for (gsize i = 0; i < length; i++) {
                gfloat confidence = gst_analytics_cls_mtd_get_level(&related_cls_mtd, i);
                GQuark label_quark = gst_analytics_cls_mtd_get_quark(&related_cls_mtd, i);
                const gchar *label = g_quark_to_string(label_quark);

                // Check if this is a transcription descriptor (label="transcription", confidence=0.0)
                if (label && g_strcmp0(label, "transcription") == 0 && confidence < 1e-6f) {
                    return true;
                }
            }
        }
        return false;
    };

    // Helper lambda to check if a classification metadata is part of any ROI
    auto is_part_of_roi = [&](GstAnalyticsMtd mtd) -> bool {
        gpointer state = nullptr;
        GstAnalyticsODMtd related_od_mtd;

        // Check if this classification is part of any object detection (ROI)
        return gst_analytics_relation_meta_get_direct_related(relation_meta, mtd.id, GST_ANALYTICS_REL_TYPE_IS_PART_OF,
                                                              gst_analytics_od_mtd_get_mtd_type(), &state,
                                                              &related_od_mtd);
    };

    // Iterate through all classification metadata
    gpointer state = nullptr;
    GstAnalyticsMtd mtd;
    while (gst_analytics_relation_meta_iterate(relation_meta, &state, gst_analytics_cls_mtd_get_mtd_type(), &mtd)) {
        GstAnalyticsClsMtd *cls_mtd = (GstAnalyticsClsMtd *)&mtd;
        gsize length = gst_analytics_cls_mtd_get_length(cls_mtd);

        // Check if this classification metadata should be included
        // Include only if: 1) not part of any ROI AND 2) related to transcription descriptor
        if (!is_part_of_roi(mtd) && is_transcription_metadata(mtd)) {
            for (gsize i = 0; i < length; i++) {
                gfloat confidence = gst_analytics_cls_mtd_get_level(cls_mtd, i);
                GQuark label_quark = gst_analytics_cls_mtd_get_quark(cls_mtd, i);
                const gchar *label = g_quark_to_string(label_quark);

                json classification = json::object();
                classification["label"] = label ? label : "";

                // Only include confidence for actual results (non-zero confidence)
                // Descriptors with 0.0 confidence are metadata markers - skip them
                const gfloat epsilon = 1e-6f;
                if (confidence > epsilon) {
                    classification["confidence"] = confidence;
                    res.push_back(classification);
                }
            }
        }
    }

    return res;
}

json convert_radar_process_meta(GstGvaMetaConvert *converter, GstBuffer *buffer) {
    UNUSED(converter);
    json result = json::object();

    // Find GstRadarProcessMeta
    gpointer state = NULL;
    GstMeta *meta;
    while ((meta = gst_buffer_iterate_meta_filtered(buffer, &state, GST_RADAR_PROCESS_META_API_TYPE))) {
        GstRadarProcessMeta *radar_meta = (GstRadarProcessMeta *)meta;

        result["frame_id"] = radar_meta->frame_id;
        result["timestamp"] = g_get_real_time();

        // Add point clouds
        json point_clouds_obj = json::object();
        point_clouds_obj["count"] = radar_meta->point_clouds_len;
        json points_array = json::array();
        for (gint i = 0; i < radar_meta->point_clouds_len; i++) {
            json point;
            point["range"] = radar_meta->ranges[i];
            point["speed"] = radar_meta->speeds[i];
            point["angle"] = radar_meta->angles[i];
            point["snr"] = radar_meta->snrs[i];
            points_array.push_back(point);
        }
        point_clouds_obj["points"] = points_array;
        result["point_clouds"] = point_clouds_obj;

        // Add clusters
        json clusters_obj = json::object();
        clusters_obj["count"] = radar_meta->num_clusters;
        json clusters_array = json::array();
        for (gint i = 0; i < radar_meta->num_clusters; i++) {
            json cluster;
            cluster["index"] = radar_meta->cluster_idx[i];
            cluster["center_x"] = radar_meta->cluster_cx[i];
            cluster["center_y"] = radar_meta->cluster_cy[i];
            cluster["radius_x"] = radar_meta->cluster_rx[i];
            cluster["radius_y"] = radar_meta->cluster_ry[i];
            cluster["avg_velocity"] = radar_meta->cluster_av[i];
            clusters_array.push_back(cluster);
        }
        clusters_obj["data"] = clusters_array;
        result["clusters"] = clusters_obj;

        // Add tracked objects
        json tracked_obj = json::object();
        tracked_obj["count"] = radar_meta->num_tracked_objects;
        json tracked_array = json::array();
        for (gint i = 0; i < radar_meta->num_tracked_objects; i++) {
            json tracker;
            tracker["id"] = radar_meta->tracker_ids[i];
            tracker["position_x"] = radar_meta->tracker_x[i];
            tracker["position_y"] = radar_meta->tracker_y[i];
            tracker["velocity_x"] = radar_meta->tracker_vx[i];
            tracker["velocity_y"] = radar_meta->tracker_vy[i];
            tracked_array.push_back(tracker);
        }
        tracked_obj["objects"] = tracked_array;
        result["tracked_objects"] = tracked_obj;

        // Only process the first radar meta
        break;
    }

    return result;
}

json get_lidar_frame_data(GstGvaMetaConvert *converter, GstBuffer *buffer, LidarMeta *lidar_meta) {
    if (!converter || !buffer || !lidar_meta) {
        if (converter)
            GST_ERROR_OBJECT(converter, "Unexpected null pointer in get_lidar_frame_data");
        else
            GST_ERROR("Unexpected null pointer in get_lidar_frame_data");
        return json::object();
    }

    json result = json::object();

    if (converter->source)
        result["source"] = converter->source;
    if (converter->tags && json::accept(converter->tags))
        result["tags"] = json::parse(converter->tags);

    if (converter->base_gvametaconvert.segment.format == GST_FORMAT_TIME && GST_CLOCK_TIME_IS_VALID(buffer->pts)) {
        GstClockTime timestamp =
            gst_segment_to_stream_time(&converter->base_gvametaconvert.segment, GST_FORMAT_TIME, buffer->pts);
        if (timestamp != G_MAXUINT64)
            result["timestamp"] = timestamp;
    }

    result["lidar_frame"] = json::object({
        {"frame_id", lidar_meta->frame_id},
        {"stream_id", lidar_meta->stream_id},
        {"point_count", lidar_meta->lidar_point_count},
        {"exit_source_timestamp", lidar_meta->exit_source_timestamp},
        {"exit_g3dinference_timestamp", lidar_meta->exit_g3dinference_timestamp},
    });

    return result;
}

/* Map a sensor modality enum to a stable JSON string. */
const char *modality_to_string(GstAnalytics3DSensorModality modality) {
    switch (modality) {
    case GST_ANALYTICS_3D_SENSOR_LIDAR:
        return "lidar";
    case GST_ANALYTICS_3D_SENSOR_RADAR:
        return "radar";
    default:
        return "unknown";
    }
}

/* Serialize every GstAnalytics3DODMtd on @rmeta to a JSON array. Each entry
 * carries the 3D oriented box, class, confidence and sensor modality, and
 * a tracking id if available. */
json convert_3d_od_mtds(GstAnalyticsRelationMeta *rmeta) {
    json objects = json::array();
    if (!rmeta)
        return objects;

    gpointer state = NULL;
    GstAnalytics3DODMtd od_mtd;
    while (gst_analytics_relation_meta_iterate(rmeta, &state, gst_analytics_3d_od_mtd_get_mtd_type(), &od_mtd)) {
        gfloat x = 0, y = 0, z = 0, length = 0, width = 0, height = 0, yaw = 0, pitch = 0, roll = 0;
        gint class_id = -1;
        gfloat confidence = 0.f;
        GstAnalytics3DSensorModality modality = GST_ANALYTICS_3D_SENSOR_LIDAR;

        if (!gst_analytics_3d_od_mtd_get_location(&od_mtd, &x, &y, &z, &length, &width, &height, &yaw, &pitch, &roll))
            continue;
        gst_analytics_3d_od_mtd_get_class(&od_mtd, &class_id, &confidence);
        gst_analytics_3d_od_mtd_get_modality(&od_mtd, &modality);

        json object = json::object({
            // Per-frame 3D detection id (the GstAnalytics3DODMtd id). Camera
            // detections reference this via "associated_3d_object_id".
            {"id", od_mtd.id},
            {"bbox_3d",
             {{"x", x},
              {"y", y},
              {"z", z},
              {"l", length},
              {"w", width},
              {"h", height},
              {"yaw", yaw},
              {"pitch", pitch},
              {"roll", roll}}},
            {"confidence", confidence},
            {"label_id", class_id},
            {"modality", modality_to_string(modality)},
        });

        // A linked tracking mtd carries the track id.
        gpointer rel_state = NULL;
        GstAnalyticsTrackingMtd trk_mtd;
        if (gst_analytics_relation_meta_get_direct_related(rmeta, od_mtd.id, GST_ANALYTICS_REL_TYPE_RELATE_TO,
                                                           gst_analytics_tracking_mtd_get_mtd_type(), &rel_state,
                                                           &trk_mtd)) {
            guint64 tracking_id = 0;
            GstClockTime first_seen = 0, last_seen = 0;
            gboolean lost = FALSE;
            if (gst_analytics_tracking_mtd_get_info(&trk_mtd, &tracking_id, &first_seen, &last_seen, &lost))
                object["track_id"] = tracking_id;
        }

        objects.push_back(object);
    }

    return objects;
}

/* Serialize every GstAnalyticsCamera3DODMtd on @rmeta to a JSON array. Each entry
 * carries the amodal 2D box, the camera-frame 3D box (bottom-centre), heading and
 * observation angle, class and confidence. */
json convert_camera_3d_od_mtds(GstAnalyticsRelationMeta *rmeta) {
    json objects = json::array();
    if (!rmeta)
        return objects;

    gpointer state = NULL;
    GstAnalyticsCamera3DODMtd mtd;
    while (gst_analytics_relation_meta_iterate(rmeta, &state, gst_analytics_camera_3d_od_mtd_get_mtd_type(), &mtd)) {
        gint class_id = -1;
        gfloat confidence = 0.f;
        gfloat x1 = 0, y1 = 0, x2 = 0, y2 = 0;
        gfloat x = 0, y = 0, z = 0, height = 0, width = 0, length = 0, rotation_y = 0, alpha = 0;

        if (!gst_analytics_camera_3d_od_mtd_get_location(&mtd, &x, &y, &z, &height, &width, &length, &rotation_y,
                                                         &alpha))
            continue;
        gst_analytics_camera_3d_od_mtd_get_class(&mtd, &class_id, &confidence);
        gst_analytics_camera_3d_od_mtd_get_box2d(&mtd, &x1, &y1, &x2, &y2);

        json object = json::object({
            {"id", mtd.id},
            {"bbox", {{"x1", x1}, {"y1", y1}, {"x2", x2}, {"y2", y2}}},
            {"bbox_3d",
             {{"x", x},
              {"y", y},
              {"z", z},
              {"h", height},
              {"w", width},
              {"l", length},
              {"rotation_y", rotation_y},
              {"alpha", alpha}}},
            {"confidence", confidence},
            {"label_id", class_id},
        });
        objects.push_back(object);
    }

    return objects;
}

json convert_lidar_inference_meta(GstGvaMetaConvert *converter, GstBuffer *buffer) {
    LidarMeta *lidar_meta = reinterpret_cast<LidarMeta *>(gst_buffer_get_meta(buffer, LIDAR_META_API_TYPE));
    if (!lidar_meta)
        return json::object();

    json result = get_lidar_frame_data(converter, buffer, lidar_meta);
    json objects = convert_3d_od_mtds(gst_buffer_get_analytics_relation_meta(buffer));

    if (!objects.empty())
        result["objects"] = objects;

    return result;
}

/* Annotate each camera 2D detection with the id of the 3D detection it was
 * fused with, if any. g3dobjectfuser records the cross-modal pairing as an
 * IS_PART_OF relation from the camera GstAnalyticsODMtd to a GstAnalyticsTrackingMtd
 * whose tracking_id is the matching GstAnalytics3DODMtd id on the 3D stream
 * (relations cannot span buffers, hence the tracking-mtd indirection). Each 2D
 * object already carries its OD mtd id as "region_id", so look the relation up
 * by that id and expose the target as "associated_3d_object_id" (matching the
 * "id" field of the corresponding objects_3d entry). */
void add_cross_modal_links(json &objects_2d, GstAnalyticsRelationMeta *rmeta) {
    if (!rmeta)
        return;
    for (json &obj : objects_2d) {
        auto it = obj.find("region_id");
        if (it == obj.end() || !it->is_number_integer())
            continue;
        guint od_id = static_cast<guint>(it->get<int>());

        gpointer state = NULL;
        GstAnalyticsTrackingMtd link_mtd;
        if (gst_analytics_relation_meta_get_direct_related(rmeta, od_id, GST_ANALYTICS_REL_TYPE_IS_PART_OF,
                                                           gst_analytics_tracking_mtd_get_mtd_type(), &state,
                                                           &link_mtd)) {
            guint64 tracking_id = 0;
            GstClockTime first_seen = 0, last_seen = 0;
            gboolean lost = FALSE;
            if (gst_analytics_tracking_mtd_get_info(&link_mtd, &tracking_id, &first_seen, &last_seen, &lost))
                obj["associated_3d_object_id"] = tracking_id;
        }
    }
}

/* Convert one stream's source buffer inside a GstAnalyticsBatchMeta to JSON.
 * Camera streams carry GstAnalyticsODMtd + tracking; the 3D-sensor stream
 * carries GstAnalytics3DODMtd + tracking. */
json convert_batch_stream(GstGvaMetaConvert *converter, GstAnalyticsBatchStream *stream) {
    json jstream = json::object();
    jstream["stream_index"] = stream->index;

    if (const gchar *stream_id = gst_analytics_batch_stream_get_stream_id(stream))
        jstream["stream_id"] = stream_id;

    // The first mini object is the stream's source buffer.
    GstBuffer *stream_buf = NULL;
    for (gsize i = 0; i < stream->n_objects; ++i) {
        if (GST_IS_BUFFER(stream->objects[i])) {
            stream_buf = GST_BUFFER_CAST(stream->objects[i]);
            break;
        }
    }
    if (!stream_buf)
        return jstream;

    GstAnalyticsRelationMeta *rmeta = gst_buffer_get_analytics_relation_meta(stream_buf);

    // 3D detections (lidar/radar sensor stream).
    json objects_3d = convert_3d_od_mtds(rmeta);
    if (!objects_3d.empty())
        jstream["objects_3d"] = objects_3d;

    // 2D detections (camera streams): Derive geometry from the stream caps,
    // falling back to the buffer's own video meta.
    GstVideoInfo stream_info;
    gst_video_info_init(&stream_info);
    bool have_info = false;
    if (GstCaps *stream_caps = gst_analytics_batch_stream_get_caps(stream))
        have_info = gst_video_info_from_caps(&stream_info, stream_caps);
    if (!have_info) {
        if (GstVideoMeta *vmeta = gst_buffer_get_video_meta(stream_buf)) {
            stream_info.width = vmeta->width;
            stream_info.height = vmeta->height;
            have_info = true;
        }
    }

    if (have_info) {
        json objects_2d = convert_roi_detection(converter, stream_buf, &stream_info);
        add_cross_modal_links(objects_2d, rmeta);
        if (!objects_2d.empty())
            jstream["objects"] = objects_2d;
    }

    return jstream;
}

/* gvastreammux tags its output with a GstAnalyticsBatchMeta in both output modes:
 * - container: an empty buffer whose meta carries the buffer of every source;
 * - passthrough: the source buffer itself, tagged with a one-stream meta that only
 *   names the source (streams[0].index) and carries no buffer.
 * Only the first is a batch. A passthrough buffer is an ordinary video frame. */
bool batch_meta_carries_buffers(const GstAnalyticsBatchMeta *batch_meta) {
    for (gsize i = 0; i < batch_meta->n_streams; ++i)
        for (gsize j = 0; j < batch_meta->streams[i].n_objects; ++j)
            if (GST_IS_BUFFER(batch_meta->streams[i].objects[j]))
                return true;
    return false;
}

/* Source index of a frame pushed by gvastreammux in passthrough mode, or -1. */
gint passthrough_stream_index(GstBuffer *buffer) {
    GstAnalyticsBatchMeta *batch_meta = gst_buffer_get_analytics_batch_meta(buffer);
    if (!batch_meta || batch_meta->n_streams != 1 || batch_meta_carries_buffers(batch_meta))
        return -1;
    return static_cast<gint>(batch_meta->streams[0].index);
}

json convert_analytics_batch_meta(GstGvaMetaConvert *converter, GstBuffer *buffer) {
    GstAnalyticsBatchMeta *batch_meta = gst_buffer_get_analytics_batch_meta(buffer);
    if (!batch_meta || batch_meta->n_streams == 0 || !batch_meta_carries_buffers(batch_meta))
        return json::object();

    json result = json::object();
    if (converter->source)
        result["source"] = converter->source;
    if (converter->tags && json::accept(converter->tags))
        result["tags"] = json::parse(converter->tags);

    if (converter->base_gvametaconvert.segment.format == GST_FORMAT_TIME && GST_CLOCK_TIME_IS_VALID(buffer->pts)) {
        GstClockTime timestamp =
            gst_segment_to_stream_time(&converter->base_gvametaconvert.segment, GST_FORMAT_TIME, buffer->pts);
        if (timestamp != G_MAXUINT64)
            result["timestamp"] = timestamp;
    }

    json streams = json::array();
    for (gsize i = 0; i < batch_meta->n_streams; ++i)
        streams.push_back(convert_batch_stream(converter, &batch_meta->streams[i]));
    result["streams"] = streams;

    return result;
}

} // namespace

gboolean to_json(GstGvaMetaConvert *converter, GstBuffer *buffer) {
    GST_DEBUG_CATEGORY_INIT(gst_json_converter_debug, "jsonconverter", 0, "JSON converter");

    if (!converter) {
        GST_ERROR("Failed convert to json: GvaMetaConvert is null");
        return FALSE;
    }

    if (!buffer) {
        GST_ERROR_OBJECT(converter, "Failed convert to json: GstBuffer is null");
        return FALSE;
    }

    try {
        // Check for a batched multi-stream buffer first
        json batch_data = convert_analytics_batch_meta(converter, buffer);
        if (!batch_data.empty()) {
            std::string json_message = batch_data.dump(converter->json_indent);
            GstGVAJSONMeta *json_meta = GST_GVA_JSON_META_ADD(buffer);
            if (json_meta) {
                json_meta->message = g_strdup(json_message.c_str());
                GST_INFO_OBJECT(converter, "Batch JSON message: %s", json_message.c_str());
            } else {
                GST_ERROR_OBJECT(converter, "Failed to add GVA JSON meta for batch data");
            }
            return TRUE;
        }

        // Check for radar metadata first
        json radar_data = convert_radar_process_meta(converter, buffer);
        if (!radar_data.empty()) {
            std::string json_message = radar_data.dump(converter->json_indent);

            // Add as GVA JSON meta
            GstGVAJSONMeta *json_meta = GST_GVA_JSON_META_ADD(buffer);
            if (json_meta) {
                json_meta->message = g_strdup(json_message.c_str());
                GST_INFO_OBJECT(converter, "Radar JSON message: %s", json_message.c_str());
            } else {
                GST_ERROR_OBJECT(converter, "Failed to add GVA JSON meta for radar data");
            }
            return TRUE;
        }

        json lidar_data = convert_lidar_inference_meta(converter, buffer);
        if (!lidar_data.empty()) {
            const bool has_objects = lidar_data.contains("objects") && !lidar_data["objects"].empty();
            const bool has_tensors = lidar_data.contains("tensors") && !lidar_data["tensors"].empty();

            if (!has_objects && !has_tensors && !converter->add_empty_detection_results) {
                GST_DEBUG_OBJECT(converter, "No LiDAR detections found. Not posting JSON message");
                return TRUE;
            }

            std::string json_message = lidar_data.dump(converter->json_indent);
            GstGVAJSONMeta *json_meta = GST_GVA_JSON_META_ADD(buffer);
            if (json_meta) {
                json_meta->message = g_strdup(json_message.c_str());
                GST_INFO_OBJECT(converter, "LiDAR JSON message: %s", json_message.c_str());
            } else {
                GST_ERROR_OBJECT(converter, "Failed to add GVA JSON meta for LiDAR data");
            }
            return TRUE;
        }

        if (converter->info) {
            json jframe = get_frame_data(converter, buffer);
            /* objects section */
            json jframe_objects;
            json roi_detection = convert_roi_detection(converter, buffer, converter->info);
            if (!roi_detection.empty()) {
                jframe_objects = roi_detection;
            } /* roi_detection can contain multiple objects, while frame_classification - only one */
            json frame_classification = convert_frame_classification(converter, buffer);
            if (!frame_classification.empty()) {
                jframe_objects.push_back(frame_classification);
            }

            /* Monocular 3D detections (e.g. from gvamono3d). */
            json objects_camera_3d = convert_camera_3d_od_mtds(gst_buffer_get_analytics_relation_meta(buffer));

            /* tensors section */
            json jframe_tensors;
            if (converter->add_tensor_data) {
                jframe_tensors = convert_frame_tensors(converter, buffer);
            }

            if (jframe_objects.empty() && jframe_tensors.empty() && objects_camera_3d.empty()) {
                if (!converter->add_empty_detection_results) {
                    GST_DEBUG_OBJECT(converter, "No detections found. Not posting JSON message");
                    return TRUE;
                }
            }

            if (!jframe.is_null()) {
                /* A frame from gvastreammux in passthrough mode: tell which source it is. */
                const gint stream_index = passthrough_stream_index(buffer);
                if (stream_index >= 0) {
                    jframe["stream_index"] = stream_index;
                }
                if (!jframe_objects.empty()) {
                    jframe["objects"] = jframe_objects;
                }
                if (!objects_camera_3d.empty()) {
                    jframe["objects_3d"] = objects_camera_3d;
                }
                if (!jframe_tensors.empty()) {
                    jframe["tensors"] = jframe_tensors;
                }
                std::string json_message = jframe.dump(converter->json_indent);
                GVA::VideoFrame video_frame(buffer, converter->info);
                video_frame.add_message(json_message);
                GST_INFO_OBJECT(converter, "JSON message: %s", json_message.c_str());
            }
        }
#ifdef AUDIO
        else {
            // For audio streams, handle transcription classification first, then fall back to traditional audio
            // metadata
            json audio_transcription_classification = convert_audio_transcription_classification(converter, buffer);
            if (!audio_transcription_classification.empty()) {
                // Create audio JSON message with analytics classification
                json audio_frame = json::object();
                GstSegment converter_segment = converter->base_gvametaconvert.segment;
                GstClockTime timestamp = gst_segment_to_stream_time(&converter_segment, GST_FORMAT_TIME, buffer->pts);

                if (converter->source)
                    audio_frame["source"] = converter->source;
                if (timestamp != G_MAXUINT64)
                    audio_frame["timestamp"] = timestamp;
                if (converter->tags && json::accept(converter->tags))
                    audio_frame["tags"] = json::parse(converter->tags);

                audio_frame["transcription"] = audio_transcription_classification;

                std::string json_message = audio_frame.dump(converter->json_indent);

                // Add as GVA JSON meta
                GstGVAJSONMeta *json_meta = GST_GVA_JSON_META_ADD(buffer);
                if (json_meta) {
                    json_meta->message = g_strdup(json_message.c_str());
                    GST_INFO_OBJECT(converter, "Audio JSON message: %s", json_message.c_str());
                } else {
                    GST_ERROR_OBJECT(converter, "Failed to add GVA JSON meta to audio buffer");
                }
                return TRUE;
            } else {
                // Fall back to traditional audio metadata conversion
                return convert_audio_meta_to_json(converter, buffer);
            }
        }
#endif
    } catch (const std::exception &e) {
        GST_ERROR_OBJECT(converter, "%s", Utils::createNestedErrorMsg(e).c_str());
        return FALSE;
    }
    return TRUE;
}