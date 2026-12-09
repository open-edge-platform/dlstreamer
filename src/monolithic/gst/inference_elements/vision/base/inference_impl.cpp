/*******************************************************************************
 * Copyright (C) 2018-2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

#include "inference_impl.h"

#include "common/mono3d_calibration.h"
#include "common/post_processor.h"
#include "common/post_processor/post_proc_common.h"
#include "common/pre_processor_info_parser.hpp"
#include "common/pre_processors.h"
#include "config.h"
#include "gmutex_lock_guard.h"
#include "gst_allocator_wrapper.h"
#include "gstgvamono3d.h"
#include "gva_base_inference.h"
#include "gva_base_inference_priv.hpp"
#include "gva_caps.h"
#include "gva_utils.h"
#include "inference_backend/logger.h"
#include "inference_backend/pre_proc.h"
#include "logger_functions.h"
#include "model_proc_provider.h"
#include "processor_types.h"
#include "region_of_interest.h"
#include "safe_arithmetic.hpp"
#include "scope_guard.h"
#include "utils.h"
#include "video_frame.h"

#include <algorithm>
#include <assert.h>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <exception>
#include <gst/analytics/analytics.h>
#include <map>
#include <memory>
#include <openvino/runtime/core.hpp>
#include <openvino/runtime/properties.hpp>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if defined(ENABLE_VAAPI) && !defined(_WIN32)
#include "vaapi_utils.h"
#endif
#ifdef _WIN32
#include "dlstreamer/openvino/utils.h"
#endif

using namespace std::placeholders;
using namespace InferenceBackend;

namespace {

const int DEFAULT_GPU_DRM_ID = 128;          // -> /dev/dri/renderD128
const int MAX_STREAMS_SHARING_VADISPLAY = 4; // Maximum number of streams sharing the same VADisplay context
// A frame whose decoded surface cannot be synchronised is skipped; this many in a row (~2 s at 15 fps) means the device
// is not recovering and the element fails instead.
constexpr unsigned kMaxConsecutiveFrameSyncFailures = 30;

inline std::shared_ptr<Allocator> CreateAllocator(const char *const allocator_name) {
    std::shared_ptr<Allocator> allocator;
    if (allocator_name != nullptr) {
        allocator = std::make_shared<GstAllocatorWrapper>(allocator_name);
        GVA_TRACE("GstAllocatorWrapper is created");
    }
    return allocator;
}

inline std::string GstVideoFormatToString(GstVideoFormat formatType) {
    switch (formatType) {
    case GST_VIDEO_FORMAT_RGBA:
        return "RGBA";
    case GST_VIDEO_FORMAT_BGRA:
        return "BGRA";
    case GST_VIDEO_FORMAT_RGBx:
        return "RGBX";
    case GST_VIDEO_FORMAT_BGRx:
        return "BGRX";
    case GST_VIDEO_FORMAT_RGB:
        return "RGB";
    case GST_VIDEO_FORMAT_BGR:
        return "BGR";
    case GST_VIDEO_FORMAT_NV12:
        return "NV12";
    case GST_VIDEO_FORMAT_I420:
        return "I420";
    default:
        return "";
    }
}

// Helper function to convert MemoryType to string
inline std::string MemoryTypeToString(MemoryType type) {
    switch (type) {
    case MemoryType::SYSTEM:
        return "SYSTEM";
    case MemoryType::VAAPI:
        return "VA(API)";
    case MemoryType::DMA_BUFFER:
        return "DMA_BUFFER";
    case MemoryType::D3D11:
        return "D3D11";
    case MemoryType::D3D12:
        return "D3D12";
    case MemoryType::ANY:
        return "ANY";
    default:
        return "UNKNOWN";
    }
}

// Helper function to convert ImagePreprocessorType to string
inline std::string ImagePreprocessorTypeToString(ImagePreprocessorType type) {
    switch (type) {
    case ImagePreprocessorType::AUTO:
        return "AUTO";
    case ImagePreprocessorType::IE:
        return "IE";
    case ImagePreprocessorType::VAAPI_SYSTEM:
        return "VA(API)";
    case ImagePreprocessorType::VAAPI_SURFACE_SHARING:
        return "VA(API)_SURFACE_SHARING";
    case ImagePreprocessorType::OPENCV:
        return "OPENCV";
    case ImagePreprocessorType::D3D11:
        return "D3D11";
    case ImagePreprocessorType::D3D11_SURFACE_SHARING:
        return "D3D11_SURFACE_SHARING";
    case ImagePreprocessorType::D3D12:
        return "D3D12";
    case ImagePreprocessorType::D3D12_SURFACE_SHARING:
        return "D3D12_SURFACE_SHARING";
    default:
        return "UNKNOWN";
    }
}

// ImagePreprocessorType as the pre-process-backend property value that selects it
inline const char *ImagePreprocessorTypeToPropertyValue(ImagePreprocessorType type) {
    switch (type) {
    case ImagePreprocessorType::AUTO:
        return "auto";
    case ImagePreprocessorType::IE:
        return "ie";
    case ImagePreprocessorType::VAAPI_SYSTEM:
        return "va";
    case ImagePreprocessorType::VAAPI_SURFACE_SHARING:
        return "va-surface-sharing";
    case ImagePreprocessorType::OPENCV:
        return "opencv";
    case ImagePreprocessorType::D3D11:
        return "d3d11";
    case ImagePreprocessorType::D3D11_SURFACE_SHARING:
        return "d3d11-surface-sharing";
    case ImagePreprocessorType::D3D12:
        return "d3d12";
    case ImagePreprocessorType::D3D12_SURFACE_SHARING:
        return "d3d12-surface-sharing";
    default:
        return "unknown";
    }
}

ImagePreprocessorType ImagePreprocessorTypeFromString(const std::string &image_preprocessor_name) {
    constexpr std::pair<const char *, ImagePreprocessorType> preprocessor_types[]{
        {"", ImagePreprocessorType::AUTO},
        {"ie", ImagePreprocessorType::IE},
        {"vaapi", ImagePreprocessorType::VAAPI_SYSTEM},
        {"vaapi-surface-sharing", ImagePreprocessorType::VAAPI_SURFACE_SHARING},
        {"va", ImagePreprocessorType::VAAPI_SYSTEM},
        {"va-surface-sharing", ImagePreprocessorType::VAAPI_SURFACE_SHARING},
        {"opencv", ImagePreprocessorType::OPENCV},
        {"d3d11", ImagePreprocessorType::D3D11},
        {"d3d11-surface-sharing", ImagePreprocessorType::D3D11_SURFACE_SHARING},
        {"d3d12", ImagePreprocessorType::D3D12},
        {"d3d12-surface-sharing", ImagePreprocessorType::D3D12_SURFACE_SHARING}};

    for (auto &elem : preprocessor_types) {
        if (image_preprocessor_name == elem.first)
            return elem.second;
    }

    throw std::runtime_error("Invalid pre-process-backend property value provided: " + image_preprocessor_name +
                             ". Check element's description for supported property values.");
}

InferenceConfig CreateNestedInferenceConfig(GvaBaseInference *gva_base_inference, const std::string &model_file,
                                            const std::string &custom_preproc_lib) {
    assert(gva_base_inference && "Expected valid GvaBaseInference");

    InferenceConfig config;
    std::map<std::string, std::string> base;
    std::map<std::string, std::string> inference = Utils::stringToMap(gva_base_inference->ie_config);
    std::map<std::string, std::string> preproc;

    base[KEY_MODEL] = model_file;
    base[KEY_CUSTOM_PREPROC_LIB] = custom_preproc_lib;
    base[KEY_OV_EXTENSION_LIB] = gva_base_inference->ov_extension_lib ? gva_base_inference->ov_extension_lib : "";
    base[KEY_NIREQ] = std::to_string(gva_base_inference->nireq);
    if (gva_base_inference->device != nullptr) {
        std::string device = gva_base_inference->device;
        base[KEY_DEVICE] = device;

        // Map legacy OV1 inference engine params to OV2 properties to keep backward compatibility:
        if (device == "CPU") {
            if (inference.find(KEY_CPU_THROUGHPUT_STREAMS) != inference.end()) {
                inference[ov::num_streams.name()] = inference[KEY_CPU_THROUGHPUT_STREAMS];
                inference.erase(KEY_CPU_THROUGHPUT_STREAMS);
                GVA_WARNING("Legacy setting detected 'ie-config=%s=x', use 'ie-config=%s=x' instead",
                            KEY_CPU_THROUGHPUT_STREAMS, ov::num_streams.name());
            }
            if (inference.find(ov::num_streams.name()) == inference.end()) {
                inference[ov::num_streams.name()] =
                    (gva_base_inference->cpu_streams == 0) ? "-1" : std::to_string(gva_base_inference->cpu_streams);
            }
            if (inference.find("CPU_THREADS_NUM") != inference.end()) {
                inference[ov::inference_num_threads.name()] = inference["CPU_THREADS_NUM"];
                inference.erase("CPU_THREADS_NUM");
                GVA_WARNING("Legacy setting detected 'ie-config=CPU_THREADS_NUM=x', use 'ie-config=%s=x' instead",
                            ov::inference_num_threads.name());
            }
            if (inference.find("CPU_BIND_THREAD") != inference.end()) {
                inference[ov::hint::enable_cpu_pinning.name()] = (inference["CPU_BIND_THREAD"] == "YES") ? "1" : "0";
                inference.erase("CPU_BIND_THREAD");
                GVA_WARNING("Legacy setting detected 'ie-config=CPU_BIND_THREAD=x', use 'ie-config=%s=x' instead",
                            ov::hint::enable_cpu_pinning.name());
            }
        }
        if (device.find("GPU") != std::string::npos) {
            if (inference.find(KEY_GPU_THROUGHPUT_STREAMS) != inference.end()) {
                inference[ov::num_streams.name()] = inference[KEY_GPU_THROUGHPUT_STREAMS];
                inference.erase(KEY_GPU_THROUGHPUT_STREAMS);
                GVA_WARNING("Legacy setting detected 'ie-config=%s=x', use 'ie-config=%s=x' instead",
                            KEY_GPU_THROUGHPUT_STREAMS, ov::num_streams.name());
            }
            if (inference.find(ov::num_streams.name()) == inference.end()) {
                inference[ov::num_streams.name()] =
                    (gva_base_inference->gpu_streams == 0) ? "-1" : std::to_string(gva_base_inference->gpu_streams);
            }
        }
    }

    base[KEY_PRE_PROCESSOR_TYPE] =
        std::to_string(static_cast<int>(ImagePreprocessorTypeFromString(gva_base_inference->pre_proc_type)));
    base[KEY_IMAGE_FORMAT] =
        GstVideoFormatToString(static_cast<GstVideoFormat>(gva_base_inference->info->finfo->format));

    const uint32_t batch = gva_base_inference->batch_size;
    base[KEY_BATCH_SIZE] = std::to_string(batch);
    base[KEY_RESHAPE] = std::to_string(gva_base_inference->reshape);
    if (gva_base_inference->reshape) {
        if ((gva_base_inference->reshape_width) || (gva_base_inference->reshape_height) || (batch > 1)) {
            base[KEY_RESHAPE_WIDTH] = std::to_string(gva_base_inference->reshape_width);
            base[KEY_RESHAPE_HEIGHT] = std::to_string(gva_base_inference->reshape_height);
        } else {
            base[KEY_RESHAPE_WIDTH] = std::to_string(gva_base_inference->info->width);
            base[KEY_RESHAPE_HEIGHT] = std::to_string(gva_base_inference->info->height);
        }
    }
    base[KEY_CAPS_FEATURE] = std::to_string(static_cast<int>(gva_base_inference->caps_feature));

    const int batch_timeout = gva_base_inference->batch_timeout;
    if (batch_timeout > -1) {
        inference[ov::auto_batch_timeout.name()] = std::to_string(batch_timeout);
    }

    // add KEY_VAAPI_THREAD_POOL_SIZE, KEY_VAAPI_FAST_SCALE_LOAD_FACTOR elements to preprocessor config
    // other elements from pre_processor info are consumed by model proc info
    for (const auto &element : Utils::stringToMap(gva_base_inference->pre_proc_config)) {
        if (element.first == KEY_VAAPI_THREAD_POOL_SIZE || element.first == KEY_VAAPI_FAST_SCALE_LOAD_FACTOR)
            preproc[element.first] = element.second;
    }

    config[KEY_BASE] = base;
    config[KEY_INFERENCE] = inference;
    config[KEY_PRE_PROCESSOR] = preproc;

    return config;
}
/*
bool DoesModelProcDefinePreProcessing(const std::vector<ModelInputProcessorInfo::Ptr> &model_input_processor_info) {
    for (const auto &it : model_input_processor_info) {
        if (!it || it->format != "image")
            continue;
        auto input_desc = PreProcParamsParser(it->params).parse();
        if (input_desc && input_desc->isDefined())
            return true;
    }
    return false;
}
*/
bool IsModelProcSupportedForIE(const std::vector<ModelInputProcessorInfo::Ptr> &model_input_processor_info,
                               GstVideoInfo *input_video_info) {
    auto format = dlstreamer::gst_format_to_video_format(GST_VIDEO_INFO_FORMAT(input_video_info));
    for (const auto &it : model_input_processor_info) {
        if (!it || it->format != "image")
            continue;
        auto input_desc = PreProcParamsParser(it->params).parse();
        if (input_desc && (input_desc->isAspectRatioMultipleOfResize() || input_desc->doNeedDistribNormalization() ||
                           input_desc->doNeedCrop() || input_desc->doNeedPadding() ||
                           input_desc->doNeedColorSpaceConversion(static_cast<int>(format))))
            return false;
    }
    return true;
}

bool IsModelProcSupportedForVaapi(const std::vector<ModelInputProcessorInfo::Ptr> &model_input_processor_info,
                                  GstVideoInfo *input_video_info) {
    auto format = dlstreamer::gst_format_to_video_format(GST_VIDEO_INFO_FORMAT(input_video_info));
    for (const auto &it : model_input_processor_info) {
        if (!it || it->format != "image")
            continue;
        auto input_desc = PreProcParamsParser(it->params).parse();
        // In these cases we need to switch to opencv preproc
        // VAAPI converts color to RGBP by default (?)
        if (input_desc && (input_desc->isAspectRatioMultipleOfResize() ||
                           (input_desc->getTargetColorSpace() != PreProcColorSpace::BGR &&
                            input_desc->getTargetColorSpace() != PreProcColorSpace::RGB &&
                            input_desc->doNeedColorSpaceConversion(static_cast<int>(format)))))
            return false;
    }
    return true;
}

bool IsModelProcSupportedForD3D(const std::vector<ModelInputProcessorInfo::Ptr> &model_input_processor_info) {
    for (const auto &it : model_input_processor_info) {
        if (!it || it->format != "image")
            continue;
        auto input_desc = PreProcParamsParser(it->params).parse();
        if (input_desc && input_desc->isAspectRatioMultipleOfResize())
            return false;
    }
    return true;
}

bool IsModelProcSupportedForVaapiSurfaceSharing(
    const std::vector<ModelInputProcessorInfo::Ptr> &model_input_processor_info, GstVideoInfo *input_video_info) {
    UNUSED(input_video_info);
    for (const auto &it : model_input_processor_info) {
        if (!it || it->format != "image")
            continue;
    }
    // VaapiSurfaceSharing converter always generates NV12 image,
    // which can be further converted to model color space using inference engine pre-processing stage.
    return true;
}

bool IsPreprocSupported(ImagePreprocessorType preproc,
                        const std::vector<ModelInputProcessorInfo::Ptr> &model_input_processor_info,
                        GstVideoInfo *input_video_info, const std::map<std::string, std::string> base_config) {
    bool isNpu = (base_config.at(KEY_DEVICE).find("NPU") != std::string::npos);
    bool isCustomLib = !base_config.at(KEY_CUSTOM_PREPROC_LIB).empty();
    // D3D surface sharing needs OV's GPU remote context, which exists only for a single
    // GPU device ("GPU", "GPU.<N>").
    bool isSingleGpu = (base_config.at(KEY_DEVICE).rfind("GPU", 0) == 0);
    switch (preproc) {
    case ImagePreprocessorType::IE:
        return !isNpu && !isCustomLib && IsModelProcSupportedForIE(model_input_processor_info, input_video_info);
    case ImagePreprocessorType::VAAPI_SYSTEM:
        return !isCustomLib && IsModelProcSupportedForVaapi(model_input_processor_info, input_video_info);
    case ImagePreprocessorType::VAAPI_SURFACE_SHARING:
        return !isNpu && !isCustomLib &&
               IsModelProcSupportedForVaapiSurfaceSharing(model_input_processor_info, input_video_info);
    case ImagePreprocessorType::OPENCV:
        return true;
    case ImagePreprocessorType::D3D11:
        return !isCustomLib && IsModelProcSupportedForD3D(model_input_processor_info);
    case ImagePreprocessorType::D3D11_SURFACE_SHARING:
        return isSingleGpu && !isCustomLib && IsModelProcSupportedForD3D(model_input_processor_info);
    case ImagePreprocessorType::D3D12:
        return !isCustomLib && IsModelProcSupportedForD3D(model_input_processor_info);
    case ImagePreprocessorType::D3D12_SURFACE_SHARING:
        return isSingleGpu && !isCustomLib && IsModelProcSupportedForD3D(model_input_processor_info);
    case ImagePreprocessorType::AUTO:
    default:
        return false;
    }
}

// Returns default suitable preprocessor according to caps and custom preprocessing options
ImagePreprocessorType
GetPreferredImagePreproc(CapsFeature caps, const std::vector<ModelInputProcessorInfo::Ptr> &model_input_processor_info,
                         GstVideoInfo *input_video_info, const std::map<std::string, std::string> base_config) {
    ImagePreprocessorType result = ImagePreprocessorType::OPENCV;
    std::string device = base_config.at(KEY_DEVICE);

    switch (caps) {
    case SYSTEM_MEMORY_CAPS_FEATURE:
        result = ImagePreprocessorType::IE;
        break;
    case VA_SURFACE_CAPS_FEATURE:
    case VA_MEMORY_CAPS_FEATURE:
        if ((device.find("NPU") != std::string::npos) || (device.find("AUTO") != std::string::npos) ||
            (device.find("MULTI") != std::string::npos)) {
            result = ImagePreprocessorType::VAAPI_SYSTEM;
        } else {
            result = ImagePreprocessorType::VAAPI_SURFACE_SHARING;
        }
        break;
    case DMA_BUF_CAPS_FEATURE:
        result = ImagePreprocessorType::VAAPI_SYSTEM;
        break;
    case D3D11_MEMORY_CAPS_FEATURE:
    case D3D12_MEMORY_CAPS_FEATURE: {
        const bool is_d3d12 = caps == D3D12_MEMORY_CAPS_FEATURE;
        const auto system = is_d3d12 ? ImagePreprocessorType::D3D12 : ImagePreprocessorType::D3D11;
        const auto sharing =
            is_d3d12 ? ImagePreprocessorType::D3D12_SURFACE_SHARING : ImagePreprocessorType::D3D11_SURFACE_SHARING;
        if ((device.find("NPU") != std::string::npos) || (device.find("AUTO") != std::string::npos) ||
            (device.find("MULTI") != std::string::npos) ||
            !IsPreprocSupported(sharing, model_input_processor_info, input_video_info, base_config)) {
            result = system;
        } else {
            result = sharing;
        }
        break;
    }
    default:
        throw std::runtime_error("Unsupported caps have been detected for image preprocessor!");
    }

    // Fallback to OPENCV
    if (!IsPreprocSupported(result, model_input_processor_info, input_video_info, base_config)) {
        result = ImagePreprocessorType::OPENCV;
    }

    return result;
}

void setPreprocessorType(InferenceConfig &config,
                         const std::vector<ModelInputProcessorInfo::Ptr> &model_input_processor_info,
                         GstVideoInfo *input_video_info) {
    // Extract the caps feature and current preprocessor type from the configuration
    const auto caps = static_cast<CapsFeature>(std::stoi(config[KEY_BASE][KEY_CAPS_FEATURE]));
    const auto current = static_cast<ImagePreprocessorType>(std::stoi(config[KEY_BASE][KEY_PRE_PROCESSOR_TYPE]));

    // Variable to hold the selected preprocessor type
    ImagePreprocessorType selected_preprocessor = current;

    // Determine the appropriate preprocessor type
    if (current == ImagePreprocessorType::AUTO) {
        // Automatically select the preferred preprocessor type based on capabilities and input info
        selected_preprocessor =
            GetPreferredImagePreproc(caps, model_input_processor_info, input_video_info, config[KEY_BASE]);
    } else if (!IsPreprocSupported(current, model_input_processor_info, input_video_info, config[KEY_BASE])) {
        // Handle unsupported preprocessor types by attempting fallback options
        if (current == ImagePreprocessorType::IE &&
            IsPreprocSupported(ImagePreprocessorType::OPENCV, model_input_processor_info, input_video_info,
                               config[KEY_BASE])) {
            // Fallback to OpenCV if IE is unsupported
            selected_preprocessor = ImagePreprocessorType::OPENCV;
            GVA_WARNING("'pre-process-backend=ie' not supported with current settings, falling back to "
                        "'pre-process-backend=opencv'");
        } else if (current == ImagePreprocessorType::VAAPI_SYSTEM &&
                   IsPreprocSupported(ImagePreprocessorType::OPENCV, model_input_processor_info, input_video_info,
                                      config[KEY_BASE])) {
            // Fallback to OpenCV if VAAPI_SYSTEM is unsupported
            selected_preprocessor = ImagePreprocessorType::OPENCV;
            GVA_WARNING("'pre-process-backend=va' not supported with current settings, falling back "
                        "to 'pre-process-backend=opencv'");
        } else if (current == ImagePreprocessorType::VAAPI_SURFACE_SHARING &&
                   IsPreprocSupported(ImagePreprocessorType::VAAPI_SYSTEM, model_input_processor_info, input_video_info,
                                      config[KEY_BASE])) {
            // Fallback to VAAPI_SYSTEM if VAAPI_SURFACE_SHARING is unsupported
            selected_preprocessor = ImagePreprocessorType::VAAPI_SYSTEM;
            GVA_WARNING("'pre-process-backend=va-surface-sharing' not supported with current settings, falling back "
                        "to 'pre-process-backend=va'");
        } else if (current == ImagePreprocessorType::D3D11_SURFACE_SHARING &&
                   IsPreprocSupported(ImagePreprocessorType::D3D11, model_input_processor_info, input_video_info,
                                      config[KEY_BASE])) {
            // Fallback to D3D11 if D3D11_SURFACE_SHARING is unsupported
            selected_preprocessor = ImagePreprocessorType::D3D11;
            GVA_WARNING("'pre-process-backend=d3d11-surface-sharing' not supported with current settings, falling back "
                        "to 'pre-process-backend=d3d11'");
        } else if (current == ImagePreprocessorType::D3D12_SURFACE_SHARING &&
                   IsPreprocSupported(ImagePreprocessorType::D3D12, model_input_processor_info, input_video_info,
                                      config[KEY_BASE])) {
            selected_preprocessor = ImagePreprocessorType::D3D12;
            GVA_WARNING("'pre-process-backend=d3d12-surface-sharing' not supported with current settings, falling back "
                        "to 'pre-process-backend=d3d12'");
        } else {
            // Throw an error if no suitable fallback is available
            throw std::runtime_error(
                "Specified pre-process-backend cannot be chosen due to unsupported operations defined in model-proc. "
                "Please remove inappropriate parameters for the desired pre-process-backend.");
        }
    }

    // Assign the selected preprocessor type to the configuration
    config[KEY_BASE][KEY_PRE_PROCESSOR_TYPE] = std::to_string(static_cast<int>(selected_preprocessor));
}

std::string three_doubles_to_str(const std::array<double, 3> &v) {
    std::string result = std::to_string(v[0]);
    if (v[1] != v[0] || v[2] != v[0]) {
        result += " " + std::to_string(v[1]) + " " + std::to_string(v[2]);
    }
    return result;
}

void UpdateConfigWithLayerInfo(const std::vector<ModelInputProcessorInfo::Ptr> &model_input_processor_info,
                               std::map<std::string, std::map<std::string, std::string>> &config,
                               bool user_provided_reshape = false) {
    std::map<std::string, std::string> input_layer_precision;
    std::map<std::string, std::string> input_format;
    for (const ModelInputProcessorInfo::Ptr &preproc : model_input_processor_info) {
        if (!preproc->precision.empty())
            input_layer_precision[preproc->layer_name] = preproc->precision;
        if (!preproc->format.empty())
            input_format[preproc->layer_name] = preproc->format;
    }

    config[KEY_INPUT_LAYER_PRECISION] = input_layer_precision;
    config[KEY_FORMAT] = input_format;

    // Aspect-ratio-multiple-of resize requires source frame size to calculate the final model input shape, so we need
    // to get the best available source size from KEY_BASE: prefer img-width/img-height, and fall back to
    // frame-width/frame-height when the image size is not populated.

    const auto get_source_size = [&config]() -> std::pair<size_t, size_t> {
        const auto base_it = config.find(KEY_BASE);
        if (base_it == config.end())
            return {0, 0};

        const auto get_base_size = [&base_it](const std::string &key) -> size_t {
            const auto value_it = base_it->second.find(key);
            if (value_it == base_it->second.end())
                return 0;
            return std::stoul(value_it->second);
        };

        size_t width = get_base_size("img-width");
        size_t height = get_base_size("img-height");
        if (width && height)
            return {width, height};

        width = get_base_size("frame-width");
        height = get_base_size("frame-height");
        return {width, height};
    };

    std::pair<size_t, size_t> resolved_static_reshape_shape = {0, 0};

    // TODO: model-proc supports per-input preprocessors, but reshape config is still model-wide
    // (KEY_RESHAPE_WIDTH/HEIGHT), and the OpenVINO backend applies that one size to every model input.
    // Until reshape becomes per-input end-to-end, all image inputs that contribute a static reshape
    // size must resolve to the same final width and height.
    const auto resolve_static_reshape_shape = [&resolved_static_reshape_shape](const std::pair<size_t, size_t> &shape,
                                                                               const char *error_message) {
        if (resolved_static_reshape_shape.first && resolved_static_reshape_shape.second &&
            resolved_static_reshape_shape != shape) {
            throw std::runtime_error(error_message);
        }

        resolved_static_reshape_shape = shape;
    };

    for (const auto &it : model_input_processor_info) {
        if (!it || it->format != "image")
            continue;
        assert(it->precision == "U8");
        auto input_desc = PreProcParamsParser(it->params).parse();

        // It is clearer to composition arbitrary set of pixel value transformations as affine transformations like v' =
        // v*affine_multiply + affine_add than to composition them as v' = (v-mean)/std However, this involves
        // conversion to OpenCV format
        double affine_multiply = 1.0;
        double affine_add = 0.0;
        if (input_desc && input_desc->doNeedRangeNormalization()) {
            const auto &range = input_desc->getRangeNormalization();
            affine_multiply = (range.max - range.min) / 255.0;
            affine_add += range.min;
        }
        double scale = 0;
        if (gst_structure_get_double(it->params, "scale", &scale)) {
            affine_multiply /= scale;
            affine_add /= scale;
        }
        std::array<double, 3> affine_add_3 = {affine_add, affine_add, affine_add};
        std::array<double, 3> affine_multiply_3 = {affine_multiply, affine_multiply, affine_multiply};

        if (input_desc && input_desc->doNeedDistribNormalization()) {
            // mean and std works as
            // v ' = (v-mean)/std
            // v ' = (v-mean) * 1/std
            // v ' = v * 1/std + (-mean/std)
            // multiplier = 1/std
            // add = (-mean/std)
            auto norm = input_desc->getDistribNormalization();
            for (int i = 0; i < 3; ++i) {
                affine_multiply_3[i] /= norm.std[i];
                affine_add_3[i] -= norm.mean[i] / norm.std[i];
            }
        }
        std::array<double, 3> mean, std_dev;
        // multiplier = 1/std
        // std = 1/multiplier
        // add = -mean/std
        // -add*std = mean
        for (int i = 0; i < 3; ++i) {
            std_dev[i] = 1.0 / affine_multiply_3[i];
            mean[i] = -affine_add_3[i] * std_dev[i];
        }
        if (std_dev != std::array<double, 3>({1.0, 1.0, 1.0})) {
            config[KEY_BASE][KEY_PIXEL_VALUE_SCALE] = three_doubles_to_str(std_dev);
        }
        if (mean != std::array<double, 3>({0.0, 0.0, 0.0})) {
            config[KEY_BASE][KEY_PIXEL_VALUE_MEAN] = three_doubles_to_str(mean);
        }

        const auto color_space = gst_structure_get_string(it->params, "color_space");
        if (color_space) {
            config[KEY_BASE][KEY_MODEL_FORMAT] = color_space;
        }

        // MODEL RESHAPE CONFIGURATION

        // When aspect-ratio-multiple-of resize is specified in model-proc,
        // the final shape depends on the source image size, because the resize preserves aspect ratio,
        // keeps one dimension fixed and adjusts the final shape to be multiple of specified value.
        if (input_desc && input_desc->isAspectRatioMultipleOfResize()) {
            if (!input_desc->hasResizeTargetSize()) {
                throw std::runtime_error("Aspect-ratio-multiple-of resize requires target size metadata");
            }

            // Source size is the negotiated input image size.
            const auto [source_width, source_height] = get_source_size();
            if (!source_width || !source_height) {
                throw std::runtime_error("Aspect-ratio-multiple-of resize requires negotiated source width and height");
            }

            // Target size is just
            // "size": {
            //   "height": (...),
            //   "width": (...)
            // }, specified in preprocessor_config.json, which is the maximum size for the resized image, and is used
            // together with source size to calculate the final model input shape.
            const auto target_size = input_desc->getResizeTargetSize();

            // Calculated shape is the final static model input size after preserving aspect ratio
            // and aligning the result to resize-multiple.
            const auto calculated_shape = InferenceBackend::InputImageLayerDesc::CalculateAspectRatioMultipleOfResize(
                source_width, source_height, target_size.first, target_size.second, input_desc->getResizeMultiple());

            resolve_static_reshape_shape(calculated_shape,
                                         "Aspect-ratio-multiple-of resize resolved conflicting reshape sizes for "
                                         "image inputs");
        } else {
            // Plain reshape_size uses the configured static width and height directly.
            if (!(input_desc && input_desc->hasResizeTargetSize()))
                continue;

            resolve_static_reshape_shape(input_desc->getResizeTargetSize(),
                                         "reshape_size resolved conflicting static reshape sizes for image inputs");
        }
    }

    // If model-proc resolved a concrete static input shape, pass it through the reshape config path.
    // This enables the backend's standard pre-compile reshape handling, even when the resolved size happens to
    // match the model's original input shape and the reshape becomes an effective no-op.
    if (resolved_static_reshape_shape.first && resolved_static_reshape_shape.second) {
        if (user_provided_reshape) {
            // User explicitly set reshape dimensions
            // SKIP model metadata overwrite and respect user's values
            std::string current_reshape_static_str = config[KEY_BASE][KEY_RESHAPE_STATIC];
            if (current_reshape_static_str.empty()) {
                config[KEY_BASE][KEY_RESHAPE_STATIC] = "1";
                config[KEY_BASE][KEY_RESHAPE] = "1";
            }
        } else {
            // No user-specified reshape, apply model metadata values as defaults
            // This allows model-proc or metadata.yaml to provide reshape configuration
            config[KEY_BASE][KEY_RESHAPE] = "1";
            config[KEY_BASE][KEY_RESHAPE_STATIC] = "1";
            config[KEY_BASE][KEY_RESHAPE_WIDTH] = std::to_string(resolved_static_reshape_shape.first);
            config[KEY_BASE][KEY_RESHAPE_HEIGHT] = std::to_string(resolved_static_reshape_shape.second);
        }
    }
}

void ApplyImageBoundaries(std::shared_ptr<InferenceBackend::Image> &image, GstVideoRegionOfInterestMeta *meta,
                          InferenceRegionType inference_region, GstBuffer *buffer) {
    if (!meta) {
        throw std::invalid_argument("Region of interest meta is null.");
    }
    if (inference_region == FULL_FRAME) {
        image->rect = InferenceBackend::Rectangle<uint32_t>(meta->x, meta->y, meta->w, meta->h);
        return;
    }

    const auto image_width = image->width;
    const auto image_height = image->height;

    GstAnalyticsRelationMeta *relation_meta = gst_buffer_get_analytics_relation_meta(buffer);

    if (!relation_meta) {
        throw std::runtime_error("Failed to get analytics relation meta");
    }

    GstAnalyticsODMtd od_mtd;
    if (!gst_analytics_relation_meta_get_od_mtd(relation_meta, meta->id, &od_mtd)) {
        throw std::runtime_error("Failed to get ODMtd from analytics relation meta");
    }

    GVA::RegionOfInterest roi(od_mtd, meta);
    const GVA::Rect<double> normalized_bbox = roi.normalized_rect();

    const constexpr double zero = 0;
    const GVA::Rect<uint32_t> raw_coordinates = {
        .x = static_cast<uint32_t>((std::max(round(normalized_bbox.x * image_width), zero))),
        .y = static_cast<uint32_t>((std::max(round(normalized_bbox.y * image_height), zero))),
        .w = static_cast<uint32_t>((std::max(round(normalized_bbox.w * image_width), zero))),
        .h = static_cast<uint32_t>((std::max(round(normalized_bbox.h * image_height), zero)))};

    image->rect.x = std::min(raw_coordinates.x, image_width);
    image->rect.y = std::min(raw_coordinates.y, image_height);
    image->rect.width = (safe_add(raw_coordinates.w, raw_coordinates.x) > image_width) ? image_width - image->rect.x
                                                                                       : raw_coordinates.w;
    image->rect.height = (safe_add(raw_coordinates.h, raw_coordinates.y) > image_height) ? image_height - image->rect.y
                                                                                         : raw_coordinates.h;
}

void UpdateClassificationHistory(gint meta_id, GvaBaseInference *gva_base_inference,
                                 const GstStructure *classification_result) {
    if (gva_base_inference->type != GST_GVA_CLASSIFY_TYPE)
        return;

    GstGvaClassify *gvaclassify = GST_GVA_CLASSIFY(gva_base_inference);
    if (gvaclassify->reclassify_interval != 1 and meta_id > 0)
        gvaclassify->classification_history->UpdateROIParams(meta_id, classification_result);
}

MemoryType GetMemoryType(CapsFeature caps_feature) {
    switch (caps_feature) {
    case CapsFeature::SYSTEM_MEMORY_CAPS_FEATURE:
        return MemoryType::SYSTEM;
    case CapsFeature::DMA_BUF_CAPS_FEATURE:
        return MemoryType::DMA_BUFFER;
    case CapsFeature::VA_SURFACE_CAPS_FEATURE:
    case CapsFeature::VA_MEMORY_CAPS_FEATURE:
        return MemoryType::VAAPI;
    case CapsFeature::D3D11_MEMORY_CAPS_FEATURE:
        return MemoryType::D3D11;
    case CapsFeature::D3D12_MEMORY_CAPS_FEATURE:
        return MemoryType::D3D12;
    case CapsFeature::ANY_CAPS_FEATURE:
    default:
        return MemoryType::ANY;
    }
}

MemoryType GetMemoryType(MemoryType input_image_memory_type, ImagePreprocessorType image_preprocessor_type) {
    MemoryType type = MemoryType::ANY;
    switch (input_image_memory_type) {
    case MemoryType::SYSTEM: {
        switch (image_preprocessor_type) {
        case ImagePreprocessorType::OPENCV:
        case ImagePreprocessorType::IE:
            type = MemoryType::SYSTEM;
            break;
        default:
            throw std::invalid_argument("For system memory only supports ie, opencv image preprocessors");
        }
        break;
    }
    case MemoryType::VAAPI:
    case MemoryType::DMA_BUFFER: {
        switch (image_preprocessor_type) {
        case ImagePreprocessorType::OPENCV:
        case ImagePreprocessorType::IE:
            type = MemoryType::SYSTEM;
            break;
        case ImagePreprocessorType::VAAPI_SURFACE_SHARING:
        case ImagePreprocessorType::VAAPI_SYSTEM:
            type = input_image_memory_type;
            break;
        default:
            throw std::invalid_argument("Invalid image preprocessor type");
        }
        break;
    }
    case MemoryType::D3D11:
    case MemoryType::D3D12: {
        switch (image_preprocessor_type) {
        case ImagePreprocessorType::OPENCV:
        case ImagePreprocessorType::IE:
            type = MemoryType::SYSTEM;
            break;
        default:
            type = input_image_memory_type;
            break;
        }
        break;
    }
    default:
        break;
    }
    return type;
}

#ifdef _WIN32
// One OpenVINO core for the GPU lookups below.
ov::Core &gpuLookupCore() {
    static ov::Core core;
    return core;
}

// Adapter LUID of the D3D11/D3D12 device in `ctx`, 0 if there is none.
gint64 getD3DAdapterLuid(const dlstreamer::ContextPtr &ctx, bool is_d3d12) {
    if (!ctx)
        return 0;
    void *device =
        ctx->handle(is_d3d12 ? dlstreamer::BaseContext::key::d3d12_device : dlstreamer::BaseContext::key::d3d11_device);
    gint64 luid = 0;
    if (device)
        g_object_get(device, "adapter-luid", &luid, nullptr);
    return luid;
}
#endif

int getGPURenderDevId(GvaBaseInference *gva_base_inference) {
    int gpuRenderDevId = 0;

    if (gva_base_inference->caps_feature == VA_MEMORY_CAPS_FEATURE ||
        gva_base_inference->caps_feature == VA_SURFACE_CAPS_FEATURE) {

        GstContext *gstCtxLcl = nullptr;
        const GstStructure *gstStrLcl = nullptr;
        GstQuery *gstQueryLcl = gst_query_new_context(
            gva_base_inference->caps_feature == VA_MEMORY_CAPS_FEATURE ? "gst.va.display.handle" : "gst.vaapi.Display");

        if (gst_pad_peer_query(gva_base_inference->base_transform.sinkpad, gstQueryLcl)) {
            // Get GST context to retrieve elements data
            gst_query_parse_context(gstQueryLcl, &gstCtxLcl);

            // Get GST structure of specific element
            gstStrLcl = gst_context_get_structure(gstCtxLcl);

            // Convert GST structure into string and read field 'path' to get renderDxxx device
            gchar *structure_str = gst_structure_to_string(gstStrLcl);
            GVA_INFO("structure_str: %s ", structure_str);
            if (gst_structure_has_field(gstStrLcl, "path")) {
                const gchar *_path = gst_structure_get_string(gstStrLcl, "path");
                std::string _str_path(_path);
                std::regex digit_regex("\\d+");
                std::smatch match;
                if (std::regex_search(_str_path, match, digit_regex)) {
                    std::string digit_str = match.str();
                    gpuRenderDevId = std::stoi(digit_str);
                }
                GVA_INFO("GPU Render Device Id : renderD%d", gpuRenderDevId);
                gpuRenderDevId = gpuRenderDevId - DEFAULT_GPU_DRM_ID;
            }
        }
        gst_query_unref(gstQueryLcl);
    }
#ifdef _WIN32
    if (gva_base_inference->caps_feature == D3D11_MEMORY_CAPS_FEATURE ||
        gva_base_inference->caps_feature == D3D12_MEMORY_CAPS_FEATURE) {
        // Match the upstream D3D11/D3D12 device against an OpenVINO GPU device by
        // comparing adapter LUIDs. DXGI's adapter index ordering (driver-defined)
        // does NOT match OV's GPU index ordering (OV puts integrated GPUs first,
        // then discrete, see ocl_device_detector.cpp + sort_devices in OV), so
        // we cannot use the DXGI adapter index directly. Return -1 if no OV GPU
        // matches (e.g. a non-Intel adapter), so that "GPU.0" is not reused for it.
        gpuRenderDevId = -1;
        const bool is_d3d12 = gva_base_inference->caps_feature == D3D12_MEMORY_CAPS_FEATURE;
        const gint64 luid = getD3DAdapterLuid(
            is_d3d12 ? gva_base_inference->priv->d3d12_device : gva_base_inference->priv->d3d11_device, is_d3d12);
        if (luid != 0) {
            try {
                const std::string gpu = dlstreamer::find_gpu_for_adapter_luid(gpuLookupCore(), luid);
                if (!gpu.empty()) {
                    // Parse "GPU.<idx>" → idx; "GPU" alone → 0.
                    gpuRenderDevId = Utils::getRelativeGpuDeviceIndex(gpu);
                    GVA_INFO("%s adapter LUID matches OV %s (index %d)", is_d3d12 ? "D3D12" : "D3D11", gpu.c_str(),
                             gpuRenderDevId);
                }
            } catch (const std::exception &e) {
                GVA_WARNING("Failed to match %s adapter LUID to OV GPU: %s", is_d3d12 ? "D3D12" : "D3D11", e.what());
            }
        }
    }
#endif
    return gpuRenderDevId;
}

bool canReuseSharedVADispCtx(GvaBaseInference *gva_base_inference, size_t max_streams) {

    const std::string device(gva_base_inference->device);

    if (!gva_base_inference->share_va_display_ctx) {
        GVA_INFO("\n[%s] Do not share VADisplay ctx (%p) for [ gva_base_inference {%s} model_instance_id {%s} ]\n",
                 __FUNCTION__, static_cast<void *>(gva_base_inference->priv->va_display.get()),
                 GST_ELEMENT_NAME(gva_base_inference), std::string(gva_base_inference->model_instance_id).c_str());
        return false;
    }

    // Check reference count if display is set
    if (gva_base_inference->priv->va_display) {
        // This counts all shared_ptr references, not just streams, but is the best available heuristic
        auto use_count = gva_base_inference->priv->va_display.use_count();
        if (use_count > static_cast<long>(max_streams)) {
            GVA_INFO("VADisplay is used by more than %zu streams (use_count=%ld), not reusing.", max_streams,
                     use_count);
            return false;
        }
    }

    if (device.find("GPU.") == device.npos && device.find("GPU") != device.npos) {
        // GPU only i.e. all available accelerators
        return true;
    }
    // Check GPU.x <--> va(renderDXXX)h264dec , va(renderDXXX)postproc
    if (device.find("GPU.") != device.npos) {
        uint32_t rel_dev_index = Utils::getRelativeGpuDeviceIndex(device);
        uint32_t gpuId = getGPURenderDevId(gva_base_inference);
        if (gpuId == rel_dev_index) {
            // Inference GPU device matches decoding GPU device so
            // we can reuse shared VADisplay Context.
            return true;
        }
    }
    return false;
}

#ifdef _WIN32
// Decide whether the upstream D3D11 device (priv->d3d11_device) can be reused
// for inference.
bool canReuseSharedD3D11Ctx(GvaBaseInference *gva_base_inference) {
    const std::string device(gva_base_inference->device);

    if (!gva_base_inference->share_d3d_ctx) {
        GVA_INFO("[%s] D3D11 ctx sharing disabled by share-d3d-ctx for element %s", __FUNCTION__,
                 GST_ELEMENT_NAME(gva_base_inference));
        return false;
    }

    if (!gva_base_inference->priv->d3d11_device)
        return false;

    // Only a GPU inference device needs a D3D11 device on its own adapter (surface sharing).
    // Others (NPU, AUTO, MULTI, ...) convert into system memory, which is cheapest on the
    // device the frames already live on.
    if (device.rfind("GPU", 0) != 0)
        return true;

    if (device.find("GPU.") == device.npos && device.find("GPU") != device.npos) {
        // "GPU" alone accepts any GPU: OV follows the D3D11 device to its adapter, which
        // needs an OV GPU there (not, for example, another vendor's adapter).
        return getGPURenderDevId(gva_base_inference) >= 0;
    }
    if (device.find("GPU.") != device.npos) {
        uint32_t rel_dev_index = Utils::getRelativeGpuDeviceIndex(device);
        uint32_t gpuId = static_cast<uint32_t>(getGPURenderDevId(gva_base_inference));
        if (gpuId == rel_dev_index)
            return true;
    }
    return false;
}

// Resolve the adapter LUID of the OV GPU that a new D3D11/D3D12 device must be
// created on. A device naming a GPU ("GPU", "GPU.<N>") must resolve: the D3D11
// remote context takes its GPU from the D3D11 device, not from the device name,
// so falling back to another adapter would silently run inference there. Other
// devices (NPU, AUTO:..., ...) use OV's default GPU and return 0 on failure, so
// the caller falls back to adapter 0.
gint64 queryOvGpuLuid(const std::string &device) {
    const bool is_gpu_device = device.rfind("GPU", 0) == 0;
    const std::string ov_dev = is_gpu_device ? device : "GPU";
    gint64 luid = 0;
    try {
        luid = dlstreamer::gpu_adapter_luid(gpuLookupCore(), ov_dev);
    } catch (const std::exception &e) {
        if (is_gpu_device)
            throw std::runtime_error("Failed to query the adapter LUID of OpenVINO™ device " + device +
                                     ". Check that the device exists: " + e.what());
        GVA_WARNING("Failed to query OV LUID for %s: %s", ov_dev.c_str(), e.what());
    }
    return luid;
}

// Create a fresh GstD3D11Device for the given OV "GPU.x" device, matching by
// LUID against OV's enumerated GPUs. Returns a D3D11Context wrapping it.
dlstreamer::ContextPtr createD3D11Display(GvaBaseInference *gva_base_inference) {
    const std::string device(gva_base_inference->device);

    const gint64 target_luid = queryOvGpuLuid(device);

    GstD3D11Device *gst_dev = nullptr;
    if (target_luid != 0)
        gst_dev = gst_d3d11_device_new_for_adapter_luid(target_luid, 0);
    if (!gst_dev) {
        // Fall back to adapter index 0 if LUID lookup failed.
        gst_dev = gst_d3d11_device_new(0, 0);
    }
    if (!gst_dev)
        return nullptr;

    GVA_INFO("createD3D11Display: created new GstD3D11Device (%p) for %s", static_cast<void *>(gst_dev),
             device.c_str());
    // D3D11Context does not own the device: release it together with the last holder.
    return std::shared_ptr<dlstreamer::D3D11Context>(new dlstreamer::D3D11Context(gst_dev),
                                                     [gst_dev](dlstreamer::D3D11Context *ctx) {
                                                         delete ctx;
                                                         gst_object_unref(gst_dev);
                                                     });
}

// D3D12 twin of canReuseSharedD3D11Ctx: reuse the upstream GstD3D12Device when
// it sits on the same adapter as the requested OV GPU.
bool canReuseSharedD3D12Ctx(GvaBaseInference *gva_base_inference) {
    const std::string device(gva_base_inference->device);

    if (!gva_base_inference->share_d3d_ctx) {
        GVA_INFO("[%s] D3D12 ctx sharing disabled by share-d3d-ctx for element %s", __FUNCTION__,
                 GST_ELEMENT_NAME(gva_base_inference));
        return false;
    }

    if (!gva_base_inference->priv->d3d12_device)
        return false;

    // Non-GPU devices convert into system memory: keep the upstream device (see the D3D11 twin).
    if (device.rfind("GPU", 0) != 0)
        return true;

    // "GPU" alone: OpenVINOContext picks the OV GPU on the upstream device's adapter.
    if (device.find("GPU.") == device.npos && device.find("GPU") != device.npos)
        return getGPURenderDevId(gva_base_inference) >= 0;
    if (device.find("GPU.") != device.npos) {
        uint32_t rel_dev_index = Utils::getRelativeGpuDeviceIndex(device);
        uint32_t gpuId = static_cast<uint32_t>(getGPURenderDevId(gva_base_inference));
        if (gpuId == rel_dev_index)
            return true;
    }
    return false;
}

// Create a fresh GstD3D12Device for the given OV "GPU.x" device, matching by
// LUID against OV's enumerated GPUs. Returns a D3D12Context wrapping it.
dlstreamer::ContextPtr createD3D12Display(GvaBaseInference *gva_base_inference) {
    const std::string device(gva_base_inference->device);

    const gint64 target_luid = queryOvGpuLuid(device);

    GstD3D12Device *gst_dev = nullptr;
    if (target_luid != 0)
        gst_dev = gst_d3d12_device_new_for_adapter_luid(target_luid);
    if (!gst_dev)
        gst_dev = gst_d3d12_device_new(0);
    if (!gst_dev)
        return nullptr;

    GVA_INFO("createD3D12Display: created new GstD3D12Device (%p) for %s", static_cast<void *>(gst_dev),
             device.c_str());
    // D3D12Context does not own the device: release it together with the last holder.
    return std::shared_ptr<dlstreamer::D3D12Context>(new dlstreamer::D3D12Context(gst_dev),
                                                     [gst_dev](dlstreamer::D3D12Context *ctx) {
                                                         delete ctx;
                                                         gst_object_unref(gst_dev);
                                                     });
}

// Surface sharing hands OV the frames on their own adapter (the D3D11 texture, or a buffer on
// the frames' D3D12 device), and shared handles can't cross adapters. When inference gets a D3D
// device of its own on another adapter, convert on the frames' device into system memory instead.
void avoidCrossAdapterSurfaceSharing(GvaBaseInference *gva_base_inference, InferenceConfig &ie_config) {
    const auto preproc = static_cast<ImagePreprocessorType>(std::stoi(ie_config[KEY_BASE][KEY_PRE_PROCESSOR_TYPE]));
    const bool is_d3d12 = preproc == ImagePreprocessorType::D3D12_SURFACE_SHARING;
    if (!is_d3d12 && preproc != ImagePreprocessorType::D3D11_SURFACE_SHARING)
        return;
    const auto &upstream = is_d3d12 ? gva_base_inference->priv->d3d12_device : gva_base_inference->priv->d3d11_device;
    if (!upstream ||
        (is_d3d12 ? canReuseSharedD3D12Ctx(gva_base_inference) : canReuseSharedD3D11Ctx(gva_base_inference)))
        return;

    const gint64 frames_luid = getD3DAdapterLuid(upstream, is_d3d12);
    const gint64 inference_luid = queryOvGpuLuid(gva_base_inference->device);
    if (frames_luid == 0 || inference_luid == 0 || frames_luid == inference_luid)
        return;

    const auto fallback = is_d3d12 ? ImagePreprocessorType::D3D12 : ImagePreprocessorType::D3D11;
    GVA_WARNING("The frames are on another adapter than %s and can't be shared with it: falling back to "
                "'pre-process-backend=%s'",
                gva_base_inference->device, is_d3d12 ? "d3d12" : "d3d11");
    ie_config[KEY_BASE][KEY_PRE_PROCESSOR_TYPE] = std::to_string(static_cast<int>(fallback));
}
#endif

// Returns a dlstreamer::ContextPtr representing a VA display context.
// The returned shared pointer may either reference a shared VA display (if reuse is possible) or a newly created
// one. The caller is responsible for holding the returned pointer for as long as the VA display context is needed.
// If a shared VA display is reused, its lifetime is managed by all holders of the shared pointer.
dlstreamer::ContextPtr createVaDisplay(GvaBaseInference *gva_base_inference) {
    assert(gva_base_inference);

    const std::string device(gva_base_inference->device);
    dlstreamer::ContextPtr display = nullptr;
#ifndef _WIN32
    if ((gva_base_inference->priv->va_display) &&
        (canReuseSharedVADispCtx(gva_base_inference, MAX_STREAMS_SHARING_VADISPLAY))) {
        // Reuse existing VADisplay context (i.e. priv->va_display) if it fits
        display = gva_base_inference->priv->va_display;
        GVA_INFO("Using shared VADisplay (%p) from element %s", static_cast<void *>(display.get()),
                 GST_ELEMENT_NAME(gva_base_inference));
    } else {
        // Create a new VADisplay context
        uint32_t rel_dev_index = 0;
        if (device.find("GPU") != device.npos) {
            rel_dev_index = Utils::getRelativeGpuDeviceIndex(device);
        }
        display = vaApiCreateVaDisplay(rel_dev_index);
        GVA_INFO("Using new VADisplay (%p) ", static_cast<void *>(display.get()));
    }

    if (!display) {
        GST_ERROR_OBJECT(GST_ELEMENT(gva_base_inference),
                         "No shared VADisplay found for device '%s', failed to create or retrieve a VADisplay context.",
                         device.c_str());
    }
#endif
    return display;
}

// Detects the MonoDETR-style auxiliary inputs (a 3x4 camera-projection "calib" input and a [B,2]
// "img_sizes" input) from the model file and, when present, appends ModelInputProcessorInfo entries
// so the backend feeds them. Values come from the gvamono3d "calibration-file" property (falling
// back to the source frame size). Only runs for the gvamono3d element.
void AppendMono3DAuxInputs(GvaBaseInference *gva_base_inference, const std::string &model_file,
                           std::vector<ModelInputProcessorInfo::Ptr> &input_processor_info) {
    if (gva_base_inference->type != GST_GVA_MONO3D_TYPE)
        return;

    std::map<std::string, std::vector<size_t>> input_shapes;
    try {
        input_shapes = ImageInference::GetModelInputShapes(model_file, gva_base_inference->ov_extension_lib);
    } catch (const std::exception &e) {
        GST_WARNING_OBJECT(gva_base_inference, "mono3d: failed to read model input shapes: %s", e.what());
        return;
    }

    std::string calib_layer, img_sizes_layer, image_layer;
    for (const auto &kv : input_shapes) {
        const auto &dims = kv.second;
        if (dims.size() == 3 && dims[1] == 3 && dims[2] == 4)
            calib_layer = kv.first;
        else if (dims.size() == 2 && dims[1] == 2)
            img_sizes_layer = kv.first;
        else if (dims.size() == 4)
            image_layer = kv.first; // NCHW/NHWC image input
    }

    // Only a model that exposes BOTH auxiliary inputs is treated as MonoDETR-style.
    if (calib_layer.empty() || img_sizes_layer.empty())
        return;

    // Don't override inputs already configured (e.g. via a model-proc file).
    for (const auto &p : input_processor_info)
        if (p->layer_name == calib_layer || p->layer_name == img_sizes_layer || p->layer_name == image_layer)
            return;

    const int default_w = gva_base_inference->info ? gva_base_inference->info->width : 0;
    const int default_h = gva_base_inference->info ? gva_base_inference->info->height : 0;
    GstGvaMono3d *mono3d = reinterpret_cast<GstGvaMono3d *>(gva_base_inference);
    const post_processing::Mono3DCalibration calib = post_processing::parseMono3DCalibration(
        mono3d->calibration_file ? mono3d->calibration_file : "", default_w, default_h);

    const auto make_info = [&calib](const std::string &layer, const std::string &fmt) {
        auto info = std::make_shared<ModelInputProcessorInfo>();
        info->format = fmt;
        info->layer_name = layer;
        info->precision = "FP32";
        info->params = gst_structure_new_empty(fmt.c_str());
        post_processing::applyMono3DCalibrationToStructure(info->params, calib);
        return info;
    };

    // Multi-input models require every input declared; mark the image input explicitly so the
    // backend applies standard image pre-processing (resize/CSC/normalize) to it.
    if (!image_layer.empty()) {
        auto image_info = std::make_shared<ModelInputProcessorInfo>();
        image_info->format = "image";
        image_info->layer_name = image_layer;
        image_info->precision = "U8";
        image_info->params = gst_structure_new_empty("image");
        input_processor_info.push_back(image_info);
    }

    input_processor_info.push_back(make_info(calib_layer, "calib"));
    input_processor_info.push_back(make_info(img_sizes_layer, "img_sizes"));

    GST_INFO_OBJECT(gva_base_inference, "mono3d: configured inputs image='%s' calib='%s' img_sizes='%s' (image %dx%d)",
                    image_layer.c_str(), calib_layer.c_str(), img_sizes_layer.c_str(), calib.orig_width,
                    calib.orig_height);
}

} // namespace

InferenceImpl::Model InferenceImpl::CreateModel(GvaBaseInference *gva_base_inference, const std::string &model_file,
                                                const std::string &model_proc_path, const std::string &labels_str,
                                                const std::string &custom_preproc_lib) {
    assert(gva_base_inference && "Expected a valid pointer to GvaBaseInference");

    if (!Utils::fileExists(model_file))
        throw std::invalid_argument("ERROR: model file '" + model_file + "' does not exist");

    if (Utils::symLink(model_file))
        throw std::invalid_argument("ERROR: model file '" + model_file + "' is a symbolic link");

    if (!custom_preproc_lib.empty()) {

        if (!Utils::fileExists(custom_preproc_lib))
            throw std::invalid_argument("ERROR: custom preprocessing library '" + custom_preproc_lib +
                                        "' does not exist");

        if (Utils::symLink(custom_preproc_lib))
            throw std::invalid_argument("ERROR: custom preprocessing library '" + custom_preproc_lib +
                                        "' is a symbolic link");
    }

    Model model;

    if (!model_proc_path.empty()) {
        const constexpr size_t MAX_MODEL_PROC_SIZE = 10 * 1024 * 1024; // 10 Mb
        if (!Utils::CheckFileSize(model_proc_path, MAX_MODEL_PROC_SIZE))
            throw std::invalid_argument("ERROR: model-proc file '" + model_proc_path +
                                        "' size exceeds the allowable size (10 MB).");
        if (Utils::symLink(model_proc_path))
            throw std::invalid_argument("ERROR: model-proc file '" + model_proc_path + "' is a symbolic link");

        ModelProcProvider model_proc_provider;
        model_proc_provider.readJsonFile(model_proc_path);
        model.input_processor_info = model_proc_provider.parseInputPreproc();
        model.output_processor_info = model_proc_provider.parseOutputPostproc();
    } else {
        // combine runtime section of model metadata file and command line pre-process parameters
        std::map<std::string, GstStructure *> model_config = ImageInference::GetModelInfoPreproc(
            model_file, gva_base_inference->pre_proc_config, gva_base_inference->ov_extension_lib);

        // to construct preprocessor info
        model.input_processor_info = ModelProcProvider::parseInputPreproc(model_config);
    }

    if (Utils::symLink(labels_str))
        throw std::invalid_argument("ERROR: labels-file '" + labels_str + "' is a symbolic link");

    // It will be parsed in PostProcessor
    model.labels = labels_str;

    // For MonoDETR-style models, append feeders for the camera-calibration and image-size inputs.
    AppendMono3DAuxInputs(gva_base_inference, model_file, model.input_processor_info);

    UpdateModelReshapeInfo(gva_base_inference);
    InferenceConfig ie_config = CreateNestedInferenceConfig(gva_base_inference, model_file, custom_preproc_lib);

    // MonoDETR's backbone overflows f16 on GPU under the default PERFORMANCE mode (NaN outputs);
    // default the execution mode to ACCURACY unless the user set it explicitly via ie-config.
    if (gva_base_inference->type == GST_GVA_MONO3D_TYPE && gva_base_inference->device &&
        std::string(gva_base_inference->device).find("GPU") != std::string::npos) {
        auto &inference_cfg = ie_config[KEY_INFERENCE];
        if (inference_cfg.find("EXECUTION_MODE_HINT") == inference_cfg.end())
            inference_cfg["EXECUTION_MODE_HINT"] = "ACCURACY";
    }
    // Use the resolved execution region, not the raw property value.
    //
    // 'inference_region' tells us what the user requested, but the backend configuration must
    // follow the mode that will actually be executed. In depth classify-on-ROI mode the user
    // still asks for ROI_LIST while inference runs once on the full frame, so img-width/
    // img-height must be populated from the whole frame here rather than taking the ROI-oriented
    // branch below.
    if (gva_base_inference->effective_inference_region == FULL_FRAME) {
        ie_config[KEY_BASE]["img-width"] = std::to_string(gva_base_inference->info->width);
        ie_config[KEY_BASE]["img-height"] = std::to_string(gva_base_inference->info->height);
    } else {
        ie_config[KEY_BASE]["img-width"] = "0";
        ie_config[KEY_BASE]["img-height"] = "0";
        ie_config[KEY_BASE]["frame-width"] = std::to_string(gva_base_inference->info->width);
        ie_config[KEY_BASE]["frame-height"] = std::to_string(gva_base_inference->info->height);
    }
    // Determine if user explicitly provided reshape dimensions (non-zero width or height)
    bool user_provided_reshape = (gva_base_inference->reshape_width != 0) || (gva_base_inference->reshape_height != 0);
    UpdateConfigWithLayerInfo(model.input_processor_info, ie_config, user_provided_reshape);
    setPreprocessorType(ie_config, model.input_processor_info, gva_base_inference->info);
#ifdef _WIN32
    avoidCrossAdapterSurfaceSharing(gva_base_inference, ie_config);
#endif
    memory_type =
        GetMemoryType(GetMemoryType(static_cast<CapsFeature>(std::stoi(ie_config[KEY_BASE][KEY_CAPS_FEATURE]))),
                      static_cast<ImagePreprocessorType>(std::stoi(ie_config[KEY_BASE][KEY_PRE_PROCESSOR_TYPE])));

    ImagePreprocessorType preproc_type =
        static_cast<ImagePreprocessorType>(std::stoi(ie_config[KEY_BASE][KEY_PRE_PROCESSOR_TYPE]));

    std::string requested_preproc_type_str = (gva_base_inference->pre_proc_type && gva_base_inference->pre_proc_type[0])
                                                 ? gva_base_inference->pre_proc_type
                                                 : "auto";

    GST_WARNING_OBJECT(
        gva_base_inference,
        "\n\nElement name: %s || device: %s || selected memory_type: %s || requested preprocessor_type: %s || "
        "selected preprocessor_type: %s\n",
        GST_ELEMENT_NAME(GST_ELEMENT(gva_base_inference)),
        gva_base_inference->device ? gva_base_inference->device : "NULL", MemoryTypeToString(memory_type).c_str(),
        requested_preproc_type_str.c_str(), ImagePreprocessorTypeToString(preproc_type).c_str());

    // Also tell the application, which can't see the selection without debug logging: a backend
    // can fall back silently and still run.
    GstStructure *preproc_structure =
        gst_structure_new("gva-inference-pre-process", "requested", G_TYPE_STRING, requested_preproc_type_str.c_str(),
                          "selected", G_TYPE_STRING, ImagePreprocessorTypeToPropertyValue(preproc_type), "device",
                          G_TYPE_STRING, gva_base_inference->device ? gva_base_inference->device : "", NULL);
    gst_element_post_message(GST_ELEMENT(gva_base_inference),
                             gst_message_new_element(GST_OBJECT(gva_base_inference), preproc_structure));

    dlstreamer::ContextPtr va_dpy;
    if (memory_type == MemoryType::VAAPI || memory_type == MemoryType::DMA_BUFFER) {
        va_dpy = createVaDisplay(gva_base_inference);

        // Modify IE config for surface sharing
        if (static_cast<ImagePreprocessorType>(std::stoi(ie_config[KEY_BASE][KEY_PRE_PROCESSOR_TYPE])) ==
            ImagePreprocessorType::VAAPI_SURFACE_SHARING) {
            // ie_config[KEY_INFERENCE][InferenceEngine::GPUConfigParams::KEY_GPU_NV12_TWO_INPUTS] =
            //    InferenceEngine::PluginConfigParams::YES;
            if (!ie_config[KEY_BASE][KEY_IMAGE_FORMAT].compare("I420")) {
                // I420 source pads are converted internally to NV12 tensors by vaapi-surface-sharing pre-processor
                GVA_INFO("Overwrite input tensor format to NV12");
                ie_config[KEY_BASE][KEY_IMAGE_FORMAT] = "NV12";
            }
        }
    } else if (memory_type == MemoryType::D3D11 || memory_type == MemoryType::D3D12) {
#ifdef _WIN32
        if (memory_type == MemoryType::D3D11) {
            if (canReuseSharedD3D11Ctx(gva_base_inference)) {
                va_dpy = gva_base_inference->priv->d3d11_device;
                GVA_INFO("Using shared D3D11 device (%p) from upstream", static_cast<void *>(va_dpy.get()));
            } else {
                va_dpy = createD3D11Display(gva_base_inference);
                GVA_INFO("Using new D3D11 device (%p)", static_cast<void *>(va_dpy.get()));
            }
        } else {
            if (canReuseSharedD3D12Ctx(gva_base_inference)) {
                va_dpy = gva_base_inference->priv->d3d12_device;
                GVA_INFO("Using shared D3D12 device (%p) from upstream", static_cast<void *>(va_dpy.get()));
            } else {
                va_dpy = createD3D12Display(gva_base_inference);
                GVA_INFO("Using new D3D12 device (%p)", static_cast<void *>(va_dpy.get()));
            }
        }
#else
        va_dpy = gva_base_inference->priv->d3d11_device;
#endif

        // D3D11/D3D12 surface sharing wraps a BGRA/RGBA texture as a single OpenCL buffer
        // tensor and leaves the channel order to OV pre-processing, so the input
        // tensor format must match the model's expected order regardless of the
        // upstream caps (BGR -> BGRA, otherwise RGBA).
        if (preproc_type == ImagePreprocessorType::D3D11_SURFACE_SHARING ||
            preproc_type == ImagePreprocessorType::D3D12_SURFACE_SHARING) {
            auto &model_fmt = ie_config[KEY_BASE][KEY_MODEL_FORMAT];
            if (model_fmt.empty()) {
                model_fmt = "BGR";
                GVA_INFO("Model advertises no channel order in rt_info (no color_space / "
                         "reverse_input_channels); assuming BGR for D3D surface sharing");
            }
            const std::string new_fmt = (model_fmt == "BGR") ? "BGRA" : "RGBA";
            if (ie_config[KEY_BASE][KEY_IMAGE_FORMAT] != new_fmt) {
                GVA_INFO("Override input tensor format to %s for D3D surface sharing", new_fmt.c_str());
                ie_config[KEY_BASE][KEY_IMAGE_FORMAT] = new_fmt;
            }
        }
    }

    // Set affinity mask if specified.
    SetAffinityMask(gva_base_inference->core_pinning_mask);

    auto image_inference = ImageInference::createImageInferenceInstance(
        memory_type, ie_config, allocator.get(), std::bind(&InferenceImpl::InferenceCompletionCallback, this, _1, _2),
        std::bind(&InferenceImpl::PushFramesIfInferenceFailed, this, _1), std::move(va_dpy));
    if (!image_inference)
        throw std::runtime_error("Failed to create inference instance");
    model.inference = image_inference;
    model.name = image_inference->GetModelName();

    // if auto batch size or OpenVINO Automatic Batching was requested, use the actual batch size determined by
    // inference instance
    if (gva_base_inference->batch_size == 0 || gva_base_inference->batch_timeout != DEFAULT_BATCH_TIMEOUT)
        gva_base_inference->batch_size = model.inference->GetBatchSize();

    return model;
}

InferenceImpl::InferenceImpl(GvaBaseInference *gva_base_inference) {
    assert(gva_base_inference != nullptr && "Expected a valid pointer to gva_base_inference");
    if (!gva_base_inference->model) {
        throw std::runtime_error("Model not specified");
    }
    std::string model_file(gva_base_inference->model);

    std::string model_proc;
    if (gva_base_inference->model_proc) {
        model_proc = gva_base_inference->model_proc;
    }

    std::string labels_str;
    if (gva_base_inference->labels) {
        labels_str = gva_base_inference->labels;
    }

    std::string custom_preproc_lib;
    if (gva_base_inference->custom_preproc_lib) {
        custom_preproc_lib = gva_base_inference->custom_preproc_lib;
    }

    allocator = CreateAllocator(gva_base_inference->allocator_name);

    GVA_INFO("Loading model: device=%s, path=%s", std::string(gva_base_inference->device).c_str(), model_file.c_str());
    GVA_INFO("Initial settings: batch_size=%u, batch_timeout=%d, nireq=%u", gva_base_inference->batch_size,
             gva_base_inference->batch_timeout, gva_base_inference->nireq);
    this->model = CreateModel(gva_base_inference, model_file, model_proc, labels_str, custom_preproc_lib);
}

dlstreamer::ContextPtr InferenceImpl::GetDisplay(GvaBaseInference *gva_base_inference) {
#ifdef _WIN32
    if (gva_base_inference->caps_feature == D3D12_MEMORY_CAPS_FEATURE)
        return gva_base_inference->priv->d3d12_device;
    return gva_base_inference->priv->d3d11_device;
#else
    return gva_base_inference->priv->va_display;
#endif
}
void InferenceImpl::SetDisplay(GvaBaseInference *gva_base_inference, const dlstreamer::ContextPtr &display) {
    gva_base_inference->priv->va_display = display;
}

void InferenceImpl::FlushInference() {
    model.inference->Flush();
}

void InferenceImpl::FlushOutputs() {
    PushOutput();
}

// Deliver this element's frames in order from its own streaming thread. A blocked downstream queue parks this thread
// inside gst_pad_push() (no locks held) and the queue wakes it the moment there is room, so there is no polling and
// no other stream of the instance is affected. Stops at the first frame still in inference, unless wait_all: then it
// waits for them (EOS/FLUSH_STOP), bounded so a lost frame cannot hang the event. A frame the completion thread is
// pushing right now is waited for in both cases: downstream of this element is blocked, and continuing would let the
// element's frames pile up behind that push without bound (the completion thread only avoids a push into a `queue`
// it can see is full; any other sink blocks it). Waiting here means that downstream of the element must be able to
// make progress without this streaming thread, as it already had to with a single element (which pushes under the
// lock): a `tee` without queues between this element and a sink that also waits for the other branch would deadlock.
//
// An inference request that never completes (issue #1240: seen on NPU, with no error anywhere) keeps the element's
// oldest frame here and, in order, every later frame of the element, while the stream keeps submitting: each retained
// frame pins a decoded surface and the process grows until the host runs out of memory. Nothing else notices, because
// the other requests of the instance keep completing, so the element is failed from here, with a clear message, once
// its oldest frame has waited for StallMonitor::kTimeout and the backend confirms a request running that long. The
// backend's view keeps two legitimate waits apart from a hang: a region in a batch that is not full yet (no request
// started), and results held behind a push blocked downstream (the request finished, its callback waits for the push;
// ages are counted from the end of such a push). The one-second re-check covers the moment right after a blocked push,
// when the pending callbacks still run.
void InferenceImpl::DrainOutput(GvaBaseInference *element, bool wait_all) {
    std::unique_lock<std::mutex> lock(output_frames_mutex);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    const auto monitor = model.inference ? model.inference->GetStallMonitor() : nullptr;
    const OutputFrame *suspect = nullptr; // the frame found stuck by an earlier pass, and until when to re-check it
    std::chrono::steady_clock::time_point confirm_until;
    for (;;) {
        auto frame = std::find_if(output_frames.begin(), output_frames.end(),
                                  [element](const OutputFrame &f) { return f.filter == element && !f.abandoned; });
        if (frame == output_frames.end())
            return;
        if (frame->inference_count != 0 || frame->pushing) {
            if (!wait_all) {
                if (frame->pushing) {
                    output_frames_cv.wait(lock); // DeliverFrame() notifies once the push is done
                    continue;
                }
                const auto now = std::chrono::steady_clock::now();
                const auto waited =
                    now - std::max(frame->queued_at, monitor ? monitor->BlockedPushEnd() : frame->queued_at);
                const bool stuck =
                    monitor && waited > InferenceBackend::StallMonitor::kTimeout && monitor->RequestStuck();
                if (!stuck)
                    return;
                if (suspect != &*frame) {
                    suspect = &*frame;
                    confirm_until = now + std::chrono::seconds(1);
                }
                if (now < confirm_until) {
                    output_frames_cv.wait_until(lock, confirm_until); // notified often in a busy instance
                    continue;
                }
                // One request of the instance is lost, not the instance: the other streams keep running, so the
                // monitor is not told the instance is stalled (every waiter of the instance would fail at once).
                const auto waiting = std::count_if(frame, output_frames.end(),
                                                   [element](const OutputFrame &f) { return f.filter == element; });
                throw std::runtime_error(
                    "Inference request of element '" + std::string(GST_ELEMENT_NAME(element)) +
                    "' has not completed for " +
                    std::to_string(std::chrono::duration_cast<std::chrono::seconds>(waited).count()) + " s; " +
                    std::to_string(waiting) + " frames of this element are waiting (model instance '" +
                    std::string(element->model_instance_id ? element->model_instance_id : "") +
                    "', stuck inference request)");
            }
            if (output_frames_cv.wait_until(lock, deadline) == std::cv_status::timeout) {
                GVA_WARNING("<%s>: output frames still pending at EOS/flush", GST_ELEMENT_NAME(element));
                return;
            }
            continue;
        }
        RecordClassificationHistory(*frame);
        DeliverFrame(lock, frame);
    }
}

// Called when the element stops. Its frames that are complete are dropped (nothing may push to a stopped element);
// those whose inference request has not completed stay queued, marked abandoned, so that the request's completion
// can still write to their buffer: they are dropped once it completes, and until then they are kept out of the
// element's order, so that the element can start again on the same (shared) instance. A request that never completes
// leaves its frame behind for the lifetime of the instance.
void InferenceImpl::ReleaseElementFrames(GvaBaseInference *element) {
    std::unique_lock<std::mutex> lock(output_frames_mutex);
    size_t dropped = 0, abandoned = 0;
    for (auto frame = output_frames.begin(); frame != output_frames.end();) {
        if (frame->filter != element) {
            ++frame;
            continue;
        }
        if (frame->pushing) { // the completion thread erases it when its push returns (FLUSHING, pad deactivated)
            output_frames_cv.wait(lock);
            frame = output_frames.begin();
            continue;
        }
        if (frame->inference_count != 0) {
            if (!frame->abandoned) { // already abandoned at an earlier stop of the same element
                frame->abandoned = true;
                ++abandoned_frames;
                ++abandoned;
            }
            ++frame;
            continue;
        }
        gst_buffer_unref(frame->buffer);
        frame = output_frames.erase(frame);
        ++dropped;
    }
    if (dropped || abandoned)
        GVA_INFO("<%s>: stopped with %zu complete frame(s) dropped and %zu frame(s) still in inference left behind",
                 GST_ELEMENT_NAME(element), dropped, abandoned);
    output_frames_cv.notify_all();
}

void InferenceImpl::UpdateObjectClasses(const gchar *obj_classes_str) {
    // Lock mutex to avoid data race in case of shared inference instance in multichannel mode
    std::unique_lock<FairMutex> lock(_mutex);

    if (obj_classes_str && obj_classes_str[0])
        object_classes = Utils::splitString(obj_classes_str, ',');
    else
        object_classes.clear();
}

void InferenceImpl::UpdateModelReshapeInfo(GvaBaseInference *gva_base_inference) {
    try {
        if (gva_base_inference->reshape)
            return;

        if (gva_base_inference->reshape_width || gva_base_inference->reshape_height) {
            GVA_WARNING("reshape switched to TRUE because reshape-width (%u) or reshape-height (%u) is non-zero",
                        gva_base_inference->reshape_width, gva_base_inference->reshape_height);
            gva_base_inference->reshape = true;
            return;
        }

        if (gva_base_inference->batch_size > 1 && gva_base_inference->batch_timeout == -1) {
            GVA_WARNING("reshape switched to TRUE because batch-size (%u) is greater than one",
                        gva_base_inference->batch_size);
            gva_base_inference->reshape = true;
            return;
        }
    } catch (const std::exception &e) {
        std::throw_with_nested(std::runtime_error("Failed to update reshape"));
    }
}

bool InferenceImpl::FilterObjectClass(GstVideoRegionOfInterestMeta *roi) const {
    if (object_classes.empty())
        return true;
    auto compare_quark_string = [roi](const std::string &str) {
        const gchar *roi_type = roi->roi_type ? g_quark_to_string(roi->roi_type) : "";
        return (strcmp(roi_type, str.c_str()) == 0);
    };
    return std::find_if(object_classes.cbegin(), object_classes.cend(), compare_quark_string) != object_classes.cend();
}

bool InferenceImpl::FilterObjectClass(GstAnalyticsODMtd roi) const {
    if (object_classes.empty())
        return true;
    auto compare_quark_string = [roi](const std::string &str) {
        GQuark label_quark = gst_analytics_od_mtd_get_obj_type(const_cast<GstAnalyticsODMtd *>(&roi));
        const gchar *roi_type = label_quark ? g_quark_to_string(label_quark) : "";
        return (strcmp(roi_type, str.c_str()) == 0);
    };
    return std::find_if(object_classes.cbegin(), object_classes.cend(), compare_quark_string) != object_classes.cend();
}

bool InferenceImpl::FilterObjectClass(const std::string &object_class) const {
    if (object_classes.empty())
        return true;
    return std::find(object_classes.cbegin(), object_classes.cend(), object_class) != object_classes.cend();
}

InferenceImpl::~InferenceImpl() {
    // The backend goes first: closing it waits for its requests (bounded) and detaches their callbacks, so nothing can
    // reach output_frames afterwards. Then the buffers of the frames left behind (abandoned, or never delivered).
    model.inference.reset();
    for (auto &frame : output_frames)
        gst_buffer_unref(frame.buffer);
    output_frames.clear();
    for (auto proc : model.output_processor_info)
        gst_structure_free(proc.second);
}

bool InferenceImpl::IsRoiSizeValid(const GstVideoRegionOfInterestMeta *roi_meta) {
    return roi_meta->w > 1 && roi_meta->h > 1;
}

bool InferenceImpl::IsRoiSizeValid(const GstAnalyticsODMtd roi_meta) {
    gint x, y, w, h;
    if (!gst_analytics_od_mtd_get_location(const_cast<GstAnalyticsODMtd *>(&roi_meta), &x, &y, &w, &h, nullptr)) {
        throw std::runtime_error("Failed to get location of od meta");
    }

    return w > 1 && h > 1;
}

/**
 * Pins current thread to the CPU core set as specified by affinity mask.
 */
#ifndef _WIN32
void InferenceImpl::SetAffinityMask(const cpu_set_t &mask) {
    if (CPU_COUNT(&mask) > 0) {
        GVA_INFO("Setting CPU affinity mask (%d cores set)\n", CPU_COUNT(&mask));

        // Build hex string from cpu_set_t using CPU_ISSET
        {
            unsigned long long low_bits = 0;
            for (int i = 0; i < 64 && i < CPU_SETSIZE; ++i) {
                if (CPU_ISSET(i, &mask))
                    low_bits |= (1ULL << i);
            }
            GVA_INFO("Setting CPU affinity mask: 0x%llx\n", low_bits);
        }

        pthread_t current_thread = pthread_self(); // Get current thread handle
        int result = pthread_setaffinity_np(current_thread, sizeof(cpu_set_t), &mask);

        if (result != 0) {
            GVA_ERROR("Error pinning thread: (%d)\n", result);
        }
    }
}
#else
void InferenceImpl::SetAffinityMask(const WinCorePinningMask &mask) {
    bool has_cores = false;
    for (WORD g = 0; g < mask.num_groups && !has_cores; ++g)
        has_cores = mask.group_mask[g] != 0;

    if (has_cores) {
        // A thread can only belong to one processor group at a time.
        // Find the first group with cores set and pin to it.
        HANDLE thread = GetCurrentThread();
        bool pinned = false;

        for (WORD g = 0; g < mask.num_groups; ++g) {
            if (mask.group_mask[g] != 0) {
                GROUP_AFFINITY group_affinity = {};
                group_affinity.Group = g;
                group_affinity.Mask = mask.group_mask[g];

                GVA_INFO("Setting CPU affinity to group %u, mask 0x%llx\n", g, (unsigned long long)mask.group_mask[g]);

                if (!SetThreadGroupAffinity(thread, &group_affinity, NULL)) {
                    GVA_ERROR("Error pinning thread to group %u: (%lu)\n", g, GetLastError());
                } else {
                    pinned = true;
                }
                break; // Thread can only be in one group
            }
        }

        if (!pinned) {
            GVA_WARNING("No cores set in affinity mask, thread affinity not changed\n");
        }
    }
}
#endif

/**
 * Pushes every completed frame, in per-element order. Called on the completion thread. When the instance is shared,
 * a frame whose downstream queue is (about to be) full is left for the element's streaming thread (DrainOutput)
 * instead - a blocked push would pin an infer request of the shared pool to one slow stream - and
 * output_frames_mutex is released around each push so other elements' completions never wait on a push.
 * With a single element nothing else can use that request, so the push simply blocks here with the lock held, as
 * before the shared-instance rework: releasing the lock only lets the streaming thread race the completion thread
 * for output_frames_mutex, which measured 5-7% lower throughput on GPU detection + GPU classification.
 * That lock-held push is only safe because IsShared() already counts every started element of the instance id
 * (see countElementsWithIdUnlocked): a second element attaching while this thread blocks on a prerolling queue
 * would wait for output_frames_mutex in DrainOutput() and the pipeline could never leave PAUSED.
 */
void InferenceImpl::PushOutput() {
    ITT_TASK(__FUNCTION__);
    std::unique_lock<std::mutex> guard(output_frames_mutex);
    const bool shared = IsShared();

    // track output queues that are full
    std::map<std::string, bool> output_full;
    // elements with an earlier frame not yet completed or still being pushed: later frames wait to keep order
    std::set<GvaBaseInference *> elements_pending;

    auto frame = output_frames.begin();
    while (frame != output_frames.end()) {
        if ((*frame).abandoned) { // its element stopped: dropped once its request has completed, never pushed
            if ((*frame).inference_count == 0) {
                gst_buffer_unref((*frame).buffer);
                frame = output_frames.erase(frame);
                --abandoned_frames;
                output_frames_cv.notify_all();
            } else {
                frame++;
            }
            continue;
        }
        if ((*frame).inference_count != 0 || (*frame).pushing) {
            elements_pending.insert((*frame).filter);
            frame++;
            continue;
        }
        if (elements_pending.count((*frame).filter)) {
            frame++;
            continue;
        }

        // 'output_frames' queue can be shared across streams and it is subject to HOL blocking
        // do not send frame to a blocked output, but check if there frames ready to non-blocked outputs
        GstObject *src = &(*frame).filter->base_transform.element.object;
        if (shared && (output_full[src->name] || CheckSrcPadBlocked(src))) {
            output_full[src->name] = true;
            frame++; // output blocked, try next frame
            continue;
        }
        RecordClassificationHistory(*frame);
        if (!shared) {
            PushBufferToSrcPad(*frame);
            frame = output_frames.erase(frame);
            output_frames_cv.notify_all();
            continue;
        }
        frame = DeliverFrame(guard, frame);
    }
}

void InferenceImpl::RecordClassificationHistory(const OutputFrame &frame) {
    for (const std::shared_ptr<InferenceFrame> &inference_roi : frame.inference_rois) {
        try {
            gint meta_id = 0;
            if (inference_roi->roi.id >= 0) {
                GMutexLockGuard guard(&inference_roi->gva_base_inference->meta_mutex);
                GstAnalyticsRelationMeta *relation_meta = gst_buffer_get_analytics_relation_meta(inference_roi->buffer);
                if (!relation_meta) {
                    throw std::runtime_error("Failed to find relation meta");
                }

                GstAnalyticsODMtd od_mtd;
                if (!gst_analytics_relation_meta_get_od_mtd(relation_meta, inference_roi->roi.id, &od_mtd)) {
                    throw std::runtime_error("Failed to find od metadata");
                }

                if (!post_processing::sameRegion(&od_mtd, &inference_roi->roi)) {
                    throw std::runtime_error("Roi and od meta are not the same region");
                }

                get_od_id(od_mtd, &meta_id);
            }

            for (const GstStructure *roi_classification : inference_roi->roi_classifications) {
                UpdateClassificationHistory(meta_id, frame.filter, roi_classification);
            }
        } catch (const std::exception &e) {
            // Called from the inference completion callback too, where an exception is only logged: the frame would
            // then never be delivered and hold back every later frame of its element (issue #1240). Deliver it
            // without the classification history update for this region instead; on the bus, rate-limited.
            const unsigned count = ++history_failures;
            if (count <= 10 || count % 1000 == 0) {
                GST_ELEMENT_WARNING(frame.filter, STREAM, FAILED,
                                    ("The classification history of a region could not be updated; the frame is "
                                     "delivered without it"),
                                    ("region %d of frame %" GST_TIME_FORMAT
                                     ", %u such region(s) of model instance '%s' "
                                     "so far: %s",
                                     inference_roi->roi.id, GST_TIME_ARGS(GST_BUFFER_PTS(frame.buffer)), count,
                                     frame.filter->model_instance_id ? frame.filter->model_instance_id : "", e.what()));
            }
        }
    }
}

/**
 * Batches are filled across frames: a batch starts once batch-size images are submitted. Until then the frames of its
 * images wait in 'output_frames', and so does every later frame, because frames leave in order. Each holds its buffer,
 * with VA memory a surface that the decoder's pool replaces with a new one. With inference on ROIs, frames without
 * ROIs add no images, so where ROIs are sparse, the wait and the number of waiting frames have no limit.
 * This starts the partly filled batch once batch-size frames that run inference on ROIs have arrived since it took its
 * first image. Full-frame inference does not need it: each frame adds an image, so a batch fills after batch-size
 * frames. Called with _mutex held, for each frame that runs inference on ROIs, before its images are submitted.
 */
void InferenceImpl::StartStalePartialBatch() {
    const uint64_t batch_id = model.inference->GetPartialBatchId();
    if (batch_id == 0 || batch_id != partial_batch_id) {
        // No partly filled batch, or a new one. With asynchronous pre-processing (VA), images reach the batch a little
        // later than their frames arrive here, so the age is counted from when the batch is first seen, not opened.
        partial_batch_id = batch_id;
        partial_batch_age = 0;
        return;
    }
    if (++partial_batch_age < model.inference->GetBatchSize())
        return;
    GVA_DEBUG("Starting a partly filled batch of model %s: %zu frames arrived without filling it", model.name.c_str(),
              partial_batch_age);
    model.inference->StartPartialBatch(batch_id);
    partial_batch_id = 0;
    partial_batch_age = 0;
}

/**
 * Starts the partly filled batch, if any. Called with _mutex held, before waiting for frames to leave: they may wait
 * for a batch that only later frames would fill.
 */
void InferenceImpl::StartPartialBatch() {
    const uint64_t batch_id = model.inference->GetPartialBatchId();
    if (batch_id != 0) {
        GVA_DEBUG("Starting a partly filled batch of model %s: frames must leave first", model.name.c_str());
        model.inference->StartPartialBatch(batch_id);
    }
    partial_batch_id = 0;
    partial_batch_age = 0;
}

// Pushes `frame` with output_frames_mutex released (gst_pad_push may block) and erases it afterwards. The `pushing`
// flag keeps every other thread from touching or reordering around it; std::list iterators stay valid meanwhile.
std::list<InferenceImpl::OutputFrame>::iterator InferenceImpl::DeliverFrame(std::unique_lock<std::mutex> &lock,
                                                                            std::list<OutputFrame>::iterator frame) {
    frame->pushing = true;
    OutputFrame to_push = *frame;
    lock.unlock();
    PushBufferToSrcPad(to_push);
    lock.lock();
    auto next = output_frames.erase(frame);
    output_frames_cv.notify_all();
    return next;
}

bool InferenceImpl::CheckSrcPadBlocked(GstObject *src) {
    bool blocked = false;

    // store peer pad to properly unref it
    GstPad *peer_pad = gst_pad_get_peer(GST_BASE_TRANSFORM_SRC_PAD(src));
    if (peer_pad == nullptr)
        return false;

    GstObject *dst = gst_pad_get_parent(peer_pad);
    gst_object_unref(peer_pad); // release peer pad ref

    if (dst == nullptr)
        return false;

    // validate dst is actually a GstElement before casting
    if (!GST_IS_ELEMENT(dst)) {
        GST_WARNING_OBJECT(src, "Downstream parent is not a GstElement");
        gst_object_unref(dst);
        return false;
    }

    // use factory name for precise queue detection
    // Handles auto-named instances: queue0, queue1, etc.
    GstElementFactory *factory = gst_element_get_factory(GST_ELEMENT(dst));
    const gchar *factory_name = factory ? gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory)) : nullptr;

    if (factory_name && strcmp(factory_name, "queue") == 0) {
        guint buf_cnt = 0, max_buf = 0, bytes = 0, max_bytes = 0;
        guint64 time = 0, max_time = 0;
        g_object_get(dst, "current-level-buffers", &buf_cnt, "max-size-buffers", &max_buf, "current-level-bytes",
                     &bytes, "max-size-bytes", &max_bytes, "current-level-time", &time, "max-size-time", &max_time,
                     NULL);

        // The queue blocks its sink pad when one more buffer would exceed any of its limits. A blocked
        // gst_pad_push from the completion thread would delay every completion of this instance, so the
        // completion thread skips such a frame and the stream's own thread delivers it (DrainOutput),
        // blocking only itself. Per-buffer size/duration are estimated from the queue's current contents.
        if (buf_cnt > 0) {
            const guint avg_bytes = bytes / buf_cnt;
            const guint64 avg_time = time / buf_cnt;
            if ((max_buf > 0 && buf_cnt + 1 >= max_buf) || (max_bytes > 0 && bytes + avg_bytes > max_bytes) ||
                (max_time > 0 && time + avg_time > max_time)) {
                blocked = true;
            }
        }
    }

    gst_object_unref(dst);
    return blocked;
}

void InferenceImpl::PushBufferToSrcPad(OutputFrame &output_frame) {
    GstBuffer *buffer = output_frame.buffer;

    if (check_gva_base_inference_stopped(output_frame.filter)) {
        gst_buffer_unref(buffer); // nothing may be pushed to a stopped element: the frame is dropped
        return;
    }
    // A push may block for as long as downstream wants (a sink in PAUSED, an appsink nobody reads); the backend
    // must not take the requests held meanwhile for a hang.
    auto monitor = model.inference ? model.inference->GetStallMonitor() : nullptr;
    const auto began = monitor ? monitor->PushBegin() : InferenceBackend::StallMonitor::TimePoint{};
    GstFlowReturn ret = gst_pad_push(GST_BASE_TRANSFORM_SRC_PAD(output_frame.filter), buffer);
    if (monitor)
        monitor->PushEnd(began);
    if (ret != GST_FLOW_OK) {
        GVA_WARNING("Inference gst_pad_push returned status: %d", ret);
    }
}

std::shared_ptr<InferenceImpl::InferenceResult>
InferenceImpl::MakeInferenceResult(GvaBaseInference *gva_base_inference, Model &model,
                                   GstVideoRegionOfInterestMeta *meta, std::shared_ptr<InferenceBackend::Image> &image,
                                   GstBuffer *buffer) {
    auto result = std::make_shared<InferenceResult>();
    /* expect that std::make_shared must throw instead of returning nullptr */
    assert(result.get() != nullptr && "Expected a valid InferenceResult");

    result->inference_frame = std::make_shared<InferenceFrame>();
    /* expect that std::make_shared must throw instead of returning nullptr */
    assert(result->inference_frame.get() != nullptr && "Expected a valid InferenceFrame");

    result->inference_frame->buffer = buffer;
    result->inference_frame->roi = *meta;
    result->inference_frame->gva_base_inference = gva_base_inference;
    if (gva_base_inference->info)
        result->inference_frame->info = gst_video_info_copy(gva_base_inference->info);

    result->model = &model;
    result->image = image;
    return result;
}

GstFlowReturn InferenceImpl::SubmitImages(GvaBaseInference *gva_base_inference,
                                          const std::vector<GstVideoRegionOfInterestMeta> &metas, GstBuffer *buffer) {
    ITT_TASK(__FUNCTION__);
    // Regions handed to the backend or accounted as skipped. The caller has already queued the frame with a count of
    // metas.size(), so on failure the remaining regions are taken off that count: otherwise the frame would wait for
    // them forever and hold back every later frame of the element.
    size_t accounted = 0;
    try {
        if (!gva_base_inference)
            throw std::invalid_argument("GvaBaseInference is null");
        if (!gva_base_inference->priv)
            throw std::invalid_argument("GvaBaseInference priv is null");
        if (!gva_base_inference->priv->buffer_mapper)
            throw std::invalid_argument("Mapper is null");
        if (!buffer)
            throw std::invalid_argument("GstBuffer is null");

        auto &buf_mapper = *gva_base_inference->priv->buffer_mapper;
        assert(buf_mapper.memoryType() == GetInferenceMemoryType() && "Mapper mem type =/= inference mem type");

        /* we invoke CreateImage::gva_buffer_map::gst_video_frame_map with
         * GST_VIDEO_FRAME_MAP_FLAG_NO_REF to avoid refcount increase.
         * CreateImage::gva_buffer_unmap::gst_video_frame_unmap also will not decrease refcount.
         */
        InferenceBackend::ImagePtr image = buf_mapper.map(buffer, GstMapFlags(GST_MAP_READ | GST_MAP_FLAG_LAST));

        if (!image)
            throw std::invalid_argument("image is null");

        size_t i = 0;
        const auto execution_region = gva_base_inference->effective_inference_region;
        // All regions of a frame share its decoded surface: a sync failure is counted once per frame, not per region.
        bool frame_sync_failed = false;
        for (auto meta : metas) {
            // Null check for Coverity; a throw (not a break) keeps the remaining regions accounted below.
            if (!image)
                throw std::logic_error("image released before the last region");

            ApplyImageBoundaries(image, &meta, execution_region, buffer);
            auto result = MakeInferenceResult(gva_base_inference, model, &meta, image, buffer);
            // Because image is a shared pointer with custom deleter which performs buffer unmapping
            // we need to manually reset it after we passed it to the last InferenceResult
            // Otherwise it may try to unmap buffer which is already pushed to downstream
            // if completion callback is called before we exit this scope
            if (++i == metas.size())
                image.reset();
            // The backend takes over the result (and with it the image); only the frame is needed in case of a failure.
            auto inference_frame = result->inference_frame;
            if (frame_sync_failed) {
                // The regions of a frame share its surface: once its sync failed, the remaining regions are accounted
                // without syncing it again (under the instance lock). The image goes first, as after a failed submit.
                result.reset();
                UpdateOutputFrames(inference_frame);
                ++accounted;
                continue;
            }
            std::map<std::string, InferenceBackend::InputLayerDesc::Ptr> input_preprocessors;
            if (!model.input_processor_info.empty() && gva_base_inference->input_prerocessors_factory)
                input_preprocessors =
                    gva_base_inference->input_prerocessors_factory(model.inference, model.input_processor_info, &meta);
            // An exception from SubmitImage means the backend did not take the region.
            try {
                model.inference->SubmitImage(std::move(result), input_preprocessors);
            } catch (const InferenceBackend::FrameSyncError &e) {
                // Issue #1240: under multi-stream load the decoder flags a frame about once an hour (sts=23), and right
                // after another GPU client died the sync can fail for a second or two (sts=1); the frames that follow
                // (into the same surface too) are fine. Pass this frame on without inference results instead of
                // stopping every stream of the process. A device that does not recover keeps failing on every frame:
                // fail the element then, so that a wedged device is still reported quickly.
                frame_sync_failed = true;
                auto &priv = *gva_base_inference->priv;
                const unsigned in_a_row = ++priv.consecutive_frame_sync_failures;
                if (in_a_row >= kMaxConsecutiveFrameSyncFailures) {
                    throw std::runtime_error(std::to_string(in_a_row) +
                                             " consecutive frames could not be synchronised, the device is not "
                                             "recovering (last failure: " +
                                             e.what() + ")");
                }
                // On the bus so that it is visible without GST_DEBUG; rate-limited in case a stream delivers nothing
                // but such frames.
                const unsigned count = ++priv.frame_sync_failures;
                if (count <= 10 || count % 1000 == 0) {
                    GST_ELEMENT_WARNING(
                        gva_base_inference, STREAM, DECODE,
                        ("Skipping inference on a frame whose decoded surface could not be synchronised (VA status %d)",
                         e.status()),
                        ("frame %u skipped by this element, %u in a row: %s", count, in_a_row, e.what()));
                }
                GVA_WARNING("Skipping inference on a frame whose decoded surface could not be synchronised (VA "
                            "status %d, frame %u skipped by this element, %u in a row): %s",
                            e.status(), count, in_a_row, e.what());
                // Account the region like a failed inference. The frame is delivered without results, in order, by
                // the completion thread or by DrainOutput() on this element's next frame: no push is made here, under
                // the instance lock.
                UpdateOutputFrames(inference_frame);
            }
            ++accounted;
        }
        if (!frame_sync_failed)
            gva_base_inference->priv->consecutive_frame_sync_failures = 0;
    } catch (const std::exception &e) {
        DiscardRegions(gva_base_inference, buffer, metas.size() - accounted);
        std::throw_with_nested(std::runtime_error("Failed to submit images to inference"));
    }

    // return FLOW_DROPPED as we push buffers from separate thread
    return GST_BASE_TRANSFORM_FLOW_DROPPED;
}

const InferenceImpl::Model &InferenceImpl::GetModel() const {
    return model;
}

GstFlowReturn InferenceImpl::TransformFrameIp(GvaBaseInference *gva_base_inference, GstBuffer *buffer) {
    ITT_TASK(__FUNCTION__);
    // Completed frames of this element that the completion thread could not push (output blocked) are delivered
    // by this thread, before it takes the instance mutex: a paced sink then throttles only its own stream.
    DrainOutput(gva_base_inference);
    std::unique_lock<FairMutex> lock(_mutex);

    assert(gva_base_inference != nullptr && "Expected a valid pointer to gva_base_inference");
    assert(gva_base_inference->info != nullptr && "Expected a valid pointer to GstVideoInfo");
    assert(buffer != nullptr && "Expected a valid pointer to GstBuffer");

    // Shallow copy input buffer instead of increasing ref count
    buffer = gst_buffer_copy(buffer);
    // Unref buffer automatically on early exit
    auto buf_guard = makeScopeGuard([buffer] { gst_buffer_unref(buffer); });

    // inference-interval can be changed while running: read it once, so the whole frame is handled with one value
    GST_OBJECT_LOCK(gva_base_inference);
    const guint inference_interval = gva_base_inference->inference_interval;
    GST_OBJECT_UNLOCK(gva_base_inference);

    InferenceStatus status = INFERENCE_EXECUTED;
    {
        ITT_TASK("InferenceImpl::TransformFrameIp check_skip");
        if (++gva_base_inference->num_skipped_frames < inference_interval) {
            status = INFERENCE_SKIPPED_PER_PROPERTY;
        }
        if (gva_base_inference->no_block) {
            if (model.inference->IsQueueFull()) {
                status = INFERENCE_SKIPPED_NO_BLOCK;
            }
        }
        if (status == INFERENCE_EXECUTED) {
            gva_base_inference->num_skipped_frames = 0;
        }
    }

    /* Collect all ROI metas into std::vector */
    std::vector<GstVideoRegionOfInterestMeta> metas;
    GstVideoRegionOfInterestMeta full_frame_meta;
    {
        ITT_TASK("InferenceImpl::TransformFrameIp collectROIMetas");
        switch (gva_base_inference->effective_inference_region) {
        case ROI_LIST: {
            /* iterates through buffer's meta and pushes it in vector if inference needed. */
            gpointer state = NULL;
            GstVideoRegionOfInterestMeta *meta = NULL;
            while ((meta = GST_VIDEO_REGION_OF_INTEREST_META_ITERATE(buffer, &state))) {
                if (!gva_base_inference->is_roi_inference_needed ||
                    gva_base_inference->is_roi_inference_needed(gva_base_inference, gva_base_inference->frame_num,
                                                                buffer, meta)) {
                    metas.push_back(*meta);
                }
            }

            break;
        }
        case FULL_FRAME: {
            /* pushes single meta in vector if full-frame inference is invoked. */
            full_frame_meta = GstVideoRegionOfInterestMeta();
            full_frame_meta.x = 0;
            full_frame_meta.y = 0;
            full_frame_meta.w = gva_base_inference->info->width;
            full_frame_meta.h = gva_base_inference->info->height;
            full_frame_meta.id = -1;
            if (IsRoiSizeValid(&full_frame_meta))
                metas.push_back(full_frame_meta);
            break;
        }
        default:
            throw std::logic_error("Unsupported inference region type");
        }
    }

    if (status == INFERENCE_EXECUTED && gva_base_inference->effective_inference_region == ROI_LIST)
        StartStalePartialBatch();

    // count number ROIs to run inference on
    size_t inference_count = (status == INFERENCE_EXECUTED) ? metas.size() : 0;
    gva_base_inference->frame_num++;
    if (gva_base_inference->frame_num == G_MAXUINT64) {
        GVA_WARNING("The frame counter value limit has been reached. This value will be reset.");
    }

    // push into output_frames queue
    {
        ITT_TASK("InferenceImpl::TransformFrameIp pushIntoOutputFramesQueue");
        std::unique_lock output_lock(output_frames_mutex);

        // Backpressure comes from DrainOutput() above: this thread blocks there until its completed frames fit
        // downstream, so the frames of one element in output_frames are bounded by the requests in flight.

        // schedule frames according to their presentation time
        if (!strcmp(gva_base_inference->scheduling_policy, "latency")) {
            // find latest presentation timestamp in buffered frames
            GstClockTime latest_pts = 0;
            for (const auto &output_frame : output_frames)
                if ((output_frame.buffer->pts != GST_CLOCK_TIME_NONE) && (output_frame.buffer->pts > latest_pts))
                    latest_pts = output_frame.buffer->pts;

            // pause if total number of buffered frames exceeds max number of frames in flight,
            // and frame presentation time is later than ones already queued
            size_t queued = SIZE_MAX;
            while ((buffer->pts > latest_pts) &&
                   (output_frames.size() >
                    model.inference->GetNireq() * model.inference->GetBatchSize() * inference_interval)) {
                // If no frame left during the last round, the queued frames wait for a batch that only this frame and
                // later ones would fill: start it. Again in later rounds, as asynchronous pre-processing (VA) can
                // still add images of queued frames to a new batch.
                const bool stalled = output_frames.size() >= queued;
                queued = output_frames.size();
                output_lock.unlock();
                if (stalled)
                    StartPartialBatch();
                lock.unlock();
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                lock.lock();
                output_lock.lock();
                for (const auto &output_frame : output_frames)
                    if ((output_frame.buffer->pts != GST_CLOCK_TIME_NONE) && (output_frame.buffer->pts > latest_pts))
                        latest_pts = output_frame.buffer->pts;
            }
        }

        if (!inference_count && output_frames.empty()) {
            // If we don't need to run inference and there are no frames queued for inference then finish transform
            return GST_FLOW_OK;
        }

        InferenceImpl::OutputFrame output_frame = {
            .buffer = buffer, .inference_count = inference_count, .filter = gva_base_inference, .inference_rois = {}};
        output_frames.push_back(output_frame);

        // No need to unref buffer copy further
        buf_guard.disable();

        if (!inference_count) {
            return GST_BASE_TRANSFORM_FLOW_DROPPED;
        }
    }

    return SubmitImages(gva_base_inference, metas, buffer);
}

/**
 * Accounts for frames whose inference failed like completed ones, just without results: each ROI
 * decrements its buffer's pending inference count and buffers are pushed in order once all their
 * ROIs are done. Pushing the buffer right away would hand it downstream while other ROIs of the
 * same buffer are still being submitted or inferred.
 *
 * @param[in] frames - frames for which inference failed
 */
void InferenceImpl::PushFramesIfInferenceFailed(
    std::vector<std::shared_ptr<InferenceBackend::ImageInference::IFrameBase>> frames) {
    std::vector<GvaBaseInference *> elements;
    unsigned reported = 0;
    for (auto &frame : frames) {
        auto inference_result = std::dynamic_pointer_cast<InferenceResult>(frame);
        /* InferenceResult is inherited from IFrameBase */
        assert(inference_result.get() != nullptr && "Expected a valid InferenceResult");

        std::shared_ptr<InferenceFrame> inference_roi = inference_result->inference_frame;
        inference_result->image.reset(); // deleter will to not make buffer_unref, see 'SubmitImages' method
        if (AccountAbandonedRegion(inference_roi->buffer))
            continue; // the element may be gone: nothing of it may be touched, nothing is reported for it
        if (std::find(elements.begin(), elements.end(), inference_roi->gva_base_inference) == elements.end())
            elements.push_back(inference_roi->gva_base_inference);
        UpdateOutputFrames(inference_roi);
        ++reported;
    }
    // On the bus, so that it is visible without GST_DEBUG; rate-limited in case a whole stream fails
    const unsigned count = failed_frames += reported;
    if (count <= 10 || count % 1000 < reported) {
        for (GvaBaseInference *element : elements) {
            GST_ELEMENT_WARNING(element, STREAM, FAILED,
                                ("Inference of a frame failed; the frame is passed on without inference results"),
                                ("%u frame(s) of model instance '%s' failed so far, see the GVA_common debug log for "
                                 "the reason",
                                 count, element->model_instance_id ? element->model_instance_id : ""));
        }
    }
    PushOutput();
}

/**
 * Updates buffer pointers for corresponding to 'inference_roi' output_frame, decreases it's inference_count.
 * May affect buffer if it's not writable.
 * Acquires output_frames_mutex with std::lock_guard.
 *
 * @param[in] inference_roi - InferenceFrame to provide buffer's and inference element's info
 */
void InferenceImpl::UpdateOutputFrames(std::shared_ptr<InferenceFrame> &inference_roi) {
    assert(inference_roi && "Inference frame is null");
    std::lock_guard<std::mutex> guard(output_frames_mutex);

    /* we must iterate through std::list because it has no lookup operations */
    for (auto &output_frame : output_frames) {
        if (output_frame.buffer != inference_roi->buffer)
            continue;
        // Two entries can refer to the same buffer address: a frame whose regions are all done is pushed with the lock
        // released, downstream may have freed its buffer already, and a newer frame of the element can have been
        // allocated at the same address and queued behind it. The region belongs to the entry that still has regions
        // outstanding. (Each element queues its own copy of the buffer, so entries of different elements never share
        // an address while both are alive.)
        if (output_frame.inference_count == 0)
            continue;
        output_frame.inference_rois.push_back(inference_roi);
        --output_frame.inference_count;
        break;
    }
    output_frames_cv.notify_all();
}

// A region of a frame its element abandoned when it stopped (see ReleaseElementFrames): the element may have been
// destroyed since, so only the buffer identifies the frame and nothing of the element is used. Takes the region off
// the frame's count; PushOutput() drops the frame once the count reaches zero. Returns false for a live frame.
// Called before the element is touched, so it must not miss a frame abandoned by a stop() that is under way: stop()
// abandons the frames before it waits for the requests in flight, and a completion that read the counter before that
// is one of the callbacks the wait does not give up on.
bool InferenceImpl::AccountAbandonedRegion(GstBuffer *buffer) {
    if (abandoned_frames == 0) // no lock on the common path: with a non-shared instance the pushes hold it
        return false;
    std::lock_guard<std::mutex> guard(output_frames_mutex);
    auto frame = std::find_if(output_frames.begin(), output_frames.end(),
                              [buffer](const OutputFrame &f) { return f.buffer == buffer && f.abandoned; });
    if (frame == output_frames.end())
        return false;
    if (frame->inference_count != 0)
        --frame->inference_count;
    output_frames_cv.notify_all();
    return true;
}

// Takes `count` regions that never reached the backend off the frame's count, so that the frame is delivered (without
// their results) once the regions that are in flight complete. As in UpdateOutputFrames(), an entry whose count is
// already zero is skipped (a frame being pushed whose address a newer frame may have taken over); the frame looked for
// here still has at least `count` regions outstanding.
void InferenceImpl::DiscardRegions(GvaBaseInference *element, GstBuffer *buffer, uint64_t count) {
    if (count == 0)
        return;
    std::lock_guard<std::mutex> guard(output_frames_mutex);
    for (auto &output_frame : output_frames) {
        if (output_frame.buffer != buffer || output_frame.filter != element || output_frame.inference_count == 0)
            continue;
        if (count > output_frame.inference_count) {
            GVA_WARNING("<%s>: %" G_GUINT64_FORMAT " regions to discard, but the frame has only %" G_GUINT64_FORMAT
                        " outstanding",
                        GST_ELEMENT_NAME(element), count, output_frame.inference_count);
            count = output_frame.inference_count;
        }
        output_frame.inference_count -= count;
        break;
    }
    output_frames_cv.notify_all();
}

namespace {
// The frames of an inference request can belong to different elements when elements share a model. Each element has
// its own post-processor, and they differ in the confidence threshold the user can set per element. Frames whose
// post-processors give the same results are converted together, in one pass (nearly always the case); otherwise there
// is one pass over the same inference output per group, limited to the frames of the group.
PostProcessorExitStatus PostProcessFrames(const std::map<std::string, InferenceBackend::OutputBlob::Ptr> &blobs,
                                          std::vector<std::shared_ptr<InferenceFrame>> &frames) {
    std::vector<std::shared_ptr<PostProcessor>> groups;
    std::vector<std::vector<bool>> active; // for each group, the frames it processes
    for (size_t i = 0; i < frames.size(); ++i) {
        // a snapshot, so the post-processor stays alive until the frames are done even if the element replaces it
        auto post_proc = gva_base_inference_get_post_processor(frames[i]->gva_base_inference);
        if (!post_proc)
            continue;
        size_t group = 0;
        while (group < groups.size() && !groups[group]->has_same_settings_as(*post_proc))
            ++group;
        if (group == groups.size()) {
            groups.push_back(std::move(post_proc));
            active.emplace_back(frames.size());
        }
        active[group][i] = true;
    }

    PostProcessorExitStatus status = PostProcessorExitStatus::SUCCESS;
    for (size_t group = 0; group < groups.size(); ++group)
        if (groups[group]->process(blobs, frames, std::move(active[group])) == PostProcessorExitStatus::FAIL)
            status = PostProcessorExitStatus::FAIL;
    return status;
}
} // namespace

/**
 * Callback called when the inference request is completed. Updates output_frames and invokes post-processing for
 * corresponding inference element then makes gst_pad_push to send buffer further down the pipeline.
 * Nullifies shared_ptr for InferenceBackend::Image created during 'SubmitImages'.
 *
 * @param[in] blobs - the resulting blobs obtained after executing inference
 * @param[in] frames - frames for which an inference was executed
 *
 * @throw throw std::runtime_error when post-processing is failed
 */
void InferenceImpl::InferenceCompletionCallback(
    std::map<std::string, InferenceBackend::OutputBlob::Ptr> blobs,
    std::vector<std::shared_ptr<InferenceBackend::ImageInference::IFrameBase>> frames) {
    ITT_TASK(__FUNCTION__);
    if (frames.empty())
        return;

    std::vector<std::shared_ptr<InferenceFrame>> inference_frames;

    for (auto &frame : frames) {
        auto inference_result = std::dynamic_pointer_cast<InferenceResult>(frame);
        /* InferenceResult is inherited from IFrameBase */
        assert(inference_result.get() != nullptr && "Expected a valid InferenceResult");

        std::shared_ptr<InferenceFrame> inference_roi = inference_result->inference_frame;
        inference_roi->image_transform_info = inference_result->GetImageTransformationParams();
        inference_result->image.reset(); // deleter will to not make buffer_unref, see 'SubmitImages' method

        if (AccountAbandonedRegion(inference_roi->buffer))
            continue; // the element may be gone: no post-processing, nothing of it may be touched
        inference_frames.push_back(inference_roi);
    }

    try {
        if (!inference_frames.empty() && PostProcessFrames(blobs, inference_frames) == PostProcessorExitStatus::FAIL)
            throw std::runtime_error("Post-processing has been exited with FAIL code.");
    } catch (const std::exception &e) {
        GST_ERROR("%s", Utils::createNestedErrorMsg(e).c_str());
    }

    for (auto &inference_roi : inference_frames) {
        UpdateOutputFrames(inference_roi);
    }
    PushOutput();
}
