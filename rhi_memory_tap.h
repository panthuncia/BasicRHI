#pragma once
// Included at the end of rhi.h, after the core types it uses.

#include <algorithm>

namespace rhi {

	/**
	 * The memory tap: what BasicRHI tells a host about GPU memory. Where each resource is placed, which memory each command list
	 * touches, and when lists are submitted. BasicRHI only reports; the host decides what is safe and when bytes are free.
	 *
	 * Levels (SetMemoryTap):
	 * - Bakes: placements, frees and, per submission, each list's bake set: every resource the list touches, once. A kept list
	 *   reports its bake set at every submission, as it touches the same memory each time.
	 * - Stream: also every use in record order (barriers with their layouts and syncs, render-target binds, indirect argument
	 *   buffers, descriptor slots), for checks that need the order.
	 *
	 * The calls come from the threads that create, free and submit. A tap must be quick and must not call back into BasicRHI,
	 * except Report's readback.
	 *
	 * Objects are named by MemoryObjectId (a resource handle's index and generation), unique while the resource lives. Spaces
	 * are heaps, named by MemorySpaceId (the heap handle's index and generation); 0 for a resource with memory of its own.
	 */
	enum class MemoryTapLevel : uint8_t { Off = 0, Bakes = 1, Stream = 2 };

	// The kind of a placed object. Textures that are render targets or depth are apart, as D3D12 initializes them differently.
	enum class MemoryObjectKind : uint8_t { Buffer, Texture, TargetTexture, PackedBuffer };

	constexpr const char* MemoryObjectKindName(MemoryObjectKind kind) noexcept {
		switch (kind) {
		case MemoryObjectKind::Buffer: return "buffer";
		case MemoryObjectKind::Texture: return "texture";
		case MemoryObjectKind::TargetTexture: return "rt/ds";
		case MemoryObjectKind::PackedBuffer: return "packed";
		}
		return "?";
	}

	// A resource's identity for the tap: its handle's index and generation, with bit 63 set so it is never 0.
	constexpr uint64_t MemoryObjectId(uint32_t index, uint32_t generation) noexcept {
		return (uint64_t(1) << 63) | (uint64_t(generation) << 32) | index;
	}
	// A space's identity for the tap: its heap handle's index and generation, with bit 62 set.
	constexpr uint64_t MemorySpaceId(uint32_t index, uint32_t generation) noexcept {
		return (uint64_t(1) << 62) | (uint64_t(generation) << 32) | index;
	}
	constexpr uint32_t MemoryObjectIndex(uint64_t id) noexcept { return static_cast<uint32_t>(id); }
	constexpr uint32_t MemoryObjectGeneration(uint64_t id) noexcept { return static_cast<uint32_t>(id >> 32) & 0x7FFFFFFFu; }

	// Each queue's completed progress when an event happened, indexed by QueueKind (graphics, compute, copy). 0 when unknown.
	struct MemoryProgress {
		std::array<uint64_t, 3> completed{};
	};

	// A resource placed in a space (created there, or bound to it).
	struct MemoryPlacement {
		uint64_t object = 0;
		uint64_t space = 0;  // 0: memory of its own (committed or dedicated)
		uint64_t offset = 0, size = 0;
		MemoryObjectKind kind = MemoryObjectKind::Buffer;
		ContentLifetime content = ContentLifetime::Unspecified;
		const char* name = "";
		MemoryProgress progress;  // when it was placed
	};

	// A space: a heap that resources are placed in. kinds: bit 1 << MemoryObjectKind for each kind it may hold.
	struct MemorySpace {
		uint64_t space = 0;
		uint64_t size = 0;
		uint8_t kinds = 0;
		const char* backend = "";  // "d3d12" or "vulkan"
		uint32_t heapTier = 0;     // D3D12's resource heap tier; 0 on Vulkan
	};

	enum class MemoryUseKind : uint8_t {
		Barrier,            // a barrier on the object (layout, access and sync before and after)
		RenderTarget,       // bound as a colour attachment
		DepthTarget,        // bound as a depth attachment
		IndirectArguments,  // read as indirect arguments: [offset, offset + size) of the object
		IndirectCount,      // read as an indirect count
		DescriptorSlot,     // a descriptor heap slot the list reads (push-index table, root heap index); slot names it
		ConstantBuffer,     // a constant buffer range the list binds by address or through a slot
	};

	enum MemoryUseFlags : uint8_t {
		MemoryUseDiscard = 1,       // the barrier discards the contents (D3D12 DISCARD, Vulkan oldLayout UNDEFINED)
		MemoryUseTexture = 2,
		MemoryUseTarget = 4,        // a render-target or depth texture
		MemoryUseInitializes = 8,   // a bind that clears or discards what was there (load op clear or don't care)
		MemoryUseWrites = 16,
		MemoryUseNoAccessBefore = 32,  // a buffer barrier from no access: what was there is not read
	};

	// One use of memory, in record order.
	struct MemoryUse {
		uint64_t object = 0;  // 0 for a descriptor slot whose resource the backend does not know
		uint64_t space = 0;
		uint64_t offset = 0, size = 0;  // the object's placement; for indirect and constant-buffer uses, the range read within it
		uint32_t label = UINT32_MAX;    // the index of the list's debug label then open, if any
		uint32_t call = 0;              // barriers of one barrier call share it
		uint32_t before = 0, after = 0, syncBefore = 0, syncAfter = 0;  // native layout or access, and sync, before and after
		uint32_t slot = UINT32_MAX;     // DescriptorSlot: the heap slot
		uint16_t mip = 0, mips = 0, slice = 0, slices = 0;
		MemoryUseKind kind = MemoryUseKind::Barrier;
		uint8_t flags = 0;
	};

	// One command list of a submission.
	struct MemoryList {
		const void* list = nullptr;    // the backend's list, for this submission only
		uint64_t recording = 0;        // which recording of the list: a kept list resubmitted keeps its number
		const char* name = "";
		Span<const uint64_t> bakes;    // every object the list touches, once, sorted
		Span<const MemoryUse> uses;    // Stream only: every use in record order
		// The list's debug labels, for MemoryUse::label: label i is the null-terminated text at labelText + labelStarts[i].
		const char* labelText = "";
		Span<const uint32_t> labelStarts;
	};

	struct MemorySubmission {
		QueueKind queue = QueueKind::Graphics;
		uint64_t point = 0;   // the queue progress value this submission signals; 0 when the queue has none
		uint64_t seq = 0;     // the backend's submission number (the crash markers' number)
		const char* backend = "";  // "d3d12" or "vulkan"
		Span<const MemoryList> lists;
	};

	// A list the GPU has not finished when a report runs.
	struct MemoryStuck {
		QueueKind queue = QueueKind::Graphics;
		uint64_t seq = 0;           // MemorySubmission::seq
		const char* list = "";      // the list's name
		const char* began = "";     // the last marker it began; empty when it did not start
		const char* finished = "";  // the last marker it finished
		bool started = false;
	};

	// A range of an object a report wants read from the GPU. The backend fills bytes and sets ok.
	struct MemoryReadRequest {
		uint64_t object = 0;
		uint64_t offset = 0, size = 0;
		std::vector<uint8_t> bytes;
		bool ok = false;
		const char* why = "";  // set by the backend when it cannot read: freed, not a buffer, no copy queue...
	};

	// Copies the objects' ranges on a queue that is not stuck into memory the CPU reads, waiting at most a_waitMs. Returns
	// false when nothing could be read.
	using MemoryReadBack = bool (*)(void* context, MemoryReadRequest* requests, uint32_t count, uint32_t waitMs) noexcept;

	struct MemoryReport {
		const char* why = "";      // "device lost" or "stall"
		bool deviceLost = false;
		Span<const MemoryStuck> stuck;
		MemoryReadBack readBack = nullptr;  // null when the backend cannot read back now
		void* readBackContext = nullptr;
	};

	/** @brief A host's tap. Every call is noexcept and must not throw. */
	class MemoryTap {
	public:
		virtual ~MemoryTap() = default;
		virtual void SpaceCreated(const MemorySpace& space) noexcept = 0;
		virtual void SpaceFreed(uint64_t space, const MemoryProgress& progress) noexcept = 0;
		/** @brief The allocator handed out (allocated) or took back a range of one of its heaps. */
		virtual void AllocatorRange(uint64_t space, uint64_t offset, uint64_t size, bool allocated, const MemoryProgress& progress) noexcept = 0;
		virtual void Placed(const MemoryPlacement& placement) noexcept = 0;
		virtual void Freed(uint64_t object, const MemoryProgress& progress) noexcept = 0;
		virtual void Renamed(uint64_t object, const char* name) noexcept = 0;
		/** @brief Before the lists go to the queue, on the submitting thread, under the queue's submission order. */
		virtual void Submitted(const MemorySubmission& submission) noexcept = 0;
		/** @brief From a device-loss report (inside DeviceLossReportScope) or a stall report, on the reporting thread. */
		virtual void Report(const MemoryReport& report) noexcept = 0;
	};

	namespace memory_tap_detail {
		inline std::atomic<MemoryTap*>& Slot() noexcept {
			static std::atomic<MemoryTap*> tap{ nullptr };
			return tap;
		}
		inline std::atomic<uint8_t>& LevelSlot() noexcept {
			static std::atomic<uint8_t> level{ 0 };
			return level;
		}
	}

	/**
	 * @brief Sets the host's tap and its level, before the device makes resources: objects made before are not reported. The tap
	 * lives until the process ends or another one is set and every device is gone. Null or Off turns it off.
	 */
	inline void SetMemoryTap(MemoryTap* tap, MemoryTapLevel level) noexcept {
		memory_tap_detail::Slot().store(tap, std::memory_order_release);
		memory_tap_detail::LevelSlot().store(tap ? static_cast<uint8_t>(level) : 0, std::memory_order_release);
	}
	inline MemoryTap* GetMemoryTap() noexcept { return memory_tap_detail::Slot().load(std::memory_order_acquire); }
	inline MemoryTapLevel GetMemoryTapLevel() noexcept {
		return static_cast<MemoryTapLevel>(memory_tap_detail::LevelSlot().load(std::memory_order_relaxed));
	}
	// Backends: each queue kind's completed progress now, for the device the tap watches. Set by the backend when it makes a
	// device while a tap is set; the allocator reads it for its ranges.
	using MemoryProgressSource = MemoryProgress (*)(void* context) noexcept;
	namespace memory_tap_detail {
		struct ProgressSlot {
			std::mutex mutex;
			MemoryProgressSource source = nullptr;
			void* context = nullptr;
		};
		inline ProgressSlot& Progress() noexcept {
			static ProgressSlot slot;
			return slot;
		}
	}
	inline void SetMemoryProgressSource(MemoryProgressSource source, void* context) noexcept {
		auto& slot = memory_tap_detail::Progress();
		std::lock_guard lock(slot.mutex);
		slot.source = source;
		slot.context = context;
	}
	// Clears the source only if it is still the given context's (a device going away).
	inline void ClearMemoryProgressSource(void* context) noexcept {
		auto& slot = memory_tap_detail::Progress();
		std::lock_guard lock(slot.mutex);
		if (slot.context == context) {
			slot.source = nullptr;
			slot.context = nullptr;
		}
	}
	inline MemoryProgress CurrentMemoryProgress() noexcept {
		auto& slot = memory_tap_detail::Progress();
		std::lock_guard lock(slot.mutex);
		return slot.source ? slot.source(slot.context) : MemoryProgress{};
	}

	inline bool MemoryTapOn() noexcept { return GetMemoryTapLevel() != MemoryTapLevel::Off; }
	inline bool MemoryTapStreams() noexcept { return GetMemoryTapLevel() == MemoryTapLevel::Stream; }

	/**
	 * @brief Backends: the memory a command list touched since its reset, its bake set and (Stream) its uses. Kept by the list
	 * until it is reset, so a kept list reports the same at each submission.
	 */
	struct MemoryTapRecord {
		std::vector<uint64_t> bakes;
		std::vector<MemoryUse> uses;
		uint64_t recording = 0;
		bool sorted = true;

		void Clear(uint64_t a_recording) noexcept {
			bakes.clear();
			uses.clear();
			recording = a_recording;
			sorted = true;
		}
		// An object the list touches, with no use the checks look at (vertex and index buffers, copies).
		void AddBake(uint64_t object) {
			if (!object || (!bakes.empty() && bakes.back() == object)) return;
			if (!bakes.empty() && bakes.back() > object) sorted = false;
			bakes.push_back(object);
		}
		void Add(const MemoryUse& use) {
			AddBake(use.object);
			// Indirect arguments and constants are kept at every level, for a report's readbacks. They are few.
			if (MemoryTapStreams() || use.kind == MemoryUseKind::IndirectArguments || use.kind == MemoryUseKind::IndirectCount ||
				use.kind == MemoryUseKind::ConstantBuffer)
				uses.push_back(use);
		}
		// Sorts and removes repeats once, before the first submission.
		Span<const uint64_t> Bakes() {
			if (!sorted) {
				std::sort(bakes.begin(), bakes.end());
				bakes.erase(std::unique(bakes.begin(), bakes.end()), bakes.end());
				sorted = true;
			}
			return { bakes.data(), static_cast<uint32_t>(bakes.size()) };
		}
	};

}  // namespace rhi
