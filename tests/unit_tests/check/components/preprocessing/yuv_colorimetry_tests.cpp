/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

// OpenCV preprocessing converts YUV frames to RGB with the color matrix and range of their caps.

#include "inference_backend/gst_colorimetry.h"
#include "inference_backend/pre_proc.h"

#include <gtest/gtest.h>
#include <opencv2/opencv.hpp>

#include <memory>
#include <string>
#include <tuple>
#include <vector>

using namespace InferenceBackend;

namespace {

// A YUV 4:2:0 frame of random values, NV12 or I420. With padding, its rows are wider than the frame, as with VA
// surfaces. Without, the planes are sequential, as libav decodes them.
class Yuv420Frame {
  public:
    Yuv420Frame(int format, int width, int height, int padding = 16)
        : _format(format), _width(width), _height(height), _stride(width + padding),
          _data(static_cast<size_t>(_stride) * height * 3 / 2) {
        cv::RNG rng(1234);
        rng.fill(_data, cv::RNG::UNIFORM, 0, 256);
    }

    int Width() const {
        return _width;
    }
    int Height() const {
        return _height;
    }

    uint8_t Y(int x, int y) const {
        return _data[y * _stride + x];
    }
    uint8_t U(int x, int y) const {
        return _format == FOURCC_NV12 ? Chroma()[(y / 2) * _stride + x / 2 * 2]
                                      : Chroma()[(y / 2) * ChromaStride() + x / 2];
    }
    uint8_t V(int x, int y) const {
        return _format == FOURCC_NV12 ? Chroma()[(y / 2) * _stride + x / 2 * 2 + 1]
                                      : Chroma()[VOffset() + (y / 2) * ChromaStride() + x / 2];
    }

    // The image of the frame, as BufferToImageMapper makes it, with the colorimetry of the caps
    Image Wrap(const YuvColorimetry &colorimetry, const InferenceBackend::Rectangle<uint32_t> &roi = {}) {
        Image img;
        img.type = MemoryType::SYSTEM;
        img.format = _format;
        img.width = _width;
        img.height = _height;
        img.planes[0] = _data.data();
        img.stride[0] = _stride;
        uint8_t *chroma = _data.data() + _stride * _height;
        if (_format == FOURCC_NV12) {
            img.planes[1] = chroma;
            img.stride[1] = _stride;
        } else {
            img.planes[1] = chroma;
            img.planes[2] = chroma + VOffset();
            img.stride[1] = img.stride[2] = ChromaStride();
        }
        img.rect = roi;
        img.colorimetry = colorimetry;
        return img;
    }

    // The frame converted by cv::cvtColor(), as BT.601 limited range
    cv::Mat OpenCvBgr() const {
        std::vector<uint8_t> packed;
        for (int y = 0; y < _height; y++)
            packed.insert(packed.end(), &_data[y * _stride], &_data[y * _stride] + _width);
        if (_format == FOURCC_NV12) {
            for (int y = 0; y < _height / 2; y++)
                packed.insert(packed.end(), Chroma() + y * _stride, Chroma() + y * _stride + _width);
        } else {
            for (int plane = 0; plane < 2; plane++)
                for (int y = 0; y < _height / 2; y++) {
                    const uint8_t *row = Chroma() + plane * VOffset() + y * ChromaStride();
                    packed.insert(packed.end(), row, row + _width / 2);
                }
        }
        cv::Mat bgr;
        cv::cvtColor(cv::Mat(_height * 3 / 2, _width, CV_8UC1, packed.data()), bgr,
                     _format == FOURCC_NV12 ? cv::COLOR_YUV2BGR_NV12 : cv::COLOR_YUV2BGR_I420);
        return bgr;
    }

  private:
    const uint8_t *Chroma() const {
        return _data.data() + _stride * _height;
    }
    int ChromaStride() const {
        return _stride / 2;
    }
    int VOffset() const {
        return ChromaStride() * (_height / 2);
    }

    int _format;
    int _width;
    int _height;
    int _stride;
    std::vector<uint8_t> _data;
};

// The pixel of a YUV value converted with the color matrix of luma coefficients Kr and Kb, as ITU-R BT.601, BT.709
// and BT.2020 define it. In limited range, Y is in [16, 235] and U, V are in [16, 240].
cv::Vec3b YuvToBgr(double kr, double kb, bool full_range, int y, int u, int v) {
    const double kg = 1.0 - kr - kb;
    const double luma = full_range ? y : (y - 16) * 255.0 / 219.0;
    const double chroma_scale = full_range ? 1.0 : 255.0 / 224.0;
    const double cb = (u - 128) * chroma_scale;
    const double cr = (v - 128) * chroma_scale;
    const double r = luma + 2.0 * (1.0 - kr) * cr;
    const double g = luma - 2.0 * (1.0 - kb) * kb / kg * cb - 2.0 * (1.0 - kr) * kr / kg * cr;
    const double b = luma + 2.0 * (1.0 - kb) * cb;
    return {cv::saturate_cast<uint8_t>(b), cv::saturate_cast<uint8_t>(g), cv::saturate_cast<uint8_t>(r)};
}

// Runs the OpenCV preprocessor without resize and returns its planar output merged back into BGR
cv::Mat Preprocess(const Image &src, int width, int height) {
    std::unique_ptr<ImagePreprocessor> preprocessor{ImagePreprocessor::Create(ImagePreprocessorType::OPENCV, "")};

    std::vector<uint8_t> data(3 * static_cast<size_t>(width) * height);
    Image dst;
    dst.type = MemoryType::SYSTEM;
    dst.format = FOURCC_RGBP;
    dst.width = width;
    dst.height = height;
    for (int i = 0; i < 3; i++) {
        dst.planes[i] = data.data() + i * width * height;
        dst.stride[i] = width;
    }

    preprocessor->Convert(src, dst);

    std::vector<cv::Mat> channels;
    for (int i = 0; i < 3; i++)
        channels.emplace_back(height, width, CV_8UC1, dst.planes[i]);
    cv::Mat merged;
    cv::merge(channels, merged);
    return merged;
}

double MaxDiff(const cv::Mat &a, const cv::Mat &b) {
    EXPECT_EQ(a.size(), b.size());
    if (a.size() != b.size())
        return 255;
    cv::Mat diff;
    cv::absdiff(a, b, diff);
    double max_diff = 0;
    cv::minMaxLoc(diff.reshape(1), nullptr, &max_diff);
    return max_diff;
}

const char *FormatName(int format) {
    return format == FOURCC_NV12 ? "NV12" : "I420";
}

struct ColorimetryCase {
    const char *name;
    YuvColorimetry colorimetry;
    double kr;
    double kb;
};

const ColorimetryCase colorimetry_cases[] = {
    {"BT709", {YuvColorimetry::Matrix::BT709, false}, 0.2126, 0.0722},
    {"BT709_full_range", {YuvColorimetry::Matrix::BT709, true}, 0.2126, 0.0722},
    {"BT601_full_range", {YuvColorimetry::Matrix::BT601, true}, 0.299, 0.114},
    {"BT2020", {YuvColorimetry::Matrix::BT2020, false}, 0.2627, 0.0593},
    {"SMPTE240M", {YuvColorimetry::Matrix::SMPTE240M, false}, 0.212, 0.087},
    {"FCC", {YuvColorimetry::Matrix::FCC, false}, 0.30, 0.11},
};

} // namespace

class YuvColorimetryTest : public testing::TestWithParam<std::tuple<int, ColorimetryCase>> {};

TEST_P(YuvColorimetryTest, ConvertsWithColorimetryOfCaps) {
    const auto [format, c] = GetParam();
    // A frame with padded rows, and a frame with sequential planes, of a size converted in parallel (QVGA and above)
    struct Frame {
        int width;
        int height;
        int padding;
    };
    for (const auto &f : {Frame{64, 48, 16}, Frame{640, 480, 0}}) {
        SCOPED_TRACE(testing::Message() << f.width << "x" << f.height << ", padding " << f.padding);
        Yuv420Frame frame(format, f.width, f.height, f.padding);

        cv::Mat result;
        ASSERT_NO_THROW(result = Preprocess(frame.Wrap(c.colorimetry), frame.Width(), frame.Height()));

        cv::Mat expected(frame.Height(), frame.Width(), CV_8UC3);
        for (int y = 0; y < frame.Height(); y++)
            for (int x = 0; x < frame.Width(); x++)
                expected.at<cv::Vec3b>(y, x) =
                    YuvToBgr(c.kr, c.kb, c.colorimetry.full_range, frame.Y(x, y), frame.U(x, y), frame.V(x, y));
        EXPECT_LE(MaxDiff(result, expected), 1);
    }
}

INSTANTIATE_TEST_SUITE_P(YuvColorimetry, YuvColorimetryTest,
                         testing::Combine(testing::Values(FOURCC_NV12, FOURCC_I420),
                                          testing::ValuesIn(colorimetry_cases)),
                         [](const testing::TestParamInfo<YuvColorimetryTest::ParamType> &info) {
                             return std::string(FormatName(std::get<0>(info.param))) + "_" +
                                    std::get<1>(info.param).name;
                         });

class YuvOpenCvColorimetryTest : public testing::TestWithParam<int> {};

TEST_P(YuvOpenCvColorimetryTest, Bt601LimitedRangeAndUnknownAreConvertedByOpenCv) {
    // BT.601 limited range is what OpenCV converts. Frames of unknown colorimetry, without caps or from the VA
    // pre-processing, are converted as BT.601 limited range too, as before.
    const int format = GetParam();
    Yuv420Frame frame(format, 64, 48);
    const cv::Mat expected = frame.OpenCvBgr();
    for (const auto &colorimetry : {YuvColorimetry{}, YuvColorimetry{YuvColorimetry::Matrix::BT601, false}}) {
        SCOPED_TRACE(colorimetry.MatrixName());
        cv::Mat result;
        ASSERT_NO_THROW(result = Preprocess(frame.Wrap(colorimetry), frame.Width(), frame.Height()));
        EXPECT_EQ(MaxDiff(result, expected), 0);
    }
}

TEST_P(YuvOpenCvColorimetryTest, RoiIsConvertedWithColorimetryOfFrame) {
    // ROIs are cropped from the frame, with its colorimetry: they convert to the same pixels as the frame
    const int format = GetParam();
    const YuvColorimetry bt709 = {YuvColorimetry::Matrix::BT709, false};
    Yuv420Frame frame(format, 64, 48);
    const cv::Mat full_frame = Preprocess(frame.Wrap(bt709), frame.Width(), frame.Height());

    std::vector<InferenceBackend::Rectangle<uint32_t>> rois = {{4, 6, 16, 12}};
    if (format == FOURCC_NV12) {
        // NV12 ROIs that are not chroma-aligned are converted from the enclosing aligned region
        rois.push_back({3, 5, 16, 12});
        rois.push_back({2, 4, 15, 17});
    }
    for (const auto &roi : rois) {
        SCOPED_TRACE(testing::Message() << roi.x << "_" << roi.y << "_" << roi.width << "x" << roi.height);
        cv::Mat result;
        ASSERT_NO_THROW(result = Preprocess(frame.Wrap(bt709, roi), roi.width, roi.height));
        const cv::Rect rect(roi.x, roi.y, roi.width, roi.height);
        EXPECT_EQ(MaxDiff(result, full_frame(rect)), 0);
    }
}

INSTANTIATE_TEST_SUITE_P(YuvColorimetry, YuvOpenCvColorimetryTest, testing::Values(FOURCC_NV12, FOURCC_I420),
                         [](const testing::TestParamInfo<int> &info) { return std::string(FormatName(info.param)); });

TEST(YuvColorimetryFromVideoInfoTest, UnknownMatrixIsGStreamerDefaultForFrameSize) {
    // Since 1.20, GStreamer defaults to BT.601 up to 576 lines and to BT.709 above, UHD included
    struct Case {
        int height;
        YuvColorimetry::Matrix expected;
    };
    for (const auto &c : {Case{576, YuvColorimetry::Matrix::BT601}, Case{720, YuvColorimetry::Matrix::BT709},
                          Case{2160, YuvColorimetry::Matrix::BT709}}) {
        SCOPED_TRACE(testing::Message() << c.height << " lines");
        GstVideoInfo info;
        ASSERT_TRUE(gst_video_info_set_format(&info, GST_VIDEO_FORMAT_NV12, 3840, c.height));
        EXPECT_EQ(YuvColorimetryFromVideoInfo(info).matrix, c.expected) << "caps without colorimetry";

        info.colorimetry.matrix = GST_VIDEO_COLOR_MATRIX_UNKNOWN;
        const YuvColorimetry colorimetry = YuvColorimetryFromVideoInfo(info);
        EXPECT_EQ(colorimetry.matrix, c.expected) << "caps with an unknown matrix";
        EXPECT_FALSE(colorimetry.full_range);
    }
}

TEST(YuvColorimetryFromVideoInfoTest, UnknownRangeIsFullRange) {
    // As GStreamer's converters and gvawatermark take it. The colorimetry strings are range:matrix:transfer:primaries,
    // with BT.709 matrix, transfer function and primaries, and an unknown, full and limited range.
    struct Case {
        const char *colorimetry;
        bool full_range;
    };
    for (const auto &c : {Case{"0:3:5:1", true}, Case{"1:3:5:1", true}, Case{"2:3:5:1", false}}) {
        SCOPED_TRACE(c.colorimetry);
        const std::string caps_string =
            std::string("video/x-raw,format=NV12,width=640,height=360,colorimetry=(string)") + c.colorimetry;
        GstCaps *caps = gst_caps_from_string(caps_string.c_str());
        ASSERT_NE(caps, nullptr);
        GstVideoInfo info;
        const bool parsed = gst_video_info_from_caps(&info, caps);
        gst_caps_unref(caps);
        ASSERT_TRUE(parsed);

        const YuvColorimetry colorimetry = YuvColorimetryFromVideoInfo(info);
        EXPECT_EQ(colorimetry.matrix, YuvColorimetry::Matrix::BT709);
        EXPECT_EQ(colorimetry.full_range, c.full_range);
    }
}
