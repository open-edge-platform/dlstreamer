/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

namespace InferenceBackend {

// pre-process-backend=vulkan-surface-sharing: the DMA-BUF of each Vulkan pre-processing output is imported once
// into OpenVINO's OpenCL context (cl_khr_external_memory). OpenCL may use an imported buffer only between
// clEnqueueAcquire/ReleaseExternalMemObjectsKHR, and OpenVINO reads its inputs on its own queue, so the output is
// copied inside that pair into a regular OpenCL buffer, which OpenVINO reads as a GPU remote tensor (the
// d3d12-surface-sharing scheme). No CPU copy.
class VulkanSurfaceSharing {
  public:
    // opencl_context: the cl_context of OpenVINO's remote context. Throws if its device cannot import DMA-BUFs.
    explicit VulkanSurfaceSharing(void *opencl_context);
    ~VulkanSurfaceSharing();

    VulkanSurfaceSharing(const VulkanSurfaceSharing &) = delete;
    VulkanSurfaceSharing &operator=(const VulkanSurfaceSharing &) = delete;

    void *Context() const;

    // Whether the OpenCL device is the GPU with this Vulkan device UUID (cl_khr_device_uuid).
    bool IsSameDevice(const uint8_t *vk_device_uuid) const;

    // Copies the output identified by key into its OpenCL buffer and returns that buffer (cl_mem), once the copy
    // is done. export_dmabuf returns a new DMA-BUF fd of the output; it is called on the first use of the key.
    void *CopyOutput(const void *key, const std::function<int()> &export_dmabuf, size_t size);

  private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

} // namespace InferenceBackend
