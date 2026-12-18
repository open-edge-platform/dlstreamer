/*******************************************************************************
 * Copyright (C) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

#include "d3d12_surface_sharing.h"

#include "inference_backend/logger.h"
#include "inference_backend/opencl_interop_queue.h"

#include <cstdio>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <CL/cl_ext.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

using namespace InferenceBackend;
using Microsoft::WRL::ComPtr;

namespace {

void check_cl(cl_int err, const char *msg) {
    if (err != CL_SUCCESS)
        throw std::runtime_error(std::string(msg) + " (cl_err=" + std::to_string(err) + ")");
}

void check_hr(HRESULT hr, const char *msg) {
    if (FAILED(hr)) {
        char code[16];
        snprintf(code, sizeof(code), "0x%08lX", static_cast<unsigned long>(hr));
        throw std::runtime_error(std::string("D3D12SurfaceSharing: ") + msg + " (HRESULT " + code + ")");
    }
}

// NPU mode: writes the RGBA/BGRA texture as planar u8 (3 planes of width*height bytes,
// B,G,R or R,G,B) into a raw buffer. Each thread packs 4 consecutive output bytes into one
// 32-bit store, so any width works and nothing needs row padding. UNORM texels are exact
// multiples of 1/255, so the bytes match a CPU deinterleave of the same texture.
constexpr char PLANAR_PACK_HLSL[] = R"(
cbuffer Params : register(b0) {
    uint g_width;      // pixels per row
    uint g_plane_size; // width * height
    uint g_total;      // 3 * plane_size, bytes to write
    uint g_flags;      // bit 0: planes in B,G,R order (else R,G,B); bits 16..31: dispatch groups in x
};
Texture2D<float4> g_src : register(t0);
RWByteAddressBuffer g_dst : register(u0);

uint channel_byte(uint byte_index) {
    uint plane = byte_index / g_plane_size;
    uint idx = byte_index - plane * g_plane_size;
    uint y = idx / g_width;
    float4 c = g_src.Load(int3(idx - y * g_width, y, 0));
    float v = plane == 1 ? c.g : (((plane == 0) == ((g_flags & 1) != 0)) ? c.b : c.r);
    return (uint)(saturate(v) * 255.0f + 0.5f);
}

[numthreads(64, 1, 1)]
void main(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    uint base = ((gid.y * (g_flags >> 16) + gid.x) * 64 + gi) * 4;
    if (base >= g_total)
        return;
    uint word = 0;
    [unroll] for (uint i = 0; i < 4; i++) {
        if (base + i < g_total)
            word |= channel_byte(base + i) << (8 * i);
    }
    g_dst.Store(base, word);
}
)";

constexpr UINT PLANAR_PACK_GROUP_SIZE = 64;
constexpr UINT MAX_DISPATCH_GROUPS_X = 32768; // fits the 16 bits of g_flags, below the 65535 limit

// Copy destination for one pooled texture plus its OpenCL view (GPU mode) or its
// cross-adapter heap (NPU mode).
struct TextureCacheEntry {
    ComPtr<ID3D12Heap> heap; // NPU mode: cross-adapter heap holding shared_buf
    ComPtr<ID3D12Resource> shared_buf;
    ComPtr<ID3D12DescriptorHeap> srv_heap; // NPU mode: shader-visible SRV of the texture
    HANDLE nt_handle = nullptr;            // of shared_buf (GPU mode) or heap (NPU mode)
    cl_mem cl_buf = nullptr;               // GPU mode: imported view of shared_buf (row pitch = footprint pitch)
    cl_mem compact = nullptr;              // GPU mode: packed copy handed to OpenVINO
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
    UINT num_rows = 0;
    uint32_t width = 0, height = 0;

    ~TextureCacheEntry() {
        if (compact)
            clReleaseMemObject(compact);
        if (cl_buf)
            clReleaseMemObject(cl_buf);
        if (nt_handle)
            CloseHandle(nt_handle);
    }
};

// Command recorder for one queue of one D3D12 device. Reused across frames because every
// submission is waited for on the CPU before the next one is recorded.
struct Recorder {
    GstD3D12CmdQueue *queue = nullptr; // owned by the GstD3D12Device
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cl;
    uint64_t last_fence_value = 0;

    void init(GstD3D12Device *gst_device, D3D12_COMMAND_LIST_TYPE type) {
        queue = gst_d3d12_device_get_cmd_queue(gst_device, type);
        if (!queue)
            throw std::runtime_error("D3D12SurfaceSharing: device has no command queue of type " +
                                     std::to_string(type));
        auto *dev = gst_d3d12_device_get_device_handle(gst_device);
        check_hr(dev->CreateCommandAllocator(type, IID_PPV_ARGS(&alloc)), "CreateCommandAllocator");
        check_hr(dev->CreateCommandList(0, type, alloc.Get(), nullptr, IID_PPV_ARGS(&cl)), "CreateCommandList");
        cl->Close();
    }

    ID3D12GraphicsCommandList *begin() {
        check_hr(alloc->Reset(), "command allocator Reset");
        check_hr(cl->Reset(alloc.Get(), nullptr), "command list Reset");
        return cl.Get();
    }

    // Executes the recorded work after the converter's DIRECT work (GPU-side fence wait),
    // then waits for it on the CPU: neither OpenCL nor the NPU has a view of the D3D12 fence.
    void submit_and_wait(ID3D12Fence *wait_fence, uint64_t wait_value) {
        check_hr(cl->Close(), "command list Close");
        ID3D12CommandList *lists[] = {cl.Get()};
        ID3D12Fence *waits[] = {wait_fence};
        UINT64 wait_values[] = {wait_value};
        guint64 fence_value = 0;
        check_hr(gst_d3d12_cmd_queue_execute_command_lists_full(queue, wait_fence ? 1 : 0, waits, wait_values, 1, lists,
                                                                &fence_value),
                 "ExecuteCommandLists");
        last_fence_value = fence_value;
        check_hr(gst_d3d12_cmd_queue_fence_wait(queue, fence_value), "fence wait");
    }

    ~Recorder() {
        if (queue && last_fence_value)
            gst_d3d12_cmd_queue_fence_wait(queue, last_fence_value);
    }
};

// NPU mode: compute pipeline running PLANAR_PACK_HLSL; one per D3D12 device.
struct PlanarPacker {
    Recorder rec; // COMPUTE queue
    ComPtr<ID3D12RootSignature> root_sig;
    ComPtr<ID3D12PipelineState> pso;

    void init(GstD3D12Device *gst_device) {
        auto *dev = gst_d3d12_device_get_device_handle(gst_device);

        ComPtr<ID3DBlob> cs, errors;
        HRESULT hr = D3DCompile(PLANAR_PACK_HLSL, sizeof(PLANAR_PACK_HLSL) - 1, "planar_pack", nullptr, nullptr, "main",
                                "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs, &errors);
        if (FAILED(hr))
            throw std::runtime_error(std::string("D3D12SurfaceSharing: compute shader compilation failed: ") +
                                     (errors ? static_cast<const char *>(errors->GetBufferPointer()) : ""));

        // b0: 4 root constants, t0: texture SRV (descriptor table), u0: raw buffer UAV (root descriptor).
        D3D12_DESCRIPTOR_RANGE srv_range = {};
        srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srv_range.NumDescriptors = 1;
        D3D12_ROOT_PARAMETER params[3] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.Num32BitValues = 4;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &srv_range;
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        D3D12_ROOT_SIGNATURE_DESC rs_desc = {};
        rs_desc.NumParameters = 3;
        rs_desc.pParameters = params;
        ComPtr<ID3DBlob> rs_blob;
        hr = D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob, &errors);
        if (FAILED(hr))
            throw std::runtime_error(std::string("D3D12SurfaceSharing: root signature serialization failed: ") +
                                     (errors ? static_cast<const char *>(errors->GetBufferPointer()) : ""));
        check_hr(
            dev->CreateRootSignature(0, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(), IID_PPV_ARGS(&root_sig)),
            "CreateRootSignature");

        D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc = {};
        pso_desc.pRootSignature = root_sig.Get();
        pso_desc.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        check_hr(dev->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&pso)), "CreateComputePipelineState");

        rec.init(gst_device, D3D12_COMMAND_LIST_TYPE_COMPUTE);
    }

    void pack(const TextureCacheEntry &entry, bool bgr, ID3D12Fence *wait_fence, uint64_t wait_value) {
        auto *cl = rec.begin();

        // The ALLOW_SIMULTANEOUS_ACCESS texture is promoted from COMMON implicitly; the buffer is
        // transitioned explicitly and returned to COMMON for the NPU.
        D3D12_RESOURCE_BARRIER barrier = {};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = entry.shared_buf.Get();
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        cl->ResourceBarrier(1, &barrier);

        const UINT plane_size = entry.width * entry.height;
        const UINT total = plane_size * 3;
        const UINT words = (total + 3) / 4;
        const UINT groups = (words + PLANAR_PACK_GROUP_SIZE - 1) / PLANAR_PACK_GROUP_SIZE;
        const UINT groups_x = groups < MAX_DISPATCH_GROUPS_X ? groups : MAX_DISPATCH_GROUPS_X;
        const UINT groups_y = (groups + groups_x - 1) / groups_x;
        const UINT constants[4] = {entry.width, plane_size, total, (groups_x << 16) | (bgr ? 1u : 0u)};

        ID3D12DescriptorHeap *heaps[] = {entry.srv_heap.Get()};
        cl->SetDescriptorHeaps(1, heaps);
        cl->SetComputeRootSignature(root_sig.Get());
        cl->SetPipelineState(pso.Get());
        cl->SetComputeRoot32BitConstants(0, 4, constants, 0);
        cl->SetComputeRootDescriptorTable(1, entry.srv_heap->GetGPUDescriptorHandleForHeapStart());
        cl->SetComputeRootUnorderedAccessView(2, entry.shared_buf->GetGPUVirtualAddress());
        cl->Dispatch(groups_x, groups_y, 1);

        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        cl->ResourceBarrier(1, &barrier);

        rec.submit_and_wait(wait_fence, wait_value);
    }
};

// The NPU can import only this kind of memory: an explicit heap with SHARED |
// SHARED_CROSS_ADAPTER (here CUSTOM, system memory), and a ROW_MAJOR cross-adapter buffer
// placed in it. Committed cross-adapter buffers can't be created on Intel drivers, nor can
// cross-adapter heaps restricted to buffers (ALLOW_ONLY_BUFFERS). Returns the NT handle of
// the heap (the NPU imports the heap, not the buffer); the caller closes it.
HANDLE create_cross_adapter_buffer(ID3D12Device *dev, size_t size, ComPtr<ID3D12Heap> &heap,
                                   ComPtr<ID3D12Resource> &buf) {
    const UINT64 align = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    D3D12_HEAP_DESC hd = {};
    hd.SizeInBytes = (size + align - 1) & ~(align - 1);
    hd.Properties.Type = D3D12_HEAP_TYPE_CUSTOM;
    hd.Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE;
    hd.Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
    hd.Alignment = align;
    hd.Flags = D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER;
    check_hr(dev->CreateHeap(&hd, IID_PPV_ARGS(&heap)), "CreateHeap(cross-adapter)");

    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Alignment = align;
    bd.Width = size;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    check_hr(dev->CreatePlacedResource(heap.Get(), 0, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&buf)),
             "CreatePlacedResource(cross-adapter buffer)");

    HANDLE handle = nullptr;
    check_hr(dev->CreateSharedHandle(heap.Get(), nullptr, GENERIC_ALL, nullptr, &handle),
             "CreateSharedHandle(cross-adapter heap)");
    return handle;
}

} // namespace

struct D3D12SurfaceSharing::Impl {
    // GPU mode only; all null in the NPU mode.
    cl_context cl_ctx = nullptr;
    cl_device_id cl_dev = nullptr;
    cl_command_queue cl_queue = nullptr;
    clEnqueueAcquireExternalMemObjectsKHR_fn acquire = nullptr;
    clEnqueueReleaseExternalMemObjectsKHR_fn release = nullptr;

    std::mutex mutex;
    std::unordered_map<ID3D12Resource *, TextureCacheEntry> cache;
    std::map<ID3D12Device *, Recorder> copy_recorders; // GPU mode, COPY queue
    std::map<ID3D12Device *, PlanarPacker> packers;    // NPU mode

    explicit Impl(cl_context ctx) {
        if (!ctx) {
            GVA_INFO("D3D12SurfaceSharing: NPU mode (D3D12 cross-adapter shared heap)");
            return;
        }

        clRetainContext(ctx);
        cl_ctx = ctx;

        check_cl(clGetContextInfo(cl_ctx, CL_CONTEXT_DEVICES, sizeof(cl_dev), &cl_dev, nullptr),
                 "clGetContextInfo(CL_CONTEXT_DEVICES)");
        cl_int err = CL_SUCCESS;
        cl_queue = CreateInteropCommandQueue(cl_ctx, cl_dev, &err);
        check_cl(err, "clCreateCommandQueue");

        cl_platform_id platform = nullptr;
        check_cl(clGetDeviceInfo(cl_dev, CL_DEVICE_PLATFORM, sizeof(platform), &platform, nullptr),
                 "clGetDeviceInfo(CL_DEVICE_PLATFORM)");

        // The win32 sub-extension string is not always advertised even when the
        // handle type is importable, so check the handle-type list instead.
        cl_external_memory_handle_type_khr htypes[16];
        size_t ret = 0;
        err = clGetDeviceInfo(cl_dev, CL_DEVICE_EXTERNAL_MEMORY_IMPORT_HANDLE_TYPES_KHR, sizeof(htypes), htypes, &ret);
        bool has_win32 = false;
        if (err == CL_SUCCESS) {
            for (size_t i = 0; i < ret / sizeof(htypes[0]); ++i)
                if (htypes[i] == CL_EXTERNAL_MEMORY_HANDLE_OPAQUE_WIN32_KHR)
                    has_win32 = true;
        }
        if (!has_win32)
            throw std::runtime_error("D3D12SurfaceSharing: OpenCL device cannot import OPAQUE_WIN32 external memory "
                                     "(cl_khr_external_memory_win32)");

        acquire = reinterpret_cast<clEnqueueAcquireExternalMemObjectsKHR_fn>(
            clGetExtensionFunctionAddressForPlatform(platform, "clEnqueueAcquireExternalMemObjectsKHR"));
        release = reinterpret_cast<clEnqueueReleaseExternalMemObjectsKHR_fn>(
            clGetExtensionFunctionAddressForPlatform(platform, "clEnqueueReleaseExternalMemObjectsKHR"));
        if (!acquire || !release)
            throw std::runtime_error("D3D12SurfaceSharing: cl_khr_external_memory entry points not available");

        GVA_INFO("D3D12SurfaceSharing: OpenCL external-memory (D3D12 shared buffer) interop initialized");
    }

    ~Impl() {
        // Drain outstanding GPU work before the buffers it reads/writes go away.
        copy_recorders.clear();
        packers.clear();
        cache.clear();
        if (cl_queue)
            clReleaseCommandQueue(cl_queue);
        if (cl_ctx)
            clReleaseContext(cl_ctx);
    }

    Recorder &get_copy_recorder(GstD3D12Device *gst_device) {
        auto *dev = gst_d3d12_device_get_device_handle(gst_device);
        auto it = copy_recorders.find(dev);
        if (it != copy_recorders.end())
            return it->second;
        try {
            auto &rec = copy_recorders[dev];
            rec.init(gst_device, D3D12_COMMAND_LIST_TYPE_COPY);
            return rec;
        } catch (...) {
            copy_recorders.erase(dev);
            throw;
        }
    }

    PlanarPacker &get_packer(GstD3D12Device *gst_device) {
        auto *dev = gst_d3d12_device_get_device_handle(gst_device);
        auto it = packers.find(dev);
        if (it != packers.end())
            return it->second;
        try {
            auto &packer = packers[dev];
            packer.init(gst_device);
            return packer;
        } catch (...) {
            packers.erase(dev);
            throw;
        }
    }

    TextureCacheEntry &get_or_create_cl(GstD3D12Device *gst_device, ID3D12Resource *texture, uint32_t subresource,
                                        uint32_t width, uint32_t height) {
        auto &entry = cache[texture];
        if (entry.cl_buf)
            return entry;

        auto *dev = gst_d3d12_device_get_device_handle(gst_device);
        D3D12_RESOURCE_DESC tex_desc = texture->GetDesc();
        UINT64 total = 0;
        dev->GetCopyableFootprints(&tex_desc, subresource, 1, 0, &entry.footprint, &entry.num_rows, nullptr, &total);
        entry.footprint.Offset = 0;
        entry.width = width;
        entry.height = height;
        const size_t buf_size = static_cast<size_t>(entry.footprint.Footprint.RowPitch) * entry.num_rows;

        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = buf_size;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        check_hr(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                              IID_PPV_ARGS(&entry.shared_buf)),
                 "CreateCommittedResource(shared buffer)");
        check_hr(dev->CreateSharedHandle(entry.shared_buf.Get(), nullptr, GENERIC_ALL, nullptr, &entry.nt_handle),
                 "CreateSharedHandle(shared buffer)");

        cl_mem_properties props[] = {static_cast<cl_mem_properties>(CL_EXTERNAL_MEMORY_HANDLE_OPAQUE_WIN32_KHR),
                                     reinterpret_cast<cl_mem_properties>(entry.nt_handle),
                                     static_cast<cl_mem_properties>(CL_MEM_DEVICE_HANDLE_LIST_KHR),
                                     reinterpret_cast<cl_mem_properties>(cl_dev),
                                     static_cast<cl_mem_properties>(CL_MEM_DEVICE_HANDLE_LIST_END_KHR),
                                     0};
        cl_int err = CL_SUCCESS;
        entry.cl_buf = clCreateBufferWithProperties(cl_ctx, props, CL_MEM_READ_WRITE, buf_size, nullptr, &err);
        if (err != CL_SUCCESS) {
            cache.erase(texture);
            check_cl(err, "clCreateBufferWithProperties(external memory)");
        }

        const size_t packed_pitch = static_cast<size_t>(width) * 4;
        entry.compact = clCreateBuffer(cl_ctx, CL_MEM_READ_WRITE, packed_pitch * height, nullptr, &err);
        if (err != CL_SUCCESS) {
            cache.erase(texture);
            check_cl(err, "clCreateBuffer(compact)");
        }

        GVA_INFO("D3D12SurfaceSharing: imported shared buffer for texture %p (%ux%u, row_pitch=%u)",
                 static_cast<void *>(texture), width, height, entry.footprint.Footprint.RowPitch);
        return entry;
    }

    TextureCacheEntry &get_or_create_npu(GstD3D12Device *gst_device, ID3D12Resource *texture, uint32_t subresource,
                                         uint32_t width, uint32_t height) {
        // The pooled textures are single 2D textures, matching the shader's Texture2D.
        const D3D12_RESOURCE_DESC tex_desc = texture->GetDesc();
        if (tex_desc.DepthOrArraySize != 1 || tex_desc.MipLevels > 1 || subresource != 0)
            throw std::invalid_argument("D3D12SurfaceSharing: NPU mode needs a single-subresource 2D texture");

        auto &entry = cache[texture];
        if (entry.nt_handle)
            return entry;

        try {
            auto *dev = gst_d3d12_device_get_device_handle(gst_device);
            entry.width = width;
            entry.height = height;
            // Planar u8, rounded up to the shader's 4-byte stores.
            const size_t buf_size = (static_cast<size_t>(width) * height * 3 + 3) & ~size_t(3);
            entry.nt_handle = create_cross_adapter_buffer(dev, buf_size, entry.heap, entry.shared_buf);

            D3D12_DESCRIPTOR_HEAP_DESC dh = {};
            dh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            dh.NumDescriptors = 1;
            dh.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            check_hr(dev->CreateDescriptorHeap(&dh, IID_PPV_ARGS(&entry.srv_heap)), "CreateDescriptorHeap(SRV)");
            D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
            srv.Format = tex_desc.Format;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv.Texture2D.MipLevels = 1;
            dev->CreateShaderResourceView(texture, &srv, entry.srv_heap->GetCPUDescriptorHandleForHeapStart());
        } catch (...) {
            cache.erase(texture);
            throw;
        }

        GVA_INFO("D3D12SurfaceSharing: created cross-adapter heap for texture %p (%ux%u planar)",
                 static_cast<void *>(texture), width, height);
        return entry;
    }
};

D3D12SurfaceSharing::D3D12SurfaceSharing(cl_context cl_ctx) : _impl(std::make_unique<Impl>(cl_ctx)) {
}

D3D12SurfaceSharing::~D3D12SurfaceSharing() = default;

cl_mem D3D12SurfaceSharing::create_cl_buffer(GstD3D12Device *device, ID3D12Resource *texture, uint32_t subresource,
                                             uint32_t width, uint32_t height, ID3D12Fence *wait_fence,
                                             uint64_t wait_value) {
    if (!device || !texture)
        throw std::invalid_argument("D3D12SurfaceSharing::create_cl_buffer: null device/texture");
    if (!_impl->cl_ctx)
        throw std::logic_error("D3D12SurfaceSharing::create_cl_buffer: created without an OpenCL context");

    std::lock_guard lk(_impl->mutex);

    auto &entry = _impl->get_or_create_cl(device, texture, subresource, width, height);
    auto &rec = _impl->get_copy_recorder(device);

    // Texture -> shared buffer on the COPY queue. ALLOW_SIMULTANEOUS_ACCESS textures decay to
    // COMMON between submissions, so no explicit barrier is needed.
    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource = entry.shared_buf.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = entry.footprint;
    D3D12_TEXTURE_COPY_LOCATION src = {};
    src.pResource = texture;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = subresource;
    rec.begin()->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    rec.submit_and_wait(wait_fence, wait_value);

    cl_int err = _impl->acquire(_impl->cl_queue, 1, &entry.cl_buf, 0, nullptr, nullptr);
    check_cl(err, "clEnqueueAcquireExternalMemObjectsKHR");

    // OpenVINO reads the buffer after the release below, and an external memory object
    // must not be used outside an acquire/release pair: hand over a packed regular copy,
    // even when the row pitch is already packed. A plain buffer copy is much cheaper
    // than a rect copy, so the rect copy only strips row padding.
    const size_t packed_pitch = static_cast<size_t>(width) * 4;
    if (entry.footprint.Footprint.RowPitch == packed_pitch) {
        err = clEnqueueCopyBuffer(_impl->cl_queue, entry.cl_buf, entry.compact, 0, 0, packed_pitch * height, 0, nullptr,
                                  nullptr);
    } else {
        const size_t zero[3] = {0, 0, 0};
        const size_t region[3] = {packed_pitch, height, 1};
        err = clEnqueueCopyBufferRect(_impl->cl_queue, entry.cl_buf, entry.compact, zero, zero, region,
                                      entry.footprint.Footprint.RowPitch, 0, packed_pitch, 0, 0, nullptr, nullptr);
    }
    // Release even if the copy failed, so the next acquire of this buffer is valid.
    const cl_int release_err = _impl->release(_impl->cl_queue, 1, &entry.cl_buf, 0, nullptr, nullptr);
    check_cl(err, "clEnqueueCopyBuffer(Rect)");
    check_cl(release_err, "clEnqueueReleaseExternalMemObjectsKHR");

    // Orders the acquire/copy before OV's own queue reads the buffer.
    check_cl(clFinish(_impl->cl_queue), "clFinish");

    return entry.compact;
}

HANDLE D3D12SurfaceSharing::export_planar_cross_adapter_buffer(GstD3D12Device *device, ID3D12Resource *texture,
                                                               uint32_t subresource, uint32_t width, uint32_t height,
                                                               bool bgr, ID3D12Fence *wait_fence, uint64_t wait_value) {
    if (!device || !texture)
        throw std::invalid_argument("D3D12SurfaceSharing::export_planar_cross_adapter_buffer: null argument");
    if (_impl->cl_ctx)
        throw std::logic_error(
            "D3D12SurfaceSharing::export_planar_cross_adapter_buffer: created for OpenCL (GPU mode)");

    std::lock_guard lk(_impl->mutex);

    auto &entry = _impl->get_or_create_npu(device, texture, subresource, width, height);
    // The NPU reads the heap memory directly, so the pass must be complete (CPU wait in
    // pack()) before the caller submits the inference.
    _impl->get_packer(device).pack(entry, bgr, wait_fence, wait_value);
    return entry.nt_handle;
}

bool D3D12SurfaceSharing::is_npu_export_supported(GstD3D12Device *device) {
    if (!device)
        return false;
    try {
        ComPtr<ID3D12Heap> heap;
        ComPtr<ID3D12Resource> buf;
        CloseHandle(create_cross_adapter_buffer(gst_d3d12_device_get_device_handle(device),
                                                D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT, heap, buf));
        return true;
    } catch (const std::exception &e) {
        GVA_WARNING("D3D12 device %p can't share frames with the NPU: %s", static_cast<void *>(device), e.what());
        return false;
    }
}
