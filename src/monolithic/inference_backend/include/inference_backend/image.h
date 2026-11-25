/*******************************************************************************
 * Copyright (C) 2018-2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

#pragma once

#include "dlstreamer/context.h"
#include "dlstreamer/frame.h"
#include "dlstreamer/image_info.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <type_traits>

#ifdef _WIN32
#include <d3d11.h>
#include <d3d12.h>
#endif

using VaApiDisplayPtr = dlstreamer::ContextPtr;

namespace {
template <int a, int b, int c, int d>
struct fourcc {
    enum { code = (a) | (b << 8) | (c << 16) | (d << 24) };
};

} // namespace

namespace InferenceBackend {

enum class MemoryType { ANY = 0, SYSTEM = 1, DMA_BUFFER = 2, VAAPI = 3, USM_DEVICE_POINTER = 4, D3D11 = 5, D3D12 = 6 };

enum FourCC {
    FOURCC_RGBP_F32 = 0x07282024,
    FOURCC_NV12 = static_cast<int>(dlstreamer::ImageFormat::NV12),
    FOURCC_BGRA = fourcc<'B', 'G', 'R', 'A'>::code,
    FOURCC_BGRX = static_cast<int>(dlstreamer::ImageFormat::BGRX),
    FOURCC_BGRP = static_cast<int>(dlstreamer::ImageFormat::BGRP),
    FOURCC_BGR = static_cast<int>(dlstreamer::ImageFormat::BGR),
    FOURCC_RGBA = fourcc<'R', 'G', 'B', 'A'>::code,
    FOURCC_RGBX = static_cast<int>(dlstreamer::ImageFormat::RGBX),
    FOURCC_RGB = static_cast<int>(dlstreamer::ImageFormat::RGB),
    FOURCC_RGBP = static_cast<int>(dlstreamer::ImageFormat::RGBP),
    FOURCC_I420 = static_cast<int>(dlstreamer::ImageFormat::I420),
    FOURCC_YUV = fourcc<'Y', 'U', 'V', ' '>::code
};

template <typename T>
struct Rectangle {
    static_assert(std::is_floating_point<T>::value or std::is_integral<T>::value,
                  "struct Rectangle can only be instantiated with numeric type types");

    T x = 0;
    T y = 0;
    T width = 0;
    T height = 0;

    Rectangle() = default;
    Rectangle(T x, T y, T width, T height) : x(x), y(y), width(width), height(height) {
    }
};

// How the values of a YUV frame convert to RGB, as its caps give it: the color matrix and the range of the values.
struct YuvColorimetry {
    enum class Matrix { UNKNOWN, BT601, BT709, BT2020, SMPTE240M, FCC };

    Matrix matrix = Matrix::UNKNOWN; // not a YUV frame, or the frame has no caps
    bool full_range = false;

    bool operator==(const YuvColorimetry &) const = default;

    const char *MatrixName() const {
        switch (matrix) {
        case Matrix::BT601:
            return "BT.601";
        case Matrix::BT709:
            return "BT.709";
        case Matrix::BT2020:
            return "BT.2020";
        case Matrix::SMPTE240M:
            return "SMPTE 240M";
        case Matrix::FCC:
            return "FCC";
        case Matrix::UNKNOWN:
            break;
        }
        return "unknown";
    }

    // The luma coefficients Kr and Kb of the color matrix, the values of gst_video_color_matrix_get_Kr_Kb(). False for
    // an unknown matrix.
    bool LumaCoefficients(double &kr, double &kb) const {
        switch (matrix) {
        case Matrix::BT601:
            kr = 0.299;
            kb = 0.114;
            return true;
        case Matrix::BT709:
            kr = 0.2126;
            kb = 0.0722;
            return true;
        case Matrix::BT2020:
            kr = 0.2627;
            kb = 0.0593;
            return true;
        case Matrix::SMPTE240M:
            kr = 0.212;
            kb = 0.087;
            return true;
        case Matrix::FCC:
            kr = 0.30;
            kb = 0.11;
            return true;
        case Matrix::UNKNOWN:
            break;
        }
        return false;
    }

    // GStreamer's default for a YUV frame whose caps don't give the matrix: BT.601 up to 576 lines, BT.709 above.
    // GStreamer assumed BT.2020 for UHD frames before 1.20, not since.
    static Matrix DefaultMatrix(uint32_t frame_height) {
        return frame_height > 576 ? Matrix::BT709 : Matrix::BT601;
    }
};

struct Image {
    MemoryType type = MemoryType::ANY;
    static const uint32_t MAX_PLANES_NUMBER = 4;

    union {
        uint8_t *planes[MAX_PLANES_NUMBER]; // if type==SYSTEM
        struct {                            // if type==VAAPI
            uint32_t va_surface_id;
            void *va_display;
        };
        struct { // if type==D3D11
#ifdef _WIN32
            struct ID3D11Texture2D *d3d11_texture;
#else
            void *d3d11_texture;
#endif
            uint32_t d3d11_subresource_index; // Array slice index for texture arrays
            void *gst_d3d11_device;           // GstD3D11Device* from source pipeline
            void *gst_d3d11_memory;           // GstMemory* (carries the array slice index)
        };
        struct { // if type==D3D12
#ifdef _WIN32
            struct ID3D12Resource *d3d12_resource;
#else
            void *d3d12_resource;
#endif
            uint32_t d3d12_subresource_index; // Subresource index of plane 0
            void *gst_d3d12_device;           // GstD3D12Device* from source pipeline
            void *gst_d3d12_memory;           // GstMemory* (carries the producer's fence)
        };
    };
    int dma_fd = -1; // if type==DMA_BUFFER

    int format = 0; // FourCC
    uint64_t drm_format_modifier = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t size = 0;
    uint32_t stride[MAX_PLANES_NUMBER] = {0, 0, 0, 0};
    uint32_t offsets[MAX_PLANES_NUMBER] = {0, 0, 0, 0};
    Rectangle<uint32_t> rect;
    // YUV formats: from the caps, for the pre-processing that converts the frame to RGB.
    YuvColorimetry colorimetry;

    // Filled in and used by the USMBufferMapper.
    void *map_context = nullptr;

    // Optional producer-supplied factory that prepares a GPU-resident input
    // for this image. The consumer passes its cl_context (as void*) and the
    // producer returns a cl_mem (as void*) holding the image pixels as an u8
    // NHWC buffer. Used by D3D11 surface sharing to avoid CPU readback.
    std::function<void *(void *cl_context)> create_cl_buffer;

    Image() = default;
};

// Returns true if the mapped image's color planes are tightly packed in memory, i.e. there is no
// padding between planes and every plane stride equals the image width.
inline bool isImageContiguous(const Image &image) {
    return (image.planes[1] - image.planes[0] == image.width * image.height) &&
           (image.planes[2] - image.planes[1] == image.width * image.height) && (image.stride[0] == image.stride[1]) &&
           (image.stride[1] == image.stride[2]) && (image.stride[2] == image.width);
}

// The GPU (VPP) aligns the start of every row of a linear render target down to 64 bytes and silently
// ignores the low bits of an unaligned pitch. DMA-BUFs imported for NPU zero-copy therefore use a row
// pitch padded up to this alignment; the NPU reads them through a strided (ROI) remote tensor.
constexpr uint32_t DMA_BUF_PITCH_ALIGNMENT = 64;

inline uint32_t alignDmaBufPitch(uint32_t row_bytes) {
    return (row_bytes + DMA_BUF_PITCH_ALIGNMENT - 1) & ~(DMA_BUF_PITCH_ALIGNMENT - 1);
}

using ImagePtr = std::shared_ptr<Image>;

// Map DMA/VAAPI image into system memory
class ImageMap {
  public:
    virtual Image Map(const Image &image) = 0;
    virtual void Unmap() = 0;

    static ImageMap *Create(MemoryType type);
    virtual ~ImageMap() = default;
};

} // namespace InferenceBackend
