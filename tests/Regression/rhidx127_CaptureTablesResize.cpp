// Review 2026-12-26, round 7, rhidx12-F1: with the capture tables on (rhi::dx12::EnableCaptureTables), a render target view on a swapchain
// image leaves a reference to that image in the tables, and DXGI refuses ResizeBuffers while a buffer reference is held.
// A destroyed swapchain's images are let go of too: the window takes a new swapchain. The control does the same view and resize with the tables off. Nothing is recorded, submitted or presented.
// Returns 0: correct, 1: the bug, 2: a control or the setup failed, 77: no device, window or swapchain.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include "rhi.h"
#include "rhi_interop.h"

#include <cstdio>

namespace {
	constexpr int kOk = 0, kBug = 1, kBroken = 2, kSkipped = 77;
	constexpr uint32_t kSize = 128, kBuffers = 3;
	constexpr rhi::Format kFormat = rhi::Format::R8G8B8A8_UNorm;

	/** Views on every image, as a renderer makes them. */
	bool MakeViews(rhi::Device& device, rhi::Swapchain& swapchain, rhi::DescriptorHeapHandle heap) {
		for (uint32_t i = 0; i < kBuffers; ++i)
			if (!rhi::IsOk(device.CreateRenderTargetView({ heap, i }, swapchain.Image(i), {}))) return false;
		return true;
	}

	int Run(HWND window) {
		rhi::DeviceCreateInfo info{};
		info.backend = rhi::Backend::D3D12;
		rhi::DevicePtr devicePtr;
		if (!rhi::IsOk(rhi::CreateD3D12Device(info, devicePtr))) {
			std::puts("SKIPPED: no D3D12 device");
			return kSkipped;
		}
		rhi::Device& device = devicePtr.Get();
		rhi::DescriptorHeapDesc heapDesc{};
		heapDesc.type = rhi::DescriptorHeapType::RTV;
		heapDesc.capacity = kBuffers;
		heapDesc.shaderVisible = false;
		heapDesc.debugName = "RegressionRtv";
		rhi::DescriptorHeapPtr heap;
		if (!rhi::IsOk(device.CreateDescriptorHeap(heapDesc, heap))) {
			std::puts("CONTROL failed: CreateDescriptorHeap");
			return kBroken;
		}
		rhi::SwapchainPtr swapchainPtr;
		if (!rhi::IsOk(device.CreateSwapchain(window, kSize, kSize, kFormat, kBuffers, false, swapchainPtr))) {
			std::puts("SKIPPED: no swapchain");
			return kSkipped;
		}
		rhi::Swapchain& swapchain = swapchainPtr.Get();

		if (!MakeViews(device, swapchain, heap->GetHandle()) || !rhi::IsOk(swapchain.ResizeBuffers(kBuffers, kSize * 2, kSize * 2, kFormat, 0))) {
			std::puts("CONTROL failed: views and ResizeBuffers with the capture tables off");
			return kBroken;
		}
		std::puts("CONTROL ok");
		std::fflush(stdout);

		rhi::dx12::EnableCaptureTables(device);
		if (!MakeViews(device, swapchain, heap->GetHandle())) {
			std::puts("CONTROL failed: views with the capture tables on");
			return kBroken;
		}
		const rhi::Result resized = swapchain.ResizeBuffers(kBuffers, kSize, kSize, kFormat, 0);
		if (!rhi::IsOk(resized)) {
			std::printf("BUG F1: expected ResizeBuffers to give Ok with the capture tables on, got %s\n", rhi::ResultName(resized));
			return kBug;
		}
		if (!MakeViews(device, swapchain, heap->GetHandle())) {
			std::puts("CONTROL failed: views after the resize");
			return kBroken;
		}
		swapchainPtr.Reset();
		const rhi::Result again = device.CreateSwapchain(window, kSize, kSize, kFormat, kBuffers, false, swapchainPtr);
		if (!rhi::IsOk(again)) {
			std::printf("BUG F1: expected a second swapchain on the window to give Ok once the first is destroyed, got %s\n", rhi::ResultName(again));
			return kBug;
		}
		std::puts("OK F1");
		return kOk;
	}
}

int main() {
	const HINSTANCE instance = GetModuleHandleW(nullptr);
	WNDCLASSW windowClass{};
	windowClass.lpfnWndProc = &DefWindowProcW;
	windowClass.hInstance = instance;
	windowClass.lpszClassName = L"RegressionRhidx127Window";
	RegisterClassW(&windowClass);
	const HWND window = CreateWindowExW(0, windowClass.lpszClassName, L"RegressionRhidx127", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 320, 240, nullptr,
		nullptr, instance, nullptr);
	if (!window) {
		std::puts("SKIPPED: no window");
		return kSkipped;
	}
	const int status = Run(window);
	DestroyWindow(window);
	return status;
}
