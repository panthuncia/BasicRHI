// rhi-F1: a submission takes the host's queue lock (QueueSubmissionHooks::lock) while it holds BasicRHI's own timeline lock, and takes the
// timeline lock again while it holds the host's. With one host lock for every queue, as Community Shaders and DXVK use, submissions on two
// queues from two threads then wait for each other for good.
// Expected value: both threads get the host's lock. ShareVulkanDevice allows any lock ("From then on every queue access BasicRHI makes takes
// hooks.lock"), and rhi_vulkan.h allows two queues to submit at the same time (VulkanQueueLock).
// The submissions only signal a timeline. The host's lock gives up after three seconds, so the test ends in both cases.
// Exit codes: 0 pass, 1 the bug is there, 2 a control or the setup failed, 77 no Vulkan device with two queues.
#include "rhi.h"
#include "rhi_helpers.h"
#include "rhi_interop_vulkan.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>

namespace {
	using namespace std::chrono_literals;

	constexpr int kPass = 0;
	constexpr int kBug = 1;
	constexpr int kBroken = 2;
	constexpr int kSkip = 77;

	enum class Role { Other, First, Second };
	thread_local Role t_role = Role::Other;
	thread_local bool t_owned = false;

	std::atomic<bool> g_firstInDriver{ false };
	std::atomic<bool> g_secondAtHostLock{ false };
	std::atomic<uint32_t> g_timeouts{ 0 };

	bool WaitFor(const std::atomic<bool>& flag, std::chrono::milliseconds limit) {
		const auto end = std::chrono::steady_clock::now() + limit;
		while (!flag.load()) {
			if (std::chrono::steady_clock::now() > end) return false;
			std::this_thread::sleep_for(1ms);
		}
		return true;
	}

	// The host's lock: one mutex for every queue, or one per queue (the control).
	struct HostLock {
		std::timed_mutex mutexes[2];
		VkQueue second = VK_NULL_HANDLE;
		bool perQueue = false;
		std::timed_mutex& Of(VkQueue queue) { return mutexes[perQueue && queue == second ? 1 : 0]; }
	};

	void Lock(void* user, VkQueue queue) {
		if (t_role == Role::Second) g_secondAtHostLock = true;
		t_owned = static_cast<HostLock*>(user)->Of(queue).try_lock_for(3s);
		if (!t_owned) ++g_timeouts;
	}
	void Unlock(void* user, VkQueue queue) {
		if (t_owned) static_cast<HostLock*>(user)->Of(queue).unlock();
		t_owned = false;
	}

	// Stands in for the device's vkQueueSubmit: the first thread stays in it until the second one asks for the host's lock.
	PFN_vkQueueSubmit g_realSubmit = nullptr;
	VKAPI_ATTR VkResult VKAPI_CALL SlowSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence) {
		if (t_role == Role::First) {
			g_firstInDriver = true;
			(void)WaitFor(g_secondAtHostLock, 2000ms);
		}
		return g_realSubmit(queue, count, submits, fence);
	}

	struct Outcome {
		bool met = false;  // both threads were inside at once, as the scenario needs
		bool submitted = false;
		uint32_t timeouts = 0;
	};

	Outcome Run(rhi::Queue first, rhi::Queue second, rhi::TimelinePoint firstPoint, rhi::TimelinePoint secondPoint) {
		g_firstInDriver = false;
		g_secondAtHostLock = false;
		g_timeouts = 0;
		rhi::Result results[2]{ rhi::Result::Failed, rhi::Result::Failed };
		std::thread a([&] {
			t_role = Role::First;
			results[0] = first.Signal(firstPoint);
		});
		std::thread b([&] {
			t_role = Role::Second;
			if (WaitFor(g_firstInDriver, 2000ms)) results[1] = second.Signal(secondPoint);
		});
		a.join();
		b.join();
		return { g_firstInDriver && g_secondAtHostLock, rhi::IsOk(results[0]) && rhi::IsOk(results[1]), g_timeouts.load() };
	}
}

int main() {
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	static HostLock perQueue, whole;  // outlive the device, which locks at its end too
	rhi::DeviceCreateInfo createInfo{};
	createInfo.backend = rhi::Backend::Vulkan;
	rhi::DevicePtr device;
	if (const rhi::Result created = rhi::CreateVulkanDevice(createInfo, device); rhi::Failed(created)) {
		std::printf("no Vulkan device (%s), skipped\n", rhi::ResultName(created));
		return kSkip;
	}
	rhi::Queue graphics = device->GetQueue(rhi::QueueKind::Graphics);
	rhi::Queue copy = device->GetQueue(rhi::QueueKind::Copy);
	const VkQueue graphicsQueue = rhi::vulkan::get_queue(graphics);
	const VkQueue copyQueue = rhi::vulkan::get_queue(copy);
	if (graphicsQueue == VK_NULL_HANDLE || copyQueue == VK_NULL_HANDLE || graphicsQueue == copyQueue) {
		std::printf("the graphics and copy queues are one VkQueue, skipped\n");
		return kSkip;
	}
	rhi::TimelinePtr timelines[2];
	for (auto& timeline : timelines) {
		if (rhi::Failed(device->CreateTimeline(timeline, 0, "Host lock order"))) {
			std::printf("CONTROL failed: the timelines\n");
			return kBroken;
		}
	}
	const auto share = [&](HostLock& lock) {
		rhi::vulkan::QueueSubmissionHooks hooks{};
		hooks.user = &lock;
		hooks.lock = &Lock;
		hooks.unlock = &Unlock;
		return rhi::vulkan::ShareVulkanDevice(device.Get(), hooks) == rhi::Result::Ok;
	};
	const auto run = [&](uint64_t value) {
		g_realSubmit = vkQueueSubmit;
		vkQueueSubmit = &SlowSubmit;
		const Outcome outcome = Run(graphics, copy, { timelines[0]->GetHandle(), value }, { timelines[1]->GetHandle(), value });
		vkQueueSubmit = g_realSubmit;
		return outcome;
	};

	// The control: a lock per queue, so that the two submissions share nothing of the host's.
	perQueue.second = whole.second = copyQueue;
	perQueue.perQueue = true;
	if (!share(perQueue)) {
		std::printf("CONTROL failed: ShareVulkanDevice\n");
		return kBroken;
	}
	const Outcome control = run(1);
	if (!control.met || !control.submitted || control.timeouts != 0) {
		std::printf("CONTROL failed: with a lock per queue, met %d, submitted %d, lock timeouts %u\n", control.met, control.submitted, control.timeouts);
		return kBroken;
	}
	std::printf("CONTROL ok\n");

	if (!share(whole)) {
		std::printf("CONTROL failed: ShareVulkanDevice a second time\n");
		return kBroken;
	}
	const Outcome outcome = run(2);
	const bool idle = rhi::IsOk(device->WaitIdle());
	if (!outcome.met) {
		std::printf("CONTROL failed: the two submissions did not meet\n");
		return kBroken;
	}
	if (outcome.timeouts != 0) {
		std::printf("BUG F1: expected both submissions to get the host's queue lock, got %u wait(s) for it timed out after 3 s "
			"(its holder was waiting for the timeline lock the other submission held)\n", outcome.timeouts);
		return kBug;
	}
	if (!outcome.submitted || !idle) {
		std::printf("CONTROL failed: submitted %d, idle %d\n", outcome.submitted, idle);
		return kBroken;
	}
	std::printf("ok\n");
	return kPass;
}
