/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

#pragma once

#include <cstdint>
#include <memory>

#define CL_TARGET_OPENCL_VERSION 300
#include <CL/cl.h>

#include <gst/d3d12/gstd3d12.h>

namespace InferenceBackend {

// D3D12 surface sharing: BGRA/RGBA D3D12 texture -> shared D3D12 buffer
// (CopyTextureRegion on the COPY queue) -> OpenCL buffer imported through
// cl_khr_external_memory (OPAQUE_WIN32 NT handle) -> copy into a regular buffer ->
// packed u8 NHWC cl_mem for OpenVINO. OpenVINO reads after the external buffer is
// released, which cl_khr_external_memory leaves undefined, hence the copy.
//
// Unlike the D3D11 path the texture itself is never seen by OpenCL; only a linear
// buffer is shared. The per-texture resources (shared buffer, NT handle, CL
// imports, command list) are cached because the producer recycles a small
// texture pool.
//
// NPU mode (null cl_context): a compute pass writes the texture as planar u8 BGR/RGB
// into a placed buffer in a D3D12 cross-adapter shared heap instead, and the heap's NT
// handle is handed out. The NPU imports that handle zero-copy (Level Zero, OpenVINO NPU
// SHARED_BUF), and it keeps reading the live memory, so the import is done once per
// texture. Ordinary shared resources (committed SHARED buffers, D3D11 shared textures)
// can't be imported by the NPU; it needs heap memory with SHARED_CROSS_ADAPTER. Planar
// rather than a copy of the texture's packed BGRA: planar input from this memory runs as
// fast as host memory, while packed 4-channel input runs 22-39% slower (yolo11n,
// mobilenetv2; Arrow Lake and Panther Lake NPUs). Planar rows also need no padding. A
// BGRA copy has rows padded to 256 bytes, which needs NPU_ENABLE_STRIDES_FOR (NPU4+ only)
// and is slower still: mobilenetv2 runs at ~1550 fps vs 7100 planar on Panther Lake.
//
// This class knows only about OpenCL and D3D12, no OpenVINO dependency.
class D3D12SurfaceSharing {
  public:
    // cl_ctx: the consumer's OpenCL context (GPU), or null for the NPU mode.
    explicit D3D12SurfaceSharing(cl_context cl_ctx);
    ~D3D12SurfaceSharing();

    D3D12SurfaceSharing(const D3D12SurfaceSharing &) = delete;
    D3D12SurfaceSharing &operator=(const D3D12SurfaceSharing &) = delete;

    // Copy `texture` (subresource `subresource`, written by `device`'s DIRECT queue up to
    // `wait_fence`/`wait_value`) into a GPU cl_mem buffer laid out as packed
    // width*height*4 bytes and return it. The returned cl_mem is cached per texture
    // and owned by this object; callers MUST NOT release it.
    cl_mem create_cl_buffer(GstD3D12Device *device, ID3D12Resource *texture, uint32_t subresource, uint32_t width,
                            uint32_t height, ID3D12Fence *wait_fence, uint64_t wait_value);

    // NPU mode only. Write `texture` (synchronized like create_cl_buffer) into a D3D12
    // cross-adapter shared heap as planar u8, 3 planes of width*height bytes in B,G,R
    // (`bgr`) or R,G,B order. Returns the heap's NT handle, cached per texture and owned by
    // this object: callers MUST NOT close it, and may cache their import of it for this
    // object's lifetime.
    HANDLE export_planar_cross_adapter_buffer(GstD3D12Device *device, ID3D12Resource *texture, uint32_t subresource,
                                              uint32_t width, uint32_t height, bool bgr, ID3D12Fence *wait_fence,
                                              uint64_t wait_value);

    // Whether `device` can create the cross-adapter heap the NPU mode needs (e.g. not on
    // adapters with resource heap tier 1, or drivers without cross-adapter heap support).
    // Creates and releases a small heap.
    static bool is_npu_export_supported(GstD3D12Device *device);

  private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

} // namespace InferenceBackend
