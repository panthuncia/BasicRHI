// Review 2026-12-26, rhidx12-F1: two queues used from two threads wait on one timeline. The D3D12 backend notes each wait in the timeline's
// recentWaits, a std::deque, with no lock. Each round has a fresh timeline and 15 waits a thread, on a value it already holds, so the GPU never
// blocks. The deque keeps 32, so every round must hold 30. The counts are read through rhi::dx12::DumpTimelineHistories, which logs them.
// Returns 0: correct, 1: the bug (a wrong count or a crash), 2: a control or the setup failed. A heap corruption stop ends the process
// with 0xC0000374, which ctest also counts as a failure. Bounded: 600 rounds, no command list is submitted.
#include <Windows.h>

#include "rhi.h"
#include "rhi_interop.h"
#include "rhi_interop_dx12.h"

#include <spdlog/spdlog.h>
#include <spdlog/sinks/base_sink.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {
	constexpr uint32_t kRounds = 600;
	constexpr uint32_t kWaits = 15;

	// Reads "... name='<timeline>') ... recentWaits=<count>" lines.
	class CountSink final : public spdlog::sinks::base_sink<std::mutex> {
	public:
		std::map<std::string, unsigned long> waits;

	protected:
		void sink_it_(const spdlog::details::log_msg& message) override {
			const std::string_view text(message.payload.data(), message.payload.size());
			const auto name = text.find("name='Review");
			const auto count = text.find("recentWaits=");
			if (name == std::string_view::npos || count == std::string_view::npos) return;
			const auto start = name + 6;
			const auto end = text.find('\'', start);
			waits[std::string(text.substr(start, end - start))] = std::strtoul(std::string(text.substr(count + 12)).c_str(), nullptr, 10);
		}
		void flush_() override {}
	};

	LONG WINAPI Crashed(EXCEPTION_POINTERS* info) {
		std::printf("BUG F1: expected %u waits noted a timeline, got exception 0x%08lX while two threads noted them\n", 2 * kWaits, info->ExceptionRecord->ExceptionCode);
		std::fflush(stdout);
		TerminateProcess(GetCurrentProcess(), 1);
		return EXCEPTION_EXECUTE_HANDLER;
	}
}

int main() {
	rhi::DeviceCreateInfo createInfo{};
	createInfo.backend = rhi::Backend::D3D12;
	rhi::DevicePtr devicePtr;
	if (!rhi::IsOk(rhi::CreateD3D12Device(createInfo, devicePtr))) {
		std::puts("CONTROL failed: no device");
		return 2;
	}
	rhi::Device& device = devicePtr.Get();
	rhi::Queue queues[2] = { device.GetQueue(rhi::QueueKind::Graphics), device.GetQueue(rhi::QueueKind::Compute) };
	auto sink = std::make_shared<CountSink>();
	spdlog::default_logger()->sinks().assign(1, sink);

	// The control: the same 30 waits from one thread.
	rhi::TimelinePtr control;
	if (!rhi::IsOk(device.CreateTimeline(control, 1, "ReviewControl"))) return 2;
	for (uint32_t i = 0; i < 2 * kWaits; ++i)
		if (!rhi::IsOk(queues[i % 2].Wait({ control->GetHandle(), 1 }))) {
			std::puts("CONTROL failed: Queue::Wait");
			return 2;
		}
	rhi::dx12::DumpTimelineHistories(device);
	if (const auto found = sink->waits.find("ReviewControl"); found == sink->waits.end() || found->second != 2 * kWaits) {
		std::printf("CONTROL failed: %lu waits read back from one thread, expected %u\n", found == sink->waits.end() ? 0ul : found->second, 2 * kWaits);
		return 2;
	}
	std::puts("CONTROL ok");
	std::fflush(stdout);

	std::vector<rhi::TimelinePtr> timelines(kRounds);
	for (uint32_t i = 0; i < kRounds; ++i)
		if (!rhi::IsOk(device.CreateTimeline(timelines[i], 1, ("Review" + std::to_string(i)).c_str()))) return 2;
	SetUnhandledExceptionFilter(&Crashed);
	std::vector<std::atomic<uint32_t>> arrived(kRounds);
	std::atomic<uint32_t> refused{ 0 };
	const auto work = [&](uint32_t which) {
		for (uint32_t round = 0; round < kRounds; ++round) {
			const rhi::TimelinePoint point{ timelines[round]->GetHandle(), 1 };
			arrived[round].fetch_add(1);
			while (arrived[round].load() < 2) YieldProcessor();
			for (uint32_t i = 0; i < kWaits; ++i)
				if (!rhi::IsOk(queues[which].Wait(point))) refused.fetch_add(1);
		}
	};
	std::thread other(work, 1u);
	work(0);
	other.join();
	(void)device.WaitIdle();
	if (refused.load() != 0) {
		std::printf("CONTROL failed: %u waits refused\n", refused.load());
		return 2;
	}
	rhi::dx12::DumpTimelineHistories(device);
	uint32_t wrong = 0;
	unsigned long example = 0;
	for (uint32_t i = 0; i < kRounds; ++i) {
		const auto found = sink->waits.find("Review" + std::to_string(i));
		const unsigned long count = found == sink->waits.end() ? 0ul : found->second;
		if (count != 2 * kWaits && wrong++ == 0) example = count;
	}
	if (wrong != 0) {
		std::printf("BUG F1: expected %u waits noted on every timeline, got a different count on %u of %u (first: %lu)\n", 2 * kWaits, wrong, kRounds, example);
		std::fflush(stdout);
		TerminateProcess(GetCurrentProcess(), 1);  // the deques are damaged: no teardown
	}
	std::puts("OK F1");
	return 0;
}
