/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

#include "vulkan_preproc.h"

#include "inference_backend/logger.h"

#include <algorithm>
#include <cstring>
#include <initializer_list>
#include <stdexcept>
#include <string>

#include <unistd.h>

using namespace InferenceBackend;

namespace {

const uint32_t kShaderCode[] =
#include "nv12_to_rgbp.spv.inc"
    ;

constexpr uint32_t kWorkgroupSize = 16; // local_size_x / local_size_y of the shader

constexpr VkBufferUsageFlags kOutputUsage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;

// Layout of the shader push constants
struct PushConstants {
    int32_t src_rect[4];
    int32_t dst_rect[4];
    int32_t dst_size[2];
    float inv_src_size[2];
    uint32_t plane_stride;
    uint32_t bgr;
    uint32_t fill;
};

void check(VkResult result, const char *call) {
    if (result != VK_SUCCESS)
        throw std::runtime_error(std::string("Vulkan pre-processing: ") + call + " failed, VkResult " +
                                 std::to_string(static_cast<int>(result)));
}

void check(gboolean ok, GError *error, const char *call) {
    if (ok)
        return;
    std::string msg = std::string("Vulkan pre-processing: ") + call + " failed";
    if (error) {
        msg += std::string(": ") + error->message;
        g_error_free(error);
    }
    throw std::runtime_error(msg);
}

struct Rect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};

struct Regions {
    Rect src;          // source region in frame pixels
    Rect dst;          // where the resized source goes in the output, the rest is filled
    uint32_t fill = 0; // 0x00RRGGBB
};

// Same crop / resize / padding rules as VaApiConverter::SetupPipelineRegionsWithCustomParams.
Regions ComputeRegions(const Image &src, int dst_width, int dst_height, const InputImageLayerDesc::Ptr &pre_proc_info,
                       const ImageTransformationParams::Ptr &transform) {
    Regions r;
    if (src.rect.width > 0 && src.rect.height > 0)
        r.src = {static_cast<int>(src.rect.x), static_cast<int>(src.rect.y), static_cast<int>(src.rect.width),
                 static_cast<int>(src.rect.height)};
    else
        r.src = {0, 0, static_cast<int>(src.width), static_cast<int>(src.height)};

    if (!pre_proc_info || !pre_proc_info->isDefined()) {
        r.dst = {0, 0, dst_width, dst_height};
        return r;
    }
    r.dst = {0, 0, r.src.w, r.src.h};

    int padding_x = 0;
    int padding_y = 0;
    if (pre_proc_info->doNeedPadding() && (!transform || !transform->WasPadding())) {
        const auto &padding = pre_proc_info->getPadding();
        padding_x = static_cast<int>(padding.stride_x);
        padding_y = static_cast<int>(padding.stride_y);
        const auto &fill = padding.fill_value;
        r.fill = static_cast<uint32_t>(fill.at(0) * 65536 + fill.at(1) * 256 + fill.at(2));
    }
    if (padding_x * 2 > dst_width || padding_y * 2 > dst_height)
        throw std::out_of_range("Invalid padding in relation to size");

    const int input_w = dst_width - padding_x * 2;
    const int input_h = dst_height - padding_y * 2;

    const bool central_resize =
        pre_proc_info->doNeedCrop() && pre_proc_info->getCropType() == InputImageLayerDesc::Crop::CENTRAL_RESIZE;
    double scale_x = 1;
    double scale_y = 1;
    if (!central_resize && pre_proc_info->doNeedResize() && (r.src.w != input_w || r.src.h != input_h)) {
        if (pre_proc_info->isAspectRatioMultipleOfResize())
            throw std::runtime_error("Aspect-ratio-multiple-of resize is supported only by the OpenCV preprocessor");
        const double crop_scale = pre_proc_info->doNeedCrop() ? 1.125 : 1;
        scale_x = static_cast<double>(input_w) / r.src.w;
        scale_y = static_cast<double>(input_h) / r.src.h;
        if (pre_proc_info->getResizeType() == InputImageLayerDesc::Resize::ASPECT_RATIO)
            scale_x = scale_y = std::min(scale_x, scale_y);
        scale_x *= crop_scale;
        scale_y *= crop_scale;

        r.dst.w = static_cast<int>(r.src.w * scale_x + 0.5);
        r.dst.h = static_cast<int>(r.src.h * scale_y + 0.5);
        if (transform)
            transform->ResizeHasDone(scale_x, scale_y);
    }

    if (pre_proc_info->doNeedCrop() && (r.dst.w != input_w || r.dst.h != input_h)) {
        if (central_resize) {
            const auto crop = InputImageLayerDesc::CalculateCentralResizeCrop(r.src.w, r.src.h, input_w, input_h);
            r.src = {r.src.x + static_cast<int>(crop.x), r.src.y + static_cast<int>(crop.y),
                     static_cast<int>(crop.width), static_cast<int>(crop.height)};
            r.dst.w = input_w;
            r.dst.h = input_h;
            if (transform)
                transform->CropThenResizeHasDone(crop.x, crop.y, static_cast<double>(input_w) / crop.width,
                                                 static_cast<double>(input_h) / crop.height);
        } else {
            int border_x = std::max(0, r.dst.w - input_w);
            int border_y = std::max(0, r.dst.h - input_h);
            const int cropped_w = r.dst.w - border_x;
            const int cropped_h = r.dst.h - border_y;
            switch (pre_proc_info->getCropType()) {
            case InputImageLayerDesc::Crop::CENTRAL:
                border_x /= 2;
                border_y /= 2;
                break;
            case InputImageLayerDesc::Crop::TOP_LEFT:
                border_x = 0;
                border_y = 0;
                break;
            case InputImageLayerDesc::Crop::TOP_RIGHT:
                border_y = 0;
                break;
            case InputImageLayerDesc::Crop::BOTTOM_LEFT:
                border_x = 0;
                break;
            case InputImageLayerDesc::Crop::BOTTOM_RIGHT:
                break;
            default:
                throw std::runtime_error("Unknown crop format.");
            }
            r.dst.w = cropped_w;
            r.dst.h = cropped_h;
            if (transform)
                transform->CropHasDone(border_x, border_y);

            // Crop the source before the resize, as VA does
            r.src.x += static_cast<int>(border_x / scale_x);
            r.src.y += static_cast<int>(border_y / scale_y);
            r.src.w = static_cast<int>(cropped_w / scale_x);
            r.src.h = static_cast<int>(cropped_h / scale_y);
        }
    }

    r.dst.x = (dst_width - r.dst.w) / 2;
    r.dst.y = (dst_height - r.dst.h) / 2;
    if (transform)
        transform->PaddingHasDone(std::max(0, r.dst.x), std::max(0, r.dst.y));
    return r;
}

// First memory type with all the flags of the earliest entry of `wanted` that has one.
uint32_t FindMemoryType(VkPhysicalDevice gpu, uint32_t type_bits, std::initializer_list<VkMemoryPropertyFlags> wanted) {
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(gpu, &props);
    for (VkMemoryPropertyFlags flags : wanted) {
        for (uint32_t i = 0; i < props.memoryTypeCount; i++) {
            if ((type_bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & flags) == flags)
                return i;
        }
    }
    throw std::runtime_error("Vulkan pre-processing: no suitable memory type for the output");
}

} // namespace

VulkanPreproc::VulkanPreproc(GstVulkanDevice *device, uint32_t width, uint32_t height, int fourcc, size_t pool_size,
                             bool export_dmabuf)
    : _device(static_cast<GstVulkanDevice *>(gst_object_ref(device))), _vk_device(device->device), _width(width),
      _height(height), _fourcc(fourcc), _plane_stride(static_cast<VkDeviceSize>(width) * height),
      _export_dmabuf(export_dmabuf) {
    if (fourcc != FOURCC_RGBP && fourcc != FOURCC_BGRP)
        throw std::invalid_argument("Vulkan pre-processing: model input must be RGBP or BGRP");
    try {
        Init(pool_size);
    } catch (...) {
        Cleanup();
        throw;
    }
    GVA_INFO("Vulkan pre-processing: %ux%u %s, pool size %zu, output %s", _width, _height,
             _fourcc == FOURCC_BGRP ? "BGRP" : "RGBP", pool_size,
             _export_dmabuf ? "device-local DMA-BUF" : "host-visible");
}

VulkanPreproc::~VulkanPreproc() {
    Cleanup();
}

bool VulkanPreproc::CanExportDmaBuf(GstVulkanDevice *device, std::string &reason) {
    // GStreamer does not enable these on the devices it creates itself.
    for (const char *extension :
         {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME}) {
        if (!gst_vulkan_device_is_extension_enabled(device, extension)) {
            reason = std::string("extension ") + extension + " is not enabled on the Vulkan device of the frames";
            return false;
        }
    }

    VkPhysicalDeviceExternalBufferInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO;
    info.usage = kOutputUsage;
    info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkExternalBufferProperties props = {};
    props.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES;
    vkGetPhysicalDeviceExternalBufferProperties(gst_vulkan_device_get_physical_device(device), &info, &props);
    if (!(props.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT)) {
        reason = "the Vulkan device cannot export storage buffers as DMA-BUF";
        return false;
    }
    return true;
}

void VulkanPreproc::GetDeviceUUID(GstVulkanDevice *device, uint8_t uuid[VK_UUID_SIZE]) {
    VkPhysicalDeviceIDProperties id = {};
    id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
    VkPhysicalDeviceProperties2 props = {};
    props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    props.pNext = &id;
    vkGetPhysicalDeviceProperties2(gst_vulkan_device_get_physical_device(device), &props);
    std::memcpy(uuid, id.deviceUUID, VK_UUID_SIZE);
}

void VulkanPreproc::Init(size_t pool_size) {
    if (_export_dmabuf) {
        std::string reason;
        if (!CanExportDmaBuf(_device, reason))
            throw std::runtime_error("Vulkan pre-processing: " + reason);
        _get_memory_fd =
            reinterpret_cast<PFN_vkGetMemoryFdKHR>(gst_vulkan_device_get_proc_address(_device, "vkGetMemoryFdKHR"));
        if (!_get_memory_fd)
            throw std::runtime_error("Vulkan pre-processing: vkGetMemoryFdKHR not available");
        if (gst_vulkan_device_is_extension_enabled(_device, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME))
            _foreign_queue_family = VK_QUEUE_FAMILY_FOREIGN_EXT;
    }

    VkPhysicalDevice gpu = gst_vulkan_device_get_physical_device(_device);
    VkPhysicalDeviceVulkan12Features features12 = {};
    features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    VkPhysicalDeviceVulkan11Features features11 = {};
    features11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    features11.pNext = &features12;
    VkPhysicalDeviceFeatures2 features = {};
    features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    features.pNext = &features11;
    vkGetPhysicalDeviceFeatures2(gpu, &features);
    // GstVulkanDevice enables every feature the device supports.
    if (!features11.samplerYcbcrConversion || !features12.storageBuffer8BitAccess)
        throw std::runtime_error("Vulkan pre-processing needs samplerYcbcrConversion and storageBuffer8BitAccess");

    _queue = gst_vulkan_device_select_queue(_device, VK_QUEUE_COMPUTE_BIT);
    if (!_queue)
        throw std::runtime_error("Vulkan pre-processing: the device has no compute queue");
    GError *error = nullptr;
    _cmd_pool = gst_vulkan_queue_create_command_pool(_queue, &error);
    check(_cmd_pool != nullptr, error, "gst_vulkan_queue_create_command_pool");

    CreatePipeline(pool_size);
    CreateImages(pool_size);
}

void VulkanPreproc::CreatePipeline(size_t pool_size) {
    // Raw Y, Cb, Cr of the nearest texel: the shader does the colour conversion and the interpolation.
    VkSamplerYcbcrConversionCreateInfo conversion_info = {};
    conversion_info.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO;
    conversion_info.format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    conversion_info.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_RGB_IDENTITY;
    conversion_info.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    conversion_info.components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                  VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
    // MIDPOINT + NEAREST: each 2x2 luma block reads one chroma sample, as OpenCV's NV12 conversion
    conversion_info.xChromaOffset = VK_CHROMA_LOCATION_MIDPOINT;
    conversion_info.yChromaOffset = VK_CHROMA_LOCATION_MIDPOINT;
    conversion_info.chromaFilter = VK_FILTER_NEAREST;
    conversion_info.forceExplicitReconstruction = VK_FALSE;
    check(vkCreateSamplerYcbcrConversion(_vk_device, &conversion_info, nullptr, &_ycbcr_conversion),
          "vkCreateSamplerYcbcrConversion");

    VkSamplerYcbcrConversionInfo sampler_conversion = {};
    sampler_conversion.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO;
    sampler_conversion.conversion = _ycbcr_conversion;
    VkSamplerCreateInfo sampler_info = {};
    sampler_info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sampler_info.pNext = &sampler_conversion;
    sampler_info.magFilter = VK_FILTER_NEAREST;
    sampler_info.minFilter = VK_FILTER_NEAREST;
    sampler_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sampler_info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    check(vkCreateSampler(_vk_device, &sampler_info, nullptr, &_sampler), "vkCreateSampler");

    // A Ycbcr sampler must be immutable.
    VkDescriptorSetLayoutBinding bindings[2] = {};
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    bindings[0].pImmutableSamplers = &_sampler;
    bindings[1].binding = 1;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo set_layout_info = {};
    set_layout_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    set_layout_info.bindingCount = 2;
    set_layout_info.pBindings = bindings;
    check(vkCreateDescriptorSetLayout(_vk_device, &set_layout_info, nullptr, &_set_layout),
          "vkCreateDescriptorSetLayout");

    VkPushConstantRange push_range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PushConstants)};
    VkPipelineLayoutCreateInfo layout_info = {};
    layout_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layout_info.setLayoutCount = 1;
    layout_info.pSetLayouts = &_set_layout;
    layout_info.pushConstantRangeCount = 1;
    layout_info.pPushConstantRanges = &push_range;
    check(vkCreatePipelineLayout(_vk_device, &layout_info, nullptr, &_pipeline_layout), "vkCreatePipelineLayout");

    VkShaderModuleCreateInfo shader_info = {};
    shader_info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    shader_info.codeSize = sizeof(kShaderCode);
    shader_info.pCode = kShaderCode;
    check(vkCreateShaderModule(_vk_device, &shader_info, nullptr, &_shader), "vkCreateShaderModule");

    VkComputePipelineCreateInfo pipeline_info = {};
    pipeline_info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    pipeline_info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pipeline_info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipeline_info.stage.module = _shader;
    pipeline_info.stage.pName = "main";
    pipeline_info.layout = _pipeline_layout;
    check(vkCreateComputePipelines(_vk_device, VK_NULL_HANDLE, 1, &pipeline_info, nullptr, &_pipeline),
          "vkCreateComputePipelines");

    // A Ycbcr combined image sampler may take several descriptors (one per plane).
    const uint32_t sets = static_cast<uint32_t>(pool_size);
    VkDescriptorPoolSize pool_sizes[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, sets * 3},
                                          {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, sets}};
    VkDescriptorPoolCreateInfo pool_info = {};
    pool_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pool_info.maxSets = sets;
    pool_info.poolSizeCount = 2;
    pool_info.pPoolSizes = pool_sizes;
    check(vkCreateDescriptorPool(_vk_device, &pool_info, nullptr, &_descriptor_pool), "vkCreateDescriptorPool");
}

void VulkanPreproc::CreateImages(size_t pool_size) {
    VkPhysicalDevice gpu = gst_vulkan_device_get_physical_device(_device);
    for (size_t i = 0; i < pool_size; i++) {
        auto image = std::make_unique<VulkanImage>();
        auto *img = image.get();
        // Cleanup() releases what is already in _images
        _images.push_back(std::move(image));

        VkExternalMemoryBufferCreateInfo external_info = {};
        external_info.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
        external_info.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkBufferCreateInfo buffer_info = {};
        buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        buffer_info.pNext = _export_dmabuf ? &external_info : nullptr;
        buffer_info.size = _plane_stride * 3;
        buffer_info.usage = kOutputUsage;
        buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        check(vkCreateBuffer(_vk_device, &buffer_info, nullptr, &img->buffer), "vkCreateBuffer");

        VkMemoryRequirements requirements;
        vkGetBufferMemoryRequirements(_vk_device, img->buffer, &requirements);
        VkMemoryDedicatedAllocateInfo dedicated_info = {};
        dedicated_info.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        dedicated_info.buffer = img->buffer;
        VkExportMemoryAllocateInfo export_info = {};
        export_info.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
        export_info.pNext = &dedicated_info;
        export_info.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkMemoryAllocateInfo alloc_info = {};
        alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        alloc_info.pNext = _export_dmabuf ? &export_info : nullptr;
        alloc_info.allocationSize = requirements.size;
        if (_export_dmabuf) {
            // Read by OpenVINO on the GPU only
            alloc_info.memoryTypeIndex =
                FindMemoryType(gpu, requirements.memoryTypeBits, {VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0});
        } else {
            // Host-cached first: OpenVINO reads the output on the CPU.
            alloc_info.memoryTypeIndex =
                FindMemoryType(gpu, requirements.memoryTypeBits,
                               {VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                    VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT});
        }
        check(vkAllocateMemory(_vk_device, &alloc_info, nullptr, &img->memory), "vkAllocateMemory");
        check(vkBindBufferMemory(_vk_device, img->buffer, img->memory, 0), "vkBindBufferMemory");
        if (!_export_dmabuf) {
            void *data = nullptr;
            check(vkMapMemory(_vk_device, img->memory, 0, VK_WHOLE_SIZE, 0, &data), "vkMapMemory");
            img->data = static_cast<uint8_t *>(data);
        }

        VkDescriptorSetAllocateInfo set_info = {};
        set_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        set_info.descriptorPool = _descriptor_pool;
        set_info.descriptorSetCount = 1;
        set_info.pSetLayouts = &_set_layout;
        check(vkAllocateDescriptorSets(_vk_device, &set_info, &img->descriptor_set), "vkAllocateDescriptorSets");

        img->operation = gst_vulkan_operation_new(_cmd_pool);
        if (!img->operation)
            throw std::runtime_error("Vulkan pre-processing: gst_vulkan_operation_new failed");
    }
}

void VulkanPreproc::Cleanup() {
    for (auto &img : _images) {
        if (img->operation) {
            gst_vulkan_operation_wait(img->operation);
            gst_object_unref(img->operation);
        }
        vkDestroyImageView(_vk_device, img->src_view, nullptr);
        if (img->dma_fd >= 0)
            close(img->dma_fd);
        if (img->data)
            vkUnmapMemory(_vk_device, img->memory);
        vkDestroyBuffer(_vk_device, img->buffer, nullptr);
        vkFreeMemory(_vk_device, img->memory, nullptr);
    }
    _images.clear();

    vkDestroyDescriptorPool(_vk_device, _descriptor_pool, nullptr);
    vkDestroyPipeline(_vk_device, _pipeline, nullptr);
    vkDestroyShaderModule(_vk_device, _shader, nullptr);
    vkDestroyPipelineLayout(_vk_device, _pipeline_layout, nullptr);
    vkDestroyDescriptorSetLayout(_vk_device, _set_layout, nullptr);
    vkDestroySampler(_vk_device, _sampler, nullptr);
    vkDestroySamplerYcbcrConversion(_vk_device, _ycbcr_conversion, nullptr);
    _descriptor_pool = VK_NULL_HANDLE;
    _pipeline = VK_NULL_HANDLE;
    _shader = VK_NULL_HANDLE;
    _pipeline_layout = VK_NULL_HANDLE;
    _set_layout = VK_NULL_HANDLE;
    _sampler = VK_NULL_HANDLE;
    _ycbcr_conversion = VK_NULL_HANDLE;

    if (_cmd_pool)
        gst_object_unref(_cmd_pool);
    if (_queue)
        gst_object_unref(_queue);
    if (_device)
        gst_object_unref(_device);
    _cmd_pool = nullptr;
    _queue = nullptr;
    _device = nullptr;
}

VulkanImage *VulkanPreproc::AcquireBuffer() {
    std::unique_lock<std::mutex> lock(_images_mutex);
    for (;;) {
        for (auto &image : _images) {
            if (image->completed) {
                image->completed = false;
                return image.get();
            }
        }
        _image_released.wait(lock);
    }
}

void VulkanPreproc::ReleaseBuffer(VulkanImage *image) {
    if (!image)
        throw std::invalid_argument("Vulkan pre-processing: released image is null");
    {
        std::lock_guard<std::mutex> lock(_images_mutex);
        image->completed = true;
    }
    _image_released.notify_one();
}

void VulkanPreproc::Flush() {
    // Wait without the lock: a scheduled task can block in OpenVINO until a completed request releases its
    // image, and ReleaseBuffer() takes the lock.
    std::vector<VulkanImage *> pending;
    {
        std::lock_guard<std::mutex> lock(_images_mutex);
        for (auto &image : _images) {
            if (!image->completed && image->sync.valid())
                pending.push_back(image.get());
        }
    }
    for (auto *image : pending)
        image->sync.wait();
}

VkImageView VulkanPreproc::CreateSourceView(GstVulkanImageMemory *mem) {
    VkImageViewUsageCreateInfo usage_info = {};
    usage_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO;
    usage_info.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    VkSamplerYcbcrConversionInfo conversion = {};
    conversion.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO;
    conversion.pNext = &usage_info;
    conversion.conversion = _ycbcr_conversion;

    VkImageViewCreateInfo view_info = {};
    view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    view_info.pNext = &conversion;
    view_info.image = mem->image;
    view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view_info.format = mem->create_info.format;
    view_info.components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                            VK_COMPONENT_SWIZZLE_IDENTITY};
    view_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    view_info.subresourceRange.baseMipLevel = 0;
    view_info.subresourceRange.levelCount = 1;
    view_info.subresourceRange.baseArrayLayer = mem->barrier.subresource_range.baseArrayLayer;
    view_info.subresourceRange.layerCount = 1;

    VkImageView view = VK_NULL_HANDLE;
    check(vkCreateImageView(_vk_device, &view_info, nullptr, &view), "vkCreateImageView");
    return view;
}

void VulkanPreproc::Convert(const Image &src, VulkanImage &dst, const InputImageLayerDesc::Ptr &pre_proc_info,
                            const ImageTransformationParams::Ptr &image_transform_info) {
    if (src.type != MemoryType::VULKAN || !src.gst_vulkan_buffer)
        throw std::invalid_argument("Vulkan pre-processing: expected a VulkanImage frame");
    GstBuffer *frame = static_cast<GstBuffer *>(src.gst_vulkan_buffer);
    GstMemory *mem = gst_buffer_n_memory(frame) == 1 ? gst_buffer_peek_memory(frame, 0) : nullptr;
    if (!mem || !gst_is_vulkan_image_memory(mem))
        throw std::invalid_argument("Vulkan pre-processing: expected one Vulkan image per frame");
    auto *img_mem = reinterpret_cast<GstVulkanImageMemory *>(mem);
    if (img_mem->device != _device)
        throw std::invalid_argument("Vulkan pre-processing: frame comes from another Vulkan device");
    if (img_mem->create_info.format != VK_FORMAT_G8_B8R8_2PLANE_420_UNORM)
        throw std::invalid_argument("Vulkan pre-processing: only NV12 frames are supported");

    const Regions regions =
        ComputeRegions(src, static_cast<int>(_width), static_cast<int>(_height), pre_proc_info, image_transform_info);

    PushConstants pc = {};
    pc.src_rect[0] = regions.src.x;
    pc.src_rect[1] = regions.src.y;
    pc.src_rect[2] = std::max(regions.src.w, 1);
    pc.src_rect[3] = std::max(regions.src.h, 1);
    pc.dst_rect[0] = regions.dst.x;
    pc.dst_rect[1] = regions.dst.y;
    pc.dst_rect[2] = std::max(regions.dst.w, 1);
    pc.dst_rect[3] = std::max(regions.dst.h, 1);
    pc.dst_size[0] = static_cast<int32_t>(_width);
    pc.dst_size[1] = static_cast<int32_t>(_height);
    // Decoder images have the coded size, which can be larger than the frame
    pc.inv_src_size[0] = 1.0f / static_cast<float>(img_mem->create_info.extent.width);
    pc.inv_src_size[1] = 1.0f / static_cast<float>(img_mem->create_info.extent.height);
    pc.plane_stride = static_cast<uint32_t>(_plane_stride);
    pc.bgr = _fourcc == FOURCC_BGRP ? 1 : 0;
    pc.fill = regions.fill;

    std::lock_guard<std::mutex> lock(_convert_mutex);
    GstVulkanOperation *op = dst.operation;
    dst.src_view = CreateSourceView(img_mem);

    try {
        VkDescriptorImageInfo image_info = {VK_NULL_HANDLE, dst.src_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorBufferInfo buffer_info = {dst.buffer, 0, VK_WHOLE_SIZE};
        VkWriteDescriptorSet writes[2] = {};
        writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[0].dstSet = dst.descriptor_set;
        writes[0].dstBinding = 0;
        writes[0].descriptorCount = 1;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[0].pImageInfo = &image_info;
        writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[1].dstSet = dst.descriptor_set;
        writes[1].dstBinding = 1;
        writes[1].descriptorCount = 1;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[1].pBufferInfo = &buffer_info;
        vkUpdateDescriptorSets(_vk_device, 2, writes, 0, nullptr);

        // Wait on the decoder's timeline semaphore on the GPU, no CPU wait
        if (!gst_vulkan_operation_add_dependency_frame(op, frame, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT))
            throw std::runtime_error("Vulkan pre-processing: gst_vulkan_operation_add_dependency_frame failed");

        GError *error = nullptr;
        check(gst_vulkan_operation_begin(op, &error), error, "gst_vulkan_operation_begin");

        try {
            // No queue ownership transfer, as the upstream Vulkan elements: GStreamer stores a passed queue in
            // the image memory without a reference and unrefs it when the memory is freed.
            if (!gst_vulkan_operation_add_frame_barrier(op, frame, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                                                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, nullptr))
                throw std::runtime_error("Vulkan pre-processing: gst_vulkan_operation_add_frame_barrier failed");

            GArray *barriers = gst_vulkan_operation_retrieve_image_barriers(op);
            if (gst_vulkan_operation_use_sync2(op)) {
                VkDependencyInfo dependency = {};
                dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
                dependency.imageMemoryBarrierCount = barriers->len;
                dependency.pImageMemoryBarriers = reinterpret_cast<VkImageMemoryBarrier2 *>(barriers->data);
                gst_vulkan_operation_pipeline_barrier2(op, &dependency);
            } else {
                gst_vulkan_command_buffer_lock(op->cmd_buf);
                vkCmdPipelineBarrier(op->cmd_buf->cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, barriers->len,
                                     reinterpret_cast<VkImageMemoryBarrier *>(barriers->data));
                gst_vulkan_command_buffer_unlock(op->cmd_buf);
            }
            g_array_unref(barriers);

            gst_vulkan_command_buffer_lock(op->cmd_buf);
            VkCommandBuffer cmd = op->cmd_buf->cmd;
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, _pipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, _pipeline_layout, 0, 1, &dst.descriptor_set, 0,
                                    nullptr);
            vkCmdPushConstants(cmd, _pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            vkCmdDispatch(cmd, (_width + kWorkgroupSize - 1) / kWorkgroupSize,
                          (_height + kWorkgroupSize - 1) / kWorkgroupSize, 1);

            VkBufferMemoryBarrier out_barrier = {};
            out_barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            out_barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            out_barrier.buffer = dst.buffer;
            out_barrier.size = VK_WHOLE_SIZE;
            VkPipelineStageFlags out_stage;
            if (_export_dmabuf) {
                // Release to OpenCL, which reads the output after the fence. No acquire before the next
                // dispatch: the output is overwritten entirely, its previous content is not needed.
                out_barrier.dstAccessMask = 0;
                out_barrier.srcQueueFamilyIndex = _queue->family;
                out_barrier.dstQueueFamilyIndex = _foreign_queue_family;
                out_stage = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
            } else {
                // Make the output visible to the host after the fence
                out_barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
                out_barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                out_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                out_stage = VK_PIPELINE_STAGE_HOST_BIT;
            }
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, out_stage, 0, 0, nullptr, 1, &out_barrier,
                                 0, nullptr);
            gst_vulkan_command_buffer_unlock(op->cmd_buf);
        } catch (...) {
            gst_vulkan_operation_reset(op);
            throw;
        }

        check(gst_vulkan_operation_end(op, &error), error, "gst_vulkan_operation_end");
    } catch (...) {
        gst_vulkan_operation_discard_dependencies(op);
        vkDestroyImageView(_vk_device, dst.src_view, nullptr);
        dst.src_view = VK_NULL_HANDLE;
        throw;
    }
}

void VulkanPreproc::Wait(VulkanImage &dst) {
    if (!gst_vulkan_operation_wait(dst.operation))
        throw std::runtime_error("Vulkan pre-processing: waiting for the dispatch failed");
    vkDestroyImageView(_vk_device, dst.src_view, nullptr);
    dst.src_view = VK_NULL_HANDLE;
}

int VulkanPreproc::ExportDmaBuf(VulkanImage &image) {
    if (!_export_dmabuf)
        throw std::logic_error("Vulkan pre-processing: the outputs are not exportable");
    VkMemoryGetFdInfoKHR info = {};
    info.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
    info.memory = image.memory;
    info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    int fd = -1;
    check(_get_memory_fd(_vk_device, &info, &fd), "vkGetMemoryFdKHR");
    return fd;
}

int VulkanPreproc::DmaBufFd(VulkanImage &image) {
    if (image.dma_fd < 0)
        image.dma_fd = ExportDmaBuf(image);
    return image.dma_fd;
}

Image VulkanPreproc::Map(VulkanImage &dst) {
    if (_export_dmabuf)
        throw std::logic_error("Vulkan pre-processing: exported outputs are not mapped");
    Wait(dst);

    Image image;
    image.type = MemoryType::SYSTEM;
    image.format = _fourcc;
    image.width = _width;
    image.height = _height;
    image.size = static_cast<uint32_t>(_plane_stride * 3);
    for (uint32_t i = 0; i < 3; i++) {
        image.planes[i] = dst.data + i * _plane_stride;
        image.stride[i] = _width;
    }
    return image;
}
