// rhi-F2: a spare queue of an adopted device keeps the submission log of its last owner when CreateQueue hands it out again, while its
// progress starts at 0 again. The old entries then read as pending, and a timeline whose work finished long ago is treated as in use.
// Expected value: destroying an idle timeline destroys its semaphore at once, as d_destroyTimeline does when no pending submission names it
// (and as the control does on the same queue before it was given back).
// The test is the host: it makes the VkDevice, as tests/VulkanAdoptionSmoke.cpp does. The submissions only signal timelines.
// Exit codes: 0 pass, 1 the bug is there, 2 a control or the setup failed, 77 no suitable Vulkan device.
#include "rhi.h"
#include "rhi_helpers.h"
#include "rhi_interop_vulkan.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {
	constexpr int kPass = 0;
	constexpr int kBug = 1;
	constexpr int kBroken = 2;
	constexpr int kSkip = 77;

	int Broken(const char* what) {
		std::printf("CONTROL failed: %s\n", what);
		return kBroken;
	}

	struct HostDevice {
		VkInstance instance = VK_NULL_HANDLE;
		VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
		VkDevice device = VK_NULL_HANDLE;
		VkQueue queues[2]{};
		uint32_t family = UINT32_MAX;
		std::vector<const char*> extensions;
		VkPhysicalDeviceFeatures2 features{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
		VkPhysicalDeviceVulkan12Features vulkan12{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
		VkPhysicalDeviceVulkan13Features vulkan13{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
		VkPhysicalDeviceDescriptorHeapFeaturesEXT descriptorHeap{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_FEATURES_EXT };
	};

	bool HasDeviceExtension(VkPhysicalDevice device, const char* name) {
		uint32_t count = 0;
		vkEnumerateDeviceExtensionProperties(device, nullptr, &count, nullptr);
		std::vector<VkExtensionProperties> props(count);
		vkEnumerateDeviceExtensionProperties(device, nullptr, &count, props.data());
		for (const auto& p : props)
			if (std::strcmp(p.extensionName, name) == 0) return true;
		return false;
	}

	// A device with two queues of one graphics family: the first is the host's, the second is spare.
	int CreateHostDevice(HostDevice& host) {
		if (volkInitialize() != VK_SUCCESS) return kSkip;
		VkApplicationInfo app{ VK_STRUCTURE_TYPE_APPLICATION_INFO };
		app.pApplicationName = "SpareQueueLogHost";
		app.apiVersion = VK_API_VERSION_1_3;
		VkInstanceCreateInfo instanceInfo{ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
		instanceInfo.pApplicationInfo = &app;
		if (vkCreateInstance(&instanceInfo, nullptr, &host.instance) != VK_SUCCESS) return kSkip;
		volkLoadInstanceOnly(host.instance);

		uint32_t count = 0;
		vkEnumeratePhysicalDevices(host.instance, &count, nullptr);
		std::vector<VkPhysicalDevice> devices(count);
		vkEnumeratePhysicalDevices(host.instance, &count, devices.data());
		for (VkPhysicalDevice candidate : devices) {
			if (!HasDeviceExtension(candidate, VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME) || !HasDeviceExtension(candidate, VK_KHR_MAINTENANCE_5_EXTENSION_NAME)) continue;
			uint32_t familyCount = 0;
			vkGetPhysicalDeviceQueueFamilyProperties(candidate, &familyCount, nullptr);
			std::vector<VkQueueFamilyProperties> families(familyCount);
			vkGetPhysicalDeviceQueueFamilyProperties(candidate, &familyCount, families.data());
			constexpr VkQueueFlags kWanted = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
			for (uint32_t i = 0; i < familyCount && host.family == UINT32_MAX; ++i)
				if ((families[i].queueFlags & kWanted) == kWanted && families[i].queueCount >= 2) host.family = i;
			if (host.family != UINT32_MAX) {
				host.physicalDevice = candidate;
				break;
			}
		}
		if (!host.physicalDevice) return kSkip;

		host.extensions = { VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME, VK_KHR_MAINTENANCE_5_EXTENSION_NAME };
		host.vulkan12.bufferDeviceAddress = VK_TRUE;
		host.vulkan12.timelineSemaphore = VK_TRUE;
		host.vulkan12.descriptorIndexing = VK_TRUE;
		host.vulkan12.runtimeDescriptorArray = VK_TRUE;
		host.vulkan12.scalarBlockLayout = VK_TRUE;
		host.vulkan13.dynamicRendering = VK_TRUE;
		host.vulkan13.synchronization2 = VK_TRUE;
		host.vulkan13.maintenance4 = VK_TRUE;
		host.descriptorHeap.descriptorHeap = VK_TRUE;
		host.features.pNext = &host.vulkan12;
		host.vulkan12.pNext = &host.vulkan13;
		host.vulkan13.pNext = &host.descriptorHeap;

		const float priorities[2] = { 1.0f, 1.0f };
		VkDeviceQueueCreateInfo queueInfo{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
		queueInfo.queueFamilyIndex = host.family;
		queueInfo.queueCount = 2;
		queueInfo.pQueuePriorities = priorities;
		VkDeviceCreateInfo deviceInfo{ VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
		deviceInfo.pNext = &host.features;
		deviceInfo.queueCreateInfoCount = 1;
		deviceInfo.pQueueCreateInfos = &queueInfo;
		deviceInfo.enabledExtensionCount = static_cast<uint32_t>(host.extensions.size());
		deviceInfo.ppEnabledExtensionNames = host.extensions.data();
		if (vkCreateDevice(host.physicalDevice, &deviceInfo, nullptr, &host.device) != VK_SUCCESS) return kBroken;
		volkLoadDevice(host.device);
		for (uint32_t i = 0; i < 2; ++i) vkGetDeviceQueue(host.device, host.family, i, &host.queues[i]);
		return kPass;
	}

	int Run(const HostDevice& host) {
		rhi::vulkan::AdoptedVulkanDeviceInfo info{};
		info.getInstanceProcAddr = vkGetInstanceProcAddr;
		info.instance = host.instance;
		info.instanceApiVersion = VK_API_VERSION_1_3;
		info.physicalDevice = host.physicalDevice;
		info.device = host.device;
		info.enabledDeviceExtensions = host.extensions.data();
		info.enabledDeviceExtensionCount = static_cast<uint32_t>(host.extensions.size());
		info.enabledFeatureChain = &host.features;
		info.queues[0] = { host.queues[0], host.family, 0 };
		const rhi::vulkan::AdoptedQueue spare{ host.queues[1], host.family, 1 };
		info.spareQueues = &spare;
		info.spareQueueCount = 1;
		rhi::DevicePtr device;
		if (rhi::Failed(rhi::vulkan::AdoptVulkanDevice(info, device))) return Broken("AdoptVulkanDevice");

		rhi::Queue queue;
		if (rhi::Failed(device->CreateQueue(rhi::QueueKind::Copy, "First owner", queue)) || rhi::vulkan::get_queue(queue) != host.queues[1])
			return Broken("the spare queue");

		// Makes a timeline that the queue signals `values` times, and waits for all of it.
		const auto use = [&](rhi::TimelinePtr& timeline, uint64_t values) {
			if (rhi::Failed(device->CreateTimeline(timeline, 0, "Spare queue log"))) return false;
			for (uint64_t value = 1; value <= values; ++value)
				if (rhi::Failed(queue.Signal({ timeline->GetHandle(), value }))) return false;
			return rhi::IsOk(timeline->HostWait(values)) && rhi::IsOk(device->WaitIdle());
		};
		// Semaphores the driver was told to destroy when the timeline goes.
		const auto destroyed = [&](rhi::TimelinePtr& timeline) {
			const uint64_t before = rhi::vulkan::GetDriverCallCounts().semaphoresDestroyed;
			timeline.Reset();
			return rhi::vulkan::GetDriverCallCounts().semaphoresDestroyed - before;
		};

		rhi::TimelinePtr control, kept, next;
		if (!use(control, 4)) return Broken("the submissions of the first owner");
		if (const uint64_t count = destroyed(control); count != 1) {
			std::printf("CONTROL failed: an idle timeline's destruction destroyed %llu semaphores, not 1\n", static_cast<unsigned long long>(count));
			return kBroken;
		}
		if (!use(kept, 4)) return Broken("the last submissions of the first owner");
		std::printf("CONTROL ok\n");

		device->DestroyQueue(queue.GetQueueHandle());
		if (rhi::Failed(device->CreateQueue(rhi::QueueKind::Copy, "Second owner", queue)) || rhi::vulkan::get_queue(queue) != host.queues[1])
			return Broken("the spare queue is handed out again");
		if (!use(next, 1)) return Broken("the submission of the second owner");
		const uint64_t count = destroyed(kept);
		next.Reset();
		device->DestroyQueue(queue.GetQueueHandle());
		if (count != 1) {
			std::printf("BUG F2: expected the idle timeline's semaphore destroyed at once (1), got %llu: the queue's new owner still has the old owner's "
				"submissions in its log, and they read as pending\n", static_cast<unsigned long long>(count));
			return kBug;
		}
		return kPass;
	}
}

int main() {
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	HostDevice host;
	int result = CreateHostDevice(host);
	if (result == kSkip) std::printf("no Vulkan device with VK_EXT_descriptor_heap and two graphics queues, skipped\n");
	else if (result == kBroken) std::printf("CONTROL failed: the host's device\n");
	else result = Run(host);
	if (host.device) {
		vkDeviceWaitIdle(host.device);
		vkDestroyDevice(host.device, nullptr);
	}
	if (host.instance) vkDestroyInstance(host.instance, nullptr);
	return result;
}
