#pragma once
// Included at the end of rhi.h, after the core types it uses. Everything here is compiled only with BASICRHI_ENABLE_MEMORY_TAP:
// without it, BasicRHI has no tap, its resources and lists carry no data for one, and the backends' tap functions are empty.
#if BASICRHI_ENABLE_MEMORY_TAP

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace rhi {

	/**
	 * The memory tap: what BasicRHI tells a host about GPU memory. Where each resource is placed, which memory each command list
	 * touches, and when lists are submitted. BasicRHI only reports; the host decides what is safe and when bytes are free.
	 *
	 * Levels (SetMemoryTap):
	 * - Bakes: placements, frees and, per submission, each list's recording: every resource the list touches, and the indirect
	 *   arguments and constants it reads. A kept list hands over the same recording at every submission.
	 * - Stream: recordings also hold every use in record order (barriers with their layouts and syncs, render-target binds), for
	 *   checks that need the order.
	 *
	 * The calls come from the threads that create, free and submit. A tap must be quick and must not call back into BasicRHI,
	 * except Report's readback. A submission costs no work per resource: the tap takes a reference to each list's recording and
	 * reads it later, on a thread of its own.
	 *
	 * Objects are named by MemoryObjectId (a resource handle's index and generation), unique while the resource lives. The index
	 * is dense, so a tap can find an object's record in an array. Spaces are heaps, named by MemorySpaceId (the heap handle's
	 * index and generation); 0 for a resource with memory of its own.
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
		uint64_t offset = 0, size = 0;  // size 0: not known (a D3D12 texture with memory of its own)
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
		IndirectArguments,  // read as indirect arguments
		IndirectCount,      // read as an indirect count
		ConstantBuffer,     // read as a constant buffer, through a descriptor slot the list pushes
		Descriptor,         // a descriptor slot the host says the list reads (NoteDescriptors)
	};

	enum MemoryUseFlags : uint8_t {
		MemoryUseDiscard = 1,       // the barrier discards the contents (D3D12 DISCARD, Vulkan oldLayout UNDEFINED)
		MemoryUseTexture = 2,
		MemoryUseTarget = 4,        // a render-target or depth texture
		MemoryUseInitializes = 8,   // a bind that clears or discards what was there (load op clear or don't care)
		MemoryUseWrites = 16,
		MemoryUseNoAccessBefore = 32,  // a buffer barrier from no access: what was there is not read
	};

	// A descriptor slot of the bound resource heap that a list's shaders read (NoteDescriptors).
	struct MemoryDescriptor {
		uint32_t slot = 0;
		uint32_t binding = 0;   // the host's number for it, for reports
		uint64_t expected = 0;  // the resource the host means the slot to name; 0 when it does not know
		bool writes = false;    // an unordered-access view
	};

	// One use of memory, in record order. The object's placement says which bytes.
	struct MemoryUse {
		uint64_t object = 0;
		uint32_t label = UINT32_MAX;  // the index of the list's debug label then open, if any
		uint32_t call = 0;            // barriers of one barrier call share it
		uint32_t before = 0, after = 0, syncBefore = 0, syncAfter = 0;  // native layout or access, and sync, before and after
		MemoryUseKind kind = MemoryUseKind::Barrier;
		uint8_t flags = 0;

		// Descriptor only: the object is the one the slot's view named when the list was first submitted (D3D12) or recorded
		// (Vulkan), or the expected one when the backend does not know. The slot, the host's binding number and the object the host expects there take the place of the
		// layouts and syncs, which a descriptor does not have.
		static MemoryUse DescriptorRead(uint64_t a_object, uint32_t a_label, const MemoryDescriptor& a_read) noexcept {
			MemoryUse use;
			use.object = a_object ? a_object : a_read.expected;
			use.label = a_label;
			use.before = a_read.slot;
			use.after = a_read.binding;
			use.syncBefore = static_cast<uint32_t>(a_read.expected);
			use.syncAfter = static_cast<uint32_t>(a_read.expected >> 32);
			use.kind = MemoryUseKind::Descriptor;
			use.flags = static_cast<uint8_t>(a_read.writes ? MemoryUseWrites : 0);
			return use;
		}
		uint32_t DescriptorSlot() const noexcept { return before; }
		uint32_t DescriptorBinding() const noexcept { return after; }
		uint64_t DescriptorExpected() const noexcept { return (uint64_t(syncAfter) << 32) | syncBefore; }
	};

	// A range a list reads to decide how much work to do, or as constants: what a report reads back.
	struct MemoryRead {
		uint64_t object = 0;
		uint64_t offset = 0, size = 0;  // within the object
		uint32_t label = UINT32_MAX;
		uint32_t slot = UINT32_MAX;     // ConstantBuffer: the descriptor slot it was read through
		uint32_t maxCount = 0;          // IndirectArguments: the most commands
		MemoryUseKind kind = MemoryUseKind::IndirectArguments;
	};

	// Root constants a list set: words [start, start + count) of MemoryRecording::pushWords.
	struct MemoryPush {
		uint32_t label = UINT32_MAX;
		uint32_t first = 0;  // the constant the first word went to
		uint32_t start = 0, count = 0;
	};

	/**
	 * @brief What a command list touched since its reset. The list records into it on its recording thread. From the first
	 * submission on it does not change, and whoever holds a reference may read it on any thread: a list reset while someone
	 * still holds its recording takes another one. SortObjects is for the one reader that owns the tap's data.
	 */
	struct MemoryRecording {
		// Reads kept per recording. The rest of a longer list's are not read back.
		static constexpr size_t kReads = 4096;

		uint64_t number = 0;            // which recording: a kept list submitted again keeps its number
		std::vector<uint64_t> objects;  // every object the list touches. Repeats are possible until SortObjects
		std::vector<MemoryUse> uses;    // Stream only: every use, in record order
		std::vector<MemoryRead> reads;
		// The root constants set after a pass noted its descriptors, for reports: whether a shader read what its list pushed.
		std::vector<MemoryPush> pushes;
		std::vector<uint32_t> pushWords;
		std::vector<uint64_t> pushObjects;  // for each word, the object that the descriptor slot of that number names, or 0 (see uses)
		bool keepsPushes = false;
		std::string name;               // the list's, set at its first submission
		// The list's debug labels: label i is the null-terminated text at labelText[labelStarts[i]].
		std::string labelText;
		std::vector<uint32_t> labelStarts;
		std::vector<uint32_t> openLabels;  // begun and not yet ended, innermost last (backends that keep no labels of their own)
		uint32_t calls = 0;             // barrier calls so far, for MemoryUse::call
		bool stream = false;
		bool sealed = false;            // submitted at least once
		bool sorted = false;

		void Clear(uint64_t a_number, bool a_stream) noexcept {
			number = a_number;
			stream = a_stream;
			objects.clear();
			uses.clear();
			reads.clear();
			pushes.clear();
			pushWords.clear();
			pushObjects.clear();
			keepsPushes = false;
			name.clear();
			labelText.clear();
			labelStarts.clear();
			openLabels.clear();
			calls = 0;
			sealed = sorted = false;
			m_recent.fill(0);
		}

		// The list touches an object. Most repeats are dropped here, by the last object seen of each index modulo the array.
		void Touch(uint64_t a_object) noexcept {
			auto& recent = m_recent[a_object % m_recent.size()];
			if (!a_object || recent == a_object) return;
			try {
				objects.push_back(a_object);
				recent = a_object;
			} catch (...) {
			}
		}
		void Use(const MemoryUse& a_use) noexcept {
			Touch(a_use.object);
			if (!stream) return;
			try {
				uses.push_back(a_use);
			} catch (...) {
			}
		}
		// A descriptor read whose object ResolveSlots finds later.
		void NoteSlot(const MemoryUse& a_use) noexcept {
			if (!stream) return;
			try {
				uses.push_back(a_use);
			} catch (...) {
			}
		}
		// Finds what the noted and pushed slots name, before the first submission. A list may be recorded before the slots it
		// reads are written, so what they named at its recording says nothing. slotObject: returns the object a slot names, or 0.
		template<class SlotObject>
		void ResolveSlots(SlotObject&& a_slotObject) noexcept {
			for (auto& use : uses) {
				if (use.kind != MemoryUseKind::Descriptor) continue;
				if (const uint64_t object = a_slotObject(use.DescriptorSlot())) use.object = object;
				Touch(use.object);
			}
			for (size_t w = 0; w < pushObjects.size(); ++w) pushObjects[w] = a_slotObject(pushWords[w]);
		}
		void Read(const MemoryRead& a_read) noexcept {
			MemoryUse use;
			use.object = a_read.object;
			use.label = a_read.label;
			use.kind = a_read.kind;
			Use(use);
			// The same constants bound again and again are one read.
			if (reads.size() >= kReads || (!reads.empty() && reads.back().object == a_read.object && reads.back().offset == a_read.offset &&
				reads.back().kind == a_read.kind && reads.back().label == a_read.label)) return;
			try {
				reads.push_back(a_read);
			} catch (...) {
			}
		}
		void Push(uint32_t a_label, uint32_t a_first, const uint32_t* a_words, uint32_t a_count) noexcept {
			if (!keepsPushes || pushes.size() >= kReads) return;
			try {
				const auto start = static_cast<uint32_t>(pushWords.size());
				pushWords.insert(pushWords.end(), a_words, a_words + a_count);
				pushObjects.resize(pushWords.size());
				pushes.push_back({ a_label, a_first, start, a_count });
			} catch (...) {
			}
		}
		// The list runs another one's recording (a secondary or bundle) under the label open now.
		void Run(const MemoryRecording& a_other, uint32_t a_label) noexcept {
			for (const uint64_t object : a_other.objects) Touch(object);
			try {
				const uint32_t firstCall = calls;
				calls += a_other.calls;
				if (stream)
					for (auto use : a_other.uses) {
						use.label = a_label;
						if (use.call) use.call += firstCall;
						uses.push_back(use);
					}
				for (auto read : a_other.reads) {
					if (reads.size() >= kReads) break;
					read.label = a_label;
					reads.push_back(read);
				}
			} catch (...) {
			}
		}
		void BeginLabel(const char* a_name) noexcept {
			try {
				const auto start = static_cast<uint32_t>(labelText.size());
				labelText.append(a_name ? a_name : "");
				labelText.push_back('\0');
				labelStarts.push_back(start);
				openLabels.push_back(static_cast<uint32_t>(labelStarts.size() - 1));
			} catch (...) {
			}
		}
		void EndLabel() noexcept {
			if (!openLabels.empty()) openLabels.pop_back();
		}
		uint32_t OpenLabel() const noexcept { return openLabels.empty() ? UINT32_MAX : openLabels.back(); }
		std::string_view Label(uint32_t a_label) const noexcept {
			return a_label < labelStarts.size() ? std::string_view(labelText.c_str() + labelStarts[a_label]) : std::string_view{};
		}
		// Sorts the objects and removes the repeats, once. Only the tap's reader calls it, and only after a submission.
		const std::vector<uint64_t>& SortObjects() {
			if (!sorted) {
				std::sort(objects.begin(), objects.end());
				objects.erase(std::unique(objects.begin(), objects.end()), objects.end());
				sorted = true;
			}
			return objects;
		}

	private:
		friend class MemoryRecordingRef;
		std::atomic<uint32_t> m_refs{ 0 };
		std::array<uint64_t, 64> m_recent{};
	};

	namespace memory_tap_detail {
		// Recordings nobody holds, kept for their arrays' capacity.
		struct RecordingPool {
			static constexpr size_t kKept = 1024;
			std::mutex mutex;
			std::vector<MemoryRecording*> free;
		};
		inline RecordingPool& Pool() noexcept {
			// Never destroyed: a list or a tap may drop its last reference while the process ends.
			static RecordingPool* const pool = new RecordingPool;
			return *pool;
		}
	}

	/** @brief A counted reference to a recording. The last one gives it back for another list. */
	class MemoryRecordingRef {
	public:
		MemoryRecordingRef() noexcept = default;
		explicit MemoryRecordingRef(MemoryRecording* a_recording) noexcept : m_recording(a_recording) { AddRef(); }
		MemoryRecordingRef(const MemoryRecordingRef& a_other) noexcept : m_recording(a_other.m_recording) { AddRef(); }
		MemoryRecordingRef(MemoryRecordingRef&& a_other) noexcept : m_recording(std::exchange(a_other.m_recording, nullptr)) {}
		MemoryRecordingRef& operator=(MemoryRecordingRef a_other) noexcept {
			std::swap(m_recording, a_other.m_recording);
			return *this;
		}
		~MemoryRecordingRef() { Reset(); }

		MemoryRecording* get() const noexcept { return m_recording; }
		MemoryRecording* operator->() const noexcept { return m_recording; }
		MemoryRecording& operator*() const noexcept { return *m_recording; }
		explicit operator bool() const noexcept { return m_recording != nullptr; }

		void Reset() noexcept {
			auto* recording = std::exchange(m_recording, nullptr);
			if (!recording || recording->m_refs.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
			auto& pool = memory_tap_detail::Pool();
			try {
				const std::lock_guard lock(pool.mutex);
				if (pool.free.size() < pool.kKept) {
					pool.free.push_back(recording);
					return;
				}
			} catch (...) {
			}
			delete recording;
		}

		// An empty recording with a number of its own: this one again when nobody else holds it, else another.
		void Renew(bool a_stream) noexcept {
			static std::atomic<uint64_t> numbers{ 0 };
			if (!m_recording || m_recording->m_refs.load(std::memory_order_acquire) != 1) {
				Reset();
				MemoryRecording* taken = nullptr;
				auto& pool = memory_tap_detail::Pool();
				{
					const std::lock_guard lock(pool.mutex);
					if (!pool.free.empty()) {
						taken = pool.free.back();
						pool.free.pop_back();
					}
				}
				if (!taken) taken = new (std::nothrow) MemoryRecording;
				if (!taken) return;
				m_recording = taken;
				AddRef();
			}
			m_recording->Clear(numbers.fetch_add(1, std::memory_order_relaxed) + 1, a_stream);
		}

	private:
		void AddRef() const noexcept {
			if (m_recording) m_recording->m_refs.fetch_add(1, std::memory_order_relaxed);
		}
		MemoryRecording* m_recording = nullptr;
	};

	/**
	 * @brief What each slot of a descriptor heap names, for a backend with no record of its own: a constant buffer's range, or
	 * the resource of another view (size 0). A slot may be written again while other threads record or submit lists that don't
	 * read it, so each value is read and written whole, without a lock.
	 */
	class MemorySlotTable {
	public:
		struct Range {
			uint64_t object = 0, offset = 0, size = 0;
		};
		explicit MemorySlotTable(uint32_t a_slots) : m_slots(a_slots) {}
		void Set(uint32_t a_slot, const Range& a_range) noexcept {
			if (a_slot >= m_slots.size()) return;
			auto& slot = m_slots[a_slot];
			std::atomic_ref(slot.object).store(a_range.object, std::memory_order_relaxed);
			std::atomic_ref(slot.offset).store(a_range.offset, std::memory_order_relaxed);
			std::atomic_ref(slot.size).store(a_range.size, std::memory_order_relaxed);
		}
		Range Get(uint32_t a_slot) const noexcept {
			if (a_slot >= m_slots.size()) return {};
			auto& slot = m_slots[a_slot];
			return { std::atomic_ref(slot.object).load(std::memory_order_relaxed), std::atomic_ref(slot.offset).load(std::memory_order_relaxed),
				std::atomic_ref(slot.size).load(std::memory_order_relaxed) };
		}
		uint32_t Size() const noexcept { return static_cast<uint32_t>(m_slots.size()); }

	private:
		mutable std::vector<Range> m_slots;  // mutable: atomic_ref takes no const object
	};

	// A slot that names another object than when a list was first submitted, seen when the list is submitted again.
	struct MemorySlotChange {
		uint64_t recording = 0;  // MemoryRecording::number
		uint32_t slot = 0;
		uint64_t object = 0;     // what it names now
	};

	struct MemorySubmission {
		QueueKind queue = QueueKind::Graphics;
		uint64_t point = 0;   // the queue progress value this submission signals; 0 when the queue has none
		uint64_t seq = 0;     // the backend's submission number (the crash markers' number)
		const char* backend = "";  // "d3d12" or "vulkan"
		Span<const MemoryRecordingRef> lists;  // each command list's recording. Copy a reference to keep it
		Span<const MemorySlotChange> slotChanges;  // of the lists submitted before, with descriptor slots noted (D3D12)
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
		/** @brief Before the lists go to the queue, on the submitting thread, in the queue's submission order. */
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

	/**
	 * @brief The commands recorded next read these descriptor slots. A backend cannot know this: the indices reach it as plain
	 * numbers in constants. Call it on the recording thread, with the resource heap bound. Only a list recorded at Stream keeps it.
	 */
	inline void NoteDescriptors(CommandList& a_list, Span<const MemoryDescriptor> a_reads) noexcept {
		if (a_list.vt && a_list.vt->noteDescriptors) a_list.vt->noteDescriptors(&a_list, a_reads);
	}

	inline bool MemoryTapOn() noexcept { return GetMemoryTapLevel() != MemoryTapLevel::Off; }
	inline bool MemoryTapStreams() noexcept { return GetMemoryTapLevel() == MemoryTapLevel::Stream; }
	// The tap while it is on, else null.
	inline MemoryTap* ActiveMemoryTap() noexcept { return MemoryTapOn() ? GetMemoryTap() : nullptr; }

}  // namespace rhi

#endif  // BASICRHI_ENABLE_MEMORY_TAP
