/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

#include "vulkan_surface_sharing.h"

#include "inference_backend/logger.h"
#include "inference_backend/opencl_interop_queue.h"

#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include <unistd.h>

using namespace InferenceBackend;

namespace {

void check_cl(cl_int err, const char *call) {
    if (err != CL_SUCCESS)
        throw std::runtime_error(std::string("Vulkan surface sharing: ") + call +
                                 " failed (cl_err=" + std::to_string(err) + ")");
}

bool CanImportDmaBuf(cl_device_id device, cl_platform_id platform) {
    for (int i = 0; i < 2; i++) {
        size_t size = 0;
        const cl_int err =
            i == 0
                ? clGetDeviceInfo(device, CL_DEVICE_EXTERNAL_MEMORY_IMPORT_HANDLE_TYPES_KHR, 0, nullptr, &size)
                : clGetPlatformInfo(platform, CL_PLATFORM_EXTERNAL_MEMORY_IMPORT_HANDLE_TYPES_KHR, 0, nullptr, &size);
        if (err != CL_SUCCESS || size == 0)
            continue;
        std::vector<cl_external_memory_handle_type_khr> types(size / sizeof(cl_external_memory_handle_type_khr));
        if (i == 0)
            clGetDeviceInfo(device, CL_DEVICE_EXTERNAL_MEMORY_IMPORT_HANDLE_TYPES_KHR, size, types.data(), nullptr);
        else
            clGetPlatformInfo(platform, CL_PLATFORM_EXTERNAL_MEMORY_IMPORT_HANDLE_TYPES_KHR, size, types.data(),
                              nullptr);
        for (auto type : types) {
            if (type == CL_EXTERNAL_MEMORY_HANDLE_DMA_BUF_KHR)
                return true;
        }
    }
    return false;
}

// One pooled output: the imported DMA-BUF and the regular buffer OpenVINO reads.
struct Entry {
    cl_mem imported = nullptr;
    cl_mem copy = nullptr;

    Entry() = default;
    Entry(const Entry &) = delete;
    Entry &operator=(const Entry &) = delete;
    ~Entry() {
        if (copy)
            clReleaseMemObject(copy);
        if (imported)
            clReleaseMemObject(imported);
    }
};

} // namespace

struct VulkanSurfaceSharing::Impl {
    cl_context context = nullptr;
    cl_device_id device = nullptr;
    cl_command_queue queue = nullptr;
    clEnqueueAcquireExternalMemObjectsKHR_fn acquire = nullptr;
    clEnqueueReleaseExternalMemObjectsKHR_fn release = nullptr;

    std::mutex mutex;
    std::unordered_map<const void *, Entry> entries;

    explicit Impl(cl_context ctx) {
        if (!ctx)
            throw std::invalid_argument("Vulkan surface sharing: OpenVINO has no OpenCL context");
        check_cl(clGetContextInfo(ctx, CL_CONTEXT_DEVICES, sizeof(device), &device, nullptr),
                 "clGetContextInfo(CL_CONTEXT_DEVICES)");
        cl_platform_id platform = nullptr;
        check_cl(clGetDeviceInfo(device, CL_DEVICE_PLATFORM, sizeof(platform), &platform, nullptr),
                 "clGetDeviceInfo(CL_DEVICE_PLATFORM)");
        if (!CanImportDmaBuf(device, platform))
            throw std::runtime_error("Vulkan surface sharing: the OpenCL device cannot import DMA-BUF memory "
                                     "(cl_khr_external_memory)");

        acquire = reinterpret_cast<clEnqueueAcquireExternalMemObjectsKHR_fn>(
            clGetExtensionFunctionAddressForPlatform(platform, "clEnqueueAcquireExternalMemObjectsKHR"));
        release = reinterpret_cast<clEnqueueReleaseExternalMemObjectsKHR_fn>(
            clGetExtensionFunctionAddressForPlatform(platform, "clEnqueueReleaseExternalMemObjectsKHR"));
        if (!acquire || !release)
            throw std::runtime_error("Vulkan surface sharing: cl_khr_external_memory entry points not available");

        cl_int err = CL_SUCCESS;
        queue = CreateInteropCommandQueue(ctx, device, &err);
        check_cl(err, "clCreateCommandQueue");
        clRetainContext(ctx);
        context = ctx;
    }

    ~Impl() {
        entries.clear();
        if (queue)
            clReleaseCommandQueue(queue);
        if (context)
            clReleaseContext(context);
    }

    Entry &GetEntry(const void *key, const std::function<int()> &export_dmabuf, size_t size) {
        auto it = entries.find(key);
        if (it != entries.end())
            return it->second;

        Entry &entry = entries[key];
        try {
            const int fd = export_dmabuf();
            cl_mem_properties props[] = {static_cast<cl_mem_properties>(CL_EXTERNAL_MEMORY_HANDLE_DMA_BUF_KHR),
                                         static_cast<cl_mem_properties>(fd),
                                         static_cast<cl_mem_properties>(CL_MEM_DEVICE_HANDLE_LIST_KHR),
                                         reinterpret_cast<cl_mem_properties>(device),
                                         static_cast<cl_mem_properties>(CL_MEM_DEVICE_HANDLE_LIST_END_KHR),
                                         0};
            cl_int err = CL_SUCCESS;
            entry.imported = clCreateBufferWithProperties(context, props, CL_MEM_READ_WRITE, size, nullptr, &err);
            // The import holds its own reference to the memory
            close(fd);
            check_cl(err, "clCreateBufferWithProperties(DMA-BUF)");
            entry.copy = clCreateBuffer(context, CL_MEM_READ_WRITE, size, nullptr, &err);
            check_cl(err, "clCreateBuffer");
        } catch (...) {
            entries.erase(key);
            throw;
        }
        GVA_INFO("Vulkan surface sharing: imported output %p (%zu bytes) into OpenCL", key, size);
        return entry;
    }
};

VulkanSurfaceSharing::VulkanSurfaceSharing(void *opencl_context)
    : _impl(std::make_unique<Impl>(static_cast<cl_context>(opencl_context))) {
}

VulkanSurfaceSharing::~VulkanSurfaceSharing() = default;

void *VulkanSurfaceSharing::Context() const {
    return _impl->context;
}

bool VulkanSurfaceSharing::IsSameDevice(const uint8_t *vk_device_uuid) const {
    cl_uchar uuid[CL_UUID_SIZE_KHR] = {};
    if (clGetDeviceInfo(_impl->device, CL_DEVICE_UUID_KHR, sizeof(uuid), uuid, nullptr) != CL_SUCCESS)
        return false;
    return std::memcmp(uuid, vk_device_uuid, CL_UUID_SIZE_KHR) == 0;
}

void *VulkanSurfaceSharing::CopyOutput(const void *key, const std::function<int()> &export_dmabuf, size_t size) {
    std::lock_guard<std::mutex> lock(_impl->mutex);
    Entry &entry = _impl->GetEntry(key, export_dmabuf, size);

    cl_int err = _impl->acquire(_impl->queue, 1, &entry.imported, 0, nullptr, nullptr);
    check_cl(err, "clEnqueueAcquireExternalMemObjectsKHR");
    err = clEnqueueCopyBuffer(_impl->queue, entry.imported, entry.copy, 0, 0, size, 0, nullptr, nullptr);
    // Release even if the copy failed, so that the next acquire is valid
    const cl_int release_err = _impl->release(_impl->queue, 1, &entry.imported, 0, nullptr, nullptr);
    check_cl(err, "clEnqueueCopyBuffer");
    check_cl(release_err, "clEnqueueReleaseExternalMemObjectsKHR");
    // OpenVINO reads the copy on its own queue
    check_cl(clFinish(_impl->queue), "clFinish");
    return entry.copy;
}
