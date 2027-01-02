#pragma once
// The deferred driver free queue behind Device::SetDeferredFrees, shared by the backends. A backend pushes an entry where it
// would free driver memory, and frees it through its own function when the client asks (FreeOne / FreeAll).
#include "rhi.h"
#include "rhi_freed_memory.h"

#include <chrono>
#include <cstring>
#include <mutex>
#include <vector>

namespace rhi::detail {

	class DeferredFreeQueue {
	public:
		struct Entry {
			uint64_t handle = 0;          // Vulkan: the VkDeviceMemory
			void* object = nullptr;       // D3D12: an IUnknown the entry holds one reference to
			std::shared_ptr<void> token;  // the backend's live ledger token, released with the memory
			uint64_t bytes = 0;
			uint64_t epoch = 0;
			MemorySegmentGroup group = MemorySegmentGroup::Local;
			const char* site = "";        // a static string
			char name[48]{};

			void SetName(const char* a_name) noexcept {
				if (!a_name) return;
				const size_t length = (std::min)(std::strlen(a_name), sizeof(name) - 1);
				std::memcpy(name, a_name, length);
				name[length] = '\0';
			}
		};
		// Does the driver free of one entry. Runs without the queue's lock.
		using FreeFn = void (*)(void* owner, Entry& entry) noexcept;

		void Bind(void* a_owner, FreeFn a_free) noexcept {
			owner = a_owner;
			freeNow = a_free;
		}

		bool On() const noexcept { return on.load(std::memory_order_acquire); }

		/** @brief Turning it off frees everything queued. */
		void SetOn(bool a_on) noexcept {
			{
				std::scoped_lock lock(mutex);
				on.store(a_on, std::memory_order_release);
			}
			if (!a_on) FreeAll();
		}

		void SetEpoch(uint64_t a_epoch) noexcept { epoch.store(a_epoch, std::memory_order_relaxed); }

		/** @brief Queues the free. False when the queue is off (or out of memory): the caller frees it itself. */
		bool Push(Entry&& a_entry) noexcept {
			if (!freeNow) return false;
			a_entry.epoch = epoch.load(std::memory_order_relaxed);
			const uint64_t bytes = a_entry.bytes;
			const uint32_t group = a_entry.group == MemorySegmentGroup::NonLocal ? 1u : 0u;
			std::scoped_lock lock(mutex);
			if (!on.load(std::memory_order_relaxed)) return false;
			try {
				entries.push_back(std::move(a_entry));
			} catch (...) {
				return false;
			}
			if (entries.size() == 1) oldestEpoch.store(entries.front().epoch, std::memory_order_relaxed);
			count.store(static_cast<uint32_t>(entries.size()), std::memory_order_relaxed);
			queuedBytes[group].fetch_add(bytes, std::memory_order_relaxed);
			queued.fetch_add(1, std::memory_order_relaxed);
			NoteFreedMemory(bytes);
			return true;
		}

		/** @brief Counts a free the backend did where it happened. */
		void NoteInline() noexcept { inlineFreed.fetch_add(1, std::memory_order_relaxed); }

		DeferredFreeResult FreeOne(DeferredFreeChooser a_chooser, void* a_ctx) noexcept {
			DeferredFreeResult result{};
			if (!a_chooser || !freeNow || count.load(std::memory_order_relaxed) == 0) return result;
			Entry entry;
			{
				std::scoped_lock lock(mutex);
				if (entries.empty()) return result;
				try {
					views.resize(entries.size());
				} catch (...) {
					return result;
				}
				for (size_t i = 0; i < entries.size(); ++i)
					views[i] = { entries[i].bytes, entries[i].epoch, entries[i].group, entries[i].site, entries[i].name };
				const int32_t chosen = a_chooser(a_ctx, views.data(), static_cast<uint32_t>(views.size()));
				if (chosen < 0 || static_cast<size_t>(chosen) >= entries.size()) return result;
				entry = std::move(entries[static_cast<size_t>(chosen)]);
				entries.erase(entries.begin() + chosen);
				TakenLocked(entry);
			}
			const auto start = std::chrono::steady_clock::now();
			freeNow(owner, entry);
			result.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
			result.bytes = (std::max)(entry.bytes, uint64_t{ 1 });
			result.site = entry.site;
			freed.fetch_add(1, std::memory_order_relaxed);
			return result;
		}

		/** @brief Frees everything queued now, on the calling thread. */
		uint32_t FreeAll() noexcept {
			if (!freeNow || count.load(std::memory_order_acquire) == 0) return 0;
			std::vector<Entry> taken;
			{
				std::scoped_lock lock(mutex);
				taken.swap(entries);
				for (Entry& entry : taken) TakenLocked(entry);
			}
			for (Entry& entry : taken) freeNow(owner, entry);
			freed.fetch_add(taken.size(), std::memory_order_relaxed);
			return static_cast<uint32_t>(taken.size());
		}

		/** @brief Forgets every entry without freeing it: the device the memory belonged to is already gone. */
		void Abandon() noexcept {
			std::scoped_lock lock(mutex);
			on.store(false, std::memory_order_release);
			entries.clear();
			count.store(0, std::memory_order_relaxed);
			queuedBytes[0].store(0, std::memory_order_relaxed);
			queuedBytes[1].store(0, std::memory_order_relaxed);
			oldestEpoch.store(0, std::memory_order_relaxed);
		}

		DeferredFreeStats Stats() const noexcept {
			DeferredFreeStats stats{};
			stats.count = count.load(std::memory_order_relaxed);
			stats.bytes[0] = queuedBytes[0].load(std::memory_order_relaxed);
			stats.bytes[1] = queuedBytes[1].load(std::memory_order_relaxed);
			stats.oldestEpoch = stats.count ? oldestEpoch.load(std::memory_order_relaxed) : 0;
			stats.queued = queued.load(std::memory_order_relaxed);
			stats.freed = freed.load(std::memory_order_relaxed);
			stats.inlineFreed = inlineFreed.load(std::memory_order_relaxed);
			return stats;
		}

	private:
		// The entry left the queue: the counters drop it. The mutex is held.
		void TakenLocked(const Entry& a_entry) noexcept {
			const uint32_t group = a_entry.group == MemorySegmentGroup::NonLocal ? 1u : 0u;
			queuedBytes[group].fetch_sub(a_entry.bytes, std::memory_order_relaxed);
			count.store(static_cast<uint32_t>(entries.size()), std::memory_order_relaxed);
			oldestEpoch.store(entries.empty() ? 0 : entries.front().epoch, std::memory_order_relaxed);
		}

		void* owner = nullptr;
		FreeFn freeNow = nullptr;
		std::mutex mutex;
		std::vector<Entry> entries;               // oldest first
		std::vector<DeferredFreeEntryView> views; // the chooser's copy, reused
		std::atomic<bool> on{ false };
		std::atomic<uint64_t> epoch{ 0 };
		std::atomic<uint32_t> count{ 0 };
		std::atomic<uint64_t> queuedBytes[2]{};
		std::atomic<uint64_t> oldestEpoch{ 0 };
		std::atomic<uint64_t> queued{ 0 }, freed{ 0 }, inlineFreed{ 0 };
	};

}  // namespace rhi::detail
