/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

/**
 * @file test_gvagenai_frame_utils.cpp
 * @brief Unit tests for gst_buffer_to_rgb_tensor(): NV12 and I420 frames are converted to RGB with the color matrix
 * and range of their caps, rows padded as decoders pad them.
 */

#include "backends/frame_utils.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <random>
#include <string>
#include <tuple>

namespace {

struct ColorimetryCase {
    const char *name;
    const char *colorimetry; // of the caps
    double kr;
    double kb;
    bool full_range;
};

const ColorimetryCase colorimetry_cases[] = {
    {"BT601", "bt601", 0.299, 0.114, false},
    {"BT709", "bt709", 0.2126, 0.0722, false},
    {"BT601_full_range", "1:4:0:0", 0.299, 0.114, true},
    {"BT2020", "bt2020", 0.2627, 0.0593, false},
};

// R, G and B of a YUV sample by the ITU formula, rounded and clamped
std::array<int, 3> YuvToRgb(const ColorimetryCase &c, int y, int u, int v) {
    const double kg = 1.0 - c.kr - c.kb;
    const double luma = c.full_range ? y : (y - 16) * 255.0 / 219.0;
    const double chroma_scale = c.full_range ? 1.0 : 255.0 / 224.0;
    const double cb = (u - 128) * chroma_scale;
    const double cr = (v - 128) * chroma_scale;
    const double rgb[3] = {luma + 2.0 * (1.0 - c.kr) * cr,
                           luma - 2.0 * (1.0 - c.kb) * c.kb / kg * cb - 2.0 * (1.0 - c.kr) * c.kr / kg * cr,
                           luma + 2.0 * (1.0 - c.kb) * cb};
    std::array<int, 3> result{};
    for (int i = 0; i < 3; i++)
        result[i] = static_cast<int>(std::lround(std::clamp(rgb[i], 0.0, 255.0)));
    return result;
}

class FrameUtilsColorimetryTest : public testing::TestWithParam<std::tuple<GstVideoFormat, ColorimetryCase>> {};

TEST_P(FrameUtilsColorimetryTest, YuvIsConvertedToRgbWithColorimetryOfCaps) {
    const GstVideoFormat format = std::get<0>(GetParam());
    const ColorimetryCase &c = std::get<1>(GetParam());
    constexpr int width = 64;
    constexpr int height = 48;
    const bool nv12 = format == GST_VIDEO_FORMAT_NV12;

    GstCaps *caps = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, gst_video_format_to_string(format),
                                        "width", G_TYPE_INT, width, "height", G_TYPE_INT, height, "colorimetry",
                                        G_TYPE_STRING, c.colorimetry, nullptr);
    GstVideoInfo info;
    ASSERT_TRUE(gst_video_info_from_caps(&info, caps));
    gst_caps_unref(caps);
    GstVideoAlignment alignment;
    gst_video_alignment_reset(&alignment);
    alignment.padding_right = 16;
    ASSERT_TRUE(gst_video_info_align(&info, &alignment));

    // Samples in the limited range, where OpenCV's BT.601 conversion follows the formula. The padding is 0, outside
    // of it, so that reading it shows.
    GstBuffer *buffer = gst_buffer_new_allocate(nullptr, GST_VIDEO_INFO_SIZE(&info), nullptr);
    GstMapInfo map;
    ASSERT_TRUE(gst_buffer_map(buffer, &map, GST_MAP_WRITE));
    std::fill(map.data, map.data + map.size, 0);
    std::mt19937 rng(1);
    std::uniform_int_distribution<int> luma(16, 235);
    std::uniform_int_distribution<int> chroma(16, 240);
    const auto fill_plane = [&](int plane, int row_bytes, int rows, std::uniform_int_distribution<int> &samples) {
        uint8_t *data = map.data + GST_VIDEO_INFO_PLANE_OFFSET(&info, plane);
        for (int row = 0; row < rows; row++)
            for (int i = 0; i < row_bytes; i++)
                data[row * GST_VIDEO_INFO_PLANE_STRIDE(&info, plane) + i] = static_cast<uint8_t>(samples(rng));
    };
    fill_plane(0, width, height, luma);
    if (nv12) {
        fill_plane(1, width, height / 2, chroma);
    } else {
        fill_plane(1, width / 2, height / 2, chroma);
        fill_plane(2, width / 2, height / 2, chroma);
    }
    gst_buffer_unmap(buffer, &map);

    dlstreamer::MemoryMapperGSTToCPU mapper(nullptr, nullptr);
    ov::Tensor tensor;
    ASSERT_NO_THROW(tensor = genai::gst_buffer_to_rgb_tensor(mapper, buffer, &info));
    ASSERT_EQ(tensor.get_shape(), ov::Shape({1, size_t(height), size_t(width), 3}));

    ASSERT_TRUE(gst_buffer_map(buffer, &map, GST_MAP_READ));
    const auto sample = [&](int plane, int row, int byte) {
        return static_cast<int>(map.data[GST_VIDEO_INFO_PLANE_OFFSET(&info, plane) +
                                         row * GST_VIDEO_INFO_PLANE_STRIDE(&info, plane) + byte]);
    };
    const uint8_t *rgb = tensor.data<uint8_t>();
    int max_diff = 0;
    for (int row = 0; row < height; row++) {
        for (int col = 0; col < width; col++) {
            const int u = nv12 ? sample(1, row / 2, col / 2 * 2) : sample(1, row / 2, col / 2);
            const int v = nv12 ? sample(1, row / 2, col / 2 * 2 + 1) : sample(2, row / 2, col / 2);
            const std::array<int, 3> expected = YuvToRgb(c, sample(0, row, col), u, v);
            for (int i = 0; i < 3; i++)
                max_diff = std::max(max_diff, std::abs(rgb[(row * width + col) * 3 + i] - expected[i]));
        }
    }
    gst_buffer_unmap(buffer, &map);
    gst_buffer_unref(buffer);
    EXPECT_LE(max_diff, 1);
}

INSTANTIATE_TEST_SUITE_P(Colorimetry, FrameUtilsColorimetryTest,
                         testing::Combine(testing::Values(GST_VIDEO_FORMAT_NV12, GST_VIDEO_FORMAT_I420),
                                          testing::ValuesIn(colorimetry_cases)),
                         [](const testing::TestParamInfo<FrameUtilsColorimetryTest::ParamType> &info) {
                             return std::string(gst_video_format_to_string(std::get<0>(info.param))) + "_" +
                                    std::get<1>(info.param).name;
                         });

} // namespace

GTEST_API_ int main(int argc, char **argv) {
    gst_init(&argc, &argv);
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
