// The memory tap (rhi_memory_tap.h) on the D3D12 backend. Included by rhi_dx12.cpp, inside namespace rhi, after the crash markers.
//
// The backend calls the Dx12Tap functions below at the places that create, free, name, use and submit memory. Without
// BASICRHI_ENABLE_MEMORY_TAP they are all empty and nothing of the tap is compiled.

#if BASICRHI_ENABLE_MEMORY_TAP

	static std::atomic<Dx12Device*> g_dx12TapDevice{ nullptr };

	static QueueKind Dx12TapQueueKind(ID3D12CommandQueue* a_queue) noexcept {
		if (!a_queue) return QueueKind::Graphics;
		switch (a_queue->GetDesc().Type) {
		case D3D12_COMMAND_LIST_TYPE_COMPUTE: return QueueKind::Compute;
		case D3D12_COMMAND_LIST_TYPE_COPY: return QueueKind::Copy;
		default: return QueueKind::Graphics;
		}
	}

	// ---- Resources and heaps ----

	// The first queue of a kind with a progress timeline is the one the tap reports; others of that kind count on no point,
	// as their progress values are of another timeline.
	static bool Dx12TapPrimary(Dx12Device* impl, QueueKind a_kind, ID3D12CommandQueue* a_queue) noexcept {
		auto& slot = impl->tap.primary[static_cast<size_t>(a_kind)];
		ID3D12CommandQueue* expected = slot.load(std::memory_order_acquire);
		if (expected) return expected == a_queue;
		return slot.compare_exchange_strong(expected, a_queue, std::memory_order_acq_rel) || expected == a_queue;
	}

	static MemoryProgress Dx12TapProgress(Dx12Device* impl) noexcept {
		MemoryProgress progress;
		if (!impl) return progress;
		try {
			std::shared_lock queueLock(impl->queues.mutex);
			std::shared_lock timelineLock(impl->timelines.mutex);
			for (const auto& queue : impl->queues.slots) {
				if (!queue.alive || !queue.obj.hasProgress || !queue.obj.pNativeQueue) continue;
				const auto kind = static_cast<size_t>(Dx12TapQueueKind(queue.obj.pNativeQueue.Get()));
				if (impl->tap.primary[kind].load(std::memory_order_acquire) != queue.obj.pNativeQueue.Get()) continue;
				if (queue.obj.progress.index < impl->timelines.slots.size() && impl->timelines.slots[queue.obj.progress.index].alive)
					if (const auto& fence = impl->timelines.slots[queue.obj.progress.index].obj.fence)
						progress.completed[kind] = fence->GetCompletedValue();
			}
		} catch (...) {
		}
		return progress;
	}

	/** @brief Reports a resource just made, placed in heap a_heap (invalid: memory of its own). */
	static void Dx12TapPlaced(Dx12Device* impl, const ResourceDesc& a_desc, HeapHandle a_heap, uint64_t a_offset, const ResourcePtr& a_out) noexcept {
		auto* tap = ActiveMemoryTap();
		if (!tap || !impl || !a_out) return;
		const auto handle = a_out->GetHandle();
		auto* R = impl->resources.get(handle);
		if (!R || !R->res) return;
		MemoryPlacement placement;
		placement.object = MemoryObjectId(handle.index, handle.generation);
		placement.space = a_heap.valid() ? MemorySpaceId(a_heap.index, a_heap.generation) : 0;
		placement.offset = a_heap.valid() ? a_offset : 0;
		placement.name = a_desc.debugName ? a_desc.debugName : "";
		placement.content = a_desc.contentLifetime;
		if (a_desc.type == ResourceType::Buffer) {
			placement.kind = R->packed ? MemoryObjectKind::PackedBuffer : MemoryObjectKind::Buffer;
			placement.size = a_desc.buffer.sizeBytes;
		} else {
			const bool target = (static_cast<uint32_t>(a_desc.resourceFlags) &
				(static_cast<uint32_t>(ResourceFlags::RF_AllowRenderTarget) | static_cast<uint32_t>(ResourceFlags::RF_AllowDepthStencil))) != 0;
			placement.kind = target ? MemoryObjectKind::TargetTexture : MemoryObjectKind::Texture;
			placement.size = R->placedSize;
			// Only a placed texture's size matters to the checks, and asking the driver for it is slow.
			if (!placement.size && placement.space) {
				const D3D12_RESOURCE_DESC desc = R->res->GetDesc();
				placement.size = impl->pNativeDevice->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
			}
		}
		R->tapped = true;
		placement.progress = Dx12TapProgress(impl);
		tap->Placed(placement);
	}

	static void Dx12TapFreed(Dx12Device* impl, ResourceHandle a_handle, const Dx12Resource* a_resource) noexcept {
		if (!a_resource || !a_resource->tapped) return;
		if (auto* tap = ActiveMemoryTap()) tap->Freed(MemoryObjectId(a_handle.index, a_handle.generation), Dx12TapProgress(impl));
	}

	static void Dx12TapRenamed(const Dx12Resource& a_resource, ResourceHandle a_handle, const char* a_name) noexcept {
		if (!a_resource.tapped) return;
		if (auto* tap = ActiveMemoryTap()) tap->Renamed(MemoryObjectId(a_handle.index, a_handle.generation), a_name);
	}

	static void Dx12TapHeapCreated(Dx12Device* impl, HeapHandle a_handle, const HeapDesc& a_desc) noexcept {
		auto* tap = ActiveMemoryTap();
		if (!tap) return;
		if (!impl->tap.heapTier) {
			D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
			impl->tap.heapTier = SUCCEEDED(impl->pNativeDevice->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options)))
				? static_cast<uint32_t>(options.ResourceHeapTier) : 0;
			SetMemoryProgressSource([](void* a_context) noexcept { return Dx12TapProgress(static_cast<Dx12Device*>(a_context)); }, impl);
			g_dx12TapDevice.store(impl, std::memory_order_release);
		}
		const auto denies = [&](HeapFlags a_flag) { return (static_cast<uint32_t>(a_desc.flags) & static_cast<uint32_t>(a_flag)) != 0; };
		uint8_t kinds = 0;
		if (!denies(HeapFlags::DenyBuffers)) kinds |= (1u << static_cast<uint32_t>(MemoryObjectKind::Buffer)) | (1u << static_cast<uint32_t>(MemoryObjectKind::PackedBuffer));
		if (!denies(HeapFlags::DenyNonRtDsTextures)) kinds |= 1u << static_cast<uint32_t>(MemoryObjectKind::Texture);
		if (!denies(HeapFlags::DenyRtDsTextures)) kinds |= 1u << static_cast<uint32_t>(MemoryObjectKind::TargetTexture);
		MemorySpace space;
		space.space = MemorySpaceId(a_handle.index, a_handle.generation);
		space.size = a_desc.sizeBytes;
		space.kinds = kinds;
		space.backend = "d3d12";
		space.heapTier = impl->tap.heapTier;
		tap->SpaceCreated(space);
	}

	static void Dx12TapHeapFreed(Dx12Device* impl, HeapHandle a_handle) noexcept {
		auto* tap = ActiveMemoryTap();
		if (tap && impl->heaps.get(a_handle)) tap->SpaceFreed(MemorySpaceId(a_handle.index, a_handle.generation), Dx12TapProgress(impl));
	}

	/** @brief The tap stops asking this device for its progress and for readbacks. */
	static void Dx12TapDeviceGone(Dx12Device* impl) noexcept {
		ClearMemoryProgressSource(impl);
		g_dx12TapDevice.compare_exchange_strong(impl, nullptr, std::memory_order_acq_rel);
	}

	// ---- Descriptor slots: the constant buffer range each slot of a shader-visible heap holds ----

	/** @brief A new shader-visible resource heap, before it is registered. */
	static void Dx12TapHeapSlots(Dx12DescriptorHeap& a_heap, uint32_t a_capacity) noexcept {
		if (!MemoryTapOn() || !a_heap.shaderVisible || a_heap.type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) return;
		try {
			a_heap.tapSlots = std::make_shared<MemorySlotTable>(a_capacity);
		} catch (...) {
		}
	}

	static void Dx12TapSlotSet(Dx12Device* impl, DescriptorSlot a_slot, ResourceHandle a_buffer, uint64_t a_offset, uint64_t a_size) noexcept {
		if (!MemoryTapOn()) return;
		if (auto* heap = impl->descHeaps.get(a_slot.heap); heap && heap->tapSlots)
			heap->tapSlots->Set(a_slot.index, { MemoryObjectId(a_buffer.index, a_buffer.generation), a_offset, a_size });
	}

	/** @brief The slot gets a shader-resource or unordered-access view. The view names no resource when a_resource is not valid. */
	static void Dx12TapSlotView(Dx12Device* impl, DescriptorSlot a_slot, ResourceHandle a_resource) noexcept {
		if (!MemoryTapOn()) return;
		if (auto* heap = impl->descHeaps.get(a_slot.heap); heap && heap->tapSlots)
			heap->tapSlots->Set(a_slot.index, { a_resource.valid() ? MemoryObjectId(a_resource.index, a_resource.generation) : 0, 0, 0 });
	}

	// ---- Recording. A list has a recording only while the tap is on (Dx12TapReset), so each call is one test without it. ----

	static void Dx12TapReset(Dx12CommandList& a_list) noexcept {
		if (MemoryTapOn()) a_list.tapRecording.Renew(MemoryTapStreams());
		else a_list.tapRecording.Reset();
		a_list.tapSlots = nullptr;
	}

	static void Dx12TapSetHeap(Dx12CommandList* l, const Dx12DescriptorHeap& a_heap) noexcept { l->tapSlots = a_heap.tapSlots.get(); }

	static uint32_t Dx12TapLabel(const Dx12CommandList* l) noexcept { return l->openLabels.empty() ? UINT32_MAX : l->openLabels.back(); }

	/** @brief The list touches a resource, in a way no check looks at (vertex and index buffers, copies). */
	static void Dx12TapTouch(Dx12CommandList* l, ResourceHandle a_handle, const Dx12Resource* a_resource) noexcept {
		if (l && l->tapRecording && a_resource) l->tapRecording->Touch(MemoryObjectId(a_handle.index, a_handle.generation));
	}

	static void Dx12TapTarget(Dx12CommandList* l, ResourceHandle a_handle, const Dx12Resource* a_resource, bool a_depth, bool a_initializes) noexcept {
		if (!l->tapRecording || !a_resource) return;
		MemoryUse use;
		use.object = MemoryObjectId(a_handle.index, a_handle.generation);
		use.label = Dx12TapLabel(l);
		use.kind = a_depth ? MemoryUseKind::DepthTarget : MemoryUseKind::RenderTarget;
		use.flags = static_cast<uint8_t>(MemoryUseTexture | MemoryUseTarget | MemoryUseWrites | (a_initializes ? MemoryUseInitializes : 0));
		l->tapRecording->Use(use);
	}

	/** @brief A descriptor slot the list reads: the constant buffer range it holds, if any. */
	static void Dx12TapSlot(Dx12CommandList* l, uint32_t a_slot) noexcept {
		if (!l->tapRecording || !l->tapSlots) return;
		const auto range = l->tapSlots->Get(a_slot);
		if (!range.object || !range.size) return;
		MemoryRead read;
		read.object = range.object;
		read.offset = range.offset;
		read.size = range.size;
		read.slot = a_slot;
		read.label = Dx12TapLabel(l);
		read.kind = MemoryUseKind::ConstantBuffer;
		l->tapRecording->Read(read);
	}

	static void cl_noteDescriptors(CommandList* a_list, Span<const MemoryDescriptor> a_reads) noexcept {
		auto* l = dx12_detail::CL(a_list);
		if (!l || !l->tapRecording || !l->tapRecording->stream) return;
		l->tapRecording->keepsPushes = true;
		for (const MemoryDescriptor& read : a_reads)
			l->tapRecording->NoteSlot(MemoryUse::DescriptorRead(0, Dx12TapLabel(l), read));
	}

	/** @brief Root constants as pushed, whatever they mean. */
	static void Dx12TapPush(Dx12CommandList* l, uint32_t a_first, const uint32_t* a_words, uint32_t a_count) noexcept {
		if (!l->tapRecording || !l->tapRecording->keepsPushes) return;
		l->tapRecording->Push(Dx12TapLabel(l), a_first, a_words, a_count);
	}

	/** @brief Root constants declared as heap indices. */
	static void Dx12TapRootSlots(Dx12CommandList* l, const uint32_t* a_words, uint32_t a_count) noexcept {
		if (!l->tapRecording || !l->tapRecording->stream) return;
		for (uint32_t w = 0; w < a_count; ++w)
			if (a_words[w]) Dx12TapSlot(l, a_words[w]);
	}

	static void Dx12TapIndirect(Dx12CommandList* l, ResourceHandle a_arguments, const Dx12Resource* a_argumentResource, uint64_t a_offset, uint64_t a_bytes,
		uint32_t a_maxCount, ResourceHandle a_count, bool a_hasCount, uint64_t a_countOffset) noexcept {
		if (!l->tapRecording || !a_argumentResource) return;
		MemoryRead read;
		read.object = MemoryObjectId(a_arguments.index, a_arguments.generation);
		read.offset = a_offset;
		read.size = a_bytes;
		read.maxCount = a_maxCount;
		read.label = Dx12TapLabel(l);
		read.kind = MemoryUseKind::IndirectArguments;
		l->tapRecording->Read(read);
		if (!a_hasCount) return;
		read.object = MemoryObjectId(a_count.index, a_count.generation);
		read.offset = a_countOffset;
		read.size = 4;
		read.maxCount = 0;
		read.kind = MemoryUseKind::IndirectCount;
		l->tapRecording->Read(read);
	}

	/** @brief A barrier call begins: its barriers share a number. */
	static void Dx12TapBarrierCall(Dx12CommandList* l) noexcept {
		if (l->tapRecording) ++l->tapRecording->calls;
	}

	/** @brief A texture barrier. a_first holds its before scope, a_last its after scope (one barrier, or a discard split off). */
	static void Dx12TapTextureBarrier(Dx12CommandList* l, ResourceHandle a_handle, const Dx12Resource* a_resource, const D3D12_TEXTURE_BARRIER& a_first,
		const D3D12_TEXTURE_BARRIER& a_last, bool a_target) noexcept {
		if (!l->tapRecording || !a_resource) return;
		MemoryUse use;
		use.object = MemoryObjectId(a_handle.index, a_handle.generation);
		use.label = Dx12TapLabel(l);
		use.call = l->tapRecording->calls;
		use.before = static_cast<uint32_t>(a_first.LayoutBefore);
		use.after = static_cast<uint32_t>(a_last.LayoutAfter);
		use.syncBefore = static_cast<uint32_t>(a_first.SyncBefore);
		use.syncAfter = static_cast<uint32_t>(a_last.SyncAfter);
		use.flags = static_cast<uint8_t>(MemoryUseTexture | (a_target ? MemoryUseTarget : 0) |
			((a_first.Flags & D3D12_TEXTURE_BARRIER_FLAG_DISCARD) || a_first.LayoutBefore == D3D12_BARRIER_LAYOUT_UNDEFINED ? MemoryUseDiscard : 0));
		l->tapRecording->Use(use);
	}

	static void Dx12TapBufferBarrier(Dx12CommandList* l, ResourceHandle a_handle, const Dx12Resource* a_resource, const D3D12_BUFFER_BARRIER& a_barrier) noexcept {
		if (!l->tapRecording || !a_resource) return;
		MemoryUse use;
		use.object = MemoryObjectId(a_handle.index, a_handle.generation);
		use.label = Dx12TapLabel(l);
		use.call = l->tapRecording->calls;
		use.before = static_cast<uint32_t>(a_barrier.AccessBefore);
		use.after = static_cast<uint32_t>(a_barrier.AccessAfter);
		use.syncBefore = static_cast<uint32_t>(a_barrier.SyncBefore);
		use.syncAfter = static_cast<uint32_t>(a_barrier.SyncAfter);
		use.flags = static_cast<uint8_t>(a_barrier.AccessBefore == D3D12_BARRIER_ACCESS_NO_ACCESS || a_barrier.AccessBefore == D3D12_BARRIER_ACCESS_COMMON
			? MemoryUseNoAccessBefore : 0);
		l->tapRecording->Use(use);
	}

	/** @brief The list runs a bundle: it touches what the bundle does. */
	static void Dx12TapRun(Dx12CommandList* l, const Dx12CommandList* a_bundle) noexcept {
		if (l->tapRecording && a_bundle->tapRecording) l->tapRecording->Run(*a_bundle->tapRecording, Dx12TapLabel(l));
	}

	// ---- Submissions and reports ----

	/** @brief Hands a submission's recordings to the tap, before the lists go to the queue and after their crash markers got its number. */
	static void Dx12TapSubmit(Dx12Device* impl, Span<CommandList> a_lists, QueueKind a_kind, const Dx12QueueState& a_queue) noexcept {
		auto* tap = ActiveMemoryTap();
		if (!tap || !impl) return;
		try {
			thread_local std::vector<MemoryRecordingRef> lists;
			thread_local std::vector<MemorySlotChange> changes;
			changes.clear();
			MemorySubmission submission;
			for (auto& L : a_lists) {
				auto* list = dx12_detail::CL(&L);
				if (!list || !list->tapRecording) continue;
				auto& recording = *list->tapRecording;
				const auto slotObject = [&](uint32_t a_slot) { return list->tapSlots ? list->tapSlots->Get(a_slot).object : 0; };
				if (!recording.sealed) {
					if (recording.keepsPushes) recording.ResolveSlots(slotObject);
					recording.name = list->debugName;
					recording.labelText = list->labels.text;
					recording.labelStarts = list->labels.starts;
					recording.sealed = true;
				} else if (recording.keepsPushes) {
					// The ledger's thread may read the recording now, so what changed since goes beside it.
					for (const auto& use : recording.uses) {
						if (use.kind != MemoryUseKind::Descriptor) continue;
						if (const uint64_t object = slotObject(use.DescriptorSlot()); object && object != use.object)
							changes.push_back({ recording.number, use.DescriptorSlot(), object });
					}
				}
				lists.push_back(list->tapRecording);
				if (list->crashMarkerSlot != UINT32_MAX) submission.seq = g_dx12Markers.slots[list->crashMarkerSlot].submitSeq;
			}
			submission.queue = a_kind;
			submission.point = a_queue.hasProgress && Dx12TapPrimary(impl, a_kind, a_queue.pNativeQueue.Get()) ? a_queue.progressSubmitted + 1 : 0;
			if (!submission.seq) submission.seq = (uint64_t(1) << 62) | impl->tap.submissions.fetch_add(1, std::memory_order_relaxed);
			submission.lists = { lists.data(), static_cast<uint32_t>(lists.size()) };
			submission.slotChanges = { changes.data(), static_cast<uint32_t>(changes.size()) };
			submission.backend = "d3d12";
			tap->Submitted(submission);
			lists.clear();
		} catch (...) {
		}
	}

	/**
	 * @brief The tap's readback: each request's buffer range copied on a copy queue (idle while a graphics queue is stuck) into
	 * memory the CPU reads. Waits at most a_waitMs.
	 */
	static bool Dx12TapReadBack(void* a_context, MemoryReadRequest* a_requests, uint32_t a_count, uint32_t a_waitMs) noexcept {
		auto* impl = static_cast<Dx12Device*>(a_context);
		if (!impl || !a_requests || !a_count) return false;
		try {
			struct Item { MemoryReadRequest* request; ID3D12Resource* source; uint64_t sourceOffset, at; };
			std::vector<Item> items;
			std::vector<Microsoft::WRL::ComPtr<IUnknown>> held;
			uint64_t total = 0;
			for (uint32_t i = 0; i < a_count; ++i) {
				auto& request = a_requests[i];
				const ResourceHandle handle{ MemoryObjectIndex(request.object), MemoryObjectGeneration(request.object) };
				const auto* R = impl->resources.get(handle);
				if (!R || !R->res) { request.why = "freed"; continue; }
				if (R->kind != Dx12ResourceKind::Buffer) { request.why = "not a buffer"; continue; }
				if (request.offset >= R->buf.size) { request.why = "past the buffer's end"; continue; }
				request.size = (std::min)(request.size, R->buf.size - request.offset);
				D3D12_HEAP_PROPERTIES heap{};
				D3D12_HEAP_FLAGS flags{};
				if (SUCCEEDED(R->res->GetHeapProperties(&heap, &flags)) && heap.Type == D3D12_HEAP_TYPE_READBACK) { request.why = "a readback buffer"; continue; }
				held.push_back(R->res);
				items.push_back({ &request, R->res.Get(), R->BufferOffset() + request.offset, total });
				total += (request.size + 255) & ~uint64_t(255);
			}
			if (items.empty()) return false;
			ID3D12CommandQueue* copyQueue = nullptr;
			{
				std::shared_lock lock(impl->queues.mutex);
				for (const auto& slot : impl->queues.slots)
					if (slot.alive && slot.obj.pNativeQueue && slot.obj.pNativeQueue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_COPY) {
						copyQueue = slot.obj.pNativeQueue.Get();
						break;
					}
			}
			if (!copyQueue) {
				for (auto& item : items) item.request->why = "no copy queue";
				return false;
			}
			auto* device = impl->pNativeDevice.Get();
			D3D12_HEAP_PROPERTIES heap{};
			heap.Type = D3D12_HEAP_TYPE_READBACK;
			D3D12_RESOURCE_DESC desc{};
			desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			desc.Width = total;
			desc.Height = 1;
			desc.DepthOrArraySize = 1;
			desc.MipLevels = 1;
			desc.SampleDesc.Count = 1;
			desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			Microsoft::WRL::ComPtr<ID3D12Resource> readback;
			Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
			Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
			Microsoft::WRL::ComPtr<ID3D12Fence> fence;
			if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))) ||
				FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&allocator))) ||
				FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) ||
				FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
				for (auto& item : items) item.request->why = "the copy could not be set up";
				return false;
			}
			for (const auto& item : items) list->CopyBufferRegion(readback.Get(), item.at, item.source, item.sourceOffset, item.request->size);
			if (FAILED(list->Close())) {
				for (auto& item : items) item.request->why = "the copy list did not close";
				return false;
			}
			held.insert(held.end(), { readback, allocator, list });
			ID3D12CommandList* lists[] = { list.Get() };
			copyQueue->ExecuteCommandLists(1, lists);
			copyQueue->Signal(fence.Get(), 1);
			const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(a_waitMs);
			while (fence->GetCompletedValue() < 1 && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(std::chrono::milliseconds(5));
			if (fence->GetCompletedValue() < 1) {
				for (auto& item : items) item.request->why = "the copy queue did not finish in time";
				impl->lateCopies.Keep(fence, std::move(held));
				return false;
			}
			void* mapped = nullptr;
			const D3D12_RANGE all{ 0, static_cast<SIZE_T>(total) };
			if (FAILED(readback->Map(0, &all, &mapped)) || !mapped) return false;
			for (auto& item : items) {
				const auto* bytes = static_cast<const uint8_t*>(mapped) + item.at;
				item.request->bytes.assign(bytes, bytes + item.request->size);
				item.request->ok = true;
			}
			const D3D12_RANGE none{ 0, 0 };
			readback->Unmap(0, &none);
			return true;
		} catch (...) {
		}
		return false;
	}

	/** @brief The lists the crash markers show unfinished, for the tap's report. */
	struct Dx12TapStuckLists {
		struct List {
			QueueKind queue = QueueKind::Graphics;
			uint64_t seq = 0;
			std::string list, began, finished;
			bool started = false;
		};
		std::vector<List> lists;
		void Add(const Dx12CrashMarkers::Slot& a_slot, const char* a_began, const char* a_finished, bool a_started) {
			if (MemoryTapOn()) lists.push_back({ Dx12TapQueueKind(a_slot.queue), a_slot.submitSeq, a_slot.name ? a_slot.name : "", a_began, a_finished, a_started });
		}
	};

	/** @brief Hands a stall or device-loss report to the tap. impl: null for the device the tap knows. */
	static void Dx12TapReport(Dx12Device* impl, const char* a_why, bool a_lost, const Dx12TapStuckLists& a_stuck) noexcept {
		auto* tap = ActiveMemoryTap();
		if (!tap) return;
		try {
			std::vector<MemoryStuck> stuck;
			for (const auto& entry : a_stuck.lists)
				stuck.push_back({ entry.queue, entry.seq, entry.list.c_str(), entry.began.c_str(), entry.finished.c_str(), entry.started });
			MemoryReport report;
			report.why = a_why;
			report.deviceLost = a_lost;
			report.stuck = { stuck.data(), static_cast<uint32_t>(stuck.size()) };
			if (!impl) impl = g_dx12TapDevice.load(std::memory_order_acquire);
			report.readBack = impl ? &Dx12TapReadBack : nullptr;
			report.readBackContext = impl;
			tap->Report(report);
		} catch (...) {
		}
	}

#else

	struct Dx12TapStuckLists {
		void Add(const auto&...) noexcept {}
	};
	static void Dx12TapPlaced(const auto&...) noexcept {}
	static void Dx12TapFreed(const auto&...) noexcept {}
	static void Dx12TapRenamed(const auto&...) noexcept {}
	static void Dx12TapHeapCreated(const auto&...) noexcept {}
	static void Dx12TapHeapFreed(const auto&...) noexcept {}
	static void Dx12TapDeviceGone(const auto&...) noexcept {}
	static void Dx12TapHeapSlots(const auto&...) noexcept {}
	static void Dx12TapSlotSet(const auto&...) noexcept {}
	static void Dx12TapSlotView(const auto&...) noexcept {}
	static void Dx12TapReset(const auto&...) noexcept {}
	static void Dx12TapSetHeap(const auto&...) noexcept {}
	static void Dx12TapTouch(const auto&...) noexcept {}
	static void Dx12TapTarget(const auto&...) noexcept {}
	static void Dx12TapSlot(const auto&...) noexcept {}
	static void Dx12TapPush(const auto&...) noexcept {}
	static void Dx12TapRootSlots(const auto&...) noexcept {}
	static void Dx12TapIndirect(const auto&...) noexcept {}
	static void Dx12TapBarrierCall(const auto&...) noexcept {}
	static void Dx12TapTextureBarrier(const auto&...) noexcept {}
	static void Dx12TapBufferBarrier(const auto&...) noexcept {}
	static void Dx12TapRun(const auto&...) noexcept {}
	static void Dx12TapSubmit(const auto&...) noexcept {}
	static void Dx12TapReport(const auto&...) noexcept {}

#endif  // BASICRHI_ENABLE_MEMORY_TAP
