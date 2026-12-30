// The memory tap (rhi_memory_tap.h) on the Vulkan backend. Included by rhi_vulkan.cpp, among its other helpers.
//
// The backend calls the VkTap functions below at the places that create, free, name, use and submit memory. Without
// BASICRHI_ENABLE_MEMORY_TAP they are all empty and nothing of the tap is compiled.

#if BASICRHI_ENABLE_MEMORY_TAP

		// ---- Resources and heaps ----

		// Each queue kind's completed progress: the progress timeline of the kind's primary queue (VkPrimaryQueueHandleForKind),
		// the one queue of the kind whose submissions carry a point. 0 for a kind whose queue has submitted nothing. Once the device is
		// lost it stays at the last value read, so a free after the loss is not judged by a completion of 0.
		static MemoryProgress VkTapProgress(VulkanDevice* impl) noexcept {
			MemoryProgress progress;
			if (!impl || impl->device == VK_NULL_HANDLE || impl->abandoned) return progress;
			try {
				const std::lock_guard lock(impl->timelinesMutex);
				for (const QueueKind kind : { QueueKind::Graphics, QueueKind::Compute, QueueKind::Copy }) {
					const VulkanQueueState* queue = VkPrimaryQueueStateForKind(impl, kind);
					if (!queue || !queue->hasProgress) continue;
					const VulkanTimeline* timeline = VkTimelineState(impl, queue->progress);
					uint64_t completed = 0;
					auto& last = impl->tap.completed[static_cast<size_t>(kind)];
					if (timeline && timeline->semaphore != VK_NULL_HANDLE && vkGetSemaphoreCounterValue(impl->device, timeline->semaphore, &completed) == VK_SUCCESS &&
						completed != UINT64_MAX)
						last.store(completed, std::memory_order_relaxed);  // under timelinesMutex, so it only rises
					progress.completed[static_cast<size_t>(kind)] = last.load(std::memory_order_relaxed);
				}
			} catch (...) {
			}
			return progress;
		}

		// The device the tap reports becomes the progress source that the allocator's ranges read, once.
		static void VkTapUseAsProgressSource(VulkanDevice* impl) noexcept {
			if (impl->tap.progressSource.load(std::memory_order_relaxed)) return;
			if (!impl->tap.progressSource.exchange(true, std::memory_order_acq_rel))
				SetMemoryProgressSource([](void* a_context) noexcept { return VkTapProgress(static_cast<VulkanDevice*>(a_context)); }, impl);
		}

		/** @brief Reports a heap just made (d_createHeap, import_d3d12_heap). Its kinds are what its flags allow. */
		static void VkTapHeapCreated(VulkanDevice* impl, HeapHandle a_handle, const HeapDesc& a_desc) noexcept {
			auto* tap = ActiveMemoryTap();
			if (!tap || !impl) return;
			VkTapUseAsProgressSource(impl);
			const auto flags = static_cast<uint32_t>(a_desc.flags);
			const auto has = [&](HeapFlags a_flag) { return (flags & static_cast<uint32_t>(a_flag)) != 0; };
			const bool onlyBuffers = has(HeapFlags::AllowOnlyBuffers);
			const bool onlyTextures = has(HeapFlags::AllowOnlyNonRtDsTextures);
			const bool onlyTargets = has(HeapFlags::AllowOnlyRtDsTextures);
			uint8_t kinds = 0;
			if (!has(HeapFlags::DenyBuffers) && !onlyTextures && !onlyTargets)
				kinds |= (1u << static_cast<uint32_t>(MemoryObjectKind::Buffer)) | (1u << static_cast<uint32_t>(MemoryObjectKind::PackedBuffer));
			if (!has(HeapFlags::DenyNonRtDsTextures) && !onlyBuffers && !onlyTargets) kinds |= 1u << static_cast<uint32_t>(MemoryObjectKind::Texture);
			if (!has(HeapFlags::DenyRtDsTextures) && !onlyBuffers && !onlyTextures) kinds |= 1u << static_cast<uint32_t>(MemoryObjectKind::TargetTexture);
			MemorySpace space;
			space.space = MemorySpaceId(a_handle.index, a_handle.generation);
			space.size = a_desc.sizeBytes;
			space.kinds = kinds;
			space.backend = "vulkan";
			space.heapTier = 0;
			tap->SpaceCreated(space);
		}

		/**
		 * @brief Reports a resource just made, its memory bound at a_offset of heap a_heap (invalid: memory of its own), a_size bytes
		 * of its memory requirements.
		 */
		static void VkTapPlaced(VulkanDevice* impl, const ResourceDesc& a_desc, ResourceHandle a_handle, HeapHandle a_heap, uint64_t a_offset,
			uint64_t a_size) noexcept {
			auto* tap = ActiveMemoryTap();
			if (!tap || !impl) return;
			try {
				VulkanResource* resource = VkResourceState(impl, a_handle);
				if (!resource) return;
				VkTapUseAsProgressSource(impl);
				MemoryPlacement placement;
				placement.object = MemoryObjectId(a_handle.index, a_handle.generation);
				placement.space = a_heap.valid() ? MemorySpaceId(a_heap.index, a_heap.generation) : 0;
				placement.offset = a_heap.valid() ? a_offset : 0;
				placement.size = a_size;
				if (a_desc.type == ResourceType::Buffer) {
					placement.kind = MemoryObjectKind::Buffer;
				} else {
					const bool target = (static_cast<uint32_t>(a_desc.resourceFlags) &
						(static_cast<uint32_t>(ResourceFlags::RF_AllowRenderTarget) | static_cast<uint32_t>(ResourceFlags::RF_AllowDepthStencil))) != 0;
					placement.kind = target ? MemoryObjectKind::TargetTexture : MemoryObjectKind::Texture;
				}
				placement.content = a_desc.contentLifetime;
				placement.name = a_desc.debugName ? a_desc.debugName : "";
				resource->tapped = true;
				placement.progress = VkTapProgress(impl);
				tap->Placed(placement);
			} catch (...) {
			}
		}

		static void VkTapFreed(VulkanDevice* impl, ResourceHandle a_handle, const VulkanResource& a_resource) noexcept {
			if (!a_resource.tapped) return;
			if (auto* tap = ActiveMemoryTap()) tap->Freed(MemoryObjectId(a_handle.index, a_handle.generation), VkTapProgress(impl));
		}

		static void VkTapRenamed(const VulkanResource& a_resource, ResourceHandle a_handle, const char* a_name) noexcept {
			if (!a_resource.tapped || !a_name) return;
			if (auto* tap = ActiveMemoryTap()) tap->Renamed(MemoryObjectId(a_handle.index, a_handle.generation), a_name);
		}

		static void VkTapHeapFreed(VulkanDevice* impl, HeapHandle a_handle) noexcept {
			if (auto* tap = ActiveMemoryTap()) tap->SpaceFreed(MemorySpaceId(a_handle.index, a_handle.generation), VkTapProgress(impl));
		}

		/** @brief The tap stops asking this device for progress, before its timelines go. */
		static void VkTapDeviceGone(VulkanDevice* impl) noexcept {
			if (impl->tap.progressSource.exchange(false, std::memory_order_acq_rel)) ClearMemoryProgressSource(impl);
		}

		// ---- Recording. A list has a recording only while the tap is on (VkTapReset), so each call is one test without it. ----

		/** @brief The list starts a new recording: with the tap on it takes a new number. */
		static void VkTapReset(VulkanCommandList& list) noexcept {
			if (MemoryTapOn()) list.tapRecording.Renew(MemoryTapStreams());
			else list.tapRecording.Reset();
		}

		/** @brief The list touches a resource, in a way no check looks at (vertex and index buffers, copies, clears). */
		static void VkTapTouch(VulkanCommandList& list, ResourceHandle a_handle) noexcept {
			if (list.tapRecording && a_handle.valid()) list.tapRecording->Touch(MemoryObjectId(a_handle.index, a_handle.generation));
		}

		/** @brief An attachment bound. A load op other than LOAD (clear or don't care) leaves nothing of what the memory held. */
		static void VkTapTarget(VulkanCommandList& list, ResourceHandle a_handle, const VkRenderingAttachmentInfo& a_info, bool a_depth, bool a_writes) noexcept {
			if (!list.tapRecording || !a_handle.valid()) return;
			MemoryUse use;
			use.object = MemoryObjectId(a_handle.index, a_handle.generation);
			use.label = list.tapRecording->OpenLabel();
			use.kind = a_depth ? MemoryUseKind::DepthTarget : MemoryUseKind::RenderTarget;
			use.flags = static_cast<uint8_t>(MemoryUseTexture | MemoryUseTarget | (a_writes ? MemoryUseWrites : 0) |
				(a_info.loadOp != VK_ATTACHMENT_LOAD_OP_LOAD ? MemoryUseInitializes : 0));
			list.tapRecording->Use(use);
		}

		/** @brief An indirect command's argument range (a_bytes from a_offset, within the buffer) and its count. */
		static void VkTapIndirect(VulkanDevice* impl, VulkanCommandList& list, ResourceHandle a_arguments, uint64_t a_offset, uint64_t a_bytes, uint32_t a_maxCount,
			ResourceHandle a_count, uint64_t a_countOffset) noexcept {
			const VulkanResource* arguments = list.tapRecording ? VkResourceState(impl, a_arguments) : nullptr;
			if (!arguments) return;
			MemoryRead read;
			read.object = MemoryObjectId(a_arguments.index, a_arguments.generation);
			read.offset = a_offset;
			read.size = a_offset < arguments->bufferSize ? (std::min)(a_bytes, arguments->bufferSize - a_offset) : 0;
			read.maxCount = a_maxCount;
			read.label = list.tapRecording->OpenLabel();
			read.kind = MemoryUseKind::IndirectArguments;
			list.tapRecording->Read(read);
			const VulkanResource* count = VkResourceState(impl, a_count);
			if (!count || count->buffer == VK_NULL_HANDLE) return;
			read.object = MemoryObjectId(a_count.index, a_count.generation);
			read.offset = a_countOffset;
			read.size = 4;
			read.maxCount = 0;
			read.kind = MemoryUseKind::IndirectCount;
			list.tapRecording->Read(read);
		}

		/**
		 * @brief A slot of the bound resource heap the list reads (a pushed index): the constant buffer range it holds, if any. The
		 * heap's own record names it. It is read without descriptorViewsMutex: the slot was written before this list reads it.
		 */
		static void VkTapSlot(VulkanCommandList& list, const VulkanDescriptorHeap& heap, uint32_t a_slot) noexcept {
			const VulkanImageViewSlot* written = heap.imageViewSlots.Read(a_slot);
			if (!written) return;
			const VulkanImageViewSlot& view = *written;
			if (view.kind != VulkanImageViewSlot::Kind::ConstantBuffer || !view.resource.valid()) return;
			MemoryRead read;
			read.object = MemoryObjectId(view.resource.index, view.resource.generation);
			read.offset = view.bufferOffset;
			read.size = view.bufferSize;
			read.slot = a_slot;
			read.label = list.tapRecording->OpenLabel();
			read.kind = MemoryUseKind::ConstantBuffer;
			list.tapRecording->Read(read);
		}

		static void cl_noteDescriptors(CommandList* a_list, Span<const MemoryDescriptor> a_reads) noexcept {
			VulkanCommandList* list = VkCommandListState(a_list);
			if (!list || !list->tapRecording || !list->tapRecording->stream) return;
			const VulkanDescriptorHeap* heap = VkDescriptorHeapState(static_cast<VulkanDevice*>(a_list->impl), list->boundCbvSrvUavHeap);
			for (const MemoryDescriptor& read : a_reads) {
				const VulkanImageViewSlot* view = heap ? heap->imageViewSlots.Read(read.slot) : nullptr;
				const ResourceHandle named = view ? view->resource : ResourceHandle{};
				list->tapRecording->Use(
					MemoryUse::DescriptorRead(named.valid() ? MemoryObjectId(named.index, named.generation) : 0, list->tapRecording->OpenLabel(), read));
			}
		}

		/**
		 * @brief The heap slots a PushConstants call writes into words [a_first32, a_first32 + a_count32) of push constant range
		 * a_range: each PushIndex range's pushed slot and the slots its table covers, and at Stream every non-zero word of a range
		 * declared as heap indices (PushConstantRangeDesc::descriptorIndices).
		 */
		static void VkTapPushedSlots(VulkanDevice* impl, VulkanCommandList& list, const VulkanPipelineLayout& layout, uint32_t a_range, uint32_t a_first32,
			uint32_t a_count32, const uint32_t* a_words) noexcept {
			if (!list.tapRecording || !a_words) return;
			const VulkanDescriptorHeap* heap = VkDescriptorHeapState(impl, list.boundCbvSrvUavHeap);
			if (!heap || heap->type != DescriptorHeapType::CbvSrvUav) return;
			for (const LayoutBindingRange& range : layout.ranges) {
				if (range.source != LayoutRangeSource::PushIndex || range.addressRootIndex != a_range || range.addressOffset32 < a_first32 ||
					range.addressOffset32 - a_first32 >= a_count32)
					continue;
				const uint32_t pushed = a_words[range.addressOffset32 - a_first32];
				const uint32_t slots = (std::min)(range.count, 16u);
				for (uint32_t i = 0; i < slots; ++i) VkTapSlot(list, *heap, pushed + range.recordOffset + i);
			}
			if (!list.tapRecording->stream || a_range >= layout.pushConstantRanges.size() || !layout.pushConstantRanges[a_range].desc.descriptorIndices) return;
			for (uint32_t w = 0; w < a_count32; ++w)
				if (a_words[w]) VkTapSlot(list, *heap, a_words[w]);
		}

		/** @brief One barrier call's barriers, recorded as the driver gets them. */
		class VkTapBarriers {
		public:
			explicit VkTapBarriers(VulkanCommandList& a_list) noexcept : m_recording(a_list.tapRecording.get()) { Noted().clear(); }
			// a_index: the barrier's place among the call's image or buffer barriers.
			void Note(ResourceHandle a_handle, const VulkanResource* a_resource, uint32_t a_index, bool a_image) noexcept {
				if (!m_recording || !a_resource) return;
				try {
					Noted().push_back({ MemoryObjectId(a_handle.index, a_handle.generation), a_resource->imageUsage, a_index, a_image });
				} catch (...) {
				}
			}
			// One call's stage masks are the whole batch's.
			void Record(VkPipelineStageFlags a_before, VkPipelineStageFlags a_after, const std::vector<VkImageMemoryBarrier>& a_images,
				const std::vector<VkBufferMemoryBarrier>& a_buffers) noexcept {
				if (!m_recording || Noted().empty()) return;
				MemoryUse use;
				use.call = ++m_recording->calls;
				use.label = m_recording->OpenLabel();
				use.syncBefore = static_cast<uint32_t>(a_before);
				use.syncAfter = static_cast<uint32_t>(a_after);
				for (const auto& noted : Noted()) {
					use.object = noted.object;
					if (noted.image) {
						const VkImageMemoryBarrier& image = a_images[noted.index];
						const bool target = (noted.usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) != 0;
						use.before = static_cast<uint32_t>(image.oldLayout);
						use.after = static_cast<uint32_t>(image.newLayout);
						use.flags = static_cast<uint8_t>(MemoryUseTexture | (target ? MemoryUseTarget : 0) |
							(image.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED ? MemoryUseDiscard : 0));
					} else {
						const VkBufferMemoryBarrier& buffer = a_buffers[noted.index];
						use.before = static_cast<uint32_t>(buffer.srcAccessMask);
						use.after = static_cast<uint32_t>(buffer.dstAccessMask);
						use.flags = static_cast<uint8_t>(buffer.srcAccessMask == 0 ? MemoryUseNoAccessBefore : 0);
					}
					m_recording->Use(use);
				}
			}

		private:
			struct Entry {
				uint64_t object;
				VkImageUsageFlags usage;
				uint32_t index;
				bool image;
			};
			static std::vector<Entry>& Noted() noexcept {
				thread_local std::vector<Entry> noted;
				return noted;
			}
			MemoryRecording* m_recording;
		};

		/** @brief The list runs secondaries: it touches what they do. */
		static void VkTapRun(VulkanCommandList& list, Span<CommandList* const> a_secondaries) noexcept {
			if (!list.tapRecording) return;
			for (CommandList* const secondary : a_secondaries)
				if (const VulkanCommandList* state = VkCommandListState(secondary); state && state->tapRecording)
					list.tapRecording->Run(*state->tapRecording, list.tapRecording->OpenLabel());
		}

		static void VkTapBeginLabel(CommandList* a_list, const char* a_name) noexcept {
			if (VulkanCommandList* list = VkCommandListState(a_list); list && list->tapRecording) list->tapRecording->BeginLabel(a_name);
		}

		static void VkTapEndLabel(CommandList* a_list) noexcept {
			if (VulkanCommandList* list = VkCommandListState(a_list); list && list->tapRecording) list->tapRecording->EndLabel();
		}

		// ---- Submissions and reports ----

		/**
		 * @brief Numbers a submission and notes the number and the queue kind in the crash marker slots of its lists, for a report's
		 * stuck lists. Returns the number; 0 without crash marker slots.
		 */
		static uint64_t VkTapNumberSubmit(VulkanDevice* impl, Span<CommandList> a_lists, QueueKind a_kind) noexcept {
			VulkanCrashMarkers& markers = impl->crashMarkers;
			if (!markers.enabled || !markers.bufferMarkers) return 0;
			try {
				const std::lock_guard lock(markers.mutex);
				const uint64_t seq = markers.nextSubmit++;
				for (const CommandList& list : a_lists) {
					const VulkanCommandList* state = VkCommandListState(impl, list.GetHandle());
					if (!state || state->crashMarkerSlot >= VulkanCrashMarkers::kSlots) continue;
					markers.slotSubmits[state->crashMarkerSlot] = seq;
					markers.slotQueueKinds[state->crashMarkerSlot] = static_cast<uint8_t>(a_kind);
				}
				return seq;
			} catch (...) {
			}
			return 0;
		}

		/** @brief Hands a submission's recordings to the tap, before the lists go to the queue. */
		static void VkTapSubmit(VulkanDevice* impl, Span<CommandList> a_lists, const Queue& a_queue, const VulkanQueueState& a_state, bool a_signalsProgress) noexcept {
			auto* tap = ActiveMemoryTap();
			if (!tap || a_lists.size == 0) return;
			try {
				thread_local std::vector<MemoryRecordingRef> lists;
				for (const CommandList& L : a_lists) {
					VulkanCommandList* list = VkCommandListState(impl, L.GetHandle());
					if (!list || !list->tapRecording) continue;
					auto& recording = *list->tapRecording;
					if (!recording.sealed) {
						recording.name = list->name.data();
						recording.sealed = true;
					}
					lists.push_back(list->tapRecording);
				}
				MemorySubmission submission;
				submission.queue = a_queue.GetKind();
				// The point is the progress value this submission signals, on the kind's primary queue only: VkTapProgress reads that
				// queue's timeline.
				if (a_signalsProgress && a_queue.GetQueueHandle() == VkPrimaryQueueHandleForKind(impl, submission.queue)) submission.point = a_state.progressSubmitted + 1;
				submission.seq = VkTapNumberSubmit(impl, a_lists, submission.queue);
				if (!submission.seq) submission.seq = (uint64_t(1) << 62) | impl->tap.submissions.fetch_add(1, std::memory_order_relaxed);
				submission.lists = { lists.data(), static_cast<uint32_t>(lists.size()) };
				submission.backend = "vulkan";
				tap->Submitted(submission);
				lists.clear();
			} catch (...) {
			}
		}

		struct VkTapStuck {
			QueueKind queue = QueueKind::Graphics;
			uint64_t seq = 0;
			std::string list, began, finished;
			bool started = false;
		};

		// The lists the crash markers show still on the GPU (begun and finished ids differ). A list that has not begun reads like
		// one that finished: the slots tell neither apart.
		static void VkTapCollectStuck(VulkanDevice* impl, std::vector<VkTapStuck>& a_out) noexcept {
			VulkanCrashMarkers& markers = impl->crashMarkers;
			if (!markers.enabled || !markers.bufferMarkers || !markers.mapped) return;
			try {
				const uint32_t used = (std::min)(markers.nextSlot.load(std::memory_order_relaxed), VulkanCrashMarkers::kSlots);
				const std::lock_guard lock(markers.mutex);
				for (uint32_t slot = 0; slot < used; ++slot) {
					const uint32_t begun = markers.mapped[slot * 2];
					const uint32_t finished = markers.mapped[slot * 2 + 1];
					if (begun == finished) continue;
					a_out.push_back({ static_cast<QueueKind>(markers.slotQueueKinds[slot]), markers.slotSubmits[slot],
						markers.slotNames[slot] ? markers.slotNames[slot] : "", VkCrashMarkerName(markers, slot, begun), VkCrashMarkerName(markers, slot, finished),
						true });
				}
			} catch (...) {
			}
		}

		/**
		 * @brief The tap's readback (MemoryReport::readBack): each request's buffer range copied into host-visible memory, on a
		 * primary queue that can copy, is no video queue and has finished all it was given, so the copy waits behind nothing that
		 * is stuck. Waits at most a_waitMs, for BasicRHI's submission lock and then for the copy. A copy not done in time keeps
		 * its objects: they cannot be destroyed while the queue may still run it.
		 */
		static bool VkTapReadBack(void* a_context, MemoryReadRequest* a_requests, uint32_t a_count, uint32_t a_waitMs) noexcept {
			auto* impl = static_cast<VulkanDevice*>(a_context);
			if (!impl || impl->device == VK_NULL_HANDLE || impl->abandoned || !a_requests || a_count == 0) return false;
			try {
				struct Item {
					MemoryReadRequest* request;
					VkBuffer source;
					uint64_t at;
				};
				std::vector<Item> items;
				uint64_t total = 0;
				for (uint32_t i = 0; i < a_count; ++i) {
					auto& request = a_requests[i];
					const ResourceHandle handle{ MemoryObjectIndex(request.object), MemoryObjectGeneration(request.object) };
					const VulkanResource* resource = VkResourceState(impl, handle);
					if (!resource) { request.why = "freed"; continue; }
					if (resource->type != ResourceType::Buffer || resource->buffer == VK_NULL_HANDLE) { request.why = "not a buffer"; continue; }
					if (request.offset >= resource->bufferSize) { request.why = "past the buffer's end"; continue; }
					request.size = (std::min)(request.size, resource->bufferSize - request.offset);
					if (request.size == 0) { request.why = "an empty range"; continue; }
					items.push_back({ &request, resource->buffer, total });
					total += (request.size + 255) & ~uint64_t(255);
				}
				if (items.empty()) return false;
				const auto failAll = [&](const char* a_why) {
					for (auto& item : items) item.request->why = a_why;
					return false;
				};
				if (!impl->timelineSemaphoreEnabled) return failAll("no timeline semaphores");
				const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(a_waitMs);
				// VK_QUEUE_VIDEO_DECODE_BIT_KHR | VK_QUEUE_VIDEO_ENCODE_BIT_KHR
				constexpr VkQueueFlags kVideoQueueBits = 0x20u | 0x40u;
				VkQueue queue = VK_NULL_HANDLE;
				uint32_t family = 0;
				// A submission holds its queue's lock while it talks to the driver, so a queue with a stuck one is passed over.
				std::unique_lock<std::mutex> submitLock;
				for (;;) {
					bool taken = false;
					for (const QueueKind kind : { QueueKind::Copy, QueueKind::Compute, QueueKind::Graphics }) {
						const VulkanQueueState* state = VkPrimaryQueueStateForKind(impl, kind);
						if (!state || state->queue == VK_NULL_HANDLE) continue;
						std::unique_lock candidate(state->lock->mutex, std::try_to_lock);
						if (!candidate.owns_lock()) {
							taken = true;
							continue;
						}
						const std::lock_guard timelineLock(impl->timelinesMutex);
						if (state->progressUnderWay || state->familyIndex >= impl->queueFamilyProperties.size()) continue;
						const VkQueueFlags flags = impl->queueFamilyProperties[state->familyIndex].queueFlags;
						if ((flags & (VK_QUEUE_TRANSFER_BIT | VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == 0 || (flags & kVideoQueueBits) != 0) continue;
						if (state->hasProgress) {
							const VulkanTimeline* progress = VkTimelineState(impl, state->progress);
							uint64_t completed = 0;
							if (!progress || progress->semaphore == VK_NULL_HANDLE ||
								vkGetSemaphoreCounterValue(impl->device, progress->semaphore, &completed) != VK_SUCCESS || completed < state->progressSubmitted)
								continue;
						}
						queue = state->queue;
						family = state->familyIndex;
						submitLock = std::move(candidate);
						break;
					}
					if (queue != VK_NULL_HANDLE) break;
					if (!taken) return failAll("no idle queue to copy on");
					if (std::chrono::steady_clock::now() >= until) return failAll("no idle queue to copy on, and a queue's lock stayed taken");
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}

				VkCommandPool pool = VK_NULL_HANDLE;
				VkCommandBuffer commands = VK_NULL_HANDLE;
				VkBuffer readback = VK_NULL_HANDLE;
				VkDeviceMemory memory = VK_NULL_HANDLE;
				VkSemaphore done = VK_NULL_HANDLE;
				const auto release = [&] {
					if (done != VK_NULL_HANDLE) vkDestroySemaphore(impl->device, done, nullptr);
					if (pool != VK_NULL_HANDLE) vkDestroyCommandPool(impl->device, pool, nullptr);
					if (readback != VK_NULL_HANDLE) vkDestroyBuffer(impl->device, readback, nullptr);
					if (memory != VK_NULL_HANDLE) vkFreeMemory(impl->device, memory, nullptr);
				};
				VkCommandPoolCreateInfo poolInfo{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
				poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
				poolInfo.queueFamilyIndex = family;
				VkBufferCreateInfo bufferInfo{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
				bufferInfo.size = total;
				bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
				bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
				VkSemaphoreTypeCreateInfo typeInfo{ VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
				typeInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
				typeInfo.initialValue = 0;
				VkSemaphoreCreateInfo semaphoreInfo{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
				semaphoreInfo.pNext = &typeInfo;
				bool ready = vkCreateCommandPool(impl->device, &poolInfo, nullptr, &pool) == VK_SUCCESS &&
					vkCreateBuffer(impl->device, &bufferInfo, nullptr, &readback) == VK_SUCCESS &&
					vkCreateSemaphore(impl->device, &semaphoreInfo, nullptr, &done) == VK_SUCCESS;
				bool coherent = false;
				if (ready) {
					VkMemoryRequirements requirements{};
					vkGetBufferMemoryRequirements(impl->device, readback, &requirements);
					uint32_t memoryType = 0;
					ready = VkFindMemoryTypeIndex(impl->memoryProperties, requirements.memoryTypeBits,
						VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
						VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, memoryType);
					if (ready) {
						coherent = (impl->memoryProperties.memoryTypes[memoryType].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
						VkMemoryAllocateInfo memoryInfo{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
						memoryInfo.allocationSize = requirements.size;
						memoryInfo.memoryTypeIndex = memoryType;
						ready = vkAllocateMemory(impl->device, &memoryInfo, nullptr, &memory) == VK_SUCCESS &&
							vkBindBufferMemory(impl->device, readback, memory, 0) == VK_SUCCESS;
					}
				}
				if (ready) {
					VkCommandBufferAllocateInfo allocateInfo{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
					allocateInfo.commandPool = pool;
					allocateInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
					allocateInfo.commandBufferCount = 1;
					VkCommandBufferBeginInfo beginInfo{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
					beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
					ready = vkAllocateCommandBuffers(impl->device, &allocateInfo, &commands) == VK_SUCCESS &&
						vkBeginCommandBuffer(commands, &beginInfo) == VK_SUCCESS;
				}
				if (ready) {
					// What the memory holds now: writes still running on a stuck queue are not waited for.
					for (const auto& item : items) {
						const VkBufferCopy region{ item.request->offset, item.at, item.request->size };
						vkCmdCopyBuffer(commands, item.source, readback, 1, &region);
					}
					VkMemoryBarrier toHost{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
					toHost.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
					toHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
					vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &toHost, 0, nullptr, 0, nullptr);
					ready = vkEndCommandBuffer(commands) == VK_SUCCESS;
				}
				if (!ready) {
					release();
					return failAll("the copy could not be set up");
				}
				const uint64_t signalValue = 1;
				VkTimelineSemaphoreSubmitInfo timelineInfo{ VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO };
				timelineInfo.signalSemaphoreValueCount = 1;
				timelineInfo.pSignalSemaphoreValues = &signalValue;
				VkSubmitInfo submitInfo{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
				submitInfo.pNext = &timelineInfo;
				submitInfo.commandBufferCount = 1;
				submitInfo.pCommandBuffers = &commands;
				submitInfo.signalSemaphoreCount = 1;
				submitInfo.pSignalSemaphores = &done;
				VkResult submitted = VK_SUCCESS;
				{
					const VkQueueAccessGuard queueAccess(impl, queue);
					submitted = vkQueueSubmit(queue, 1, &submitInfo, VK_NULL_HANDLE);
				}
				submitLock.unlock();
				if (submitted != VK_SUCCESS) {
					release();
					return failAll("the copy was not submitted");
				}
				const auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(until - std::chrono::steady_clock::now()).count();
				VkSemaphoreWaitInfo waitInfo{ VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO };
				waitInfo.semaphoreCount = 1;
				waitInfo.pSemaphores = &done;
				waitInfo.pValues = &signalValue;
				const VkResult waited = vkWaitSemaphores(impl->device, &waitInfo, left > 0 ? static_cast<uint64_t>(left) : 0);
				if (waited != VK_SUCCESS) return failAll(waited == VK_TIMEOUT ? "the copy did not finish in time" : "the copy failed");
				void* mapped = nullptr;
				if (vkMapMemory(impl->device, memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS || !mapped) {
					release();
					return failAll("the readback memory did not map");
				}
				if (!coherent) {
					VkMappedMemoryRange range{ VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE };
					range.memory = memory;
					range.offset = 0;
					range.size = VK_WHOLE_SIZE;
					(void)vkInvalidateMappedMemoryRanges(impl->device, 1, &range);
				}
				for (auto& item : items) {
					const auto* bytes = static_cast<const uint8_t*>(mapped) + item.at;
					item.request->bytes.assign(bytes, bytes + item.request->size);
					item.request->ok = true;
					item.request->why = "";
				}
				vkUnmapMemory(impl->device, memory);
				release();
				return true;
			} catch (...) {
			}
			return false;
		}

		/** @brief Hands a stall or device-loss report to the tap, with the lists the crash markers show unfinished. */
		static void VkTapReport(VulkanDevice* impl, const char* a_why, bool a_lost) noexcept {
			auto* tap = ActiveMemoryTap();
			if (!tap || !impl) return;
			try {
				std::vector<VkTapStuck> found;
				VkTapCollectStuck(impl, found);
				std::vector<MemoryStuck> stuck;
				for (const auto& entry : found)
					stuck.push_back({ entry.queue, entry.seq, entry.list.c_str(), entry.began.c_str(), entry.finished.c_str(), entry.started });
				MemoryReport report;
				report.why = a_why;
				report.deviceLost = a_lost;
				report.stuck = { stuck.data(), static_cast<uint32_t>(stuck.size()) };
				// A lost device runs no copy, and its report may come from inside a submission that holds its queue's lock.
				report.readBack = a_lost ? nullptr : &VkTapReadBack;
				report.readBackContext = a_lost ? nullptr : impl;
				tap->Report(report);
			} catch (...) {
			}
		}

		/** @brief The host asks for a report (DumpTimelineHistories). A loss BasicRHI saw itself was reported to the tap then. */
		static void VkTapHostReport(VulkanDevice* impl, bool a_lost) noexcept {
			if (!a_lost || !impl->crashMarkers.lossNotified.load(std::memory_order_relaxed)) VkTapReport(impl, a_lost ? "device lost" : "stall", a_lost);
		}

#else

		struct VkTapBarriers {
			explicit VkTapBarriers(const VulkanCommandList&) noexcept {}
			void Note(const auto&...) noexcept {}
			void Record(const auto&...) noexcept {}
		};
		static void VkTapReport(VulkanDevice*, const char*, bool) noexcept {}
		static void VkTapHostReport(const auto&...) noexcept {}
		static void VkTapPlaced(const auto&...) noexcept {}
		static void VkTapFreed(const auto&...) noexcept {}
		static void VkTapRenamed(const auto&...) noexcept {}
		static void VkTapHeapCreated(const auto&...) noexcept {}
		static void VkTapHeapFreed(const auto&...) noexcept {}
		static void VkTapDeviceGone(const auto&...) noexcept {}
		static void VkTapReset(const auto&...) noexcept {}
		static void VkTapTouch(const auto&...) noexcept {}
		static void VkTapTarget(const auto&...) noexcept {}
		static void VkTapIndirect(const auto&...) noexcept {}
		static void VkTapPushedSlots(const auto&...) noexcept {}
		static void VkTapRun(const auto&...) noexcept {}
		static void VkTapBeginLabel(const auto&...) noexcept {}
		static void VkTapEndLabel(const auto&...) noexcept {}
		static void VkTapSubmit(const auto&...) noexcept {}

#endif  // BASICRHI_ENABLE_MEMORY_TAP
