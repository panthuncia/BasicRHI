#pragma once
// How much device memory was given back, and a wait for more. For a caller whose allocation was refused.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace rhi {

	namespace detail {
		struct FreedMemory {
			std::atomic<uint64_t> bytes{ 0 };
			std::atomic<uint32_t> waiters{ 0 };
			std::mutex mutex;
			std::condition_variable woken;
		};
		inline FreedMemory g_freedMemory;
	}

	/**
	 * @brief Notes memory that a new allocation can use from now on: freed by the driver, waiting in the deferred free queue (a refused
	 * allocation empties that itself), or free again inside one of the allocator's blocks. Memory that goes through more than one of
	 * these counts each time, so a waiter may try early. Any thread, under any lock: it takes only its own, and only while someone waits.
	 */
	inline void NoteFreedMemory(uint64_t a_bytes) noexcept {
		auto& freed = detail::g_freedMemory;
		// Both sides write their own counter and then read the other's, in one total order, so one of them sees the other.
		freed.bytes.fetch_add(a_bytes, std::memory_order_seq_cst);
		if (freed.waiters.load(std::memory_order_seq_cst) == 0) return;
		{ std::scoped_lock lock(freed.mutex); }
		freed.woken.notify_all();
	}

	/** @brief The bytes noted so far. Read before the allocation, so that a free during it is not missed. Any thread. */
	inline uint64_t FreedMemoryBytes() noexcept { return detail::g_freedMemory.bytes.load(std::memory_order_seq_cst); }

	/** @brief Sleeps until FreedMemoryBytes reaches a_bytes. False when a_longest passed first. */
	inline bool WaitForFreedMemory(uint64_t a_bytes, std::chrono::milliseconds a_longest) {
		auto& freed = detail::g_freedMemory;
		std::unique_lock lock(freed.mutex);
		freed.waiters.fetch_add(1, std::memory_order_seq_cst);
		const bool reached = freed.woken.wait_for(lock, a_longest, [&] { return FreedMemoryBytes() >= a_bytes; });
		freed.waiters.fetch_sub(1, std::memory_order_seq_cst);
		return reached;
	}

}  // namespace rhi
