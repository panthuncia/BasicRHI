// A window is minimized while its owner keeps presenting, then restored.
// A minimized Win32 window's surface has the extent 0x0 (VK_KHR_win32_surface: currentExtent is the window's client size), and Vulkan
// makes no swapchain of that size (VUID-VkSwapchainCreateInfoKHR-imageExtent-01689: both members must be non-zero). A create call also
// retires the swapchain it names as old, even when it fails, and a retired one may not be named again
// (VUID-VkSwapchainCreateInfoKHR-oldSwapchain-01933). So presenting to a minimized window must ask for no swapchain at all, and the
// presents after the restore must show images again.
// GPU: a small window and a few presents. This executable plays the host's Streamline interposer, as PresentationLayerSmoke does. While
// the window is minimized its exports answer the acquires and presents with VK_ERROR_OUT_OF_DATE_KHR, as a driver may, and an invalid
// create is counted and answered here: none of them reaches the driver.
// Exit codes: 0 pass, 1 the bug is there, 2 a control or the setup failed, 77 no Vulkan device.
#include "rhi.h"
#include "rhi_interop_vulkan.h"
#include "sl.h"

#include <atomic>
#include <cstdio>
#include <cstring>

#include <Windows.h>

namespace {
	constexpr int kPass = 0;
	constexpr int kBug = 1;
	constexpr int kBroken = 2;
	constexpr int kSkip = 77;
	constexpr int kMinimizedPresents = 5;

	namespace fake {
		std::atomic<bool> outOfDate{ false };           // the window is minimized
		std::atomic<uint32_t> acquires{ 0 };            // acquires that gave an image
		std::atomic<uint32_t> presents{ 0 };            // presents passed on to the driver
		std::atomic<uint32_t> outOfDateAnswers{ 0 };    // acquires and presents answered here
		std::atomic<uint32_t> creates{ 0 };             // every create call
		std::atomic<uint32_t> emptyCreates{ 0 };        // create calls with a zero extent
		std::atomic<uint32_t> retiredOldSwapchains{ 0 };  // create calls that name a swapchain an earlier call retired
		VkSwapchainKHR retired = VK_NULL_HANDLE;        // presenting thread only
		PFN_vkGetInstanceProcAddr realGetInstanceProcAddr = nullptr;
		PFN_vkGetDeviceProcAddr realGetDeviceProcAddr = nullptr;
		PFN_vkCreateSwapchainKHR realCreate = nullptr;
		PFN_vkAcquireNextImageKHR realAcquire = nullptr;
		PFN_vkQueuePresentKHR realPresent = nullptr;

		VkResult VKAPI_CALL CreateSwapchain(VkDevice device, const VkSwapchainCreateInfoKHR* info, const VkAllocationCallbacks* allocator, VkSwapchainKHR* out) {
			creates.fetch_add(1);
			if (info->oldSwapchain != VK_NULL_HANDLE && info->oldSwapchain == retired) retiredOldSwapchains.fetch_add(1);
			retired = info->oldSwapchain;
			if (info->imageExtent.width == 0 || info->imageExtent.height == 0) {
				emptyCreates.fetch_add(1);
				return VK_ERROR_INITIALIZATION_FAILED;
			}
			const VkResult result = realCreate(device, info, allocator, out);
			// BasicRHI destroys the old swapchain once the new one is made, so its handle value may come back.
			if (result == VK_SUCCESS) retired = VK_NULL_HANDLE;
			return result;
		}

		// The acquire thread calls this too.
		VkResult VKAPI_CALL AcquireNextImage(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* index) {
			if (outOfDate.load()) {
				outOfDateAnswers.fetch_add(1);
				return VK_ERROR_OUT_OF_DATE_KHR;
			}
			const VkResult result = realAcquire(device, swapchain, timeout, semaphore, fence, index);
			if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) acquires.fetch_add(1);
			return result;
		}

		VkResult VKAPI_CALL QueuePresent(VkQueue queue, const VkPresentInfoKHR* info) {
			if (outOfDate.load()) {
				outOfDateAnswers.fetch_add(1);
				return VK_ERROR_OUT_OF_DATE_KHR;
			}
			presents.fetch_add(1);
			return realPresent(queue, info);
		}

		PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char* name) {
			const PFN_vkVoidFunction real = realGetDeviceProcAddr(device, name);
			if (std::strcmp(name, "vkCreateSwapchainKHR") == 0) {
				realCreate = reinterpret_cast<PFN_vkCreateSwapchainKHR>(real);
				return reinterpret_cast<PFN_vkVoidFunction>(&CreateSwapchain);
			}
			if (std::strcmp(name, "vkAcquireNextImageKHR") == 0) {
				realAcquire = reinterpret_cast<PFN_vkAcquireNextImageKHR>(real);
				return reinterpret_cast<PFN_vkVoidFunction>(&AcquireNextImage);
			}
			if (std::strcmp(name, "vkQueuePresentKHR") == 0) {
				realPresent = reinterpret_cast<PFN_vkQueuePresentKHR>(real);
				return reinterpret_cast<PFN_vkVoidFunction>(&QueuePresent);
			}
			return real;
		}
	}
}

// The interposer exports BasicRHI resolves from DeviceCreateInfo::StreamlineHost::interposer (this executable).
extern "C" sl::Result FakeSlGetFeatureRequirements(int, void*) { return sl::Result::eErrorNotInitialized; }
extern "C" sl::Result FakeSlSetVulkanInfo(const void*) { return sl::Result::eOk; }
extern "C" PFN_vkVoidFunction VKAPI_CALL FakeVkGetInstanceProcAddr(VkInstance instance, const char* name) {
	if (!fake::realGetInstanceProcAddr) {
		fake::realGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(LoadLibraryW(L"vulkan-1.dll"), "vkGetInstanceProcAddr"));
	}
	if (std::strcmp(name, "vkGetDeviceProcAddr") == 0) {
		fake::realGetDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(fake::realGetInstanceProcAddr(instance, name));
		return reinterpret_cast<PFN_vkVoidFunction>(&fake::GetDeviceProcAddr);
	}
	return fake::realGetInstanceProcAddr(instance, name);
}
#pragma comment(linker, "/EXPORT:slShutdown")
#pragma comment(linker, "/EXPORT:slGetFeatureRequirements=FakeSlGetFeatureRequirements")
#pragma comment(linker, "/EXPORT:slSetVulkanInfo=FakeSlSetVulkanInfo")
#pragma comment(linker, "/EXPORT:vkGetInstanceProcAddr=FakeVkGetInstanceProcAddr")

namespace {
	LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
		return DefWindowProcW(hwnd, message, wParam, lParam);
	}

	void PumpMessages() {
		MSG message{};
		while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
			TranslateMessage(&message);
			DispatchMessageW(&message);
		}
	}

	int Broken(const char* what) {
		std::printf("CONTROL failed: %s\n", what);
		return kBroken;
	}

	bool Usable(rhi::Result result) { return result == rhi::Result::Ok || result == rhi::Result::ModeChanged; }

	bool ClientEmpty(HWND window) {
		RECT client{};
		return GetClientRect(window, &client) && (client.right <= client.left || client.bottom <= client.top);
	}

	int Run(rhi::Device& device, HWND window, uint32_t width, uint32_t height) {
		rhi::SwapchainDesc desc{};
		desc.hwnd = window;
		desc.width = width;
		desc.height = height;
		desc.format = rhi::Format::R8G8B8A8_UNorm;
		desc.bufferCount = 3;
		desc.allowTearing = true;
		desc.colorSpace = rhi::SwapchainColorSpace::SrgbNonlinear;
		desc.presentationLayer = false;
		rhi::SwapchainPtr swapchain;
		if (rhi::Failed(device.CreateSwapchain(desc, swapchain)) || !swapchain) return Broken("CreateSwapchain");
		rhi::Swapchain& sc = swapchain.Get();

		// Nothing is drawn: an image used for the first time is moved to the present layout by its acquire.
		for (int frame = 0; frame < 4; ++frame) {
			(void)sc.CurrentImageIndex();
			if (!Usable(sc.Present(false))) return Broken("a plain present");
			PumpMessages();
		}
		if (fake::creates.load() == 0 || fake::acquires.load() < 4 || fake::presents.load() != 4 || fake::emptyCreates.load() != 0)
			return Broken("four presents reach the driver, through this executable's functions");
		// Reading the index finishes the acquire in flight, so the acquire thread is idle while the window changes.
		(void)sc.CurrentImageIndex();

		ShowWindow(window, SW_SHOWMINNOACTIVE);
		PumpMessages();
		if (!IsIconic(window) || !ClientEmpty(window)) return Broken("the minimized window has no client area");
		std::printf("CONTROL ok\n");

		const uint32_t createsBefore = fake::creates.load();
		fake::outOfDate.store(true);
		rhi::Result minimized = rhi::Result::Ok;
		int otherPresents = 0, imagesClaimed = 0, otherResizes = 0;
		for (int frame = 0; frame < kMinimizedPresents; ++frame) {
			(void)sc.CurrentImageIndex();
			minimized = sc.Present(false);
			if (minimized != rhi::Result::PresentOccluded) ++otherPresents;
			if (sc.ImageStatus() == rhi::Result::Ok) ++imagesClaimed;
			// A host that resizes on its own path must not reach the driver either.
			const rhi::Result resizes[] = { sc.ResizeBuffers(3, width, height, desc.format, 0), sc.ResizeBuffersAfterFrames(3, width, height, desc.format, 0) };
			for (const rhi::Result resized : resizes)
				if (resized != rhi::Result::PresentOccluded) ++otherResizes;
			PumpMessages();
		}
		// A host that makes a new swapchain now (a change of the colour space) is told to ask again later, not that it failed.
		rhi::SwapchainPtr another;
		const rhi::Result createdMinimized = device.CreateSwapchain(desc, another);
		const uint32_t minimizedCreates = fake::creates.load() - createsBefore;
		const uint32_t emptyCreates = fake::emptyCreates.load();
		if (fake::outOfDateAnswers.load() == 0) return Broken("a present or an acquire of the minimized window was answered out of date");
		if (minimizedCreates > emptyCreates) return Broken("the driver gives a minimized window's surface the extent 0x0");
		std::printf("%d presents to the minimized window: %u create calls, the last present returned %s\n", kMinimizedPresents, minimizedCreates,
			rhi::ResultName(minimized));

		ShowWindow(window, SW_SHOWNOACTIVATE);
		PumpMessages();
		if (IsIconic(window) || ClientEmpty(window)) return Broken("the restored window has a client area");
		fake::outOfDate.store(false);
		const uint32_t presentsBefore = fake::presents.load();
		rhi::Result restored = rhi::Result::Ok;
		for (int frame = 0; frame < 4; ++frame) {
			(void)sc.CurrentImageIndex();
			restored = sc.Present(false);
			PumpMessages();
		}
		const uint32_t shown = fake::presents.load() - presentsBefore;
		const uint32_t retiredOld = fake::retiredOldSwapchains.load();

		int code = kPass;
		if (emptyCreates != 0) {
			std::printf("BUG: expected 0 swapchains of extent 0x0 asked for while the window is minimized, got %u in %d presents\n", emptyCreates,
				kMinimizedPresents);
			code = kBug;
		}
		if (otherPresents != 0 || otherResizes != 0) {
			std::printf("BUG: expected PresentOccluded from every present and resize of the minimized window, got %d other presents and %d other resizes\n",
				otherPresents, otherResizes);
			code = kBug;
		}
		if (createdMinimized != rhi::Result::PresentOccluded || another) {
			std::printf("BUG: expected PresentOccluded and no swapchain from a create for the minimized window, got %s and %s\n",
				rhi::ResultName(createdMinimized), another ? "one" : "none");
			code = kBug;
		}
		if (imagesClaimed != 0) {
			std::printf("BUG: expected ImageStatus to name no usable image after an acquire that was out of date, got Ok %d times\n", imagesClaimed);
			code = kBug;
		}
		if (retiredOld != 0) {
			std::printf("BUG: expected 0 create calls that name a retired swapchain as the old one, got %u\n", retiredOld);
			code = kBug;
		}
		// The first of the four may only make the swapchain again.
		if (shown < 3) {
			std::printf("BUG: expected at least 3 of 4 presents after the restore to show an image, got %u (the last returned %s)\n", shown,
				rhi::ResultName(restored));
			code = kBug;
		}
		return code;
	}
}

int main() {
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	rhi::DeviceCreateInfo::StreamlineHost host{};
	host.interposer = GetModuleHandleW(nullptr);
	rhi::DeviceCreateInfo createInfo{};
	createInfo.backend = rhi::Backend::Vulkan;
	createInfo.streamlineHost = &host;
	rhi::DevicePtr device;
	const rhi::Result created = rhi::CreateVulkanDevice(createInfo, device);
	if (created != rhi::Result::Ok) {
		std::printf("no Vulkan device (%s), skipped\n", rhi::ResultName(created));
		return kSkip;
	}
	const wchar_t* className = L"RegressionFrameMinimizedWindow";
	HINSTANCE instance = GetModuleHandleW(nullptr);
	WNDCLASSW windowClass{};
	windowClass.lpfnWndProc = WindowProc;
	windowClass.hInstance = instance;
	windowClass.lpszClassName = className;
	RegisterClassW(&windowClass);
	HWND window = CreateWindowExW(0, className, L"Regression_frame", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 320, 240, nullptr, nullptr, instance, nullptr);
	if (!window) return Broken("CreateWindowExW");
	ShowWindow(window, SW_SHOWNOACTIVATE);
	RECT client{};
	GetClientRect(window, &client);
	const int code = Run(device.Get(), window, static_cast<uint32_t>(client.right - client.left), static_cast<uint32_t>(client.bottom - client.top));
	(void)device->WaitIdle();
	DestroyWindow(window);
	return code;
}
