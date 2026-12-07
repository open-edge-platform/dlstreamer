/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

#pragma once

#include "inference_backend/image.h"
#include "inference_backend/input_image_layer_descriptor.h"

#include <gst/gst.h>
#include <gst/video/video.h>
// gstvkoperation.h has no G_BEGIN_DECLS (GStreamer 1.28): include it with C linkage before the umbrella header.
extern "C" {
#include <gst/vulkan/gstvkoperation.h>
}
#include <gst/vulkan/vulkan.h>

#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <vector>

namespace InferenceBackend {

// One pre-processing output: a host-visible planar RGB / BGR buffer of the model input size and the
// operation that fills it.
struct VulkanImage {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    uint8_t *data = nullptr;
    VkDescriptorSet descriptor_set = VK_NULL_HANDLE;
    GstVulkanOperation *operation = nullptr;
    VkImageView src_view = VK_NULL_HANDLE; // view of the input frame used by the submission in flight
    std::future<void> sync;
    bool completed = true;
};

// Crop, resize and NV12 -> RGBP / BGRP of memory:VulkanImage frames in one compute dispatch, on a compute
// queue of the decoder's GstVulkanDevice. Same submit / map / pool model as the VA backend.
class VulkanPreproc {
  public:
    VulkanPreproc(GstVulkanDevice *device, uint32_t width, uint32_t height, int fourcc, size_t pool_size);
    ~VulkanPreproc();

    VulkanPreproc(const VulkanPreproc &) = delete;
    VulkanPreproc &operator=(const VulkanPreproc &) = delete;

    GstVulkanDevice *Device() const {
        return _device;
    }

    VulkanImage *AcquireBuffer();
    void ReleaseBuffer(VulkanImage *image);

    // Records and submits the dispatch, returns without waiting.
    void Convert(const Image &src, VulkanImage &dst, const InputImageLayerDesc::Ptr &pre_proc_info,
                 const ImageTransformationParams::Ptr &image_transform_info);

    // Waits for the dispatch of dst and returns its output as a system-memory image.
    Image Map(VulkanImage &dst);

    // Waits for every image handed out by AcquireBuffer to be scheduled.
    void Flush();

  private:
    GstVulkanDevice *_device = nullptr;
    VkDevice _vk_device = VK_NULL_HANDLE;
    GstVulkanQueue *_queue = nullptr;
    GstVulkanCommandPool *_cmd_pool = nullptr;

    VkSamplerYcbcrConversion _ycbcr_conversion = VK_NULL_HANDLE;
    VkSampler _sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout _set_layout = VK_NULL_HANDLE;
    VkPipelineLayout _pipeline_layout = VK_NULL_HANDLE;
    VkShaderModule _shader = VK_NULL_HANDLE;
    VkPipeline _pipeline = VK_NULL_HANDLE;
    VkDescriptorPool _descriptor_pool = VK_NULL_HANDLE;

    uint32_t _width;
    uint32_t _height;
    int _fourcc;
    VkDeviceSize _plane_stride;

    std::vector<std::unique_ptr<VulkanImage>> _images;
    std::mutex _images_mutex;
    std::condition_variable _image_released;

    // Recording into command buffers of one pool must not run concurrently.
    std::mutex _convert_mutex;

    void Init(size_t pool_size);
    void CreatePipeline(size_t pool_size);
    void CreateImages(size_t pool_size);
    void Cleanup();
    VkImageView CreateSourceView(GstVulkanImageMemory *mem);
};

} // namespace InferenceBackend
