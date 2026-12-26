// Review 2026-12-26, area rhivk, finding F1: a present after a failed acquire.
// GPU: a small window and a few presents. The failing calls are answered here and never reach the driver.
// This executable plays the host's Streamline interposer, as PresentationLayerSmoke does: its exports hand BasicRHI swapchain
// functions that note which images are acquired. One vkAcquireNextImageKHR answers VK_ERROR_OUT_OF_DATE_KHR, as after a window
// resize. Vulkan lets a present name only an image that was acquired and not presented since
// (VUID-VkPresentInfoKHR-pImageIndices-01430), so no later Present may name another.
// Exit codes: 0 pass, 1 the bug is there, 2 a control or the setup failed, 77 no Vulkan device.
#include "rhi.h"
#include "rhi_interop_vulkan.h"
#include "sl.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <utility>

#include <Windows.h>

namespace {
	constexpr int kPass = 0;
	constexpr int kBug = 1;
	constexpr int kBroken = 2;
	constexpr int kSkip = 77;

	namespace fake {
		std::mutex mutex;
		std::set<std::pair<VkSwapchainKHR, uint32_t>> acquired;  // acquired and not presented since
		std::atomic<bool> failNextAcquire{ false };
		std::atomic<bool> suboptimalAcquires{ false };
		std::atomic<uint32_t> acquires{ 0 };
		std::atomic<uint32_t> presents{ 0 };
		std::atomic<uint32_t> invalidPresents{ 0 };
		PFN_vkGetInstanceProcAddr realGetInstanceProcAddr = nullptr;
		PFN_vkGetDeviceProcAddr realGetDeviceProcAddr = nullptr;
		PFN_vkAcquireNextImageKHR realAcquire = nullptr;
		PFN_vkQueuePresentKHR realPresent = nullptr;

		// The acquire thread calls this too.
		VkResult VKAPI_CALL AcquireNextImage(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* index) {
			if (failNextAcquire.exchange(false)) return VK_ERROR_OUT_OF_DATE_KHR;
			const VkResult result = realAcquire(device, swapchain, timeout, semaphore, fence, index);
			if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) {
				acquires.fetch_add(1);
				const std::lock_guard lock(mutex);
				acquired.insert({ swapchain, *index });
			}
			return result == VK_SUCCESS && suboptimalAcquires.load() ? VK_SUBOPTIMAL_KHR : result;
		}

		VkResult VKAPI_CALL QueuePresent(VkQueue queue, const VkPresentInfoKHR* info) {
			presents.fetch_add(1);
			{
				const std::lock_guard lock(mutex);
				if (acquired.erase({ info->pSwapchains[0], info->pImageIndices[0] }) == 0) {
					invalidPresents.fetch_add(1);
					// Not passed on. The answer makes BasicRHI build the swapchain again, which it can.
					return VK_ERROR_OUT_OF_DATE_KHR;
				}
			}
			return realPresent(queue, info);
		}

		PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char* name) {
			const PFN_vkVoidFunction real = realGetDeviceProcAddr(device, name);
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
		if (fake::acquires.load() < 4 || fake::presents.load() != 4 || fake::invalidPresents.load() != 0)
			return Broken("each of four presents names an acquired image, through this executable's functions");
		std::printf("CONTROL ok\n");

		// This present shows an image that is already acquired; the acquire of the image after it fails. The first call finishes
		// the acquire in flight, so the failure cannot hit that one.
		(void)sc.CurrentImageIndex();
		fake::failNextAcquire.store(true);
		if (!Usable(sc.Present(false))) return Broken("the present before the failing acquire");
		(void)sc.CurrentImageIndex();
		if (fake::failNextAcquire.load()) return Broken("the acquire after that present was made, and failed");
		const rhi::Result reported = sc.Present(false);
		// The host learns of it here. Frames it already queued still present before it resizes (RendererFrameRendering.cpp).
		(void)sc.CurrentImageIndex();
		const rhi::Result next = sc.Present(false);
		const uint32_t invalid = fake::invalidPresents.load();
		std::printf("the present after the failed acquire returned %s, the one after it %s\n", rhi::ResultName(reported), rhi::ResultName(next));
		if (invalid != 0) {
			std::printf("BUG F1: expected 0 presents of an image that was not acquired, got %u\n", invalid);
			return kBug;
		}

		// The first acquire after a resize is out of date: the window changed again. The swapchain exists, and a present remakes it.
		(void)sc.CurrentImageIndex();  // finishes the acquire in flight, so the failure can't hit that one
		fake::failNextAcquire.store(true);
		const rhi::Result resized = sc.ResizeBuffers(3, width, height, desc.format, 0);
		if (fake::failNextAcquire.load()) return Broken("the resize acquired an image");
		if (resized != rhi::Result::Ok || sc.ImageStatus() != rhi::Result::ModeChanged) {
			std::printf("BUG: a resize whose first acquire is out of date returned %s, image status %s\n", rhi::ResultName(resized), rhi::ResultName(sc.ImageStatus()));
			return kBug;
		}
		const rhi::ResourceHandle before = sc.Image(0);
		if (sc.Present(false) != rhi::Result::ModeChanged || sc.Image(0) == before || sc.ImageStatus() != rhi::Result::Ok) {
			std::printf("BUG: the present after it did not make new images\n");
			return kBug;
		}
		if (!Usable(sc.Present(false))) return Broken("a present after the remake");

		// The same while a swapchain is made.
		(void)device.WaitIdle();
		swapchain.Reset();
		fake::failNextAcquire.store(true);
		rhi::SwapchainPtr made;
		const rhi::Result createdAgain = device.CreateSwapchain(desc, made);
		if (fake::failNextAcquire.load()) return Broken("the creation acquired an image");
		if (createdAgain != rhi::Result::Ok || !made) {
			std::printf("BUG: CreateSwapchain returned %s and %s swapchain\n", rhi::ResultName(createdAgain), made ? "a" : "no");
			return kBug;
		}
		(void)made->Present(false);
		if (!Usable(made->Present(false)) || made->ImageStatus() != rhi::Result::Ok) return Broken("presents after the creation");

		// Suboptimal is the answer of a surface that changed, and of some surfaces always. Only the first asks for a new swapchain.
		fake::suboptimalAcquires.store(true);
		if (made->ResizeBuffers(3, width, height, desc.format, 0) != rhi::Result::Ok) return Broken("a resize with a suboptimal acquire");
		for (int frame = 0; frame < 4; ++frame) {
			(void)made->CurrentImageIndex();
			if (const rhi::Result result = made->Present(false); result != rhi::Result::Ok) {
				std::printf("BUG: present %d on an always suboptimal surface returned %s\n", frame, rhi::ResultName(result));
				return kBug;
			}
			PumpMessages();
		}
		fake::suboptimalAcquires.store(false);
		return kPass;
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
	const wchar_t* className = L"ReviewRhivkPresentWindow";
	HINSTANCE instance = GetModuleHandleW(nullptr);
	WNDCLASSW windowClass{};
	windowClass.lpfnWndProc = WindowProc;
	windowClass.hInstance = instance;
	windowClass.lpszClassName = className;
	RegisterClassW(&windowClass);
	HWND window = CreateWindowExW(0, className, L"Regression_rhivk", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 320, 240, nullptr, nullptr, instance, nullptr);
	if (!window) return Broken("CreateWindowExW");
	ShowWindow(window, SW_SHOWNOACTIVATE);
	RECT client{};
	GetClientRect(window, &client);
	const int code = Run(device.Get(), window, static_cast<uint32_t>(client.right - client.left), static_cast<uint32_t>(client.bottom - client.top));
	(void)device->WaitIdle();
	DestroyWindow(window);
	return code;
}
