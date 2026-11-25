/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

#include <glib/gstdio.h>
#include <gst/analytics/gstanalyticsbatchmeta.h>
#include <gst/check/gstcheck.h>
#include <gst/check/gstharness.h>
#include <gst/video/video.h>

#include <cmath>
#include <cstring>

#include "g3d_test_fixtures.h"
#include "g3d_test_golden.h"

#ifndef TEST_FILES_DIR
#define TEST_FILES_DIR ""
#endif

static gchar *render_output_path(const gchar *filename) {
    const gchar *output_dir = g_getenv("G3DRENDER_OUTPUT_DIR");
    if (!output_dir || !*output_dir)
        output_dir = g_get_tmp_dir();
    else if (g_mkdir_with_parents(output_dir, 0755) != 0)
        g_error("Failed to create g3drender output directory: %s", output_dir);

    return g_build_filename(output_dir, filename, NULL);
}

/*
 * Synthetic scene: LiDAR X=forward Y=left. Three 3D detections at R=20 m:
 *   D (30°L) — matched to camera box B
 *   E (30°R) — matched to camera box C
 *   F (60°R) — unmatched (outside 640-px camera FOV)
 * Camera: 640×240, f=180, cx=320. Three 2D detections:
 *   A (~58°L) — unmatched   B (~30°L) → D   C (~30°R) → E
 */

static const Scenario SCENARIOS[] = {
    {"pure_lidar", "pure_lidar.png", 0, 0, 0, FALSE, FALSE, 800, 800, -50, 50, -50, 50, 2, 4, 2.0f, 0, 35, 30, 180, 60,
     FALSE},
    {"lidar_with_detections",
     "lidar_with_detections.png",
     0,
     0,
     0,
     TRUE,
     FALSE,
     800,
     800,
     -50,
     50,
     -50,
     50,
     2,
     4,
     2.0f,
     1,
     35,
     30,
     180,
     60,
     FALSE},
    {"batch_single_cam",
     "batch_single_cam.png",
     1,
     640,
     240,
     FALSE,
     FALSE,
     1600,
     800,
     -50,
     50,
     -50,
     50,
     2,
     4,
     2.0f,
     0,
     35,
     30,
     180,
     60,
     FALSE},
    {"batch_single_cam_with_detections",
     "batch_single_cam_with_detections.png",
     1,
     640,
     240,
     TRUE,
     TRUE,
     1600,
     800,
     -50,
     50,
     -50,
     50,
     2,
     4,
     2.0f,
     1,
     35,
     30,
     180,
     60,
     FALSE},
    {"batch_two_cams",
     "batch_two_cams.png",
     2,
     640,
     240,
     FALSE,
     FALSE,
     1600,
     800,
     -50,
     50,
     -50,
     50,
     2,
     4,
     2.0f,
     0,
     35,
     30,
     180,
     60,
     FALSE},
    {"batch_two_cams_with_detections",
     "batch_two_cams_with_detections.png",
     2,
     640,
     240,
     TRUE,
     TRUE,
     1600,
     800,
     -50,
     50,
     -50,
     50,
     2,
     4,
     2.0f,
     1,
     35,
     30,
     180,
     60,
     FALSE},
    /* point-radius=1 exercises the single-pixel fast path instead of cv::circle */
    {"lidar_single_pixel_radius",
     "lidar_single_pixel_radius.png",
     0,
     0,
     0,
     FALSE,
     FALSE,
     800,
     800,
     -50,
     50,
     -50,
     50,
     1,
     4,
     2.0f,
     0,
     35,
     30,
     180,
     60,
     FALSE},
    /* point-stride=1 renders all 5848 points; default stride=4 renders ~1462 */
    {"lidar_dense_stride",
     "lidar_dense_stride.png",
     0,
     0,
     0,
     FALSE,
     FALSE,
     800,
     800,
     -50,
     50,
     -50,
     50,
     2,
     1,
     2.0f,
     0,
     35,
     30,
     180,
     60,
     FALSE},
    /* n_cams=4 switches the camera panel from 1 column to 2×2 grid layout */
    {"batch_four_cams",
     "batch_four_cams.png",
     4,
     640,
     240,
     FALSE,
     FALSE,
     1600,
     800,
     -50,
     50,
     -50,
     50,
     2,
     4,
     2.0f,
     0,
     35,
     30,
     180,
     60,
     FALSE},
    {"batch_three_cams",
     "batch_three_cams.png",
     3,
     640,
     240,
     FALSE,
     FALSE,
     1600,
     800,
     -50,
     50,
     -50,
     50,
     2,
     4,
     2.0f,
     0,
     35,
     30,
     180,
     60,
     FALSE},
};

static const Scenario CAM_PROJ_SCENARIOS[] = {
    {"cam_proj_with_calib",
     "cam_proj_with_calib.png",
     1,
     640,
     240,
     TRUE,
     TRUE,
     1600,
     800,
     -50,
     50,
     -50,
     50,
     2,
     4,
     2.0f,
     2,
     35,
     30,
     180,
     60,
     TRUE},
    {"cam_proj_no_calib",
     "cam_proj_no_calib.png",
     1,
     640,
     240,
     TRUE,
     FALSE,
     1600,
     800,
     -50,
     50,
     -50,
     50,
     2,
     4,
     2.0f,
     2,
     35,
     30,
     180,
     60,
     FALSE},
};

static void run_scenario_impl(const Scenario *sc) {
    g_print("\n[%s]\n", sc->label);

    GstHarness *h = (sc->n_cams == 0) ? make_lidar_harness(sc) : make_batch_harness(sc);
    GstBuffer *buf = (sc->n_cams == 0) ? build_lidar_buf(h, sc) : build_batch_buf(h, sc);

    if (sc->use_calib)
        gst_harness_push_event(h, build_calib_event());

    gst_harness_push(h, buf);
    GstBuffer *out = gst_harness_pull(h);
    ck_assert_msg(out != NULL, "g3drender produced no output for %s", sc->label);

    gsize out_size = gst_buffer_get_size(out);
    gint out_w = (gint)(out_size / (3 * sc->height));
    gint out_h = sc->height;

    GstMapInfo m;
    ck_assert_msg(gst_buffer_map(out, &m, GST_MAP_READ), "[%s] Failed to map output buffer", sc->label);

    gchar *golden_path = g_build_filename(TEST_FILES_DIR, "golden_files", sc->out_name, NULL);

    const gchar *dump_env = g_getenv("G3DRENDER_DUMP_GOLDEN");
    if (dump_env && atoi(dump_env) != 0) {
        save_png(golden_path, m.data, out_w, out_h);
        g_print("  dumped golden -> %s\n", golden_path);
    } else {
        gchar *output_path = render_output_path(sc->out_name);
        save_png(output_path, m.data, out_w, out_h);
        g_print("  rendered output -> %s\n", output_path);
        g_free(output_path);

        gint gw = 0, gh = 0;
        guint8 *golden = load_png(golden_path, &gw, &gh);
        ck_assert_msg(golden != NULL,
                      "[%s] golden PNG not found: %s\n"
                      "  Run once with G3DRENDER_DUMP_GOLDEN=1 to generate it.",
                      sc->label, golden_path);

        gchar fail_msg[256] = "";
        gint max_diff = compare_with_golden(m.data, out_w, out_h, golden, gw, gh, fail_msg, sizeof(fail_msg));
        g_free(golden);
        g_print("  golden diff: max=%d (threshold=%d)\n", max_diff, MAX_PIXEL_DIFF);
        ck_assert_msg(max_diff >= 0, "[%s] %s", sc->label, fail_msg);
        ck_assert_msg(max_diff <= MAX_PIXEL_DIFF, "[%s] pixel diff exceeds threshold: %s", sc->label, fail_msg);
    }

    g_free(golden_path);
    gst_buffer_unmap(out, &m);
    gst_buffer_unref(out);
    gst_harness_teardown(h);
}

GST_START_TEST(test_render_scenario) {
    run_scenario_impl(&SCENARIOS[__i__]);
}
GST_END_TEST;

GST_START_TEST(test_cam_proj_scenario) {
    run_scenario_impl(&CAM_PROJ_SCENARIOS[__i__]);
}
GST_END_TEST;

static const Scenario SC_EMPTY_POINT_CLOUD = {"empty_point_cloud",
                                              NULL,
                                              0,
                                              0,
                                              0,
                                              FALSE,
                                              FALSE,
                                              800,
                                              800,
                                              -50,
                                              50,
                                              -50,
                                              50,
                                              2,
                                              4,
                                              2.0f,
                                              0,
                                              35,
                                              30,
                                              180,
                                              60,
                                              FALSE};
static const Scenario SC_MISSING_LIDAR_META = {"missing_lidar_meta",
                                               NULL,
                                               0,
                                               0,
                                               0,
                                               FALSE,
                                               FALSE,
                                               800,
                                               800,
                                               -50,
                                               50,
                                               -50,
                                               50,
                                               2,
                                               4,
                                               2.0f,
                                               0,
                                               35,
                                               30,
                                               180,
                                               60,
                                               FALSE};
static const Scenario SC_CAM_ONLY_BATCH = {"cam_only_batch",
                                           NULL,
                                           1,
                                           640,
                                           240,
                                           FALSE,
                                           FALSE,
                                           1600,
                                           800,
                                           -50,
                                           50,
                                           -50,
                                           50,
                                           2,
                                           4,
                                           2.0f,
                                           0,
                                           35,
                                           30,
                                           180,
                                           60,
                                           FALSE};

static const Scenario SC_CAM_PROJ_BG_TUNED = {"cam_proj_bg_tuned",
                                              "cam_proj_bg_tuned.png",
                                              1,
                                              640,
                                              240,
                                              TRUE,
                                              TRUE,
                                              1600,
                                              800,
                                              -50,
                                              50,
                                              -50,
                                              50,
                                              2,
                                              4,
                                              2.0f,
                                              2,
                                              35,
                                              30,
                                              180,
                                              60,
                                              TRUE};

static const Scenario SC_CAM_PROJ_BG_BASELINE = {"cam_proj_bg_baseline",
                                                 "cam_proj_bg_baseline.png",
                                                 1,
                                                 640,
                                                 240,
                                                 TRUE,
                                                 TRUE,
                                                 1600,
                                                 800,
                                                 -50,
                                                 50,
                                                 -50,
                                                 50,
                                                 2,
                                                 4,
                                                 2.0f,
                                                 2,
                                                 35,
                                                 30,
                                                 180,
                                                 60,
                                                 TRUE};

/* bev mode with calibration for both camera pads and class names: the 3D boxes
 * are projected onto each camera tile in per-class colours, and forward-axis=y
 * turns the BEV panel so that sensor +y points up. */
static const Scenario SC_TILES_WITH_CALIB = {"tiles_with_calib",
                                             "tiles_with_calib.png",
                                             2,
                                             640,
                                             240,
                                             TRUE,
                                             TRUE,
                                             1600,
                                             800,
                                             -50,
                                             50,
                                             -50,
                                             50,
                                             2,
                                             4,
                                             2.0f,
                                             0,
                                             35,
                                             30,
                                             180,
                                             60,
                                             TRUE};

GST_START_TEST(test_tiles_with_calib_golden) {
    const Scenario *sc = &SC_TILES_WITH_CALIB;
    g_print("\n[%s]\n", sc->label);

    GstHarness *h = make_batch_harness(sc);
    GstElement *el = gst_harness_find_element(h, "g3drender");
    gst_util_set_object_arg(G_OBJECT(el), "forward-axis", "y");
    gst_object_unref(el);

    static const gchar *const class_names[] = {"car", "truck", NULL};
    GstBuffer *buf = build_batch_buf(h, sc);
    gst_harness_push_event(h, build_calib_event_for_cameras(sc->n_cams, class_names));
    gst_harness_push(h, buf);
    GstBuffer *out = gst_harness_pull(h);
    ck_assert_msg(out != NULL, "g3drender produced no output for %s", sc->label);

    gsize out_size = gst_buffer_get_size(out);
    gint out_w = (gint)(out_size / (3 * sc->height));
    gint out_h = sc->height;

    GstMapInfo m;
    ck_assert_msg(gst_buffer_map(out, &m, GST_MAP_READ), "[%s] Failed to map output buffer", sc->label);

    gchar *golden_path = g_build_filename(TEST_FILES_DIR, "golden_files", sc->out_name, NULL);
    const gchar *dump_env = g_getenv("G3DRENDER_DUMP_GOLDEN");
    if (dump_env && atoi(dump_env) != 0) {
        save_png(golden_path, m.data, out_w, out_h);
        g_print("  dumped golden -> %s\n", golden_path);
    } else {
        gchar *output_path = render_output_path(sc->out_name);
        save_png(output_path, m.data, out_w, out_h);
        g_print("  rendered output -> %s\n", output_path);
        g_free(output_path);

        gint gw = 0, gh = 0;
        guint8 *golden = load_png(golden_path, &gw, &gh);
        ck_assert_msg(golden != NULL,
                      "[%s] golden PNG not found: %s\n"
                      "  Run once with G3DRENDER_DUMP_GOLDEN=1 to generate it.",
                      sc->label, golden_path);

        gchar fail_msg[256] = "";
        gint max_diff = compare_with_golden(m.data, out_w, out_h, golden, gw, gh, fail_msg, sizeof(fail_msg));
        g_free(golden);
        g_print("  golden diff: max=%d (threshold=%d)\n", max_diff, MAX_PIXEL_DIFF);
        ck_assert_msg(max_diff >= 0, "[%s] %s", sc->label, fail_msg);
        ck_assert_msg(max_diff <= MAX_PIXEL_DIFF, "[%s] pixel diff exceeds threshold: %s", sc->label, fail_msg);
    }

    g_free(golden_path);
    gst_buffer_unmap(out, &m);
    gst_buffer_unref(out);
    gst_harness_teardown(h);
}
GST_END_TEST;

GST_START_TEST(test_empty_point_cloud) {
    GstHarness *h = make_lidar_harness(&SC_EMPTY_POINT_CLOUD);
    GstBuffer *buf = build_empty_lidar_buf(h);
    gst_harness_push(h, buf);
    GstBuffer *out = gst_harness_pull(h);
    ck_assert_msg(out != NULL, "g3drender produced no output for empty point cloud");
    gst_buffer_unref(out);
    gst_harness_teardown(h);
}
GST_END_TEST;

GST_START_TEST(test_missing_lidar_meta) {
    GstHarness *h = make_lidar_harness(&SC_MISSING_LIDAR_META);
    GstBuffer *buf = build_no_meta_lidar_buf(h);
    gst_harness_push(h, buf);
    GstBuffer *out = gst_harness_pull(h);
    ck_assert_msg(out != NULL, "g3drender produced no output when LidarMeta is absent");
    gst_buffer_unref(out);
    gst_harness_teardown(h);
}
GST_END_TEST;

GST_START_TEST(test_cam_only_batch) {
    GstHarness *h = make_batch_harness(&SC_CAM_ONLY_BATCH);
    GstBuffer *buf = build_cam_only_batch_buf(h, &SC_CAM_ONLY_BATCH);
    gst_harness_push(h, buf);
    GstBuffer *out = gst_harness_pull(h);
    ck_assert_msg(out != NULL, "g3drender produced no output when batch has no LiDAR stream");
    gst_buffer_unref(out);
    gst_harness_teardown(h);
}
GST_END_TEST;

/* A batch of one NV12 camera of one color, with the colorimetry of its caps */
static GstBuffer *build_cam_only_nv12_batch_buf(const Scenario *sc, guint8 y, guint8 u, guint8 v,
                                                const gchar *colorimetry) {
    GstBuffer *batch_buf = gst_buffer_new();
    GstAnalyticsBatchMeta *meta = gst_buffer_add_analytics_batch_meta(batch_buf);
    meta->n_streams = 1;
    meta->streams = g_new0(GstAnalyticsBatchStream, 1);
    GstAnalyticsBatchStream *stream = &meta->streams[0];
    stream->index = 0;

    GstCaps *caps =
        gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, "NV12", "width", G_TYPE_INT, sc->cam_w, "height",
                            G_TYPE_INT, sc->cam_h, "colorimetry", G_TYPE_STRING, colorimetry, NULL);
    GstVideoInfo vinfo;
    ck_assert(gst_video_info_from_caps(&vinfo, caps));
    GstBuffer *cam_buf = gst_buffer_new_allocate(NULL, GST_VIDEO_INFO_SIZE(&vinfo), NULL);
    GstMapInfo m;
    gst_buffer_map(cam_buf, &m, GST_MAP_WRITE);
    for (gint r = 0; r < sc->cam_h; r++)
        memset(m.data + GST_VIDEO_INFO_PLANE_OFFSET(&vinfo, 0) + (gsize)r * GST_VIDEO_INFO_PLANE_STRIDE(&vinfo, 0), y,
               sc->cam_w);
    for (gint r = 0; r < sc->cam_h / 2; r++) {
        guint8 *row =
            m.data + GST_VIDEO_INFO_PLANE_OFFSET(&vinfo, 1) + (gsize)r * GST_VIDEO_INFO_PLANE_STRIDE(&vinfo, 1);
        for (gint i = 0; i < sc->cam_w / 2; i++) {
            row[2 * i] = u;
            row[2 * i + 1] = v;
        }
    }
    gst_buffer_unmap(cam_buf, &m);

    stream->n_objects = 1;
    stream->objects = g_new0(GstMiniObject *, 1);
    stream->objects[0] = GST_MINI_OBJECT_CAST(cam_buf);
    stream->n_sticky_events = 1;
    stream->sticky_events = g_new0(GstEvent *, 1);
    stream->sticky_events[0] = gst_event_new_caps(caps);
    gst_caps_unref(caps);
    return batch_buf;
}

/* B, G and R of Y, U and V by the ITU formula, rounded and clamped */
static void yuv_to_bgr(gdouble kr, gdouble kb, gboolean full_range, gint y, gint u, gint v, gint bgr[3]) {
    const gdouble kg = 1.0 - kr - kb;
    const gdouble luma = full_range ? y : (y - 16) * 255.0 / 219.0;
    const gdouble chroma_scale = full_range ? 1.0 : 255.0 / 224.0;
    const gdouble cb = (u - 128) * chroma_scale;
    const gdouble cr = (v - 128) * chroma_scale;
    const gdouble values[3] = {luma + 2.0 * (1.0 - kb) * cb,
                               luma - 2.0 * (1.0 - kb) * kb / kg * cb - 2.0 * (1.0 - kr) * kr / kg * cr,
                               luma + 2.0 * (1.0 - kr) * cr};
    for (gint i = 0; i < 3; i++)
        bgr[i] = (gint)std::lround(CLAMP(values[i], 0.0, 255.0));
}

/* NV12 camera frames are converted with the color matrix and range of their caps */
GST_START_TEST(test_cam_nv12_colorimetry) {
    static const struct {
        const gchar *colorimetry;
        gdouble kr, kb;
        gboolean full_range;
    } cases[] = {
        {"bt601", 0.299, 0.114, FALSE},
        {"bt709", 0.2126, 0.0722, FALSE},
        {"1:4:0:0", 0.299, 0.114, TRUE}, /* BT.601 full range */
    };
    const guint8 y = 120, u = 100, v = 160;

    for (gsize c = 0; c < G_N_ELEMENTS(cases); c++) {
        GstHarness *h = make_batch_harness(&SC_CAM_ONLY_BATCH);
        gst_harness_push(h, build_cam_only_nv12_batch_buf(&SC_CAM_ONLY_BATCH, y, u, v, cases[c].colorimetry));
        GstBuffer *out = gst_harness_pull(h);
        ck_assert_msg(out != NULL, "[%s] g3drender produced no output", cases[c].colorimetry);

        GstCaps *out_caps = gst_pad_get_current_caps(h->sinkpad);
        GstVideoInfo out_info;
        ck_assert(gst_video_info_from_caps(&out_info, out_caps));
        gst_caps_unref(out_caps);
        /* The BEV view puts the LiDAR in a square on the right and centers the camera in the area on the left */
        const gint x = (GST_VIDEO_INFO_WIDTH(&out_info) - GST_VIDEO_INFO_HEIGHT(&out_info)) / 2;
        const gint row = GST_VIDEO_INFO_HEIGHT(&out_info) / 2;

        gint expected[3];
        yuv_to_bgr(cases[c].kr, cases[c].kb, cases[c].full_range, y, u, v, expected);
        GstMapInfo m;
        gst_buffer_map(out, &m, GST_MAP_READ);
        const guint8 *pixel = m.data + (gsize)row * GST_VIDEO_INFO_PLANE_STRIDE(&out_info, 0) + (gsize)x * 3;
        for (gint i = 0; i < 3; i++)
            ck_assert_msg(ABS(pixel[i] - expected[i]) <= 1, "[%s] BGR channel %d is %d, expected %d",
                          cases[c].colorimetry, i, pixel[i], expected[i]);
        gst_buffer_unmap(out, &m);
        gst_buffer_unref(out);
        gst_harness_teardown(h);
    }
}
GST_END_TEST;

GST_START_TEST(test_cam_proj_bg_tuned_golden) {
    const Scenario *sc = &SC_CAM_PROJ_BG_TUNED;
    g_print("\n[%s]\n", sc->label);

    GstHarness *h = make_batch_harness(sc);
    GstElement *el = gst_harness_find_element(h, "g3drender");
    g_object_set(G_OBJECT(el), "cam-bg-grayscale", FALSE, "cam-bg-dim", 1.0f, NULL);
    gst_object_unref(el);

    GstBuffer *buf = build_batch_buf(h, sc);
    gst_harness_push_event(h, build_calib_event());
    gst_harness_push(h, buf);
    GstBuffer *out = gst_harness_pull(h);
    ck_assert_msg(out != NULL, "g3drender produced no output for %s", sc->label);

    gsize out_size = gst_buffer_get_size(out);
    gint out_w = (gint)(out_size / (3 * sc->height));
    gint out_h = sc->height;

    GstMapInfo m;
    ck_assert_msg(gst_buffer_map(out, &m, GST_MAP_READ), "[%s] Failed to map output buffer", sc->label);

    gchar *golden_path = g_build_filename(TEST_FILES_DIR, "golden_files", sc->out_name, NULL);
    const gchar *dump_env = g_getenv("G3DRENDER_DUMP_GOLDEN");
    if (dump_env && atoi(dump_env) != 0) {
        save_png(golden_path, m.data, out_w, out_h);
        g_print("  dumped golden -> %s\n", golden_path);
    } else {
        gchar *output_path = render_output_path(sc->out_name);
        save_png(output_path, m.data, out_w, out_h);
        g_print("  rendered output -> %s\n", output_path);
        g_free(output_path);

        gint gw = 0, gh = 0;
        guint8 *golden = load_png(golden_path, &gw, &gh);
        ck_assert_msg(golden != NULL,
                      "[%s] golden PNG not found: %s\n"
                      "  Run once with G3DRENDER_DUMP_GOLDEN=1 to generate it.",
                      sc->label, golden_path);

        gchar fail_msg[256] = "";
        gint max_diff = compare_with_golden(m.data, out_w, out_h, golden, gw, gh, fail_msg, sizeof(fail_msg));
        g_free(golden);
        g_print("  golden diff: max=%d (threshold=%d)\n", max_diff, MAX_PIXEL_DIFF);
        ck_assert_msg(max_diff >= 0, "[%s] %s", sc->label, fail_msg);
        ck_assert_msg(max_diff <= MAX_PIXEL_DIFF, "[%s] pixel diff exceeds threshold: %s", sc->label, fail_msg);
    }

    g_free(golden_path);
    gst_buffer_unmap(out, &m);
    gst_buffer_unref(out);
    gst_harness_teardown(h);
}
GST_END_TEST;

GST_START_TEST(test_cam_proj_bg_baseline_golden) {
    const Scenario *sc = &SC_CAM_PROJ_BG_BASELINE;
    g_print("\n[%s]\n", sc->label);

    GstHarness *h = make_batch_harness(sc);
    GstElement *el = gst_harness_find_element(h, "g3drender");
    g_object_set(G_OBJECT(el), "cam-bg-grayscale", TRUE, "cam-bg-dim", 0.65f, NULL);
    gst_object_unref(el);

    GstBuffer *buf = build_batch_buf(h, sc);
    gst_harness_push_event(h, build_calib_event());
    gst_harness_push(h, buf);
    GstBuffer *out = gst_harness_pull(h);
    ck_assert_msg(out != NULL, "g3drender produced no output for %s", sc->label);

    gsize out_size = gst_buffer_get_size(out);
    gint out_w = (gint)(out_size / (3 * sc->height));
    gint out_h = sc->height;

    GstMapInfo m;
    ck_assert_msg(gst_buffer_map(out, &m, GST_MAP_READ), "[%s] Failed to map output buffer", sc->label);

    gchar *golden_path = g_build_filename(TEST_FILES_DIR, "golden_files", sc->out_name, NULL);
    const gchar *dump_env = g_getenv("G3DRENDER_DUMP_GOLDEN");
    if (dump_env && atoi(dump_env) != 0) {
        save_png(golden_path, m.data, out_w, out_h);
        g_print("  dumped golden -> %s\n", golden_path);
    } else {
        gchar *output_path = render_output_path(sc->out_name);
        save_png(output_path, m.data, out_w, out_h);
        g_print("  rendered output -> %s\n", output_path);
        g_free(output_path);

        gint gw = 0, gh = 0;
        guint8 *golden = load_png(golden_path, &gw, &gh);
        ck_assert_msg(golden != NULL,
                      "[%s] golden PNG not found: %s\n"
                      "  Run once with G3DRENDER_DUMP_GOLDEN=1 to generate it.",
                      sc->label, golden_path);

        gchar fail_msg[256] = "";
        gint max_diff = compare_with_golden(m.data, out_w, out_h, golden, gw, gh, fail_msg, sizeof(fail_msg));
        g_free(golden);
        g_print("  golden diff: max=%d (threshold=%d)\n", max_diff, MAX_PIXEL_DIFF);
        ck_assert_msg(max_diff >= 0, "[%s] %s", sc->label, fail_msg);
        ck_assert_msg(max_diff <= MAX_PIXEL_DIFF, "[%s] pixel diff exceeds threshold: %s", sc->label, fail_msg);
    }

    g_free(golden_path);
    gst_buffer_unmap(out, &m);
    gst_buffer_unref(out);
    gst_harness_teardown(h);
}
GST_END_TEST;

/* 802 BGR pixels are 2406 bytes, not a multiple of 4. */
#define UNALIGNED_WIDTH 802
#define UNALIGNED_HEIGHT 400

/* A width whose BGR rows are not a multiple of 4 bytes: the frame has GStreamer's default
 * stride, padded to 4 bytes, so its size matches the caps and videoconvert reads the same
 * picture instead of rejecting the buffer. */
GST_START_TEST(test_unaligned_width) {
    const Scenario sc = {"unaligned_width",
                         NULL,
                         0,
                         0,
                         0,
                         TRUE,
                         FALSE,
                         UNALIGNED_WIDTH,
                         UNALIGNED_HEIGHT,
                         -40,
                         40,
                         -40,
                         40,
                         2,
                         1,
                         1.0f,
                         0,
                         35,
                         30,
                         180,
                         60,
                         FALSE};
    const gchar *props = "width=802 height=400 point-radius=2 point-stride=1";

    gchar *desc = g_strdup_printf("g3drender %s", props);
    GstHarness *h = gst_harness_new_parse(desc);
    g_free(desc);
    gst_harness_set_src_caps_str(h, "application/x-lidar");
    ck_assert_int_eq(gst_harness_push(h, build_lidar_buf(h, &sc)), GST_FLOW_OK);
    GstBuffer *bgr = gst_harness_pull(h);
    ck_assert(bgr != NULL);
    GstCaps *caps = gst_pad_get_current_caps(h->sinkpad);
    GstVideoInfo info;
    ck_assert(gst_video_info_from_caps(&info, caps));
    gst_caps_unref(caps);
    ck_assert_int_eq(GST_VIDEO_INFO_WIDTH(&info), UNALIGNED_WIDTH);
    ck_assert_int_eq(GST_VIDEO_INFO_PLANE_STRIDE(&info, 0), GST_ROUND_UP_4(UNALIGNED_WIDTH * 3));
    ck_assert_uint_eq(gst_buffer_get_size(bgr), GST_VIDEO_INFO_SIZE(&info));
    gst_harness_teardown(h);

    desc = g_strdup_printf("g3drender %s ! videoconvert ! capsfilter caps=video/x-raw,format=BGRx", props);
    h = gst_harness_new_parse(desc);
    g_free(desc);
    gst_harness_set_src_caps_str(h, "application/x-lidar");
    ck_assert_int_eq(gst_harness_push(h, build_lidar_buf(h, &sc)), GST_FLOW_OK);
    GstBuffer *bgrx = gst_harness_pull(h);
    ck_assert(bgrx != NULL);
    gst_harness_teardown(h);

    GstMapInfo a, b;
    ck_assert(gst_buffer_map(bgr, &a, GST_MAP_READ));
    ck_assert(gst_buffer_map(bgrx, &b, GST_MAP_READ));
    const gint bgr_stride = GST_VIDEO_INFO_PLANE_STRIDE(&info, 0);
    const gint bgrx_stride = UNALIGNED_WIDTH * 4;
    ck_assert_uint_ge(b.size, (gsize)bgrx_stride * UNALIGNED_HEIGHT);
    gint differing = 0;
    for (gint y = 0; y < UNALIGNED_HEIGHT; y++)
        for (gint x = 0; x < UNALIGNED_WIDTH; x++)
            differing += memcmp(a.data + y * bgr_stride + x * 3, b.data + y * bgrx_stride + x * 4, 3) != 0;
    gst_buffer_unmap(bgr, &a);
    gst_buffer_unmap(bgrx, &b);
    gst_buffer_unref(bgr);
    gst_buffer_unref(bgrx);
    ck_assert_msg(differing == 0, "%d pixels differ after videoconvert", differing);
}
GST_END_TEST;

static Suite *g3drender_suite(void) {
    Suite *s = suite_create("g3drender");

    TCase *tc = tcase_create("fixture");
    tcase_add_loop_test(tc, test_render_scenario, 0, G_N_ELEMENTS(SCENARIOS));
    suite_add_tcase(s, tc);

    TCase *tc_proj = tcase_create("cam-proj");
    tcase_add_loop_test(tc_proj, test_cam_proj_scenario, 0, G_N_ELEMENTS(CAM_PROJ_SCENARIOS));
    suite_add_tcase(s, tc_proj);

    TCase *tc_edge = tcase_create("edge-cases");
    tcase_add_test(tc_edge, test_empty_point_cloud);
    tcase_add_test(tc_edge, test_missing_lidar_meta);
    tcase_add_test(tc_edge, test_cam_only_batch);
    tcase_add_test(tc_edge, test_cam_nv12_colorimetry);
    suite_add_tcase(s, tc_edge);

    TCase *tc_proj_bg = tcase_create("cam-proj-bg");
    tcase_add_test(tc_proj_bg, test_cam_proj_bg_tuned_golden);
    tcase_add_test(tc_proj_bg, test_cam_proj_bg_baseline_golden);
    suite_add_tcase(s, tc_proj_bg);

    TCase *tc_tiles = tcase_create("tiles-calib");
    tcase_add_test(tc_tiles, test_tiles_with_calib_golden);
    suite_add_tcase(s, tc_tiles);

    TCase *tc_layout = tcase_create("output-layout");
    tcase_add_test(tc_layout, test_unaligned_width);
    suite_add_tcase(s, tc_layout);

    return s;
}

GST_CHECK_MAIN(g3drender);
