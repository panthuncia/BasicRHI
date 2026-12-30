#pragma once

#include "rhi.h"
#include "rhi_pipeline_cache.h"
#include "rhi_pipeline_cache_files.h"
#include "rhi_deferred_free.h"

#include "volk.h"

#ifdef VOLK_NAMESPACE
// BasicRHI historically uses Vulkan entry points unqualified.  Volk's
// namespace mode is required when DX12 and Vulkan coexist in an executable;
// make its dispatch table visible without changing the public RHI surface.
using namespace volk;
#endif

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <memory>
#include <list>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include <vector>

#if BASICRHI_ENABLE_RESHAPE
namespace Backend { class Environment; }
#endif

namespace rhi {
	template<class Obj> struct VulkanHandleFor;

	struct VulkanDescriptorHeap;
	struct VulkanResource;
	struct VulkanSwapchain;
	struct VulkanCommandAllocator;
	struct VulkanCommandList;
	struct VulkanPipeline;
	struct VulkanPipelineLayout;
	struct VulkanCommandSignature;
	struct VulkanIndirectPipelineSet;
	struct VulkanTimeline;
	struct VulkanHeap;
	struct VulkanQueryPool;
	struct VulkanAccelerationStructure;
	struct VulkanQueueState;

	template<> struct VulkanHandleFor<VulkanDescriptorHeap> { using type = DescriptorHeapHandle; };
	template<> struct VulkanHandleFor<VulkanResource> { using type = ResourceHandle; };
	template<> struct VulkanHandleFor<VulkanSwapchain> { using type = SwapChainHandle; };
	template<> struct VulkanHandleFor<VulkanCommandAllocator> { using type = CommandAllocatorHandle; };
	template<> struct VulkanHandleFor<VulkanCommandList> { using type = CommandListHandle; };
	template<> struct VulkanHandleFor<VulkanPipeline> { using type = PipelineHandle; };
	template<> struct VulkanHandleFor<VulkanPipelineLayout> { using type = PipelineLayoutHandle; };
	template<> struct VulkanHandleFor<VulkanCommandSignature> { using type = CommandSignatureHandle; };
	template<> struct VulkanHandleFor<VulkanIndirectPipelineSet> { using type = IndirectPipelineSetHandle; };
	template<> struct VulkanHandleFor<VulkanTimeline> { using type = TimelineHandle; };
	template<> struct VulkanHandleFor<VulkanHeap> { using type = HeapHandle; };
	template<> struct VulkanHandleFor<VulkanQueryPool> { using type = QueryPoolHandle; };
	template<> struct VulkanHandleFor<VulkanAccelerationStructure> { using type = AccelerationStructureHandle; };
	template<> struct VulkanHandleFor<VulkanQueueState> { using type = QueueHandle; };

	template<typename T>
	struct VulkanSlot {
		T obj{};
		uint32_t generation{ 1 };
		bool alive{ false };
	};

	template<typename T>
	struct VulkanRegistry {
		using HandleT = typename VulkanHandleFor<T>::type;

		std::deque<VulkanSlot<T>> slots;
		std::vector<uint32_t> freelist;
		// Registry mutations still serialize deque metadata. Readers retain the
		// normal RHI lifetime responsibility for an object returned by get().
		// Backend teardown occurs after releasing this lock. Parking blocked readers
		// avoids priority inversion if a short writer is preempted.
		mutable std::shared_mutex mutex;

		VulkanRegistry() = default;
		VulkanRegistry(const VulkanRegistry&) = delete;
		VulkanRegistry& operator=(const VulkanRegistry&) = delete;
		~VulkanRegistry() { FreeIndex(); }

		HandleT alloc(T value) {
			const std::scoped_lock lock(mutex);
			if (!freelist.empty()) {
				const uint32_t index = freelist.back();
				freelist.pop_back();
				auto& slot = slots[index];
				slot.obj = std::move(value);
				// The generation before alive: a reader that sees the slot alive sees its new generation (get).
				std::atomic_ref(slot.generation).store(slot.generation + 1, std::memory_order_relaxed);
				std::atomic_ref(slot.alive).store(true, std::memory_order_release);
				return HandleT{ index, slot.generation };
			}

			const uint32_t index = static_cast<uint32_t>(slots.size());
			slots.push_back({ std::move(value), 1u, true });
			Publish(index, &slots.back());
			return HandleT{ index, 1u };
		}

		void free(HandleT handle) {
			T retired{};
			{
				const std::scoped_lock lock(mutex);
				const uint32_t index = handle.index;
				if (index >= slots.size()) {
					return;
				}

				auto& slot = slots[index];
				if (!slot.alive || slot.generation != handle.generation) {
					return;
				}

				std::atomic_ref(slot.alive).store(false, std::memory_order_relaxed);
				using std::swap;
				swap(retired, slot.obj);
				freelist.push_back(index);
			}
			// Vector/string teardown and allocator callbacks stay outside the
			// registry's exclusive critical section.
		}

		// Lock-free for every slot the index holds: the recording threads look handles up per command, and a shared lock's
		// atomic word moved between their cores on every call. Slots past the index's capacity take the lock.
		T* get(HandleT handle) {
			VulkanSlot<T>* slot = Find(handle.index);
			if (!slot) {
				return nullptr;
			}
			if (!std::atomic_ref(slot->alive).load(std::memory_order_acquire) ||
				std::atomic_ref(slot->generation).load(std::memory_order_relaxed) != handle.generation) {
				return nullptr;
			}
			return &slot->obj;
		}

		const T* get(HandleT handle) const {
			return const_cast<VulkanRegistry*>(this)->get(handle);
		}

		void clear() {
			const std::scoped_lock lock(mutex);
			FreeIndex();
			slots.clear();
			freelist.clear();
		}

	private:
		// The index: chunks of slot pointers that never move (a deque's elements keep their address when it grows). Readers take
		// no lock: published bounds the indices whose pointers are written. Written under mutex.
		static constexpr uint32_t kChunkBits = 12;
		static constexpr uint32_t kChunkSize = 1u << kChunkBits;
		static constexpr uint32_t kChunks = 1024;
		std::array<std::atomic<VulkanSlot<T>**>, kChunks> chunks{};
		std::atomic<uint32_t> published{ 0 };

		void Publish(uint32_t index, VulkanSlot<T>* slot) {
			const uint32_t chunk = index >> kChunkBits;
			if (chunk >= kChunks) {
				return;  // past the index: get() takes the lock for it
			}
			VulkanSlot<T>** pointers = chunks[chunk].load(std::memory_order_relaxed);
			if (!pointers) {
				pointers = new VulkanSlot<T>*[kChunkSize]{};
				chunks[chunk].store(pointers, std::memory_order_release);
			}
			pointers[index & (kChunkSize - 1)] = slot;
			published.store(index + 1, std::memory_order_release);
		}

		VulkanSlot<T>* Find(uint32_t index) {
			if (index < published.load(std::memory_order_acquire)) {
				return chunks[index >> kChunkBits].load(std::memory_order_acquire)[index & (kChunkSize - 1)];
			}
			if ((index >> kChunkBits) < kChunks) {
				return nullptr;  // never allocated
			}
			const std::shared_lock lock(mutex);
			return index < slots.size() ? &slots[index] : nullptr;
		}

		void FreeIndex() {
			published.store(0, std::memory_order_release);
			for (auto& chunk : chunks) {
				delete[] chunk.exchange(nullptr, std::memory_order_acq_rel);
			}
		}
	};

	// A queue's last submissions: the progress value each signals, its thread, lists, waits and signals. q_submit and the
	// present relay write it under timelinesMutex. The stall report (DumpCrashDiagnostics) and the reset of a pending list
	// read it: a submission past the queue's completed progress shows what it waits for.
	struct VulkanSubmitLog {
		struct Entry {
			uint64_t progress = 0;  // the queue's progress value it signals
			uint32_t thread = 0;
			uint32_t lists = 0;
			const char* kind = "";
			uint8_t waitCount = 0, signalCount = 0;
			std::array<TimelinePoint, 6> waits{}, signals{};  // the first six
		};
		static constexpr uint32_t kEntries = 64;
		std::array<Entry, kEntries> entries{};
		uint64_t count = 0;
		void Note(const char* a_kind, uint64_t a_progress, uint32_t a_thread, uint32_t a_lists, Span<TimelinePoint> a_waits, Span<TimelinePoint> a_signals) noexcept
		{
			auto& entry = entries[count++ % kEntries];
			entry = {};
			entry.progress = a_progress;
			entry.thread = a_thread;
			entry.lists = a_lists;
			entry.kind = a_kind;
			for (const auto& wait : a_waits)
				if (entry.waitCount < entry.waits.size()) entry.waits[entry.waitCount++] = wait;
			for (const auto& signal : a_signals)
				if (entry.signalCount < entry.signals.size()) entry.signals[entry.signalCount++] = signal;
		}
	};

	// A submission that waits in its queue's order, not yet given to the driver (VulkanQueueLock::ordered).
	struct VulkanHeldBatch {
		QueueHandle queue{};
		std::vector<TimelinePoint> waits;
		std::vector<TimelinePoint> signals;
		std::vector<VkSemaphore> waitSemaphores;
		std::vector<uint64_t> waitValues;
		std::vector<VkSemaphore> signalSemaphores;
		std::vector<uint64_t> signalValues;
		std::vector<VkCommandBuffer> commandBuffers;
	};

	// One VkQueue's lock. Vulkan wants the calls on a queue (submits, presents, idling it) made one at a time, but not those on
	// different queues: a present can take the driver a long time, and the other queues keep submitting meanwhile. It also
	// keeps the queue's progress values in submission order. VulkanDevice::queueLocks has its place in the lock order.
	// Handles that share a VkQueue share its lock (VulkanDevice::queueLocks).
	struct VulkanQueueLock {
		VkQueue queue = VK_NULL_HANDLE;
		std::mutex mutex;
		// Two of our queues share this VkQueue because the device has no other. A VkQueue starts its batches in order, so one that
		// waits for a signal submitted after it would block that signal for good. A batch therefore goes to the driver only once
		// every signal it waits for was given to the driver or made by the CPU. Until then it stays in held, and the later batches
		// of the same queue stay behind it, while the other queue's go ahead. Set when the device is made; held is under the mutex.
		bool ordered = false;
		std::deque<VulkanHeldBatch> held;
	};

	struct VulkanQueueState {
		VkQueue queue = VK_NULL_HANDLE;
		uint32_t familyIndex = 0xFFFFFFFFu;
		uint32_t queueIndex = 0;
		void* tracyGpuContext = nullptr;
		// Owned by the host of an adopted device: never idled or reused by BasicRHI.
		bool external = false;
		// A spare queue (the host's, or an owned device's kept transfer queue): offered again when destroyed.
		bool spare = false;
		// Queue::Progress: a timeline every submission signals, made at the first; the last value submitted. Under timelinesMutex.
		TimelineHandle progress{};
		bool hasProgress = false;
		uint64_t progressSubmitted = 0;
		// A submission is in the driver, with timelinesMutex released: it signals the value after progressSubmitted.
		bool progressUnderWay = false;
		uint64_t progressCompleted = 0;  // the last completed value read (VkCheckListIdleLocked)
		VulkanSubmitLog submitLog;
		// Waits of wait-only submissions, carried into the queue's next submission with work or signals. A semaphore wait
		// orders only its own batch, so a batch with nothing in it would order nothing after it. Under the queue's lock.
		std::vector<TimelinePoint> carriedWaits;
		// The VkQueue's lock, set when the state is made (VkMakeQueueState).
		VulkanQueueLock* lock = nullptr;
	};

	struct VulkanImageViewSlot;
	struct VulkanResource {
		// Intrusive reverse list of descriptor views. The device's descriptorViewsMutex
		// protects both this head and the links in VulkanImageViewSlot.
		VulkanImageViewSlot* firstDescriptorView = nullptr;
		VkBuffer buffer = VK_NULL_HANDLE;
		VkImage image = VK_NULL_HANDLE;
		VkDeviceMemory memory = VK_NULL_HANDLE;
		VkDeviceSize memoryOffset = 0;
		void* mappedData = nullptr;
		uint32_t mapRefCount = 0;
		VkDeviceAddress deviceAddress = 0;
		uint64_t bufferSize = 0;
		// The buffer's debug name, truncated: the fault report names buffers by it.
		std::array<char, 48> name{};
		VkFormat format = VK_FORMAT_UNDEFINED;
		// The format the resource was created with, when its image is stored in another (VulkanDevice::formatRemaps); Unknown for
		// an imported image.
		Format rhiFormat = Format::Unknown;
		ResourceType type = ResourceType::Unknown;
		ResourceAccessType currentAccess = ResourceAccessType::Common;
		ResourceLayout currentLayout = ResourceLayout::Undefined;
		ResourceSyncState currentSync = ResourceSyncState::All;
		ResourceAccessType submittedAccess = ResourceAccessType::Common;
		ResourceLayout submittedLayout = ResourceLayout::Undefined;
		ResourceSyncState submittedSync = ResourceSyncState::All;
		uint32_t width = 0;
		uint32_t height = 0;
		uint16_t depthOrLayers = 1;  // a Texture3D's depth, else its array layers (VkTextureLayerCount gives the layers)
		uint16_t mipLevels = 1;
		VkImageCreateFlags imageCreateFlags = 0;
		VkImageUsageFlags imageUsage = 0;
		bool hostVisible = false;
		bool isSwapchainImage = false;
		bool ownsBuffer = false;
		bool ownsImage = false;
		bool ownsMemory = false;
		// A placed resource's reference to its heap's memory (VulkanHeap::lifetime).
		std::shared_ptr<const void> heapMemory;
		// VK_SHARING_MODE_CONCURRENT: queue-family ownership barriers are ignored.
		bool concurrentSharing = false;
		// Simultaneous access (D3D12 RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS, always COMMON): the image stays in
		// VK_IMAGE_LAYOUT_GENERAL, so views and attachments of it are used in GENERAL.
		bool generalLayoutOnly = false;
#if BASICRHI_ENABLE_MEMORY_TAP
		bool tapped = false;  // the memory tap was told of its creation
#endif
	};

	struct VulkanImageViewSlot {
		VulkanResource* descriptorResource = nullptr;
		VulkanImageViewSlot* previousResourceView = nullptr;
		VulkanImageViewSlot* nextResourceView = nullptr;
		enum class Kind : uint8_t {
			None,
			ImageView,
			BufferView,
			ConstantBuffer,
			Sampler,
			AccelerationStructure,
		};

		Kind kind = Kind::None;
		VkImageView view = VK_NULL_HANDLE;
		VkBufferView bufferView = VK_NULL_HANDLE;
		VkSampler sampler = VK_NULL_HANDLE;
		ResourceHandle resource{};
		VkFormat format = VK_FORMAT_UNDEFINED;
		VkImageAspectFlags aspectMask = 0;
		TextureSubresourceRange range{};
		uint64_t bufferOffset = 0;
		uint64_t bufferSize = 0;
		uint32_t bufferStride = 0;
		BufferViewKind bufferKind = BufferViewKind::Raw;
		ComponentMapping componentMapping = 0;
		CbvDesc cbv{};
		SamplerDesc samplerDesc{};
		AccelerationStructureHandle accelerationStructure{};
		VkDeviceAddress accelerationStructureDeviceAddress = 0;
		bool partitionedAccelerationStructure = false;
	};

	// A descriptor heap's slots, in pages that are made when a slot of theirs is first written. A heap is made for the most
	// descriptors a program may need, and most of them are never used.
	// Pages never move and live as long as the table, because resources link the slots that view them.
	// Writers hold VulkanDevice::descriptorViewsMutex. Readers take no lock to find a page.
	class VulkanImageViewSlots {
	public:
		VulkanImageViewSlots() = default;
		explicit VulkanImageViewSlots(uint32_t capacity) :
			count(capacity), pages((static_cast<size_t>(capacity) + kPageSize - 1) / kPageSize) {}

		uint32_t size() const noexcept { return count; }

		// The slot to write. Null past the end or without memory for its page.
		VulkanImageViewSlot* Write(uint32_t index) noexcept {
			if (index >= count)
				return nullptr;
			std::unique_ptr<Page>& page = pages[index / kPageSize].owner;
			if (!page) {
				page.reset(new (std::nothrow) Page{});
				pages[index / kPageSize].readers.store(page.get(), std::memory_order_release);
			}
			return page ? &(*page)[index % kPageSize] : nullptr;
		}

		// The slot to read: an empty one if it was never written. Null past the end.
		const VulkanImageViewSlot* Read(uint32_t index) const noexcept {
			static const VulkanImageViewSlot empty{};
			if (index >= count)
				return nullptr;
			const Page* page = pages[index / kPageSize].readers.load(std::memory_order_acquire);
			return page ? &(*page)[index % kPageSize] : &empty;
		}

		// The slot if its page exists, else null: it holds nothing to reset.
		VulkanImageViewSlot* Existing(uint32_t index) noexcept {
			Page* page = index < count ? pages[index / kPageSize].owner.get() : nullptr;
			return page ? &(*page)[index % kPageSize] : nullptr;
		}

		// Calls visit for every slot that may have been written.
		template<typename Visit>
		void ForEachExisting(Visit&& visit) {
			for (PageEntry& entry : pages) {
				if (entry.owner) {
					for (VulkanImageViewSlot& slot : *entry.owner)
						visit(slot);
				}
			}
		}

	private:
		static constexpr uint32_t kPageSize = 256;
		using Page = std::array<VulkanImageViewSlot, kPageSize>;
		struct PageEntry {
			std::unique_ptr<Page> owner;
			std::atomic<Page*> readers{ nullptr };
		};

		uint32_t count = 0;
		std::vector<PageEntry> pages;
	};

	struct VulkanDescriptorHeap {
		DescriptorHeapType type = DescriptorHeapType::CbvSrvUav;
		uint32_t capacity = 0;
		bool shaderVisible = false;
		VkBuffer buffer = VK_NULL_HANDLE;
		VkDeviceMemory memory = VK_NULL_HANDLE;
		void* mappedData = nullptr;
		VkDeviceAddress deviceAddress = 0;
		uint64_t descriptorStride = 0;
		uint64_t descriptorBytes = 0;
		uint64_t reservedRangeOffset = 0;
		uint64_t reservedRangeSize = 0;
		// Descriptor-buffer model: element 0's byte offset (the universal set layout's binding offset), the buffer's usage
		// (vkCmdBindDescriptorBuffersEXT names it), and a CPU-only heap's descriptors, kept in host memory (mappedData points
		// into it) rather than in a descriptor buffer.
		uint64_t descriptorBaseOffset = 0;
		VkBufferUsageFlags descriptorBufferUsage = 0;
		std::vector<std::byte> hostDescriptors;
		// Descriptor-sets model: a shader-visible heap's update-after-bind set and the pool it came from, the elements each of its
		// bindings has, and for a resource heap the kind each element's descriptor was last written as
		// (VulkanDescriptorSetsModel::Kind), so that a change of kind nulls the old binding's element.
		VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
		VkDescriptorSet descriptorSet = VK_NULL_HANDLE;
		uint32_t setElements = 0;
		std::vector<uint8_t> setKinds;
		VulkanImageViewSlots imageViewSlots;
	};

	// A swapchain's acquire thread (rhi_vulkan.cpp).
	struct VulkanAcquireWorker;

	struct VulkanSwapchain {
		VkSurfaceKHR surface = VK_NULL_HANDLE;
		VkSwapchainKHR swapchain = VK_NULL_HANDLE;
		VkFormat format = VK_FORMAT_UNDEFINED;
		Format rhiFormat = Format::Unknown;
		// The format asked for at creation or resize. SrgbNonlinear presents in it; the HDR colour spaces fix their own.
		Format sdrFormat = Format::Unknown;
		SwapchainColorSpace colorSpace = SwapchainColorSpace::SrgbNonlinear;
		uint32_t width = 0;
		uint32_t height = 0;
		// The surface's transform when the swapchain was made.
		VkSurfaceTransformFlagBitsKHR transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
		uint32_t imageCount = 0;
		uint32_t currentImageIndex = 0;
		// The thread a present hands the next image's host acquire to (VkStartAcquire); made at the first present. Shared because
		// the registry copies its objects; one swapchain owns it.
		std::shared_ptr<VulkanAcquireWorker> acquireWorker;
		// A host acquire is running on acquireWorker; VkFinishAcquire completes it.
		bool acquireInFlight = false;
		// The last present left the next image's acquire to its first use (VkAcquiresAtUse); VkFinishAcquire makes it.
		bool acquireAtUse = false;
		// Why no image is acquired: presents return this without presenting. ModeChanged has the next present make the swapchain
		// again; any other error stays until the swapchain is resized.
		Result acquireError = Result::Ok;
		// A create call that failed named `swapchain` as the old one, which retires it all the same: no later one may name it.
		bool retired = false;
		// The last acquire was suboptimal: the next present shows its image, then returns ModeChanged (VkReportsSuboptimal).
		bool acquireSuboptimal = false;
		// A present of this swapchain was not suboptimal.
		bool wasOptimal = false;
		bool allowTearing = false;
		// SwapchainDesc::presentationLayer: no pNext chains, no present mode switch, destroy before create.
		bool presentationLayer = false;
		// The mode the swapchain was created with, or the last one a present switched to.
		VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
		// The surface's modes, and those a present can switch to without recreation (VK_EXT_swapchain_maintenance1;
		// empty without it).
		std::vector<VkPresentModeKHR> surfacePresentModes;
		std::vector<VkPresentModeKHR> switchablePresentModes;
		std::vector<VkImage> images;
		std::vector<ResourceHandle> imageHandles;
		std::vector<VkSemaphore> presentWaitSemaphores;
		// Acquire slots, one per acquire in flight. A slot's wait batch signals its fence, and the slot (its semaphore and
		// command buffer) is reused once that fence has signalled.
		std::vector<VkSemaphore> acquireSemaphores;
		std::vector<VkFence> acquireFences;
		std::vector<uint8_t> acquireFencePending;
		std::vector<VkCommandBuffer> acquireCommandBuffers;
		uint32_t nextAcquireSlot = 0;
		// Images still in VK_IMAGE_LAYOUT_UNDEFINED. Their first acquire batch moves them to PRESENT_SRC, the layout every
		// later use starts from (as D3D12 back buffers start in PRESENT).
		std::vector<uint8_t> imageNeedsInitialLayout;
		VkCommandPool acquireCommandPool = VK_NULL_HANDLE;
		uint32_t acquireCommandPoolFamily = 0xFFFFFFFFu;
		// The queue that presented last. The next acquire's wait goes on it, which orders the acquire before every later
		// submission there.
		QueueHandle presentQueue{};
		// The timeline the acquire batch signals, at acquireValue for the current image (Swapchain::AcquirePoint): other
		// queues wait on it. Created at the first acquire; none without timeline semaphores.
		TimelineHandle acquireTimeline{};
		bool hasAcquireTimeline = false;
		uint64_t acquireValue = 0;
		// Presented frames not yet known to have finished: each one's point on its queue's progress timeline.
		struct PendingFrame {
			TimelineHandle timeline{};
			uint64_t value = 0;
			uint64_t presentId = 0;
		};
		std::deque<PendingFrame> pendingFrames;
		uint32_t maxFrameLatency = 2;
		uint64_t presentCount = 0;
		// The first present id the current VkSwapchainKHR takes (presentCount + 1 when it was made). Present ids belong to a
		// swapchain: a wait for an id an earlier swapchain took never completes on this one, so waits for those return at once.
		uint64_t swapchainFirstPresentId = 1;
		bool hasHdrMetadata = false;
		HdrMetadata hdrMetadata{};
	};

	struct VulkanCommandAllocator {
		VkCommandPool pool = VK_NULL_HANDLE;
		QueueKind kind = QueueKind::Graphics;
		uint32_t familyIndex = 0xFFFFFFFFu;
	};

	struct VulkanPushConstantRange {
		PushConstantRangeDesc desc{};
		uint32_t byteOffset = 0;
		uint32_t byteSize = 0;
		uint32_t dataByteSize = 0;
	};

	struct VulkanPipelineLayout {
		PipelineLayoutFlags flags = PF_None;
		std::vector<LayoutBindingRange> ranges;
		std::vector<PushConstantRangeDesc> pushConstants;
		std::vector<StaticSamplerDesc> staticSamplers;
		std::vector<VulkanPushConstantRange> pushConstantRanges;
		uint32_t totalPushDataBytes = 0;
		bool usesDescriptorHeap = false;
		// Descriptor-buffer model (VulkanBindingModel::DescriptorBuffer): push data bytes [0, pushedBytes) are push constants of
		// the universal pipeline layout, the rest are spilled to memory whose address is the push constant at
		// spillAddressOffset (0xFFFFFFFF: nothing spilled); and the sampler heap element of each static sampler's first
		// element (the static-sampler tail, VulkanDevice::descriptorBuffer).
		bool usesDescriptorBuffer = false;
		uint32_t pushedBytes = 0;
		uint32_t spillAddressOffset = 0xFFFFFFFFu;
		std::vector<uint32_t> staticSamplerElements;
		// Descriptor-sets model with bound uniform buffers (VulkanDescriptorSetsModel::boundUniforms): the PushIndex ranges'
		// push descriptor set and the pipeline layout pipelines of this layout are made with (both the device's), and per range
		// the first binding of its uniform buffers in that set (ranges that are not PushIndex hold 0). Null when the layout has
		// no PushIndex range or does not fit the limits: its PushIndex ranges are lowered like heap CBVs.
		VkDescriptorSetLayout boundUniformSetLayout = VK_NULL_HANDLE;
		VkPipelineLayout boundUniformPipelineLayout = VK_NULL_HANDLE;
		std::vector<uint32_t> boundUniformBindings;
		uint32_t boundUniformCount = 0;
	};

	// A destroyed pipeline, kept until every submission made before the call and one graphics submission after it completed.
	// Destroying pipelines the moment their owner lets go of them loses the device now and then on NVIDIA's driver.
	struct VulkanHeldPipeline {
		VkPipeline pipeline = VK_NULL_HANDLE;
		std::string name;
		std::vector<TimelinePoint> after;
	};

	struct VulkanPipeline {
		VkPipeline pipeline = VK_NULL_HANDLE;
		VkPipelineLayout layout = VK_NULL_HANDLE;
		VkPipelineBindPoint bindPoint = VK_PIPELINE_BIND_POINT_MAX_ENUM;
		PipelineLayoutHandle rhiLayout{};
		bool isCompute = false;
		bool isRayTracing = false;
		bool isRayTracingLibrary = false;
		uint32_t shaderGroupCount = 0;
		uint32_t rayTracingStackSize = 0;
		bool indirectBindable = false;       // created with PipelineFlags_IndirectBindable
		bool dynamicVertexStride = false;    // vertex input strides are dynamic state
		bool dynamicStencilReference = false; // the stencil reference is dynamic state (stencil test on)
		bool dynamicBlendConstants = false;  // the blend constants are dynamic state (a blend reads them)
		PrimitiveTopology topology = PrimitiveTopology::Unknown; // the created one, Unknown without an input assembler
		VkShaderStageFlags shaderStages = 0; // stages the pipeline contains
		// With crash markers on, the pipeline's label (set_pipeline_statistics_label): a bind writes a marker with it, so a device
		// lost inside a pass names the last pipeline the GPU began. Empty otherwise.
		std::string crashMarkerName;
	};

	struct VulkanAccelerationStructure {
		VkAccelerationStructureKHR accelerationStructure = VK_NULL_HANDLE;
		ResourceHandle storage{};
		uint64_t storageOffset = 0;
		uint64_t sizeBytes = 0;
		RayTracingAccelerationStructureType type = RayTracingAccelerationStructureType::BottomLevel;
		VkDeviceAddress deviceAddress = 0;
	};

	struct VulkanCommandSignature {
		std::vector<IndirectArg> args;
		uint32_t byteStride = 0;
		VkIndirectCommandsLayoutEXT indirectLayout = VK_NULL_HANDLE;
		IndirectPipelineSetHandle pipelineSet{};  // set a PipelineIndex argument selects from
		bool explicitPreprocess = false;  // the layout has EXPLICIT_PREPROCESS: every execution is preprocessed first
	};

	struct VulkanIndirectPipelineSet {
		VkIndirectExecutionSetEXT executionSet = VK_NULL_HANDLE;
		PipelineHandle initialPipeline{};
		uint32_t maxPipelineCount = 0;
		VkShaderStageFlags shaderStages = 0;
		VkPipelineBindPoint bindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	};

	struct VulkanTimeline {
		VkSemaphore semaphore = VK_NULL_HANDLE;
		uint64_t lastSubmittedSignalValue = 0;
		// The last value the driver was given or the CPU signalled. Kept only on a device with an ordered queue
		// (VulkanQueueLock::ordered), where a batch counts as submitted while it is still held.
		uint64_t driverSignalValue = 0;
		uint64_t integrityCookie = 0x564B54494D454C4Eull;
		bool importedD3D12Fence = false;
		bool poisonReported = false;  // the UINT64_MAX read is logged once per timeline (a lost device reads it on every poll)
		uint64_t lastCompletedRead = 0;  // the highest value read before the device was lost, for the loss report
		uint32_t activeHostWaits = 0;
	};

	struct VulkanHeap {
		VkDeviceMemory memory = VK_NULL_HANDLE;
		VkDeviceSize size = 0;
		uint32_t memoryTypeIndex = 0;
		HeapType heapType = HeapType::DeviceLocal;
		bool externalD3D12 = false;
		// Frees the memory with its last reference. The heap holds one and so does each resource placed in it, as D3D12's placed
		// resources keep their heap: a heap may be released before them.
		std::shared_ptr<const void> lifetime;
	};

	struct VulkanQueryPool {
		VkQueryPool pool = VK_NULL_HANDLE;
		QueryType type = QueryType::Timestamp;
		uint32_t count = 0;
		PipelineStatsMask statsMask = 0;
		VkQueryPipelineStatisticFlags vkStats = 0;
	};

	struct VulkanCommandList {
		struct GeneratedCommandsPreprocessPage {
			VkBuffer buffer = VK_NULL_HANDLE;
			VkDeviceMemory memory = VK_NULL_HANDLE;
			VkDeviceAddress deviceAddress = 0;
			VkDeviceSize capacity = 0;
			VkDeviceSize cursor = 0;
			uint32_t memoryTypeIndex = UINT32_MAX;
		};

		struct TracyGpuZoneEvent {
			void* context = nullptr;
			uint32_t queryId = 0;
			bool begin = false;
			std::string name;
		};
		struct TracyGpuOpenZone {
			void* context = nullptr;
			uint32_t beginQueryId = 0;
		};

		struct RecordedTextureBarrier {
			ResourceHandle texture{};
			ResourceAccessType beforeAccess = ResourceAccessType::Common;
			ResourceAccessType afterAccess = ResourceAccessType::Common;
			ResourceLayout beforeLayout = ResourceLayout::Common;
			ResourceLayout afterLayout = ResourceLayout::Common;
			ResourceSyncState beforeSync = ResourceSyncState::All;
			ResourceSyncState afterSync = ResourceSyncState::All;
			bool discard = false;
		};

		struct RecordedBufferBarrier {
			ResourceHandle buffer{};
			ResourceAccessType beforeAccess = ResourceAccessType::Common;
			ResourceAccessType afterAccess = ResourceAccessType::Common;
			ResourceSyncState beforeSync = ResourceSyncState::All;
			ResourceSyncState afterSync = ResourceSyncState::All;
			bool discard = false;
		};

		struct RecordedBarrierBatch {
			std::vector<RecordedTextureBarrier> textures;
			std::vector<RecordedBufferBarrier> buffers;
		};

		struct RecordingTextureState {
			ResourceHandle texture{};
			ResourceAccessType access = ResourceAccessType::Common;
			ResourceLayout layout = ResourceLayout::Undefined;
			ResourceSyncState sync = ResourceSyncState::All;
		};

		struct RecordingBufferState {
			ResourceHandle buffer{};
			ResourceAccessType access = ResourceAccessType::Common;
			ResourceSyncState sync = ResourceSyncState::All;
		};

		struct EmulatedRootConstantScratchPage {
			VkBuffer buffer = VK_NULL_HANDLE;
			VkDeviceMemory memory = VK_NULL_HANDLE;
			void* mappedData = nullptr;
			VkDeviceAddress deviceAddress = 0;
			uint32_t capacity = 0;
			uint32_t cursor = 0;
		};

		struct EmulatedRootConstantShadowState {
			uint32_t set = 0;
			uint32_t binding = 0;
			std::vector<uint32_t> values;
		};

		// rhi::census: this recording's counts, its label, and the previous render pass's attachments.
		census::Counts census{};
		std::string censusLabel;
		bool censusLabelled = false;
		bool censusBarrierSincePass = false;
		bool censusWorkSeen = false;          // a pass, dispatch, copy or clear recorded in the list
		bool censusWorkSinceBarrier = false;  // ...since its last barrier command
		std::vector<ResourceHandle> censusPreviousAttachments;
		std::vector<ResourceHandle> censusAttachments;
		// The barrier probe's entries this recording holds (BASICRHI_BARRIER_PROBE), released when it resets.
		std::vector<uint32_t> barrierProbeEntries;

		VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
		CommandAllocatorHandle allocatorHandle{};
		QueueKind kind = QueueKind::Graphics;
		Result pendingError = Result::Ok;
		bool isRecording = false;
		// Native crash markers (VulkanCrashMarkers): the list's slot pair, given at its first marker, and its open debug
		// labels' marker names.
		uint32_t crashMarkerSlot = UINT32_MAX;
		std::vector<const char*> crashLabelStack;
		// The last submission's queue and the progress value it signals (q_submit). A reset or another submission before that
		// value completes is reported (VkCheckListIdleLocked).
		QueueHandle submittedQueue{};
		uint64_t submittedProgress = 0;
		// The timeline points that submission signals besides the progress value.
		std::vector<TimelinePoint> submittedSignals;
		// Counts the list's resets, so a link to one recording of it can tell that the list was recorded again since.
		uint64_t recordingSerial = 0;
		// Links between primaries and the secondaries they execute (ExecuteCommands), for the post-hang2 checks. A primary keeps
		// the secondaries this recording executes; a secondary keeps the recordings of primaries that execute it. Under
		// timelinesMutex.
		struct ListLink {
			CommandListHandle list{};
			uint64_t serial = 0;  // the linked list's recordingSerial when linked
		};
		std::vector<ListLink> executedSecondaries;
		std::vector<ListLink> executors;
		std::array<char, 48> name{};  // SetName's, truncated
		// A secondary (VK_COMMAND_BUFFER_LEVEL_SECONDARY, Device::CreateSecondaryCommandList).
		bool secondary = false;
		// This recording of a secondary continues the executing primary's rendering (BeginSecondary with insideRendering):
		// passActive is set by BeginSecondary and the rendering is never ended here. Cleared by Recycle.
		bool continuesRendering = false;
		// A foreign VkCommandBuffer wrapped by AdoptCommandBuffer: begun, ended, reset, submitted and freed by its owner.
		bool adopted = false;
		bool passActive = false;
		PipelineLayoutHandle boundLayout{};
		PipelineHandle boundPipeline{};
		// boundPipeline is what the command buffer has bound: a bind of the same pipeline records nothing. False when the buffer's
		// pipeline is undefined although boundPipeline names one (generated commands with an execution set, not bound again).
		bool boundPipelineRecorded = false;
		// The stencil reference set with SetStencilRef (0 until then). Applied: the buffer holds it. A bound pipeline with
		// the state static, or executed secondaries, lose it, and the next pipeline that has it dynamic sets it again.
		uint32_t stencilReference = 0;
		bool stencilReferenceApplied = false;
		// The topology the command buffer has now. Unknown until one is set.
		PrimitiveTopology topology = PrimitiveTopology::Unknown;
		// The same for the blend constants (SetBlendFactor; {1, 1, 1, 1} until then).
		float blendConstants[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
		bool blendConstantsApplied = false;
		DescriptorHeapHandle boundCbvSrvUavHeap{};
		DescriptorHeapHandle boundSamplerHeap{};
		// Diagnostics (DiagnosticDedupeHeapBinds): the heaps the list's last bind emitted; cleared where the binding may be lost.
		DescriptorHeapHandle emittedCbvSrvUavHeap{};
		DescriptorHeapHandle emittedSamplerHeap{};
		// The last BeginPass's debug name, for the unbound-heaps report (VkNoteUnboundHeaps).
		char lastPassName[64] = {};
		VkRect2D passRenderArea{};
		// The scissors as last set (SetScissors, or the render area by BeginPass and BeginSecondary), and a bit per viewport
		// last set with no area. Vulkan takes no such viewport: it is set as 1x1 with an empty scissor, and the stored
		// scissor comes back once the viewport has an area again.
		std::array<VkRect2D, MAX_VIEWPORTS> scissors{};
		uint32_t emptyViewportMask = 0;
		// Secondaries were executed inside this list's pass, where only vkCmdExecuteCommands may be recorded: EndPass binds
		// the placeholder vertex and index buffers.
		bool placeholderInputBindPending = false;
		std::vector<ResourceHandle> passColorResources;
		ResourceHandle passDepthResource{};
		std::vector<RecordedBarrierBatch> recordedBarrierBatches;
		std::vector<RecordingTextureState> recordingTextureStates;
		std::vector<RecordingBufferState> recordingBufferStates;
		std::vector<EmulatedRootConstantScratchPage> emulatedRootConstantScratchPages;
		// VK_EXT_device_generated_commands preprocess memory is writable scratch.
		// Keep unique ranges with the command list so overlapping recorded lists
		// (and distinct commands in one list) never alias the same scratch bytes.
		// Held until the list's reset, which gives them back to the device's pool (VulkanDevice::preprocessPool).
		std::vector<GeneratedCommandsPreprocessPage> generatedCommandsPreprocessPages;
		// Explicit preprocesses recorded in this list and not yet executed, each consumed by the one execution it matches.
		struct PreprocessedIndirect {
			CommandSignatureHandle signature{};
			ResourceHandle argumentBuffer{};
			uint64_t argumentOffset = 0;
			ResourceHandle countBuffer{};
			uint64_t countOffset = 0;
			uint32_t maxCommandCount = 0;
			VkPipeline pipeline = VK_NULL_HANDLE;
			VkDeviceAddress preprocessAddress = 0;
			VkDeviceSize preprocessSize = 0;
			// Descriptor-buffer model: the universal layout's whole push constant range (VulkanDescriptorBufferModel::
			// pushConstantBytes of it) as the preprocess saw it - the pushed prefix and the spill address, whose scratch is this
			// list's - pushed again, unchanged, before the execution (VUID-vkCmdExecuteGeneratedCommandsEXT-isPreprocessed-11048).
			std::array<uint8_t, 256> pushConstants{};
			bool pushConstantsRecorded = false;
		};
		std::vector<PreprocessedIndirect> preprocessedIndirect;
		// A preprocess was recorded since the last barrier making preprocess output visible to executions.
		bool preprocessBarrierPending = false;
		std::vector<EmulatedRootConstantShadowState> emulatedRootConstantShadowStates;
		// Descriptor-buffer model: the bound layout's push data image as last written (PushConstants). Its pushed prefix is
		// recorded as push constants when written; pushedDataDirty asks for it again (after ExecuteCommands or generated
		// commands left push constants undefined). Its spilled rest is uploaded to emulated-root-constant scratch and its
		// address pushed before the next draw, dispatch, trace or ExecuteIndirect when spilledDataDirty. Descriptor-heap model:
		// the push data as written, pushed again when pushedDataDirty (after generated commands left it undefined).
		std::vector<uint8_t> pushDataShadow;
		bool pushedDataDirty = false;
		bool spilledDataDirty = false;
		// Descriptor-sets model, bound uniform buffers: the bound layout's push descriptor set layout (null: it has none), and
		// whether its descriptors must be checked before the next command that reads them (BindLayout, PushConstants over a
		// pushed index). boundUniformPushed* is what the buffer holds: the set layout and heap slots last pushed; a null set
		// layout means nothing valid (SetDescriptorHeaps, ExecuteCommands and generated commands disturb the push).
		VkDescriptorSetLayout boundUniformSetLayout = VK_NULL_HANDLE;
		bool boundUniformsDirty = false;
		VkDescriptorSetLayout boundUniformPushedSetLayout = VK_NULL_HANDLE;
		DescriptorHeapHandle boundUniformPushedHeap{};
		std::vector<uint32_t> boundUniformPushedSlots;
		std::vector<VkQueryPool> transientQueryPools;
		std::vector<TracyGpuOpenZone> tracyGpuZoneStack;
		std::vector<TracyGpuZoneEvent> tracyGpuZoneEvents;
		bool tracyGpuZoneEventsSubmitted = false;
#if BASICRHI_ENABLE_MEMORY_TAP
		MemoryRecordingRef tapRecording;  // with the memory tap on: what the list touched since its reset, and its debug labels
#endif
	};

	// How shaders reach descriptor heaps; fixed for a device (rhi_interop_vulkan.h BindingModelBits).
	enum class VulkanBindingModel : uint8_t {
		None,              // neither: pipelines and pipeline layouts are unsupported
		DescriptorHeap,    // VK_EXT_descriptor_heap: heaps are bound as they are, shaders keep DXC's bindings (set/binding mappings)
		DescriptorBuffer,  // VK_EXT_descriptor_buffer + VK_EXT_mutable_descriptor_type: one universal pipeline layout, shaders lowered
		DescriptorSets,    // update-after-bind descriptor sets, one binding per descriptor kind: the same universal layout shape, shaders
		                   // lowered per type (devices without mutable descriptors)
	};

	// The descriptor-sets model's device state (VulkanBindingModel::DescriptorSets). It shares VulkanDescriptorBufferModel's
	// universal-layout state (push constants, the sampler set, static samplers, the sampler cache, the pipeline layout); this is
	// what differs. Set 0 has one update-after-bind binding per descriptor kind, each resourceCapacity elements long and indexed by
	// the heap slot. A slot's descriptor sits in its kind's binding only.
	struct VulkanDescriptorSetsModel {
		// The kinds of set 0's bindings, in binding order. A heap's per-slot kind byte holds one of these, or kNoKind.
		enum Kind : uint8_t { SampledImage, StorageImage, UniformTexelBuffer, StorageTexelBuffer, StorageBuffer, AccelerationStructure, KindCount };
		static constexpr uint8_t kNoKind = 0xFF;
		static constexpr uint32_t kBinding[KindCount] = { 0, 1, 2, 3, 4, 5 };
		// Binding 5 exists only when acceleration structures are enabled.
		bool accelerationStructures = false;

		// Bound uniform buffers: a layout's PushIndex ranges become real uniform buffers in a push descriptor set at
		// kBoundUniformSet (VK_KHR_push_descriptor), instead of heap CBVs read as storage buffers. The command list pushes
		// them from the heap slots the pushed index names. Off without push descriptors.
		static constexpr uint32_t kBoundUniformSet = 2;
		static constexpr uint32_t kMaxBoundUniforms = 32;  // per layout, whatever the device allows
		bool boundUniforms = false;
		// What one layout may bind: uniform buffers visible to one stage, and in all (push descriptors, set limits).
		uint32_t boundUniformsPerStage = 0;
		uint32_t boundUniformsPerLayout = 0;
		// The push descriptor set layouts and their pipeline layouts (the universal sets 0 and 1, the universal push range,
		// and the push set), by each binding's stage flags. Layouts with the same bindings share one, so they stay compatible.
		// Made on first use and kept until the device goes.
		struct BoundUniformLayout {
			VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
			VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
		};
		std::mutex boundUniformLayoutsMutex;
		std::vector<std::pair<std::vector<VkShaderStageFlags>, BoundUniformLayout>> boundUniformLayouts;
	};

	// The descriptor-buffer model's device state (VulkanBindingModel::DescriptorBuffer), set up once the VkDevice exists.
	struct VulkanDescriptorBufferModel {
		// Static samplers follow the caller's samplers, at elements [samplerCapacity, samplerCapacity + staticSamplerCapacity) of
		// every shader-visible sampler heap, so that a lowered shader's constant element is the same whichever sampler heap is
		// bound.
		static constexpr uint32_t kMaxStaticSamplers = 256;
		// The universal pipeline layout: set 0 the resource heap (one MUTABLE_EXT variable-count binding), set 1 the sampler
		// heap (one SAMPLER variable-count binding), push constants [0, pushConstantBytes) for every stage: the device's
		// maxPushConstantsSize, at least the base spec's 128 and at most kMaxPushConstantBytes. Spilled push data is read through
		// pointers, which some drivers load per lane (AMD's: never scalar loads), so a device's whole push range is used.
		static constexpr uint32_t kMinPushConstantBytes = 128;
		static constexpr uint32_t kMaxPushConstantBytes = 256;
		uint32_t pushConstantBytes = kMinPushConstantBytes;
		// A layout whose push data exceeds pushConstantBytes pushes the ranges within pushedPrefixBytes and spills the rest;
		// the spill image's address is the push constant at spillAddressOffset (the range's last 8 bytes).
		uint32_t pushedPrefixBytes = kMinPushConstantBytes - 8;
		uint32_t spillAddressOffset = kMinPushConstantBytes - 8;
		VkDescriptorSetLayout resourceSetLayout = VK_NULL_HANDLE;
		VkDescriptorSetLayout samplerSetLayout = VK_NULL_HANDLE;
		VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
		// The resource heap's mutable type list includes uniform buffers (else CBVs are written as storage buffers) and
		// acceleration structures.
		bool uniformBuffers = false;
		bool accelerationStructures = false;
		// Acceleration structures are not in the mutable list: a heap slot holds a storage buffer descriptor over an 8-byte cell with the
		// structure's device address, and lowered shaders convert the address (LoweringTarget::accelerationStructuresByAddress).
		bool accelerationStructuresByAddress = false;
		// The cells, one per distinct address, kept until the device goes. Under descriptorViewsMutex.
		std::unordered_map<VkDeviceAddress, VkDeviceAddress> accelerationStructureCells;
		std::vector<VulkanCommandList::EmulatedRootConstantScratchPage> accelerationStructureCellPages;
		// Fragment modules that read the resource heap get a dead storage buffer read (LoweringTarget::fragmentHeapStorageUse), for
		// AMD's GCN legacy driver.
		bool fragmentHeapStorageUse = false;
		uint32_t resourceCapacity = 0;       // descriptors of set 0: the largest shader-visible resource heap (the chosen capacity)
		uint32_t samplerCapacity = 0;         // the largest shader-visible sampler heap's caller samplers (the chosen capacity)
		uint32_t staticSamplerCapacity = 0;   // the static-sampler tail past samplerCapacity
		uint64_t resourceStride = 0;          // bytes between consecutive elements (vkGetDescriptorSetLayoutSizeEXT)
		uint64_t samplerStride = 0;
		uint64_t resourceBindingOffset = 0;   // vkGetDescriptorSetLayoutBindingOffsetEXT of binding 0
		uint64_t samplerBindingOffset = 0;
		// vkGetDescriptorEXT data sizes, robust ones where robustBufferAccess is enabled.
		size_t samplerSize = 0, sampledImageSize = 0, storageImageSize = 0, uniformTexelSize = 0, storageTexelSize = 0;
		size_t uniformBufferSize = 0, storageBufferSize = 0, accelerationStructureSize = 0;
		// Distinct VkSamplers BasicRHI may create: maxSamplerAllocationCount less the host's (AdoptedVulkanDeviceInfo::
		// hostSamplerObjects).
		uint32_t samplerBudget = 0;
		// One VkSampler per distinct sampler description, shared by every slot (and static sampler) that describes it.
		struct CachedSampler {
			VkSampler sampler = VK_NULL_HANDLE;
			uint32_t references = 0;
		};
		std::mutex samplerCacheMutex;
		std::unordered_map<std::string, CachedSampler> samplerCache;
		std::unordered_map<VkSampler, std::string> samplerCacheKeys;
		// Static samplers registered by pipeline layouts (deduplicated), each at tail elements [element, element + count) of
		// every shader-visible sampler heap. Guarded by the device's descriptorViewsMutex.
		struct StaticSampler {
			std::string key;
			uint32_t count = 0;
			uint32_t element = 0;
			VkSampler sampler = VK_NULL_HANDLE;
		};
		std::vector<StaticSampler> staticSamplers;
		uint32_t staticSamplersUsed = 0;
	};

	// Native crash diagnostics on a device BasicRHI created (DeviceCreateInfo::enableCrashMarkers or
	// BASICRHI_VK_CRASH_MARKERS=1). Markers are written at command list begin and end and at every debug label, with
	// VK_AMD_buffer_marker and VK_NV_device_diagnostic_checkpoints when present. VK_EXT_device_fault is queried on device
	// loss. An adopted device uses its host's checkpoint callbacks instead (VulkanDevice::registerCheckpoint).
	struct VulkanCrashMarkers {
		// Command lists that hold a marker slot pair: the last marker the GPU began (top of pipe) and the last it finished
		// (bottom of pipe). Lists past this many share slots.
		static constexpr uint32_t kSlots = 1024;
		// Marker ids remembered with their names; older ids show as overwritten.
		static constexpr uint32_t kHistory = 8192;
		bool enabled = false;
		bool deviceFault = false;
		bool deviceFaultVendorBinary = false;
		bool bufferMarkers = false;
		bool checkpoints = false;
		VkBuffer buffer = VK_NULL_HANDLE;
		VkDeviceMemory memory = VK_NULL_HANDLE;
		volatile uint32_t* mapped = nullptr;  // kSlots pairs of { begun, finished } marker ids
		std::atomic<uint32_t> nextSlot{ 0 };
		std::atomic<bool> lossReported{ false };
		std::atomic<bool> lossNotified{ false };  // the host's loss callback ran (VkReportDeviceLoss)
		std::mutex mutex;  // guards everything below
		uint32_t nextId = 1;
		std::array<uint32_t, kHistory> historyIds{};
		std::array<const char*, kHistory> historyNames{};
		std::array<const char*, kSlots> slotNames{};  // the command list's name (SetName) per slot
		// The markers written into each slot's list since its last reset, in order: a list kept and submitted again for minutes
		// keeps its names here after the global history above has moved on. At most kSlotMarkers per list.
		static constexpr uint32_t kSlotMarkers = 4096;
		std::array<std::vector<std::pair<uint32_t, const char*>>, kSlots> slotMarkers{};
		// Interned, so the pointers above stay valid. Looked up by string_view, so a name already seen allocates nothing.
		struct NameHash {
			using is_transparent = void;
			size_t operator()(std::string_view name) const noexcept { return std::hash<std::string_view>{}(name); }
		};
		std::unordered_set<std::string, NameHash, std::equal_to<>> names;
		std::unordered_map<const char*, const char*> endNames;  // an interned label's "end: <label>" name
#if BASICRHI_ENABLE_MEMORY_TAP
		// With the memory tap on: each submission's number, and per slot the number and queue kind of the last submission that
		// carried its list, so a report names the submission of a list still on the GPU (MemoryStuck).
		uint64_t nextSubmit = 1;
		std::array<uint64_t, kSlots> slotSubmits{};
		std::array<uint8_t, kSlots> slotQueueKinds{};
#endif
	};

	struct VulkanDevice {
		~VulkanDevice();
		void Shutdown() noexcept;

		Device self{};
		VkInstance instance = VK_NULL_HANDLE;
		VkDebugUtilsMessengerEXT debugMessenger = VK_NULL_HANDLE;
		struct ValidationMessage {
			VkDebugUtilsMessageSeverityFlagBitsEXT severity{};
			std::string text;
		};
		mutable std::mutex validationMessagesMutex;
		std::deque<ValidationMessage> validationMessages;
		uint64_t droppedValidationMessageCount = 0;
		VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
		VkDevice device = VK_NULL_HANDLE;
		// The formats this device stores in another (FormatSupport), the rules DXVK's format table uses: VK_FORMAT_D24_UNORM_S8_UINT
		// as D32_SFLOAT_S8_UINT where it is no depth attachment (AMD), VK_FORMAT_A8_UNORM_KHR as R8 with its red read as alpha where
		// A8 cannot be sampled, stored and rendered to, VK_FORMAT_A4R4G4B4_UNORM_PACK16 as B4G4R4A4 with a swizzle. Set once at creation (VkApplyEnabledDeviceState); every conversion reads it.
		struct FormatRemap {
			VkFormat from = VK_FORMAT_UNDEFINED;
			VkFormat to = VK_FORMAT_UNDEFINED;
			// Makes the format's channels from the stored ones (identity: none).
			VkComponentMapping swizzle{};
		};
		std::vector<FormatRemap> formatRemaps;
		VkPhysicalDeviceProperties physicalDeviceProperties{};
		VkPhysicalDeviceMemoryProperties memoryProperties{};
		VkPhysicalDeviceFeatures supportedFeatures{};
		VkPhysicalDeviceDescriptorHeapPropertiesEXT descriptorHeapProperties{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_PROPERTIES_EXT };
		VkPhysicalDeviceDescriptorBufferPropertiesEXT descriptorBufferProperties{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_PROPERTIES_EXT };
		VkPhysicalDeviceMeshShaderPropertiesEXT meshShaderProperties{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_PROPERTIES_EXT };
		VkPhysicalDeviceComputeShaderDerivativesPropertiesKHR computeShaderDerivativesProperties{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_PROPERTIES_KHR };
		VkPhysicalDeviceAccelerationStructureFeaturesKHR accelerationStructureFeatures{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR };
		VkPhysicalDeviceRayTracingPipelineFeaturesKHR rayTracingPipelineFeatures{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR };
		VkPhysicalDeviceRayQueryFeaturesKHR rayQueryFeatures{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR };
		VkPhysicalDeviceAccelerationStructurePropertiesKHR accelerationStructureProperties{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR };
		VkPhysicalDeviceRayTracingPipelinePropertiesKHR rayTracingPipelineProperties{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR };
#if defined(VK_NV_cluster_acceleration_structure)
		VkPhysicalDeviceClusterAccelerationStructureFeaturesNV clusterAccelerationStructureFeatures{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CLUSTER_ACCELERATION_STRUCTURE_FEATURES_NV };
		VkPhysicalDeviceClusterAccelerationStructurePropertiesNV clusterAccelerationStructureProperties{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CLUSTER_ACCELERATION_STRUCTURE_PROPERTIES_NV };
#endif
#if defined(VK_NV_partitioned_acceleration_structure)
		VkPhysicalDevicePartitionedAccelerationStructureFeaturesNV partitionedAccelerationStructureFeatures{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PARTITIONED_ACCELERATION_STRUCTURE_FEATURES_NV };
		VkPhysicalDevicePartitionedAccelerationStructurePropertiesNV partitionedAccelerationStructureProperties{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PARTITIONED_ACCELERATION_STRUCTURE_PROPERTIES_NV };
#endif
		uint32_t loaderApiVersion = VK_API_VERSION_1_0;
		uint32_t instanceApiVersion = VK_API_VERSION_1_0;
		bool swapchainExtensionEnabled = false;
		// Present extensions, each enabled when the device has it (VkEnablePresentExtensions). VK_KHR_present_id and
		// VK_KHR_present_wait are left off under Streamline, whose interposer may not pass a present ID through.
		bool swapchainColorSpaceEnabled = false;      // instance VK_EXT_swapchain_colorspace
		bool surfaceMaintenance1Enabled = false;      // instance VK_EXT_surface_maintenance1 + VK_KHR_get_surface_capabilities2
		bool swapchainMaintenance1Enabled = false;    // VK_EXT_swapchain_maintenance1 (or the KHR promotion)
		bool presentIdEnabled = false;                // VK_KHR_present_id
		bool presentWaitEnabled = false;              // VK_KHR_present_wait
		bool hdrMetadataEnabled = false;              // VK_EXT_hdr_metadata
		bool bufferDeviceAddressEnabled = false;
		bool maintenance4Enabled = false;  // vkGetDeviceImageMemoryRequirements may be called
		bool bufferDeviceAddressCaptureReplayEnabled = false;
		bool timelineSemaphoreEnabled = false;
		bool externalMemoryWin32Enabled = false;
		bool externalSemaphoreWin32Enabled = false;
		bool externalMemoryFdEnabled = false;
		bool externalSemaphoreFdEnabled = false;
		bool descriptorIndexingEnabled = false;
		bool runtimeDescriptorArrayEnabled = false;
		bool scalarBlockLayoutEnabled = false;
		bool descriptorHeapEnabled = false;
		bool descriptorBufferEnabled = false;          // VK_EXT_descriptor_buffer descriptorBuffer
		bool mutableDescriptorTypeEnabled = false;     // VK_EXT_mutable_descriptor_type (or the VALVE alias)
		bool variableDescriptorCountEnabled = false;   // descriptorBindingVariableDescriptorCount
		VulkanBindingModel bindingModel = VulkanBindingModel::None;
		// The failed checks of the binding models the device could have used (VkRecordBindingModelFailures), for
		// MissingRequiredFeatures when it has none.
		std::vector<std::string> bindingModelFailures;
		// The shader-visible heap capacities the device was set up with (min(DescriptorHeapCapacities preferred, the device's
		// limit) for its binding model; ShaderFeatureInfo reports them). Larger shader-visible heaps fail creation.
		uint32_t shaderVisibleResourceCapacity = 0;
		uint32_t shaderVisibleSamplerCapacity = 0;
		VulkanDescriptorBufferModel descriptorBuffer;
		VulkanDescriptorSetsModel descriptorSets;
		// Buffer view refs (rhi_shader_abi.h): a pair is two storage buffer descriptors over the buffer's address range, written into
		// two adjacent slots of the client's heap (Device::SetBufferViewRefSlots) that its allocator hands out. The heap writes and
		// `scratch` are under descriptorViewsMutex; the maps also under `lock`, so a ref already made is found without the views mutex.
		struct ViewRefPairs {
			std::shared_mutex lock;
			bool ready = false;  // the backend can write pairs
			uint64_t stride = 0;      // the heaps' descriptor stride
			uint64_t descriptorSize = 0;  // a storage buffer descriptor's bytes
			std::vector<std::byte> scratch;  // one descriptor, `stride` bytes
			DescriptorHeapHandle heap{};  // the client's heap, invalid until set
			BufferViewRefSlotSource source{};
			std::unordered_map<uint64_t, uint32_t> pairByResource;  // ResourceHandle index and generation -> the pair's first slot
			bool loggedFull = false;
			// Per pair, by first slot: the range its descriptors were last written with and the buffer's handle. Kept after a release
			// (live false) so a fault report can name a freed buffer a stale ref still reads.
			struct PairRecord {
				uint64_t address = 0;
				uint64_t range = 0;
				uint64_t key = 0;
				bool live = false;
				uint64_t releasedNs = 0;  // steady clock at the release, 0 while live
			};
			std::unordered_map<uint32_t, PairRecord> pairs;
			// BASICRHI_VK_VIEW_REF_POISON=1 (diagnostic): a released pair's descriptors cover kPoisonBase + first slot * kPoisonSpan,
			// an address range nothing is bound at, so a load through a stale ref faults there and the fault report names the pair.
			// A released pair goes back to the client only once kPoisonQuarantine others were released after it.
			static constexpr uint64_t kPoisonBase = 0x100000000000ull;
			static constexpr uint64_t kPoisonSpan = 1ull << 24;
			static constexpr size_t kPoisonQuarantine = 4096;
			bool poison = false;
			std::deque<uint32_t> quarantine;  // released first slots, oldest first
		} viewRefs;
		// The last buffers destroyed with a device address, for the fault report: a read in one is a use after free.
		struct RetiredBuffer {
			uint64_t address = 0;
			uint64_t size = 0;
			uint64_t key = 0;
			bool owned = false;
			std::array<char, 48> name{};
		};
		struct RetiredBufferRing {
			std::mutex mutex;
			std::array<RetiredBuffer, 4096> entries{};
			uint64_t next = 0;
		} retiredBuffers;
		// The last images destroyed with memory BasicRHI bound (placed or committed), for the fault report: a write in one is a
		// use after free, and with the live images it shows which image, or which unbound gap, a faulting address is in.
		struct RetiredImage {
			VkDeviceMemory memory = VK_NULL_HANDLE;
			uint64_t offset = 0;
			uint64_t size = 0;
			int64_t ticks = 0;  // QueryPerformanceCounter
			uint32_t width = 0;
			uint32_t height = 0;
			std::array<char, 48> name{};
		};
		struct RetiredImageRing {
			std::mutex mutex;
			std::array<RetiredImage, 2048> entries{};
			uint64_t next = 0;
		} retiredImages;
		// VK_EXT_device_address_binding_report events (with crash markers): every bind and unbind of GPU addresses
		// to images, buffers and memory, for the fault report. A read in an unbound range names the freed object.
		struct AddressBinding {
			uint64_t address = 0;
			uint64_t size = 0;
			uint64_t handle = 0;
			int64_t ticks = 0;  // QueryPerformanceCounter
			uint32_t objectType = 0;
			uint32_t thread = 0;
			bool bound = false;
			std::array<char, 48> name{};
		};
		struct AddressBindingRing {
			std::mutex mutex;
			std::vector<AddressBinding> entries;  // 1 << 18 entries once enabled
			uint64_t next = 0;
		} addressBindings;
		VkDebugUtilsMessengerEXT addressMessenger = VK_NULL_HANDLE;
		bool nullDescriptorEnabled = false;  // VK_EXT_robustness2 nullDescriptor: views with no resource
		bool pushDescriptorEnabled = false;  // VK_KHR_push_descriptor (bound uniform buffers in the descriptor-sets model)
		// Every feature the descriptor-sets model needs: update-after-bind and non-uniform indexing for each kind, partially bound,
		// update unused while pending, null descriptors, buffer device address, runtime arrays and scalar block layout.
		bool descriptorSetsFeaturesEnabled = false;
		bool descriptorHeapCaptureReplayEnabled = false;
		bool meshShaderEnabled = false;
		bool taskShaderEnabled = false;
		bool meshShaderPipelineStatsEnabled = false;
		bool deviceGeneratedCommandsEnabled = false;
		bool waveOpsSupported = false;  // every wave operation of shader model 6.0, in compute and pixel shaders
		bool drawIndirectCountEnabled = false;  // Vulkan 1.2 drawIndirectCount: vkCmdDraw*IndirectCount
		bool dynamicGeneratedPipelineLayoutEnabled = false;
		bool dynamicRenderingEnabled = false;
		// VK_KHR_maintenance5: pipeline create flags go in VkPipelineCreateFlags2CreateInfo; without it (AMD's legacy Polaris driver)
		// in the legacy flags (VkChainPipelineCreateFlags).
		bool maintenance5Enabled = false;
		// VK_KHR_pipeline_binary's pipelineBinaries: the pipeline binary store (pipelineBinaries below).
		bool pipelineBinaryEnabled = false;
		// A hash of what the device was created with that a driver may compile into its pipelines: its enabled extensions and
		// feature structures (VkDeviceConfigurationHash). The pipeline cache file and the binary and identifier stores are kept
		// per value (VkDeviceCachePath). DXVK's device and BasicRHI's own enable different features on the same GPU and driver,
		// and AMD's driver lays out a pipeline's push constants and descriptor buffer addresses differently for each, so a
		// pipeline built by one misreads its bindings on the other.
		uint64_t deviceConfigurationHash = 0;
		// VK_EXT_shader_module_identifier's shaderModuleIdentifier, with pipelineCreationCacheControl: the module identifier store
		// (loweredModules.identifiers).
		bool shaderModuleIdentifierEnabled = false;
		// VK_EXT_pipeline_robustness's pipelineRobustness. When chainPipelineRobustness is set, every graphics and compute
		// pipeline gets pipelineRobustness chained in (VkConfigurePipelineRobustness, BASICRHI_VK_PIPELINE_ROBUSTNESS).
		bool pipelineRobustnessEnabled = false;
		bool chainPipelineRobustness = false;
		VkPipelineRobustnessCreateInfoEXT pipelineRobustness{ VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO_EXT };
		// The stages whose SubobjShader::preferredWaveSize is honoured, as a required subgroup size from minWaveSize to maxWaveSize. None
		// where the device has one size or no subgroupSizeControl.
		VkShaderStageFlags waveSizeStages = 0;
		uint32_t minWaveSize = 0, maxWaveSize = 0;
		// VK_KHR_pipeline_executable_properties' pipelineExecutableInfo: the debugging switches' (DXVK_PIPELINE_STATS, BASICRHI_VK_DUMP_ISA).
		bool pipelineExecutableInfoEnabled = false;
		bool shaderDemoteToHelperInvocationEnabled = false;
		bool computeDerivativeGroupQuadsEnabled = false;
		bool computeDerivativeGroupLinearEnabled = false;
		bool shaderImageInt64AtomicsEnabled = false;
		bool fragmentShaderBarycentricEnabled = false;
		bool shaderSubgroupPartitionedEnabled = false;
		bool shaderStencilExportEnabled = false;  // VK_EXT_shader_stencil_export
		bool maintenance8Enabled = false;  // VK_KHR_maintenance8: vkCmdCopyImage between depth and colour aspects
		bool deferredHostOperationsEnabled = false;
		bool accelerationStructureEnabled = false;
		bool rayTracingPipelineEnabled = false;
		bool rayQueryEnabled = false;
		bool rayTracingPipelineLibraryEnabled = false;
		bool clusterAccelerationStructureEnabled = false;
		bool partitionedAccelerationStructureEnabled = false;
		bool validateBarrierTransitions = false;
		bool streamlineInitialized = false;
		// VK_EXT_debug_utils was enabled on the instance: object names and command buffer labels may
		// be issued. volk resolves the entry points whether or not it was, so a null check is not enough.
		bool debugUtilsEnabled = false;
		// The validation layer was enabled on the instance (DeviceCreateInfo::enableDebug). Pipelines then skip the binary and module
		// identifier stores: the layer only checks, and GPU-assisted validation only instruments, the SPIR-V it is given.
		bool validationLayerEnabled = false;
		// A labelled pipeline's modules get the label as entry point and source file name (SpirvWithCaptureNames). Only with debug
		// utils and a capture tool in the process (VkCaptureToolLoaded): the names make each pipeline's SPIR-V unique, so pipelines
		// that would share stages stop sharing binary store entries and the driver's compiled stages. DXVK's crash-diagnostics
		// mode (DXVK_DEBUG=hang) turns debug utils on for its markers, and must not cost that.
		bool captureNames = false;
		// VK_EXT_memory_budget: per-heap budgets and usage for QueryVideoMemoryInfo and QueryMemoryHeapBudgets.
		bool memoryBudgetEnabled = false;
		VulkanCrashMarkers crashMarkers;
		// A small vertex and index buffer that ExecuteCommands binds after secondaries (VkBindPlaceholderInputBuffers).
		// Created at the first ExecuteCommands; never read.
		std::once_flag placeholderInputBufferOnce;
		VkBuffer placeholderInputBuffer = VK_NULL_HANDLE;
		VkDeviceMemory placeholderInputMemory = VK_NULL_HANDLE;
		PFN_vkCmdSetCheckpointNV setCheckpoint = nullptr;
		void* checkpointUser = nullptr;
		const void* (*registerCheckpoint)(void*, const char*) noexcept = nullptr;
		bool detailedCheckpoints = false;
		// AdoptVulkanDevice: the instance and device belong to the host. Every VkQueue
		// access is bracketed by the host's submission lock, and whole-device waits are
		// replaced by waits on BasicRHI's own timelines.
		bool ownsInstance = true;
		bool ownsDevice = true;
		// The host destroyed the VkDevice before BasicRHI shut down: skip every vkDestroy*.
		bool abandoned = false;
		// ShareVulkanDevice: a device BasicRHI created that a guest API also submits to. Queue access takes the submission hooks
		// and whole-device waits become waits on BasicRHI's timelines, as on an adopted device; BasicRHI still destroys it.
		bool sharedQueues = false;
		// The queue hooks (vulkan::QueueSubmissionHooks), or null. A published set is never changed: ShareVulkanDevice
		// publishes a new one while other threads may still be inside the old one's lock, so each access reads the pointer
		// once, and every set ever published lives until the device is destroyed.
		struct SubmissionHooks {
			void* user = nullptr;
			void (*lock)(void* user, VkQueue queue) = nullptr;
			void (*unlock)(void* user, VkQueue queue) = nullptr;
			VkResult (*submit)(void* user, VkQueue queue, const VkSubmitInfo2& submitInfo) = nullptr;
		};
		std::atomic<const SubmissionHooks*> submissionHooks{ nullptr };
		std::mutex submissionHooksMutex;
		std::vector<std::unique_ptr<const SubmissionHooks>> publishedSubmissionHooks;
		std::vector<VkQueueFamilyProperties> queueFamilyProperties;
		// Spare queues not handed out: AdoptVulkanDevice's (AdoptedVulkanDeviceInfo::spareQueues), or an owned device's kept
		// copy queue (DeviceCreateInfo::vulkanSpareSingleCopyQueue). And the families of all of them, which Concurrent
		// resources share with besides the primary queues'.
		std::mutex spareQueuesMutex;
		std::vector<VulkanQueueState> spareQueues;
		std::vector<uint32_t> spareQueueFamilies;
		VulkanRegistry<VulkanDescriptorHeap> descriptorHeaps;
		// Image-view slots are updated by parallel graph materialization. The
		// intrusive resource-to-view lists and vkCreate/vkDestroy pairs are
		// protected here; retiring a resource never scans descriptor heaps.
		mutable std::recursive_mutex descriptorViewsMutex;
		VulkanRegistry<VulkanResource> resources;
		// Vulkan requires host access to each VkDeviceMemory object to be
		// externally synchronized. Resource setup and upload mapping can occur on
		// parallel graph/setup threads, so serialize memory bind/map operations.
		// Vulkan memory-object creation, binding, mapping, and destruction can be
		// reached concurrently by async backing construction and deferred retirement.
		// Keep each compound lifetime operation atomic. Recursive locking lets the
		// compound helpers reuse the synchronized bind/map helpers safely.
		mutable std::recursive_mutex deviceMemoryMutex;
		// Device memory frees waiting for the client (Device::SetDeferredFrees). Entries hold the VkDeviceMemory.
		detail::DeferredFreeQueue deferredFrees;
		// VK_EXT_device_generated_commands preprocess pages no command list holds. A list gives its pages back at its reset (its
		// buffer is not pending then, so the GPU is done with them) and takes ranges from them before allocating, so the memory
		// is what the lists not yet reset hold, not every page a pooled list ever needed. The pool holds at most
		// kPreprocessPoolIdleBytes: past that, the pages given back longest ago are freed first.
		static constexpr uint64_t kPreprocessPoolIdleBytes = 16ull * 1024ull * 1024ull;
		struct PooledPreprocessPage {
			VulkanCommandList::GeneratedCommandsPreprocessPage page;
			uint64_t returnedAt = 0;  // preprocessPoolResets when it came back: the oldest go first
		};
		std::mutex preprocessPoolMutex;
		std::vector<PooledPreprocessPage> preprocessPool;
		uint64_t preprocessPoolResets = 0;
		uint64_t preprocessPoolBytes = 0;
		// Emulated root constants' scratch pages no command list holds, kept the same way: a list gives its pages back at its reset
		// and takes them from here before allocating. So a list that never spills its constants holds no page, and the memory is
		// what the lists not yet reset hold. Bounded by bytes like the preprocess pool.
		static constexpr uint64_t kScratchPoolIdleBytes = 16ull * 1024ull * 1024ull;
		struct PooledScratchPage {
			VulkanCommandList::EmulatedRootConstantScratchPage page;
			uint64_t returnedAt = 0;  // scratchPoolResets when it came back: the oldest go first
		};
		std::mutex scratchPoolMutex;
		std::vector<PooledScratchPage> scratchPool;
		uint64_t scratchPoolResets = 0;
		uint64_t scratchPoolBytes = 0;
		struct HostMemoryMapping {
			void* base = nullptr;
			uint32_t refCount = 0;
		};
		std::unordered_map<VkDeviceMemory, HostMemoryMapping> hostMemoryMappings;
		VulkanRegistry<VulkanSwapchain> swapchains;
		VulkanRegistry<VulkanCommandAllocator> allocators;
		VulkanRegistry<VulkanPipeline> pipelines;
		VulkanRegistry<VulkanPipelineLayout> pipelineLayouts;
		VulkanRegistry<VulkanCommandSignature> commandSignatures;
		VulkanRegistry<VulkanIndirectPipelineSet> indirectPipelineSets;
		VulkanRegistry<VulkanTimeline> timelines;
		// Timeline completion is polled from retirement/streaming threads while the
		// render threads submit and deferred deletion can recycle registry slots.
		// Registry lookups hold timelinesMutex. A semaphore call made without it pins
		// the timeline (activeHostWaits), and d_destroyTimeline waits on
		// timelinesCondition until no pin is left.
		mutable std::mutex timelinesMutex;
		std::vector<VulkanHeldPipeline> heldPipelines;  // under timelinesMutex
		std::condition_variable timelinesCondition;
		uint32_t timelineDestroyWaiters = 0;  // d_destroyTimeline calls waiting on timelinesCondition (under timelinesMutex)
		// Semaphores of destroyed timelines that a submission still pending on a queue names (d_destroyTimeline): each goes once
		// that queue's progress reaches the submission. An adopted device's host may still hold such a submission in its own
		// stream (DXVK's), where it is handed to the driver later. Under timelinesMutex.
		struct ParkedSemaphore {
			VkSemaphore semaphore = VK_NULL_HANDLE;
			TimelineHandle progress{};
			uint64_t value = 0;
		};
		std::vector<ParkedSemaphore> parkedSemaphores;
		// The lock of every VkQueue BasicRHI uses, in elements that never move. A thread takes at most one of them. Only a whole-device
		// wait, which Vulkan wants every queue still for, takes them all, and it never waits for one while it holds another
		// (VkIdleQueues). queueLocksMutex guards the list itself, and may be taken with a queue's lock held, never before one.
		//
		// The order of the locks around a queue call: the VkQueue's lock here, then the host's (the queue hooks), then timelinesMutex.
		// The hooks, lock and submit both, are never called with timelinesMutex held: a host or guest thread that holds the host's
		// lock may read a timeline, which takes timelinesMutex.
		//
		// The queue calls run without timelinesMutex: a capture layer (RenderDoc) can block inside vkQueueSubmit until the GPU
		// finishes, and that work may wait on a value another thread signals after it polls a timeline.
		std::mutex queueLocksMutex;
		std::deque<VulkanQueueLock> queueLocks;
		// The lock of the ordered queue (VulkanQueueLock::ordered), or null: then every one of our queues has its own VkQueue.
		VulkanQueueLock* orderedQueue = nullptr;
		// The batches the ordered queue holds. Changed under timelinesMutex, so a CPU signal sees every batch held before it.
		uint32_t heldBatches = 0;
		// Rises with every signal that can release a held batch. VkLockQueueInOrder waits on it.
		std::atomic<uint64_t> orderedProgress{ 0 };
		VulkanRegistry<VulkanHeap> heaps;
		VulkanRegistry<VulkanQueryPool> queryPools;
		// Host query-pool reset is externally synchronized by Vulkan, and graph
		// command lists are recorded concurrently.
		mutable std::mutex queryResetMutex;
		VulkanRegistry<VulkanAccelerationStructure> accelerationStructures;
		VulkanRegistry<VulkanCommandList> commandLists;
		// Changed under timelinesMutex once the device is made: whoever walks the slots holds that.
		VulkanRegistry<VulkanQueueState> queues;
		// The queue indices CreateQueue has not handed out, and those DestroyQueue gave back. Under spareQueuesMutex.
		std::vector<uint32_t> queueFamilyNextQueueIndex;
		std::vector<std::vector<uint32_t>> queueFamilyFreeQueueIndices;
#if BASICRHI_ENABLE_RESHAPE
		std::unique_ptr<::Backend::Environment> reshapeEnvironment;
#endif
		QueueHandle gfxHandle{};
		QueueHandle compHandle{};
		QueueHandle copyHandle{};
		// The on-disk pipeline cache (Device::OpenPipelineCache). Pipeline creation reads `cache` under a shared lock, so
		// threads create pipelines in parallel; opening and closing it take the lock exclusively.
		struct PipelineCacheState {
			mutable std::shared_mutex mutex;
			VkPipelineCache cache = VK_NULL_HANDLE;
			std::string path;
			detail::PipelineCacheUse use;  // other processes leave this configuration's files alone while it is open
			detail::PipelineCacheIdentity identity{};
			// VK_EXT_pipeline_creation_feedback (core in 1.3) tells hits from misses.
			bool creationFeedback = false;
			// The file was not loaded because the pipeline binary store holds the lowered pipelines: the next save writes the
			// cache even with nothing added, so the file shrinks to what still goes through it.
			bool rewritePending = false;
			// The payload the file holds, as loaded or last written. The driver often returns the same data after a session
			// that added nothing it keeps, and a save then leaves the file alone.
			uint64_t fileHash = 0;
			uint64_t fileBytes = 0;
			bool fileKnown = false;
			std::mutex saveMutex;
			detail::PipelineCacheCounters counters;
		} pipelineCache;
		// Lowered shader modules by a hash of everything their lowering reads (VkCreateBufferModelShaderModule). Pipelines share
		// stages, so a load's thousands of pipelines lowered the same modules again and again, which was most of their build time.
		// Least recently used first in `order`; past kMaxWords the oldest go.
		//
		// The module identifier store (VK_EXT_shader_module_identifier) sits beside it, where the pipeline binary store is off
		// (NVIDIA by default): `identifiers` holds the driver's identifier of each lowered module by the same key, kept in a file
		// beside the pipeline cache (VkOpenModuleIdentifierStore). A pipeline whose stages all have identifiers is first made from
		// them alone, through the pipeline cache, with no lowering and no modules; only a cache miss lowers.
		struct LoweredModules {
			using Order = std::list<uint64_t>;
			struct Entry {
				std::shared_ptr<const std::vector<uint32_t>> words;
				Order::iterator use;
			};
			struct ModuleIdentifier {
				uint32_t size = 0;
				uint8_t bytes[VK_MAX_SHADER_MODULE_IDENTIFIER_SIZE_EXT]{};
				// Sessions in a row the identifier went unused, as loaded from the file.
				uint32_t idleSessions = 0;
				// Used (recorded or made a pipeline) this session.
				bool used = true;
			};
			std::mutex mutex;
			std::unordered_map<uint64_t, Entry> byKey;
			Order order;
			size_t words = 0;  // held in all
			uint64_t hits = 0, misses = 0, evicted = 0;
			static constexpr size_t kMaxWords = size_t(64) << 20;  // 256 MiB
			// The identifier store. `path` is empty while it is closed; `loweringHash` is the lowering build its keys were made by.
			std::unordered_map<uint64_t, ModuleIdentifier> identifiers;
			std::string path;
			uint64_t loweringHash = 0;
			// Identifiers recorded or first used; the pipeline cache's save writes the file when it changed.
			std::atomic<uint64_t> changes{ 0 };
			uint64_t savedChanges = 0;
			// Pipelines made from identifiers, and those whose identifiers missed the cache and were lowered.
			std::atomic<uint64_t> identifierHits{ 0 }, identifierMisses{ 0 };
			std::mutex saveMutex;
		} loweredModules;
		// The pipeline binary store (VK_KHR_pipeline_binary), opened and saved with the pipeline cache, in a file beside it. A
		// lowered model's pipeline is keyed by everything its creation reads, its modules taken before lowering; a stored pipeline
		// is made from the driver's binaries, with no lowering and no compile. Lookups take `mutex` shared; open, close and
		// inserts take it exclusively. Binaries never change once stored, so saves copy their pointers and write outside the lock.
		struct PipelineBinaryStore {
			struct KeyHash {
				size_t operator()(const detail::Hash128Value& key) const noexcept { return static_cast<size_t>(key.lo ^ (key.hi * 0x9E3779B97F4A7C15ull)); }
			};
			// A driver binary's key (VkPipelineBinaryKeyKHR). Under one global key it names the binary's data, so pipelines that
			// share a binary share one copy of it.
			struct BinaryKey {
				uint32_t size = 0;
				uint8_t bytes[VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR]{};
				friend bool operator==(const BinaryKey& a, const BinaryKey& b) noexcept {
					return a.size == b.size && std::memcmp(a.bytes, b.bytes, a.size) == 0;
				}
			};
			struct BinaryKeyHash {
				size_t operator()(const BinaryKey& key) const noexcept {
					uint64_t hash = 14695981039346656037ull;
					for (uint32_t i = 0; i < key.size; ++i) {
						hash ^= key.bytes[i];
						hash *= 1099511628211ull;
					}
					return static_cast<size_t>(hash);
				}
			};
			struct Binary {
				BinaryKey key;
				std::vector<uint8_t> data;
			};
			// An entry's binaries, each shared with every other entry that has the same binary key.
			using Binaries = std::vector<std::shared_ptr<const Binary>>;
			struct Entry {
				std::shared_ptr<const Binaries> binaries;
				// Sessions in a row the entry went unused, as loaded; a save writes 0 for entries used this session.
				uint32_t idleSessions = 0;
				// Used (made from, or stored) this session.
				mutable std::atomic<bool> used{ false };
			};
			// Entries unused for this many sessions are left out of the file.
			static constexpr uint32_t kMaxIdleSessions = 4;
			// Entries unused this session are kept in the file only while it stays under this size. Each binary counts once.
			// Each device configuration has its own file (VulkanDevice::deviceConfigurationHash), so this holds one mode's
			// pipelines: about 300 MB of binaries for guest mode on AMD and about 200 MB for native Vulkan.
			static constexpr uint64_t kMaxFileBytes = uint64_t(512) << 20;
			// Where a static sampler sat in the static-sampler tail last time: its sampler key (VkSamplerCacheKey), its element
			// count and its offset past samplerCapacity. Lowered shaders bake the element in, so the same placement every run
			// keeps their store keys the same.
			struct StaticSamplerPlacement {
				std::string key;
				uint32_t count = 0;
				uint32_t offset = 0;
			};
			mutable std::shared_mutex mutex;
			std::unordered_map<detail::Hash128Value, Entry, KeyHash> entries;
			// Every live binary by its key, so a capture reuses a binary already held. Entries own the binaries.
			std::unordered_map<BinaryKey, std::weak_ptr<const Binary>, BinaryKeyHash> binaries;
			// The placements read from the file. Static sampler registration prefers them (VkRegisterStaticSamplers).
			std::vector<StaticSamplerPlacement> staticSamplerPlacements;
			bool open = false;  // a file path is set and the device has pipelineBinaries
			std::string path;
			uint64_t loweringHash = 0;  // the lowering build the entries were keyed for (vulkan_binding::LoweringIdentity)
			uint32_t globalKeySize = 0;  // vkGetPipelineKeyKHR's global key: the driver's binaries change with it
			uint8_t globalKey[VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR]{};
			std::mutex saveMutex;
			std::atomic<PipelineCacheLoadResult> load{ PipelineCacheLoadResult::Off };
			std::atomic<uint64_t> hits{ 0 }, misses{ 0 }, stored{ 0 }, pruned{ 0 }, loadedBytes{ 0 }, savedBytes{ 0 };
			std::atomic<uint64_t> changes{ 0 };     // entries added or first used since open
			std::atomic<uint64_t> savedChanges{ 0 };  // `changes` at the last write; a save with no change since skips the write
			// Built pipelines (store misses) this session by kind (0 graphics, 1 compute): count, and nanoseconds spent lowering
			// the stages and in the driver's vkCreate*Pipelines. The save line logs them.
			struct MissTimes {
				std::atomic<uint64_t> count{ 0 }, lowerNs{ 0 }, createNs{ 0 }, slowestCreateNs{ 0 };
			};
			MissTimes missTimes[2];
		} pipelineBinaries;
#if BASICRHI_ENABLE_MEMORY_TAP
		// The memory tap: whether this device is the progress source (SetMemoryProgressSource), and the submission numbers
		// used when the crash markers number none (bit 62 set).
		struct TapState {
			std::atomic<bool> progressSource{ false };
			std::atomic<uint64_t> submissions{ 0 };
			// Per queue kind, the last progress read from a working device. A lost device's semaphores say nothing true.
			std::array<std::atomic<uint64_t>, 3> completed{};
		} tap;
#endif
		std::weak_ptr<VulkanDevice> selfWeak;
	};

	extern const DeviceVTable g_vkdevvt;
	extern const QueueVTable g_vkqvt;
	extern const CommandListVTable g_vkclvt;
	extern const SwapchainVTable g_vkscvt;
	extern const CommandAllocatorVTable g_vkcalvt;
	extern const ResourceVTable g_vkbuf_rvt;
	extern const ResourceVTable g_vktex_rvt;
	extern const QueryPoolVTable g_vkqpvt;
	extern const AccelerationStructureVTable g_vkasvt;
	extern const PipelineVTable g_vkpsovt;
	extern const WorkGraphVTable g_vkwgvt;
	extern const PipelineLayoutVTable g_vkplvt;
	extern const CommandSignatureVTable g_vkcsvt;
	extern const IndirectPipelineSetVTable g_vkipsvt;
	extern const DescriptorHeapVTable g_vkdhvt;
	extern const SamplerVTable g_vksvt;
	extern const TimelineVTable g_vktlvt;
	extern const HeapVTable g_vkhevt;

} // namespace rhi
