// rhi_interop_dx12.h  (include only where needed)
#pragma once
#include "rhi.h"
#include "rhi_interop.h"
#if BASICRHI_ENABLE_D3D12
#include "rhi_dx12_headers.h"
#else
// D3D12 backend disabled: the native getters below only forward opaque pointers,
// and every function returns Unsupported (rhi_dx12_stub.cpp).
struct ID3D12Device; struct IDXGIFactory7; struct IDXGIAdapter4; struct ID3D12CommandQueue;
struct ID3D12GraphicsCommandList; struct ID3D12CommandAllocator; struct IDXGISwapChain3;
struct ID3D12Resource; struct ID3D12Heap; struct ID3D12QueryHeap; struct ID3D12PipelineState;
struct ID3D12RootSignature; struct ID3D12CommandSignature; struct ID3D12DescriptorHeap;
struct ID3D12Fence; struct ID3D12StateObject;
#endif

namespace rhi::dx12 {

    // Retains and imports a native resource into BasicRHI. The returned handle owns only
    // its COM reference; the resource allocation remains owned by the creating API.
    Result import_resource(rhi::Device device, ID3D12Resource* resource, rhi::ResourcePtr& out) noexcept;

    // The caller owns the returned Win32 HANDLE and must close it after every
    // target API has imported it.
    Result export_shared_resource(rhi::Device device, rhi::Resource resource, ExternalHandle& out) noexcept;
	Result export_shared_heap(rhi::Device device, rhi::Heap heap, ExternalHandle& out) noexcept;
    Result export_shared_timeline(rhi::Device device, rhi::Timeline timeline, ExternalHandle& out) noexcept;

    inline ID3D12Device* get_device(rhi::Device d) {
        D3D12DeviceInfo info{};
        if (!QueryNativeDevice(d, RHI_IID_D3D12_DEVICE, &info, sizeof(info))) return nullptr;
        return static_cast<ID3D12Device*>(info.device);
    }
    inline IDXGIFactory7* get_factory(rhi::Device d) {
        D3D12DeviceInfo info{};
        if (!QueryNativeDevice(d, RHI_IID_D3D12_DEVICE, &info, sizeof(info))) return nullptr;
        return static_cast<IDXGIFactory7*>(info.factory);
    }
    inline IDXGIAdapter4* get_adapter(rhi::Device d) {
        D3D12DeviceInfo info{};
        if (!QueryNativeDevice(d, RHI_IID_D3D12_DEVICE, &info, sizeof(info))) return nullptr;
        return static_cast<IDXGIAdapter4*>(info.adapter);
    }
    inline uint64_t get_adapter_luid(rhi::Device d) {
#if !BASICRHI_ENABLE_D3D12
        (void)d;
        return 0;
#else
        auto* adapter = get_adapter(d);
        if (!adapter) return 0;
        DXGI_ADAPTER_DESC3 desc{};
        if (FAILED(adapter->GetDesc3(&desc))) return 0;
        return static_cast<uint64_t>(static_cast<uint32_t>(desc.AdapterLuid.LowPart)) |
            (static_cast<uint64_t>(static_cast<uint32_t>(desc.AdapterLuid.HighPart)) << 32u);
#endif
    }
    inline ID3D12CommandQueue* get_queue(rhi::Queue q) {
        D3D12QueueInfo info{};
        if (!QueryNativeQueue(q, RHI_IID_D3D12_QUEUE, &info, sizeof(info))) return nullptr;
        return static_cast<ID3D12CommandQueue*>(info.queue);
    }
    inline ID3D12GraphicsCommandList* get_cmd_list(rhi::CommandList cl) {
        D3D12CmdListInfo info{};
        if (!QueryNativeCmdList(cl, RHI_IID_D3D12_CMD_LIST, &info, sizeof(info))) return nullptr;
        return static_cast<ID3D12GraphicsCommandList*>(info.cmdList);
    }
    inline ID3D12GraphicsCommandList* get_streamline_cmd_list(rhi::CommandList cl) {
        D3D12CmdListInfo info{};
        if (!QueryNativeCmdList(cl, RHI_IID_D3D12_STREAMLINE_CMD_LIST, &info, sizeof(info))) return nullptr;
        return static_cast<ID3D12GraphicsCommandList*>(info.cmdList);
    }
    inline ID3D12CommandAllocator* get_allocator(rhi::CommandList cl) {
        D3D12CmdListInfo info{};
        if (!QueryNativeCmdList(cl, RHI_IID_D3D12_CMD_LIST, &info, sizeof(info))) return nullptr;
        return static_cast<ID3D12CommandAllocator*>(info.allocator);
    }
    inline IDXGISwapChain3* get_swapchain(rhi::Swapchain sc) {
        D3D12SwapchainInfo info{};
        if (!QueryNativeSwapchain(sc, RHI_IID_D3D12_SWAPCHAIN, &info, sizeof(info))) return nullptr;
        return static_cast<IDXGISwapChain3*>(info.swapchain);
    }
    inline ID3D12Resource* get_resource(rhi::Resource h) {
		D3D12ResourceInfo info{};
		if (!QueryNativeResource(h, RHI_IID_D3D12_RESOURCE, &info, sizeof(info))) return nullptr;
		return static_cast<ID3D12Resource*>(info.resource);
	}
	/** @brief A buffer's resource and the byte offset where the buffer starts in it (a packed buffer shares its resource). */
	inline ID3D12Resource* get_buffer_range(rhi::Resource h, uint64_t& offset) {
		D3D12BufferRangeInfo info{};
		offset = 0;
		if (!QueryNativeResource(h, RHI_IID_D3D12_BUFFER_RANGE, &info, sizeof(info))) return nullptr;
		offset = info.offset;
		return static_cast<ID3D12Resource*>(info.resource);
	}
    inline ID3D12Heap* get_heap(rhi::Heap h) {
        D3D12HeapInfo info{};
		if (!QueryNativeHeap(h, RHI_IID_D3D12_HEAP, &info, sizeof(info))) return nullptr;
		return static_cast<ID3D12Heap*>(info.heap);
	}
    inline ID3D12QueryHeap* get_querypool(rhi::QueryPool qp) {
		D3D12QueryPoolInfo info{};
		if (!QueryNativeQueryPool(qp, RHI_IID_D3D12_QUERY_POOL, &info, sizeof(info))) return nullptr;
		return static_cast<ID3D12QueryHeap*>(info.queryPool);
	}
    inline ID3D12PipelineState* get_pipeline(rhi::Pipeline p) {
        D3D12PipelineInfo info{};
        if (!QueryNativePipeline(p, RHI_IID_D3D12_PIPELINE, &info, sizeof(info))) return nullptr;
        return static_cast<ID3D12PipelineState*>(info.pipeline);
	}
    inline ID3D12RootSignature* get_pipeline_layout(rhi::PipelineLayout pl) {
        D3D12PipelineLayoutInfo info{};
        if (!QueryNativePipelineLayout(pl, RHI_IID_D3D12_PIPELINE_LAYOUT, &info, sizeof(info))) return nullptr;
        return static_cast<ID3D12RootSignature*>(info.layout);
	}
    inline ID3D12CommandSignature* get_command_signature(rhi::CommandSignature cs) {
        D3D12CommandSignatureInfo info{};
        if (!QueryNativeCommandSignature(cs, RHI_IID_D3D12_COMMAND_SIGNATURE, &info, sizeof(info))) return nullptr;
        return static_cast<ID3D12CommandSignature*>(info.cmdSig);
	}
    inline ID3D12DescriptorHeap* get_descriptor_heap(rhi::DescriptorHeap dh) {
        D3D12DescriptorHeapInfo info{};
        if (!QueryNativeDescriptorHeap(dh, RHI_IID_D3D12_DESCRIPTOR_HEAP, &info, sizeof(info))) return nullptr;
        return static_cast<ID3D12DescriptorHeap*>(info.descHeap);
	}
    inline ID3D12Fence* get_timeline(rhi::Timeline t) {
        D3D12TimelineInfo info{};
        if (!QueryNativeTimeline(t, RHI_IID_D3D12_TIMELINE, &info, sizeof(info))) return nullptr;
        return static_cast<ID3D12Fence*>(info.timeline);
	}
    inline ID3D12StateObject* get_work_graph(rhi::WorkGraph wg) {
        D3D12WorkGraphInfo info{};
        if (!QueryNativeWorkGraph(wg, RHI_IID_D3D12_WORK_GRAPH, &info, sizeof(info))) return nullptr;
        return static_cast<ID3D12StateObject*>(info.workGraph);
    }
} // namespace rhi::dx12
