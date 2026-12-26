// Review 2026-12-26, round 6, area rhivk, finding F1: the frame latency wait of a swapchain made for a presentation layer.
// GPU: two small windows, a few presents each. Nothing is drawn and every wait is a CPU wait with a short timeout.
// A swapchain with SwapchainDesc::presentationLayer presents without a pNext chain (rhi.h), so without a present id, and its
// Caps().presentWait is false. Expected values, from rhi.h: WaitForFrameLatency then waits for the frame to finish on the GPU (Ok here,
// the presents have no work), and WaitForPresent is Unsupported.
// Exit codes: 0 pass, 1 the bug is there, 2 a control or the setup failed, 77 no Vulkan device or no present wait on it.
#include "rhi.h"

#include <cstdint>
#include <cstdio>

#include <Windows.h>

namespace {
	constexpr int kPass = 0;
	constexpr int kBug = 1;
	constexpr int kBroken = 2;
	constexpr int kSkip = 77;
	constexpr uint64_t kTimeoutNs = 1'000'000'000ull;
	constexpr int kFrames = 4;

	int Broken(const char* what) {
		std::printf("CONTROL failed: %s\n", what);
		return kBroken;
	}

	bool Usable(rhi::Result result) { return result == rhi::Result::Ok || result == rhi::Result::ModeChanged; }

	void PumpMessages() {
		MSG message{};
		while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
			TranslateMessage(&message);
			DispatchMessageW(&message);
		}
	}

	HWND MakeWindow() {
		HWND window = CreateWindowExW(0, L"Review6RhivkWindow", L"Regression_rhivk6", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 320, 240, nullptr,
			nullptr, GetModuleHandleW(nullptr), nullptr);
		if (window) ShowWindow(window, SW_SHOWNOACTIVATE);
		return window;
	}

	// What one swapchain answered after kFrames presents.
	struct Answers {
		rhi::SwapchainCaps caps{};
		rhi::Result frameLatency = rhi::Result::Failed;
		rhi::Result present = rhi::Result::Failed;
	};

	// Null on success, else what failed.
	const char* Measure(rhi::Device& device, HWND window, bool presentationLayer, Answers& out) {
		RECT client{};
		GetClientRect(window, &client);
		rhi::SwapchainDesc desc{};
		desc.hwnd = window;
		desc.width = static_cast<uint32_t>(client.right - client.left);
		desc.height = static_cast<uint32_t>(client.bottom - client.top);
		desc.format = rhi::Format::R8G8B8A8_UNorm;
		desc.bufferCount = 3;
		desc.allowTearing = true;
		desc.presentationLayer = presentationLayer;
		rhi::SwapchainPtr swapchain;
		if (rhi::Failed(device.CreateSwapchain(desc, swapchain)) || !swapchain) return "CreateSwapchain";
		rhi::Swapchain& sc = swapchain.Get();
		if (sc.SetMaximumFrameLatency(1) != rhi::Result::Ok) return "SetMaximumFrameLatency";
		out.caps = sc.Caps();
		// Nothing is drawn: an image used for the first time is moved to the present layout by its acquire.
		for (int frame = 0; frame < kFrames; ++frame) {
			(void)sc.CurrentImageIndex();
			if (!Usable(sc.Present(false))) return "Present";
			PumpMessages();
		}
		if (sc.PresentCount() != kFrames) return "PresentCount counts the presents";
		// The work is finished on the GPU, so a wait for that is over at once.
		if (device.WaitIdle() != rhi::Result::Ok) return "WaitIdle";
		out.frameLatency = sc.WaitForFrameLatency(kTimeoutNs);
		out.present = sc.WaitForPresent(sc.PresentCount(), kTimeoutNs);
		return nullptr;
	}

	int Run(rhi::Device& device, HWND plainWindow, HWND layerWindow) {
		Answers plain;
		if (const char* failed = Measure(device, plainWindow, false, plain)) return Broken(failed);
		if (!plain.caps.presentWait) {
			std::printf("the device has no present wait, skipped\n");
			return kSkip;
		}
		if (plain.frameLatency != rhi::Result::Ok || plain.present != rhi::Result::Ok) return Broken("both waits of a plain swapchain return Ok");

		Answers layer;
		if (const char* failed = Measure(device, layerWindow, true, layer)) return Broken(failed);
		if (!layer.caps.presentationLayer || layer.caps.presentWait) return Broken("the second swapchain is a presentation layer's, without present wait");
		std::printf("CONTROL ok\n");

		int code = kPass;
		if (layer.frameLatency != rhi::Result::Ok) {
			std::printf("BUG F1: expected Ok from WaitForFrameLatency with every frame finished, got %s\n", rhi::ResultName(layer.frameLatency));
			code = kBug;
		}
		if (layer.present != rhi::Result::Unsupported) {
			std::printf("BUG F1: expected Unsupported from WaitForPresent without Caps().presentWait, got %s\n", rhi::ResultName(layer.present));
			code = kBug;
		}
		return code;
	}
}

int main() {
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	rhi::DeviceCreateInfo createInfo{};
	createInfo.backend = rhi::Backend::Vulkan;
	rhi::DevicePtr device;
	const rhi::Result created = rhi::CreateVulkanDevice(createInfo, device);
	if (created != rhi::Result::Ok) {
		std::printf("no Vulkan device (%s), skipped\n", rhi::ResultName(created));
		return kSkip;
	}
	WNDCLASSW windowClass{};
	windowClass.lpfnWndProc = DefWindowProcW;
	windowClass.hInstance = GetModuleHandleW(nullptr);
	windowClass.lpszClassName = L"Review6RhivkWindow";
	RegisterClassW(&windowClass);
	HWND plainWindow = MakeWindow();
	HWND layerWindow = MakeWindow();
	if (!plainWindow || !layerWindow) return Broken("CreateWindowExW");
	const int code = Run(device.Get(), plainWindow, layerWindow);
	(void)device->WaitIdle();
	DestroyWindow(layerWindow);
	DestroyWindow(plainWindow);
	return code;
}
