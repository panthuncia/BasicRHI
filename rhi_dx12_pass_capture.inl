// Pass captures (rhi_interop.h, BeginPassCapture) on the D3D12 backend. Included by rhi_dx12.cpp, inside namespace rhi.
//
// A captured pass is recorded into a native list of its own: the list is closed before and after it and goes on in another one. A kept
// list is submitted for many frames, so what the pass reads is only known when it runs. An armed submission stops the queue at the
// pass's list, follows the descriptor indices from the root arguments through the buffers they lead to, and copies the contents.
//
// Without BASICRHI_ENABLE_PASS_CAPTURE the functions the backend calls are empty.

#if BASICRHI_ENABLE_PASS_CAPTURE

	static std::string Dx12CaptureId(const void* a_object) { return std::format("\"{:#x}\"", reinterpret_cast<uintptr_t>(a_object)); }

	static std::string Dx12CaptureText(std::string_view a_text) {
		std::string out = "\"";
		for (const char c : a_text) {
			if (c == '"' || c == '\\') out += '\\';
			if (static_cast<unsigned char>(c) >= 0x20) out += c;
		}
		return out + "\"";
	}

	static std::string Dx12CaptureHex(const void* a_data, size_t a_bytes) {
		static constexpr char digits[] = "0123456789abcdef";
		std::string out = "\"";
		for (size_t i = 0; i < a_bytes; ++i) {
			const auto byte = static_cast<const uint8_t*>(a_data)[i];
			out += digits[byte >> 4];
			out += digits[byte & 15];
		}
		return out + "\"";
	}

	static std::string Dx12CaptureName(ID3D12Object* a_object) {
		wchar_t wide[256]{};
		UINT bytes = sizeof(wide) - sizeof(wchar_t);
		if (!a_object || FAILED(a_object->GetPrivateData(WKPDID_D3DDebugObjectNameW, &bytes, wide))) return {};
		std::string name;
		for (const wchar_t* c = wide; *c; ++c) name += *c < 128 ? static_cast<char>(*c) : '?';
		return name;
	}

	static UINT Dx12CapturePlanes(DXGI_FORMAT a_format) noexcept {
		switch (a_format) {
		case DXGI_FORMAT_D24_UNORM_S8_UINT:
		case DXGI_FORMAT_R24G8_TYPELESS:
		case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
		case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
		case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
		case DXGI_FORMAT_R32G8X24_TYPELESS:
		case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
		case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT: return 2;
		default: return 1;
		}
	}
	static UINT Dx12CaptureSubresources(const D3D12_RESOURCE_DESC& a_desc) noexcept {
		const UINT slices = a_desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : a_desc.DepthOrArraySize;
		return a_desc.MipLevels * slices * Dx12CapturePlanes(a_desc.Format);
	}

	// ---- What the tables learn as objects are made ----

	static void Dx12CaptureRootSignature(Dx12Device* a_device, ID3D12RootSignature* a_root, ID3DBlob* a_blob) noexcept {
		if (!a_device->capture.enabled.load(std::memory_order_relaxed)) return;
		const auto* data = static_cast<const uint8_t*>(a_blob->GetBufferPointer());
		std::lock_guard lock(a_device->capture.mutex);
		a_device->capture.rootSignatures[a_root].assign(data, data + a_blob->GetBufferSize());
	}
	static void Dx12CaptureCommandSignature(Dx12Device* a_device, ID3D12CommandSignature* a_signature, const std::vector<D3D12_INDIRECT_ARGUMENT_DESC>& a_args) noexcept {
		if (!a_device->capture.enabled.load(std::memory_order_relaxed)) return;
		std::lock_guard lock(a_device->capture.mutex);
		a_device->capture.commandSignatures[a_signature] = a_args;
	}
	static void Dx12CaptureTexture(Dx12Device* a_device, ID3D12Resource* a_texture, D3D12_BARRIER_LAYOUT a_layout, const std::vector<DXGI_FORMAT>& a_castable) noexcept {
		if (!a_device->capture.enabled.load(std::memory_order_relaxed)) return;
		Dx12CaptureTables::Texture texture;
		texture.layouts.assign(Dx12CaptureSubresources(a_texture->GetDesc()), a_layout);
		texture.castable = a_castable;
		std::lock_guard lock(a_device->capture.mutex);
		a_device->capture.textures[a_texture] = std::move(texture);
	}
	static void Dx12CaptureHeaps(Dx12CommandList* a_list, ID3D12DescriptorHeap* const (&a_heaps)[2], DescriptorHeapHandle a_resources,
		const std::optional<DescriptorHeapHandle>& a_samplers) noexcept {
		a_list->boundHeaps[0] = a_heaps[0];
		a_list->boundHeaps[1] = a_heaps[1];
		a_list->boundResourceHeap = a_resources;
		a_list->boundSamplerHeap = a_samplers.value_or(DescriptorHeapHandle{});
	}

	// ---- Recording ----

	/** @brief One captured pass as it was recorded: its commands as JSON, and the objects and root words they name. */
	struct Dx12PassRecorder final : notes::Sink {
		struct BufferUse {
			Microsoft::WRL::ComPtr<ID3D12Resource> resource;
			uint64_t offset = 0, bytes = 0;
			bool written = false;
		};
		struct TextureUse {
			Microsoft::WRL::ComPtr<ID3D12Resource> resource;
			bool written = false;
		};
		struct IndirectCall {
			Microsoft::WRL::ComPtr<ID3D12Resource> arguments, count;
			ID3D12CommandSignature* signature = nullptr;
			uint64_t offset = 0, countOffset = 0;
			uint32_t stride = 0, commandBytes = 0, most = 0;
		};

		Dx12Device* dev = nullptr;
		Dx12CommandList* list = nullptr;  // while it records
		std::string name;
		std::vector<std::string> commands, errors;
		std::set<uint32_t> words;  // every root word pushed
		std::set<uint32_t> slots;  // descriptors a command names itself
		std::vector<BufferUse> buffers;
		std::vector<TextureUse> textures;
		std::vector<IndirectCall> indirects;
		std::map<ID3D12PipelineState*, PipelineHandle> pipelines;
		bool draws = false;  // it has a render pass
		std::map<ID3D12RootSignature*, Dx12PipelineLayout> layouts;
		std::map<ID3D12CommandSignature*, uint32_t> signatures;
		const Dx12PipelineLayout* bound = nullptr;
		DescriptorHeapHandle resourceHeap{}, samplerHeap{};
		bool directWork = false;  // a draw or dispatch whose counts are not in a buffer
		// The pass's time at each submission, from two timestamps in its own list.
		Microsoft::WRL::ComPtr<ID3D12QueryHeap> queries;
		Microsoft::WRL::ComPtr<ID3D12Resource> times;
		std::vector<double> samples;

		void Put(std::string a_command) { commands.push_back("{\"op\": " + std::move(a_command) + "}"); }
		void Refuse(std::string a_what) {
			errors.push_back(a_what);
			Put(std::format("\"unsupported\", \"what\": {}", Dx12CaptureText(a_what)));
		}
		const Dx12Resource* Texture(ResourceHandle a_handle, bool a_written) {
			const auto* resource = dev->resources.get(a_handle);
			if (!resource || !resource->res) return nullptr;
			textures.push_back({ resource->res, a_written });
			return resource;
		}
		const Dx12Resource* Buffer(ResourceHandle a_handle, uint64_t a_offset, uint64_t a_bytes, bool a_written) {
			const auto* resource = dev->resources.get(a_handle);
			if (!resource || !resource->res) return nullptr;
			buffers.push_back({ resource->res, resource->BufferOffset() + a_offset, a_bytes, a_written });
			return resource;
		}
		// A render target or depth view as it is now: the native call copies it while it records.
		std::string View(DescriptorSlot a_slot) {
			const auto* heap = dev->descHeaps.get(a_slot.heap);
			if (!heap) return "null";
			std::lock_guard lock(dev->capture.mutex);
			const auto found = dev->capture.slots.find(heap->cpuStart.ptr + SIZE_T(a_slot.index) * heap->inc);
			if (found == dev->capture.slots.end() || !found->second.resource) {
				errors.push_back(std::format("no view was recorded for target slot {}", a_slot.index));
				return "null";
			}
			textures.push_back({ found->second.resource, true });
			return std::format("{{\"resource\": {}, \"raw\": {}}}", Dx12CaptureId(found->second.resource.Get()), Dx12CaptureHex(found->second.desc, sizeof(found->second.desc)));
		}

		void Pass(const PassBeginInfo& a_pass) noexcept override {
			draws = true;
			std::string colors;
			for (const auto& color : a_pass.colors)
				colors += std::format("{}{{\"view\": {}, \"load\": {}, \"mip\": {}, \"clear\": [{}, {}, {}, {}]}}", colors.empty() ? "" : ", ", View(color.rtv),
					static_cast<int>(color.loadOp), static_cast<int>(color.mipSlice), color.clear.rgba[0], color.clear.rgba[1], color.clear.rgba[2], color.clear.rgba[3]);
			std::string depth = "null";
			if (a_pass.depth)
				depth = std::format("{{\"view\": {}, \"depthLoad\": {}, \"stencilLoad\": {}, \"depth\": {}, \"stencil\": {}}}", View(a_pass.depth->dsv),
					static_cast<int>(a_pass.depth->depthLoad), static_cast<int>(a_pass.depth->stencilLoad), a_pass.depth->clear.depthStencil.depth,
					a_pass.depth->clear.depthStencil.stencil);
			Put(std::format("\"pass\", \"colors\": [{}], \"depth\": {}, \"x\": {}, \"y\": {}, \"width\": {}, \"height\": {}, \"minDepth\": {}, \"maxDepth\": {}", colors, depth,
				a_pass.x, a_pass.y, a_pass.width, a_pass.height, a_pass.minDepth, a_pass.maxDepth));
		}
		void Area(const Viewport& a_viewport) noexcept override { Viewports({ &a_viewport, 1u }); }
		void Scissor(const ScissorRect& a_scissor) noexcept override { Scissors({ &a_scissor, 1u }); }
		void Push(const uint32_t* a_words, uint32_t a_count) noexcept override { PushConstants(0, 0, 0, a_words, a_count); }
		void Dispatch(uint32_t a_x, uint32_t a_y, uint32_t a_z) noexcept override {
			directWork |= a_x && a_y && a_z;
			Put(std::format("\"dispatch\", \"x\": {}, \"y\": {}, \"z\": {}", a_x, a_y, a_z));
		}
		void Indirect() noexcept override {}
		void Source(std::string_view, uint32_t, bool) noexcept override {}
		void Copy(uint32_t, uint32_t) noexcept override {}
		void Viewports(Span<const Viewport> a_viewports) noexcept override {
			std::string list;
			for (const auto& v : a_viewports)
				list += std::format("{}[{}, {}, {}, {}, {}, {}]", list.empty() ? "" : ", ", v.x, v.y, v.width, v.height, v.minDepth, v.maxDepth);
			Put(std::format("\"viewports\", \"list\": [{}]", list));
		}
		void Scissors(Span<const ScissorRect> a_scissors) noexcept override {
			std::string list;
			for (const auto& s : a_scissors)
				list += std::format("{}[{}, {}, {}, {}]", list.empty() ? "" : ", ", s.x, s.y, s.width, s.height);
			Put(std::format("\"scissors\", \"list\": [{}]", list));
		}
		void PushConstants(uint32_t a_set, uint32_t a_binding, uint32_t a_offset, const uint32_t* a_words, uint32_t a_count) noexcept override {
			if (!bound) return Refuse("root constants before a layout");
			const auto found = std::ranges::find_if(bound->rcParams, [&](const auto& r) { return r.set == a_set && r.binding == a_binding; });
			if (found == bound->rcParams.end() || a_offset >= found->num32) return;
			a_count = (std::min)(a_count, found->num32 - a_offset);
			std::string values;
			for (uint32_t i = 0; i < a_count; ++i) {
				words.insert(a_words[i]);
				for (const auto& table : bound->pushIndexTables)
					if (table.pushRootIndex == found->rootIndex && table.dword == a_offset + i)
						for (uint32_t k = 0; k < table.count; ++k) slots.insert(a_words[i] + table.slotOffset + k);
				values += std::format("{}{}", i ? ", " : "", a_words[i]);
			}
			Put(std::format("\"push\", \"root\": {}, \"offset\": {}, \"words\": [{}]", found->rootIndex, a_offset, values));
		}
		void ExecuteIndirect(CommandSignatureHandle a_signature, ResourceHandle a_arguments, uint64_t a_offset, ResourceHandle a_count, uint64_t a_countOffset,
			uint32_t a_most) noexcept override {
			const auto* signature = dev->commandSignatures.get(a_signature);
			if (!signature || !a_most) return;
			const uint64_t bytes = uint64_t(signature->stride) * (a_most - 1) + signature->commandBytes;
			const auto* arguments = Buffer(a_arguments, a_offset, bytes, false);
			const auto* count = a_count.valid() ? Buffer(a_count, a_countOffset, 4, false) : nullptr;
			if (!arguments) return Refuse("an indirect call without an argument buffer");
			signatures[signature->sig.Get()] = signature->stride;
			auto& indirect = indirects.emplace_back();
			indirect.arguments = arguments->res;
			indirect.signature = signature->sig.Get();
			indirect.offset = arguments->BufferOffset() + a_offset;
			indirect.stride = signature->stride;
			indirect.commandBytes = signature->commandBytes;
			indirect.most = a_most;
			if (count) {
				indirect.count = count->res;
				indirect.countOffset = count->BufferOffset() + a_countOffset;
			}
			Put(std::format("\"indirect\", \"signature\": {}, \"arguments\": {}, \"offset\": {}, \"count\": {}, \"countOffset\": {}, \"max\": {}",
				Dx12CaptureId(indirect.signature), Dx12CaptureId(indirect.arguments.Get()), indirect.offset, count ? Dx12CaptureId(indirect.count.Get()) : "null",
				indirect.countOffset, a_most));
		}
		void Layout(PipelineLayoutHandle a_layout) noexcept override {
			const auto* layout = dev->pipelineLayouts.get(a_layout);
			if (!layout || !layout->root) return Refuse("a layout that is gone");
			bound = &layouts.try_emplace(layout->root.Get(), *layout).first->second;
			Put(std::format("\"layout\", \"id\": {}", Dx12CaptureId(layout->root.Get())));
		}
		void Pipeline(PipelineHandle a_pipeline) noexcept override {
			const auto* pipeline = dev->pipelines.get(a_pipeline);
			if (!pipeline || !pipeline->pso) return Refuse("a ray tracing pipeline");
			pipelines[pipeline->pso.Get()] = a_pipeline;
			Put(std::format("\"pipeline\", \"id\": {}", Dx12CaptureId(pipeline->pso.Get())));
		}
		void Heaps(DescriptorHeapHandle a_resources, DescriptorHeapHandle a_samplers) noexcept override {
			const auto same = [](DescriptorHeapHandle a, DescriptorHeapHandle b) { return a.index == b.index && a.generation == b.generation; };
			if (!same(a_resources, resourceHeap) || (a_samplers.valid() && !same(a_samplers, samplerHeap))) Refuse("a descriptor heap of its own");
		}
		void VertexBuffers(uint32_t a_first, Span<const VertexBufferView> a_views) noexcept override {
			std::string list;
			for (const auto& view : a_views) {
				const auto* buffer = dev->resources.get(view.buffer);
				if (!buffer || !buffer->res) return Refuse("a vertex buffer that is gone");
				const uint64_t size = buffer->packed ? buffer->buf.size : buffer->res->GetDesc().Width;
				const uint64_t bytes = view.sizeBytes ? view.sizeBytes : size - (std::min)(size, view.offset);
				Buffer(view.buffer, view.offset, bytes, false);
				list += std::format("{}{{\"resource\": {}, \"offset\": {}, \"bytes\": {}, \"stride\": {}}}", list.empty() ? "" : ", ", Dx12CaptureId(buffer->res.Get()),
					buffer->BufferOffset() + view.offset, bytes, view.stride);
			}
			Put(std::format("\"vertexBuffers\", \"first\": {}, \"list\": [{}]", a_first, list));
		}
		void IndexBuffer(const IndexBufferView& a_view) noexcept override {
			const auto* buffer = dev->resources.get(a_view.buffer);
			if (!buffer || !buffer->res) return Refuse("an index buffer that is gone");
			const uint64_t size = buffer->packed ? buffer->buf.size : buffer->res->GetDesc().Width;
			const uint64_t bytes = a_view.sizeBytes ? a_view.sizeBytes : size - (std::min)(size, a_view.offset);
			Buffer(a_view.buffer, a_view.offset, bytes, false);
			Put(std::format("\"indexBuffer\", \"resource\": {}, \"offset\": {}, \"bytes\": {}, \"format\": {}", Dx12CaptureId(buffer->res.Get()),
				buffer->BufferOffset() + a_view.offset, bytes, static_cast<int>(ToDxgi(a_view.format))));
		}
		void Topology(PrimitiveTopology a_topology) noexcept override { Put(std::format("\"topology\", \"value\": {}", static_cast<int>(ToDX(a_topology)))); }
		void StencilRef(uint32_t a_reference) noexcept override { Put(std::format("\"stencilRef\", \"value\": {}", a_reference)); }
		void BlendFactor(const float* a_rgba) noexcept override {
			Put(std::format("\"blendFactor\", \"value\": [{}, {}, {}, {}]", a_rgba[0], a_rgba[1], a_rgba[2], a_rgba[3]));
		}
		void Draw(uint32_t a_vertices, uint32_t a_instances, uint32_t a_firstVertex, uint32_t a_firstInstance) noexcept override {
			directWork |= a_vertices && a_instances;
			Put(std::format("\"draw\", \"args\": [{}, {}, {}, {}]", a_vertices, a_instances, a_firstVertex, a_firstInstance));
		}
		void DrawIndexed(uint32_t a_indices, uint32_t a_instances, uint32_t a_firstIndex, int32_t a_vertexOffset, uint32_t a_firstInstance) noexcept override {
			directWork |= a_indices && a_instances;
			Put(std::format("\"drawIndexed\", \"args\": [{}, {}, {}, {}, {}]", a_indices, a_instances, a_firstIndex, a_vertexOffset, a_firstInstance));
		}
		void DispatchMesh(uint32_t, uint32_t, uint32_t) noexcept override { Refuse("a mesh dispatch"); }
		void TraceRays(const RayTracingDispatchDesc&) noexcept override { Refuse("a ray dispatch"); }
		void TraceRaysIndirect(const RayTracingDispatchIndirectDesc&) noexcept override { Refuse("an indirect ray dispatch"); }
		void BuildAccelerationStructures(Span<const AccelerationStructureBuildDesc>) noexcept override { Refuse("an acceleration structure build"); }
		void CopyAccelerationStructure(const AccelerationStructureCopyDesc&) noexcept override { Refuse("an acceleration structure copy"); }
		void ClearRenderTarget(DescriptorSlot a_slot, const ClearValue& a_value) noexcept override {
			directWork = true;
			Put(std::format("\"clearTarget\", \"view\": {}, \"value\": [{}, {}, {}, {}]", View(a_slot), a_value.rgba[0], a_value.rgba[1], a_value.rgba[2], a_value.rgba[3]));
		}
		void ClearDepthStencil(DescriptorSlot a_slot, bool a_depth, bool a_stencil, float a_depthValue, uint8_t a_stencilValue) noexcept override {
			directWork = true;
			Put(std::format("\"clearDepth\", \"view\": {}, \"flags\": {}, \"depth\": {}, \"stencil\": {}", View(a_slot), (a_depth ? 1 : 0) | (a_stencil ? 2 : 0),
				a_depthValue, a_stencilValue));
		}
		void ClearUav(const UavClearInfo& a_info, const uint32_t* a_words, bool a_float) noexcept override {
			const auto* resource = dev->resources.get(a_info.resource.GetHandle());
			if (!resource || !resource->res) return;
			directWork = true;
			slots.insert(a_info.shaderVisible.index);
			Put(std::format("\"clearUav\", \"slot\": {}, \"resource\": {}, \"float\": {}, \"words\": [{}, {}, {}, {}]", a_info.shaderVisible.index,
				Dx12CaptureId(resource->res.Get()), a_float, a_words[0], a_words[1], a_words[2], a_words[3]));
		}
		static std::string Region(const Dx12Resource& a_resource, const TextureCopyRegion& a_region) {
			return std::format("{{\"resource\": {}, \"mip\": {}, \"slice\": {}, \"at\": [{}, {}, {}], \"size\": [{}, {}, {}]}}", Dx12CaptureId(a_resource.res.Get()), a_region.mip,
				a_region.arraySlice, a_region.x, a_region.y, a_region.z, a_region.width, a_region.height, a_region.depth);
		}
		void CopyTexture(const TextureCopyRegion& a_to, const TextureCopyRegion& a_from) noexcept override {
			directWork = true;
			const auto* to = Texture(a_to.texture, true);
			const auto* from = Texture(a_from.texture, false);
			if (!to || !from) return Refuse("a texture copy whose texture is gone");
			Put(std::format("\"copyTexture\", \"to\": {}, \"from\": {}", Region(*to, a_to), Region(*from, a_from)));
		}
		void CopyBuffer(ResourceHandle a_to, uint64_t a_toOffset, ResourceHandle a_from, uint64_t a_fromOffset, uint64_t a_bytes) noexcept override {
			directWork = true;
			const auto* to = Buffer(a_to, a_toOffset, a_bytes, true);
			const auto* from = Buffer(a_from, a_fromOffset, a_bytes, false);
			if (!to || !from) return Refuse("a buffer copy whose buffer is gone");
			if (to->res.Get() == from->res.Get()) return Refuse("a copy between two packed buffers of one heap");
			Put(std::format("\"copyBuffer\", \"to\": {}, \"toOffset\": {}, \"from\": {}, \"fromOffset\": {}, \"bytes\": {}", Dx12CaptureId(to->res.Get()),
				to->BufferOffset() + a_toOffset, Dx12CaptureId(from->res.Get()), from->BufferOffset() + a_fromOffset, a_bytes));
		}
		void CopyTextureBuffer(const BufferTextureCopyFootprint&, bool) noexcept override {
			directWork = true;
			Refuse("a copy between a texture and a buffer");
		}
		void ExecuteLists(Span<CommandList* const>) noexcept override {
			directWork = true;
			Refuse("a bundle, whose commands are not recorded");
		}
		void Other(const char* a_what, uint32_t) noexcept override { Refuse(a_what ? a_what : "work without a name"); }
		void Opaque(const char* a_what, Span<const ResourceHandle>) noexcept override { Refuse(a_what ? std::format("native work: {}", a_what) : "the list's native handle was taken"); }
	};

	static Dx12ListPieces& Dx12PiecesOf(Dx12CommandList& a_list) {
		if (!a_list.pieces) a_list.pieces = std::make_shared<Dx12ListPieces>();
		return *a_list.pieces;
	}

	static void Dx12CaptureBarriers(Dx12CommandList* a_list, const std::vector<D3D12_TEXTURE_BARRIER>& a_discards, const std::vector<D3D12_TEXTURE_BARRIER>& a_textures,
		const std::vector<D3D12_BUFFER_BARRIER>& a_buffers, const std::vector<D3D12_GLOBAL_BARRIER>& a_globals) noexcept {
		if (!a_list->dev->capture.enabled.load(std::memory_order_relaxed)) return;
		auto& pieces = Dx12PiecesOf(*a_list);
		for (const auto& barrier : a_textures)
			pieces.layouts.push_back({ barrier.pResource, barrier.Subresources, barrier.LayoutAfter, static_cast<uint32_t>(pieces.pieces.size()) });
		if (!pieces.open) return;
		const auto texture = [&](const D3D12_TEXTURE_BARRIER& b) {
			pieces.open->textures.push_back({ b.pResource, false });
			return std::format("{{\"resource\": {}, \"sync\": [{}, {}], \"access\": [{}, {}], \"layout\": [{}, {}], \"range\": [{}, {}, {}, {}, {}, {}], \"flags\": {}}}",
				Dx12CaptureId(b.pResource), static_cast<uint32_t>(b.SyncBefore), static_cast<uint32_t>(b.SyncAfter), static_cast<uint32_t>(b.AccessBefore),
				static_cast<uint32_t>(b.AccessAfter), static_cast<int>(b.LayoutBefore), static_cast<int>(b.LayoutAfter), b.Subresources.IndexOrFirstMipLevel,
				b.Subresources.NumMipLevels, b.Subresources.FirstArraySlice, b.Subresources.NumArraySlices, b.Subresources.FirstPlane, b.Subresources.NumPlanes,
				static_cast<uint32_t>(b.Flags));
		};
		if (!a_discards.empty()) {
			std::string list;
			for (const auto& b : a_discards) list += (list.empty() ? "" : ", ") + texture(b);
			pieces.open->Put(std::format("\"barrier\", \"textures\": [{}], \"buffers\": [], \"globals\": []", list));
		}
		std::string textures, buffers, globals;
		for (const auto& b : a_textures) textures += (textures.empty() ? "" : ", ") + texture(b);
		for (const auto& b : a_buffers) {
			pieces.open->buffers.push_back({ b.pResource, 0, 0, false });
			buffers += std::format("{}{{\"resource\": {}, \"sync\": [{}, {}], \"access\": [{}, {}]}}", buffers.empty() ? "" : ", ", Dx12CaptureId(b.pResource),
				static_cast<uint32_t>(b.SyncBefore), static_cast<uint32_t>(b.SyncAfter), static_cast<uint32_t>(b.AccessBefore), static_cast<uint32_t>(b.AccessAfter));
		}
		for (const auto& b : a_globals)
			globals += std::format("{}{{\"sync\": [{}, {}], \"access\": [{}, {}]}}", globals.empty() ? "" : ", ", static_cast<uint32_t>(b.SyncBefore),
				static_cast<uint32_t>(b.SyncAfter), static_cast<uint32_t>(b.AccessBefore), static_cast<uint32_t>(b.AccessAfter));
		pieces.open->Put(std::format("\"barrier\", \"textures\": [{}], \"buffers\": [{}], \"globals\": [{}]", textures, buffers, globals));
	}

	/** @brief Closes the list's native list as a piece of a_pass (or of nothing) and goes on in another one, with the heaps bound again. */
	static bool Dx12SplitList(Dx12CommandList& a_list, std::shared_ptr<Dx12PassRecorder> a_pass) noexcept {
		auto& pieces = Dx12PiecesOf(a_list);
		auto* allocator = a_list.dev->allocators.get(a_list.recordedFrom);
		if (!allocator || !allocator->alloc) return false;
		if (const auto hr = a_list.cl->Close(); FAILED(hr)) {
			spdlog::error("DX12 pass capture: '{}' failed to close at a split (0x{:08X})", a_list.debugName, static_cast<uint32_t>(hr));
			a_list.pendingError = Result::Failed;
		}
		pieces.pieces.push_back({ a_list.cl, std::move(a_pass) });
		Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList10> next;
		if (!pieces.spare.empty()) {
			next = std::move(pieces.spare.back());
			pieces.spare.pop_back();
			if (FAILED(next->Reset(allocator->alloc.Get(), nullptr))) next.Reset();
		}
		if (!next && FAILED(a_list.dev->pNativeDevice->CreateCommandList(0, a_list.type, allocator->alloc.Get(), nullptr, IID_PPV_ARGS(&next)))) {
			spdlog::critical("DX12 pass capture: no native list to go on in for '{}'", a_list.debugName);
			std::abort();
		}
		a_list.cl = next;
		const UINT heaps = a_list.boundHeaps[0] ? (a_list.boundHeaps[1] ? 2u : 1u) : 0u;
		if (heaps) a_list.cl->SetDescriptorHeaps(heaps, a_list.boundHeaps);
		// The new list holds none of the old one's state. Each pass binds its own layout, pipeline and topology.
		a_list.boundLayout = {};
		a_list.boundLayoutPtr = nullptr;
		a_list.rootConstantValues.clear();
		a_list.activeRootCbvShadowStateCount = 0;
		a_list.topology = PrimitiveTopology::Unknown;
		a_list.stencilRefApplied = false;
		a_list.blendFactorApplied = false;
		return true;
	}

	/** @brief A reset list starts whole again. Its extra native lists are kept closed for the next recording. */
	static void Dx12DropPieces(Dx12CommandList& a_list) noexcept {
		if (!a_list.pieces) return;
		auto& pieces = *a_list.pieces;
		pieces.layouts.clear();
		pieces.open.reset();
		a_list.boundHeaps[0] = a_list.boundHeaps[1] = nullptr;
		if (pieces.pieces.empty()) return;
		if (a_list.open) a_list.cl->Close();
		pieces.spare.push_back(a_list.cl);
		a_list.cl = pieces.pieces.front().cl;
		a_list.open = false;
		for (size_t i = 1; i < pieces.pieces.size(); ++i) pieces.spare.push_back(pieces.pieces[i].cl);
		pieces.pieces.clear();
	}

	static notes::Sink* Dx12BeginPassCapture(const CommandList& a_list, const char* a_pass) noexcept {
		if (!a_list.IsValid() || memcheck::BackendTable(a_list.vt) != &g_clvt) return nullptr;
		auto* list = dx12_detail::CL(&a_list);
		if (!list || !list->dev || !list->dev->capture.enabled.load(std::memory_order_relaxed)) return nullptr;
		if (list->bundle || list->type == D3D12_COMMAND_LIST_TYPE_COPY || !list->open) {
			spdlog::warn("DX12 pass capture: '{}' is recorded into {}, which cannot be split", a_pass, list->bundle ? "a bundle" : "a copy list");
			return nullptr;
		}
		auto pass = std::make_shared<Dx12PassRecorder>();
		pass->dev = list->dev;
		pass->list = list;
		pass->name = a_pass;
		pass->resourceHeap = list->boundResourceHeap;
		pass->samplerHeap = list->boundSamplerHeap;
		if (!Dx12SplitList(*list, nullptr)) return nullptr;
		D3D12_QUERY_HEAP_DESC queries{ D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0 };
		const CD3DX12_HEAP_PROPERTIES readback(D3D12_HEAP_TYPE_READBACK);
		const auto buffer = CD3DX12_RESOURCE_DESC::Buffer(16);
		auto* device = list->dev->pNativeDevice.Get();
		if (FAILED(device->CreateQueryHeap(&queries, IID_PPV_ARGS(&pass->queries))) ||
			FAILED(device->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&pass->times))))
			pass->queries.Reset();
		if (pass->queries) list->cl->EndQuery(pass->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
		list->pieces->open = pass;
		return pass.get();
	}

	static void Dx12EndPassCapture(notes::Sink* a_sink) noexcept {
		auto* pass = static_cast<Dx12PassRecorder*>(a_sink);
		if (!pass || !pass->list || !pass->list->pieces || pass->list->pieces->open.get() != pass) return;
		auto& list = *pass->list;
		pass->list = nullptr;
		if (pass->queries) {
			list.cl->EndQuery(pass->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
			list.cl->ResolveQueryData(pass->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, pass->times.Get(), 0);
		}
		auto owned = std::move(list.pieces->open);
		list.pieces->open.reset();
		Dx12SplitList(list, std::move(owned));
	}

	// ---- The dump ----

	/** @brief Whether a_name is asked for by a_passes: names separated by ';', each may end in '*'. */
	static bool Dx12PassAsked(std::string_view a_passes, std::string_view a_name) noexcept {
		while (!a_passes.empty()) {
			const auto end = a_passes.find(';');
			const auto one = a_passes.substr(0, end);
			if (one.ends_with('*') ? a_name.starts_with(one.substr(0, one.size() - 1)) : one == a_name) return true;
			if (end == std::string_view::npos) break;
			a_passes.remove_prefix(end + 1);
		}
		return false;
	}
	/** @brief The passes asked for by their full name that are not dumped. The caller holds the tables' mutex. */
	static std::string Dx12PassesMissing(const Dx12CaptureTables& a_tables) {
		std::string missing;
		std::string_view rest = a_tables.request.passes;
		while (!rest.empty()) {
			const auto end = rest.find(';');
			const auto one = rest.substr(0, end);
			if (!one.empty() && !one.ends_with('*') && std::ranges::find(a_tables.done, one) == a_tables.done.end())
				missing += (missing.empty() ? "" : ", ") + std::string(one);
			if (end == std::string_view::npos) break;
			rest.remove_prefix(end + 1);
		}
		return missing;
	}

	class Dx12PassDump {
	public:
		Dx12PassDump(Dx12Device& a_device, Dx12QueueState& a_queue, Dx12PassRecorder& a_pass) : dev(a_device), queue(a_queue.pNativeQueue.Get()), pass(a_pass), errors(a_pass.errors) {
			request = dev.capture.request;
			folder = std::filesystem::path(request.folder) / Safe(pass.name);
			type = queue->GetDesc().Type;
			auto* device = dev.pNativeDevice.Get();
			ok = SUCCEEDED(device->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator))) &&
			     SUCCEEDED(device->CreateCommandList(0, type, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) &&
			     SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
			if (ok) list->Close();
		}

		/** @brief Before the pass runs: everything it can reach. False when the pass has no work this time, or the dump cannot be made. */
		bool Before() {
			failed = !ok || !Idle();
			if (failed || !ReadIndirects()) return false;
			started = std::chrono::steady_clock::now();
			Reach();
			for (auto& [resource, buffer] : buffers) ReadBuffer(*resource, buffer, false);
			for (auto& [resource, texture] : textures) texture.wanted = true;
			ReadTextures(false);
			return true;
		}

		/** @brief After it ran alone: what it wrote, and the files. */
		void After() {
			if (!Idle()) return;
			captureMs = Time();
			for (auto& [resource, buffer] : buffers)
				if (buffer.written) ReadBuffer(*resource, buffer, true);
			for (auto& [resource, texture] : textures) texture.wanted = texture.written;
			ReadTextures(true);
			const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
			std::string manifest;
			auto files = std::make_shared<std::vector<File>>();
			manifest = Manifest(*files);
			spdlog::info("DX12 pass capture: '{}' took {:.0f} ms: {} buffers, {} textures, {} views, {:.0f} MiB, {} errors; writing {}", pass.name, ms, buffers.size(),
				textures.size(), views.size(), double(taken) / 1048576.0, errors.size(), detail::PathText(folder));
			for (const auto& error : errors) spdlog::warn("DX12 pass capture: '{}': {}", pass.name, error);
			std::error_code ignored;
			std::filesystem::create_directories(folder / "res", ignored);
			std::filesystem::create_directories(folder / "shaders", ignored);
			for (const auto& [name, code] : shaders) {
				Write(folder / name, code.data(), code.size());
				if (request.shader) request.shader(code.data(), code.size(), detail::PathText(folder / name).c_str());
			}
			// The contents can be gigabytes: written beside the game's frames. The manifest comes last, so a folder with one is whole.
			auto& writing = dev.capture.writing;
			writing.fetch_add(1, std::memory_order_acq_rel);
			std::thread([files, manifest = std::move(manifest), folder = folder, name = pass.name, &writing] {
				SetThreadDescription(GetCurrentThread(), L"BasicRHI pass capture");
				bool good = true;
				for (const auto& file : *files) good &= Write(folder / file.name, file.bytes->data(), file.bytes->size());
				good &= Write(folder / "manifest.json", manifest.data(), manifest.size());
				if (good) spdlog::info("DX12 pass capture: '{}' written", name);
				else spdlog::error("DX12 pass capture: '{}' could not be written to {}", name, detail::PathText(folder));
				writing.fetch_sub(1, std::memory_order_acq_rel);
			}).detach();
		}

		/** @brief Whether Before gave up: the queue did not answer. */
		bool Failed() const noexcept { return failed; }

	private:
		using Bytes = std::shared_ptr<std::vector<uint8_t>>;
		struct Range {
			uint64_t end = 0;
			Bytes before, after;
		};
		struct BufferState {
			Microsoft::WRL::ComPtr<ID3D12Resource> hold;
			std::map<uint64_t, Range> ranges;  // by start; merged, apart
			bool written = false;
		};
		struct TextureState {
			Microsoft::WRL::ComPtr<ID3D12Resource> hold;
			std::vector<D3D12_BARRIER_LAYOUT> layouts, start;  // now, and when the pass began
			std::vector<DXGI_FORMAT> castable;
			Bytes before, after;
			std::string skipped;  // why its contents are not here
			bool written = false, wanted = false, asked = false;
			bool named = false;  // by a command, not only by a descriptor
		};
		struct File {
			std::string name;
			Bytes bytes;
		};

		static std::string Safe(std::string a_name) {
			for (char& c : a_name)
				if (!std::isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '-' && c != '_') c = '_';
			return a_name;
		}
		static bool Write(const std::filesystem::path& a_path, const void* a_data, size_t a_bytes) {
			std::ofstream stream(a_path, std::ios::binary);
			stream.write(static_cast<const char*>(a_data), static_cast<std::streamsize>(a_bytes));
			return stream.good();
		}

		// Everything submitted to the queue so far is done.
		bool Idle() {
			const uint64_t value = ++fenceValue;
			if (FAILED(queue->Signal(fence.Get(), value))) return false;
			const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
			bool done = SUCCEEDED(fence->SetEventOnCompletion(value, event)) && WaitForSingleObject(event, 20000) == WAIT_OBJECT_0;
			CloseHandle(event);
			done = done && fence->GetCompletedValue() != UINT64_MAX;
			if (!done) spdlog::error("DX12 pass capture: the queue did not finish before '{}'; nothing is dumped", pass.name);
			return done;
		}
		bool Begin() { return SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator.Get(), nullptr)); }
		bool Run() {
			if (FAILED(list->Close())) return false;
			ID3D12CommandList* lists[]{ list.Get() };
			queue->ExecuteCommandLists(1, lists);
			return Idle();
		}
		ID3D12Resource* Readback(uint64_t a_bytes) {
			if (readback && readbackBytes >= a_bytes) return readback.Get();
			readback.Reset();
			readbackBytes = (std::max)(a_bytes, uint64_t(64) << 20);
			const CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_READBACK);
			const auto desc = CD3DX12_RESOURCE_DESC::Buffer(readbackBytes);
			if (FAILED(dev.pNativeDevice->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)))) {
				readbackBytes = 0;
				return nullptr;
			}
			return readback.Get();
		}

		Bytes ReadRange(ID3D12Resource& a_buffer, uint64_t a_offset, uint64_t a_bytes) {
			D3D12_HEAP_PROPERTIES heap{};
			if (SUCCEEDED(a_buffer.GetHeapProperties(&heap, nullptr)) && heap.Type == D3D12_HEAP_TYPE_READBACK) return nullptr;
			auto bytes = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(a_bytes));
			constexpr uint64_t most = uint64_t(256) << 20;
			for (uint64_t at = 0; at < a_bytes; at += most) {
				const uint64_t part = (std::min)(most, a_bytes - at);
				auto* target = Readback(part);
				if (!target || !Begin()) return nullptr;
				list->CopyBufferRegion(target, 0, &a_buffer, a_offset + at, part);
				void* mapped = nullptr;
				const D3D12_RANGE range{ 0, static_cast<SIZE_T>(part) }, none{};
				if (!Run() || FAILED(target->Map(0, &range, &mapped))) return nullptr;
				std::memcpy(bytes->data() + at, mapped, static_cast<size_t>(part));
				target->Unmap(0, &none);
			}
			return bytes;
		}

		bool Afford(uint64_t a_bytes) {
			if (taken + a_bytes > request.mostBytes) return false;
			taken += a_bytes;
			return true;
		}

		void ReadBuffer(ID3D12Resource& a_buffer, BufferState& a_state, bool a_after) {
			for (auto& [start, range] : a_state.ranges) {
				auto& to = a_after ? range.after : range.before;
				if (to || (a_after && !range.before)) continue;
				if (!Afford(range.end - start)) {
					errors.push_back(std::format("buffer {} '{}' [{}, {}) is over the size limit", Dx12CaptureId(&a_buffer), Dx12CaptureName(&a_buffer), start, range.end));
					continue;
				}
				to = ReadRange(a_buffer, start, range.end - start);
				if (!to) errors.push_back(std::format("buffer {} '{}' could not be read", Dx12CaptureId(&a_buffer), Dx12CaptureName(&a_buffer)));
				if (a_after && to && *to == *range.before) to.reset();
			}
		}

		// Adds [a_offset, a_offset + a_bytes) and gives back the range that holds it. Ranges that touch it are joined and read again.
		void AddRange(ID3D12Resource* a_buffer, uint64_t a_offset, uint64_t a_bytes, bool a_written) {
			auto& state = buffers[a_buffer];
			state.hold = a_buffer;
			state.written |= a_written;
			const uint64_t width = a_buffer->GetDesc().Width;
			uint64_t start = (std::min)(a_offset, width), end = (std::min)(a_offset + a_bytes, width);
			start &= ~uint64_t(3);
			end = (std::min)((end + 3) & ~uint64_t(3), width);
			if (end <= start) return;
			auto at = state.ranges.upper_bound(start);
			if (at != state.ranges.begin()) {
				const auto before = std::prev(at);
				if (before->second.end >= end) return;
				if (before->second.end >= start) at = before;
			}
			while (at != state.ranges.end() && at->first <= end) {
				start = (std::min)(start, at->first);
				end = (std::max)(end, at->second.end);
				if (at->second.before) taken -= at->second.before->size();
				at = state.ranges.erase(at);
			}
			state.ranges[start] = { end, nullptr, nullptr };
		}

		void AddTexture(ID3D12Resource* a_texture, bool a_written, bool a_asked, bool a_named) {
			auto& state = textures[a_texture];
			state.written |= a_written;
			state.asked |= a_asked;
			state.named |= a_named;
			if (state.hold) return;
			state.hold = a_texture;
			std::lock_guard lock(dev.capture.mutex);
			if (const auto found = dev.capture.textures.find(a_texture); found != dev.capture.textures.end()) {
				state.layouts = found->second.layouts;
				state.castable = found->second.castable;
			} else {
				state.layouts.assign(Dx12CaptureSubresources(a_texture->GetDesc()), D3D12_BARRIER_LAYOUT_COMMON);
				state.skipped = "its layout is not known: it was not made by this backend";
			}
			state.start = state.layouts;
		}

		// Whether a descriptor's access can be valid in the layout. A texture in another one is not read by the pass, and it may share
		// its memory with one that is, so it is left alone.
		static bool ShaderReads(D3D12_BARRIER_LAYOUT a_layout) noexcept {
			switch (a_layout) {
			case D3D12_BARRIER_LAYOUT_UNDEFINED:
			case D3D12_BARRIER_LAYOUT_RENDER_TARGET:
			case D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE:
			case D3D12_BARRIER_LAYOUT_COPY_DEST:
			case D3D12_BARRIER_LAYOUT_RESOLVE_DEST: return false;
			default: return true;
			}
		}
		// The layouts a list of the queue may move to COPY_SOURCE and back.
		bool Copyable(D3D12_BARRIER_LAYOUT a_layout) const noexcept {
			switch (a_layout) {
			case D3D12_BARRIER_LAYOUT_UNDEFINED: return false;
			case D3D12_BARRIER_LAYOUT_RENDER_TARGET:
			case D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE:
			case D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_READ:
			case D3D12_BARRIER_LAYOUT_RESOLVE_SOURCE:
			case D3D12_BARRIER_LAYOUT_RESOLVE_DEST:
			case D3D12_BARRIER_LAYOUT_SHADING_RATE_SOURCE:
			case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COMMON:
			case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_GENERIC_READ:
			case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS:
			case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_SHADER_RESOURCE:
			case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_SOURCE:
			case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_DEST: return type == D3D12_COMMAND_LIST_TYPE_DIRECT;
			case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COMMON:
			case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_GENERIC_READ:
			case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS:
			case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_SHADER_RESOURCE:
			case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COPY_SOURCE:
			case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COPY_DEST: return type == D3D12_COMMAND_LIST_TYPE_COMPUTE;
			default: return true;
			}
		}

		void ReadTextures(bool a_after) {
			std::vector<std::pair<ID3D12Resource*, TextureState*>> batch;
			uint64_t batchBytes = 0;
			for (auto& [resource, state] : textures) {
				if (!state.wanted || !state.skipped.empty()) continue;
				if (a_after) {
					// The pass's own barriers moved it.
					std::lock_guard lock(dev.capture.mutex);
					if (const auto found = dev.capture.textures.find(resource); found != dev.capture.textures.end()) state.layouts = found->second.layouts;
				}
				const auto desc = resource->GetDesc();
				if (!a_after && !state.named && std::ranges::none_of(state.layouts, &ShaderReads))
					state.skipped = std::format("no shader can read it in its layout {}", static_cast<int>(state.layouts.front()));
				else if (desc.SampleDesc.Count > 1) state.skipped = "it is multisampled";
				else if (const auto bad = std::ranges::find_if(state.layouts, [&](auto l) { return !Copyable(l); }); bad != state.layouts.end())
					state.skipped = std::format("its layout {} cannot be copied from here", static_cast<int>(*bad));
				if (!state.skipped.empty()) continue;
				uint64_t bytes = 0;
				dev.pNativeDevice->GetCopyableFootprints(&desc, 0, Dx12CaptureSubresources(desc), 0, nullptr, nullptr, nullptr, &bytes);
				if (bytes == UINT64_MAX || !Afford(bytes)) {
					state.skipped = "the dump is over its size limit";
					continue;
				}
				if (batchBytes + bytes > (uint64_t(256) << 20)) {
					ReadTextureBatch(batch, batchBytes, a_after);
					batch.clear();
					batchBytes = 0;
				}
				batch.emplace_back(resource, &state);
				batchBytes += (bytes + 511) & ~uint64_t(511);
			}
			ReadTextureBatch(batch, batchBytes, a_after);
		}

		void ReadTextureBatch(const std::vector<std::pair<ID3D12Resource*, TextureState*>>& a_batch, uint64_t a_bytes, bool a_after) {
			if (a_batch.empty()) return;
			auto* target = Readback(a_bytes);
			if (!target || !Begin()) {
				for (const auto& [resource, state] : a_batch) state->skipped = "no memory to read it back";
				return;
			}
			std::vector<uint64_t> starts, sizes;
			uint64_t at = 0;
			for (const auto& [resource, state] : a_batch) {
				const auto desc = resource->GetDesc();
				const UINT count = Dx12CaptureSubresources(desc);
				std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(count);
				uint64_t bytes = 0;
				dev.pNativeDevice->GetCopyableFootprints(&desc, 0, count, at, footprints.data(), nullptr, nullptr, &bytes);
				std::vector<D3D12_TEXTURE_BARRIER> there, back;
				for (UINT i = 0; i < count; ++i) {
					if (state->layouts[i] == D3D12_BARRIER_LAYOUT_COPY_SOURCE) continue;
					D3D12_TEXTURE_BARRIER barrier{};
					barrier.SyncAfter = D3D12_BARRIER_SYNC_COPY;
					barrier.AccessBefore = D3D12_BARRIER_ACCESS_NO_ACCESS;
					barrier.AccessAfter = D3D12_BARRIER_ACCESS_COPY_SOURCE;
					barrier.LayoutBefore = state->layouts[i];
					barrier.LayoutAfter = (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) ? state->layouts[i] : D3D12_BARRIER_LAYOUT_COPY_SOURCE;
					barrier.pResource = resource;
					barrier.Subresources.IndexOrFirstMipLevel = i;
					there.push_back(barrier);
					std::swap(barrier.SyncBefore, barrier.SyncAfter);
					std::swap(barrier.AccessBefore, barrier.AccessAfter);
					std::swap(barrier.LayoutBefore, barrier.LayoutAfter);
					back.push_back(barrier);
				}
				const auto barriers = [&](const std::vector<D3D12_TEXTURE_BARRIER>& a_list) {
					if (a_list.empty()) return;
					D3D12_BARRIER_GROUP group{};
					group.Type = D3D12_BARRIER_TYPE_TEXTURE;
					group.NumBarriers = static_cast<UINT>(a_list.size());
					group.pTextureBarriers = a_list.data();
					list->Barrier(1, &group);
				};
				barriers(there);
				for (UINT i = 0; i < count; ++i) {
					const CD3DX12_TEXTURE_COPY_LOCATION to(target, footprints[i]), from(resource, i);
					list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
				}
				barriers(back);
				starts.push_back(at);
				sizes.push_back(bytes);
				at += (bytes + 511) & ~uint64_t(511);
			}
			uint8_t* mapped = nullptr;
			const D3D12_RANGE range{ 0, static_cast<SIZE_T>(at) }, none{};
			if (!Run() || FAILED(target->Map(0, &range, reinterpret_cast<void**>(&mapped)))) {
				for (const auto& [resource, state] : a_batch) state->skipped = "its copy failed";
				return;
			}
			for (size_t i = 0; i < a_batch.size(); ++i) {
				auto bytes = std::make_shared<std::vector<uint8_t>>(mapped + starts[i], mapped + starts[i] + sizes[i]);
				auto& state = *a_batch[i].second;
				if (!a_after) state.before = std::move(bytes);
				else if (!state.before || *bytes != *state.before) state.after = std::move(bytes);
			}
			target->Unmap(0, &none);
		}

		// The arguments the pass's indirect calls read. A pass whose calls are all empty, a closed gate, has no work.
		bool ReadIndirects() {
			bool work = pass.directWork;
			for (const auto& indirect : pass.indirects) {
				uint32_t count = indirect.most;
				if (indirect.count)
					if (const auto bytes = ReadRange(*indirect.count.Get(), indirect.countOffset, 4)) count = (std::min)(count, *reinterpret_cast<const uint32_t*>(bytes->data()));
				if (!count) continue;
				const uint64_t bytes = uint64_t(indirect.stride) * (count - 1) + indirect.commandBytes;
				const auto arguments = ReadRange(*indirect.arguments.Get(), indirect.offset, bytes);
				std::vector<D3D12_INDIRECT_ARGUMENT_DESC> kinds;
				{
					std::lock_guard lock(dev.capture.mutex);
					if (const auto found = dev.capture.commandSignatures.find(indirect.signature); found != dev.capture.commandSignatures.end()) kinds = found->second;
				}
				if (!arguments || kinds.empty()) {
					errors.push_back("an indirect call's arguments could not be read");
					continue;
				}
				for (uint32_t i = 0; i < count; ++i) {
					uint64_t at = uint64_t(indirect.stride) * i;
					for (const auto& kind : kinds) {
						uint32_t size = 4;
						const auto word = [&](uint32_t k) { uint32_t v; std::memcpy(&v, arguments->data() + at + 4 * k, 4); return v; };
						const auto address = [&] { uint64_t v; std::memcpy(&v, arguments->data() + at, 8); return v; };
						switch (kind.Type) {
						case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH: size = 12; work |= word(0) && word(1) && word(2); break;
						case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW: size = 16; work |= word(0) && word(1); break;
						case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED: size = 20; work |= word(0) && word(1); break;
						case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
							size = 4 * kind.Constant.Num32BitValuesToSet;
							for (uint32_t k = 0; k < kind.Constant.Num32BitValuesToSet; ++k) pass.words.insert(word(k));
							break;
						case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW:
						case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW: size = 16; addresses.push_back({ address(), word(2) }); break;
						case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW: size = 8; addresses.push_back({ address(), 65536 }); break;
						case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
						case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW: size = 8; addresses.push_back({ address(), UINT64_MAX }); break;
						default: errors.push_back(std::format("an indirect argument of type {}", static_cast<int>(kind.Type))); break;
						}
						at += size;
					}
				}
			}
			return work;
		}

		// Follows the descriptor indices. Every word of the root arguments and of a buffer view up to scanBytes that names a slot with a
		// recorded view counts as one: a word that only looks like an index adds a resource the pass does not read, never a wrong value.
		// Draws reach their textures through tables too large to search, so a pass with draws gets every view of the heap.
		void Reach() {
			for (const auto& use : pass.buffers) AddRange(use.resource.Get(), use.offset, use.bytes, use.written);
			for (const auto& use : pass.textures) AddTexture(use.resource.Get(), use.written, true, true);
			AddAddresses();
			const auto* heap = dev.descHeaps.get(pass.resourceHeap);
			if (!heap) {
				errors.push_back("no resource descriptor heap was bound");
				return;
			}
			const D3D12_CPU_DESCRIPTOR_HANDLE start = heap->cpuStart;
			const UINT increment = heap->inc;
			capacity = heap->heap->GetDesc().NumDescriptors;
			std::vector<uint32_t> next(pass.words.begin(), pass.words.end());
			next.insert(next.end(), pass.slots.begin(), pass.slots.end());
			std::unordered_set<uint32_t> asked(next.begin(), next.end());
			std::unordered_set<uint32_t> seen;
			for (const uint32_t slot : pass.slots)
				if (!Recorded(start, increment, slot)) errors.push_back(std::format("descriptor {} is named by a command, but no view was recorded there", slot));
			// A slot keeps its view after the descriptor is freed. Its resource may have lost its memory then, so only live ones are read.
			std::unordered_set<ID3D12Resource*> live;
			{
				std::shared_lock lock(dev.resources.mutex);
				for (auto& slot : dev.resources.slots)
					if (slot.alive && slot.obj.res) live.insert(slot.obj.res.Get());
			}
			bool everything = pass.draws;
			for (uint32_t depth = 0; !next.empty(); ++depth) {
				std::vector<uint32_t> found;
				for (const uint32_t slot : next) {
					if (slot >= capacity || !seen.insert(slot).second) continue;
					Dx12CaptureTables::Slot view;
					{
						std::lock_guard lock(dev.capture.mutex);
						const auto entry = dev.capture.slots.find(start.ptr + SIZE_T(slot) * increment);
						if (entry == dev.capture.slots.end()) continue;
						view = entry->second;
					}
					if (view.resource && !live.contains(view.resource.Get())) {
						if (std::ranges::find(pass.slots, slot) != pass.slots.end()) errors.push_back(std::format("descriptor {} is of a resource that is no longer live", slot));
						continue;
					}
					AddView(slot, view, depth, asked.contains(slot), found);
					// A buffer's raw writable view is in the slot after its readable one, and shaders reach it by adding one.
					if (view.kind == rhi::dx12::DescriptorSlotKind::Srv && slot + 1 < capacity) {
						std::lock_guard lock(dev.capture.mutex);
						const auto beside = dev.capture.slots.find(start.ptr + SIZE_T(slot + 1) * increment);
						if (beside != dev.capture.slots.end() && beside->second.kind == rhi::dx12::DescriptorSlotKind::Uav && beside->second.resource == view.resource) found.push_back(slot + 1);
					}
				}
				next = std::move(found);
				if (next.empty() && everything) {
					everything = false;
					for (uint32_t slot = 0; slot < capacity; ++slot)
						if (!seen.contains(slot) && Recorded(start, increment, slot)) next.push_back(slot);
				}
			}
			ReadSamplers();
		}
		bool Recorded(D3D12_CPU_DESCRIPTOR_HANDLE a_start, UINT a_increment, uint32_t a_slot) {
			std::lock_guard lock(dev.capture.mutex);
			return dev.capture.slots.contains(a_start.ptr + SIZE_T(a_slot) * a_increment);
		}

		void AddAddresses() {
			if (addresses.empty()) return;
			std::vector<rhi::dx12::BufferResourceInfo> live;
			{
				std::unordered_set<ID3D12Resource*> seen;
				std::shared_lock lock(dev.resources.mutex);
				for (auto& slot : dev.resources.slots)
					if (slot.alive && slot.obj.kind == Dx12ResourceKind::Buffer && slot.obj.res && seen.insert(slot.obj.res.Get()).second)
						live.push_back({ slot.obj.res.Get(), slot.obj.res->GetGPUVirtualAddress(), slot.obj.res->GetDesc().Width });
			}
			std::ranges::sort(live, {}, &rhi::dx12::BufferResourceInfo::address);
			for (const auto& [address, bytes] : addresses) {
				if (!address) continue;
				auto at = std::ranges::upper_bound(live, address, {}, &rhi::dx12::BufferResourceInfo::address);
				if (at == live.begin() || address >= std::prev(at)->address + std::prev(at)->bytes) {
					errors.push_back(std::format("no live buffer holds the address {:#x} of an indirect argument", address));
					continue;
				}
				--at;
				AddRange(static_cast<ID3D12Resource*>(at->resource), address - at->address, (std::min)(bytes, at->bytes - (address - at->address)), false);
			}
		}

		// The bytes of one element of a typed buffer view.
		uint64_t ElementBytes(DXGI_FORMAT a_format) const {
			const auto texel = CD3DX12_RESOURCE_DESC::Tex2D(a_format, 1, 1, 1, 1);
			UINT64 bytes = 0;
			dev.pNativeDevice->GetCopyableFootprints(&texel, 0, 1, 0, nullptr, nullptr, &bytes, nullptr);
			return bytes && bytes != UINT64_MAX ? bytes : 4;
		}

		void AddView(uint32_t a_slot, const Dx12CaptureTables::Slot& a_view, uint32_t a_depth, bool a_asked, std::vector<uint32_t>& a_found) {
			using Kind = rhi::dx12::DescriptorSlotKind;
			auto* resource = a_view.resource.Get();
			uint64_t offset = 0, bytes = 0;
			bool buffer = false;
			const auto elements = [&](DXGI_FORMAT format, UINT stride, UINT64 first, UINT count) {
				const uint64_t unit = stride ? stride : format == DXGI_FORMAT_R32_TYPELESS ? 4 : ElementBytes(format);
				buffer = true;
				offset = first * unit;
				bytes = uint64_t(count) * unit;
			};
			std::string type;
			if (a_view.kind == Kind::Srv) {
				const auto& desc = *reinterpret_cast<const D3D12_SHADER_RESOURCE_VIEW_DESC*>(a_view.desc);
				type = "srv";
				if (desc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) elements(desc.Format, desc.Buffer.StructureByteStride, desc.Buffer.FirstElement, desc.Buffer.NumElements);
				if (desc.ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE) {
					if (a_asked) errors.push_back(std::format("descriptor {} is an acceleration structure, which is not dumped", a_slot));
					return;
				}
			} else if (a_view.kind == Kind::Uav) {
				const auto& desc = *reinterpret_cast<const D3D12_UNORDERED_ACCESS_VIEW_DESC*>(a_view.desc);
				type = "uav";
				if (desc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) elements(desc.Format, desc.Buffer.StructureByteStride, desc.Buffer.FirstElement, desc.Buffer.NumElements);
			} else if (a_view.kind == Kind::Cbv) {
				const auto& desc = *reinterpret_cast<const D3D12_CONSTANT_BUFFER_VIEW_DESC*>(a_view.desc);
				type = "cbv";
				buffer = true;
				if (resource) offset = desc.BufferLocation - resource->GetGPUVirtualAddress();
				bytes = desc.SizeInBytes;
			} else {
				return;
			}
			views.push_back(std::format("{{\"slot\": {}, \"type\": \"{}\", \"resource\": {}, \"depth\": {}, \"offset\": {}, \"bytes\": {}, \"raw\": {}}}", a_slot, type,
				resource ? Dx12CaptureId(resource) : "null", a_depth, offset, bytes, Dx12CaptureHex(a_view.desc, sizeof(a_view.desc))));
			if (!resource) return;
			const bool written = a_view.kind == Kind::Uav;
			if (!buffer) {
				AddTexture(resource, written, a_asked, false);
				return;
			}
			AddRange(resource, offset, bytes, written);
			if (bytes > request.scanBytes) {
				unscanned.push_back(std::format("{{\"slot\": {}, \"bytes\": {}}}", a_slot, bytes));
				return;
			}
			auto& ranges = buffers[resource].ranges;
			auto at = ranges.upper_bound(offset);
			if (at == ranges.begin()) return;
			--at;
			if (!at->second.before) {
				at->second.before = Afford(at->second.end - at->first) ? ReadRange(*resource, at->first, at->second.end - at->first) : nullptr;
				if (!at->second.before) return;
			}
			const auto& data = *at->second.before;
			const uint64_t first = offset > at->first ? offset - at->first : 0;
			for (uint64_t i = first; i + 4 <= data.size() && i < first + bytes; i += 4) {
				uint32_t word;
				std::memcpy(&word, data.data() + i, 4);
				if (word && word < capacity) a_found.push_back(word);
			}
		}

		void ReadSamplers() {
			const auto* heap = dev.descHeaps.get(pass.samplerHeap);
			if (!heap) return;
			samplerCapacity = heap->heap->GetDesc().NumDescriptors;
			std::lock_guard lock(dev.capture.mutex);
			for (UINT i = 0; i < samplerCapacity; ++i)
				if (const auto found = dev.capture.slots.find(heap->cpuStart.ptr + SIZE_T(i) * heap->inc); found != dev.capture.slots.end())
					samplers.push_back(std::format("{{\"slot\": {}, \"raw\": {}}}", i, Dx12CaptureHex(found->second.desc, sizeof(D3D12_SAMPLER_DESC))));
		}

		double Time() const {
			UINT64 frequency = 0;
			const uint64_t* mapped = nullptr;
			const D3D12_RANGE range{ 0, 16 }, none{};
			if (!pass.queries || FAILED(queue->GetTimestampFrequency(&frequency)) || !frequency) return 0.0;
			if (FAILED(pass.times->Map(0, &range, reinterpret_cast<void**>(const_cast<uint64_t**>(&mapped))))) return 0.0;
			const double ms = mapped[1] > mapped[0] ? double(mapped[1] - mapped[0]) * 1000.0 / double(frequency) : 0.0;
			pass.times->Unmap(0, &none);
			return ms;
		}

		static std::string Join(const std::vector<std::string>& a_lines) {
			std::string out;
			for (const auto& line : a_lines) out += (out.empty() ? "\n    " : ",\n    ") + line;
			return out;
		}

		std::string Shader(const std::vector<uint8_t>& a_code, const char* a_stage) {
			if (a_code.empty()) return "null";
			uint64_t hash = 1469598103934665603ull;
			for (const uint8_t byte : a_code) hash = (hash ^ byte) * 1099511628211ull;
			auto name = std::format("shaders/{:016x}.{}.dxil", hash, a_stage);
			shaders[name] = a_code;
			return "\"" + name + "\"";
		}

		std::string Manifest(std::vector<File>& a_files) {
			std::vector<std::string> resources;
			for (const auto& [resource, state] : buffers) {
				const auto desc = resource->GetDesc();
				D3D12_HEAP_PROPERTIES heap{};
				resource->GetHeapProperties(&heap, nullptr);
				std::string ranges;
				for (const auto& [start, range] : state.ranges) {
					if (!range.before) continue;
					const auto file = std::format("res/{:x}-{:x}", reinterpret_cast<uintptr_t>(resource), start);
					a_files.push_back({ file + ".bin", range.before });
					if (range.after) a_files.push_back({ file + ".after.bin", range.after });
					ranges += std::format("{}{{\"offset\": {}, \"bytes\": {}, \"file\": \"{}.bin\"{}}}", ranges.empty() ? "" : ", ", start, range.end - start, file,
						range.after ? std::format(", \"after\": \"{}.after.bin\"", file) : "");
				}
				resources.push_back(std::format("{{\"id\": {}, \"kind\": \"buffer\", \"name\": {}, \"bytes\": {}, \"flags\": {}, \"gpuVA\": \"{:#x}\", \"heapType\": {}, "
												"\"cpuPage\": {}, \"pool\": {}, \"written\": {}, \"parts\": [{}], \"ranges\": [{}]}}",
					Dx12CaptureId(resource), Dx12CaptureText(Dx12CaptureName(resource)), desc.Width, static_cast<uint32_t>(desc.Flags), resource->GetGPUVirtualAddress(),
					static_cast<int>(heap.Type), static_cast<int>(heap.CPUPageProperty), static_cast<int>(heap.MemoryPoolPreference), state.written, Parts(resource, state), ranges));
			}
			for (const auto& [resource, state] : textures) {
				const auto desc = resource->GetDesc();
				const auto file = std::format("res/{:x}", reinterpret_cast<uintptr_t>(resource));
				if (state.before) a_files.push_back({ file + ".bin", state.before });
				if (state.after) a_files.push_back({ file + ".after.bin", state.after });
				if (!state.skipped.empty() && state.asked)
					errors.push_back(std::format("texture {} '{}' has no contents: {}", Dx12CaptureId(resource), Dx12CaptureName(resource), state.skipped));
				std::string layouts, castable;
				for (const auto layout : state.start) layouts += std::format("{}{}", layouts.empty() ? "" : ", ", static_cast<int>(layout));
				for (const auto format : state.castable) castable += std::format("{}{}", castable.empty() ? "" : ", ", static_cast<int>(format));
				resources.push_back(std::format("{{\"id\": {}, \"kind\": \"texture\", \"name\": {}, \"dimension\": {}, \"format\": {}, \"width\": {}, \"height\": {}, "
												"\"depthOrArraySize\": {}, \"mips\": {}, \"samples\": {}, \"flags\": {}, \"written\": {}, \"layouts\": [{}], \"castable\": [{}], "
												"\"file\": {}, \"after\": {}, \"skipped\": {}}}",
					Dx12CaptureId(resource), Dx12CaptureText(Dx12CaptureName(resource)), static_cast<int>(desc.Dimension), static_cast<int>(desc.Format), desc.Width, desc.Height,
					desc.DepthOrArraySize, desc.MipLevels, desc.SampleDesc.Count, static_cast<uint32_t>(desc.Flags), state.written, layouts, castable,
					state.before ? "\"" + file + ".bin\"" : "null", state.after ? "\"" + file + ".after.bin\"" : "null", Dx12CaptureText(state.skipped)));
			}

			std::vector<std::string> layouts, signatures, pipelines, failures;
			for (const auto& [root, layout] : pass.layouts) AddLayout(root, &layout, layouts);
			{
				std::lock_guard lock(dev.capture.mutex);
				for (const auto& [signature, stride] : pass.signatures) {
					std::string args;
					for (const auto& arg : dev.capture.commandSignatures[signature])
						args += std::format("{}{}", args.empty() ? "" : ", ", Dx12CaptureHex(&arg, sizeof(arg)));
					signatures.push_back(std::format("{{\"id\": {}, \"stride\": {}, \"args\": [{}]}}", Dx12CaptureId(signature), stride, args));
				}
			}
			for (const auto& [pso, handle] : pass.pipelines) {
				std::shared_ptr<const rhi::dx12::PipelineCaptureInfo> info;
				{
					std::lock_guard lock(dev.capture.mutex);
					if (const auto found = dev.capture.pipelines.find((uint64_t(handle.generation) << 32) | handle.index); found != dev.capture.pipelines.end()) info = found->second;
				}
				if (!info || info->otherStages) {
					errors.push_back(std::format("pipeline '{}' {}", Dx12CaptureName(pso), info ? "has stages that are not dumped" : "was not recorded"));
					continue;
				}
				AddLayout(static_cast<ID3D12RootSignature*>(info->rootSignature), nullptr, layouts);
				std::string formats;
				for (const auto format : info->rtvFormats) formats += std::format("{}{}", formats.empty() ? "" : ", ", format);
				std::string inputs;
				for (const auto& input : info->inputs)
					inputs += std::format("{}[{}, {}, {}, {}, {}, {}, {}]", inputs.empty() ? "" : ", ", Dx12CaptureText(input.semantic), input.index, input.format, input.slot,
						input.offset, input.perInstance, input.stepRate);
				pipelines.push_back(std::format("{{\"id\": {}, \"name\": {}, \"layout\": {}, \"cs\": {}, \"vs\": {}, \"ps\": {}, \"rasterizer\": {}, \"depthStencil\": {}, "
												"\"blend\": {}, \"rtvCount\": {}, \"rtvFormats\": [{}], \"dsvFormat\": {}, \"sampleCount\": {}, \"sampleQuality\": {}, "
												"\"sampleMask\": {}, \"topologyType\": {}, \"inputs\": [{}]}}",
					Dx12CaptureId(pso), Dx12CaptureText(Dx12CaptureName(pso)), Dx12CaptureId(info->rootSignature), Shader(info->cs, "cs"), Shader(info->vs, "vs"),
					Shader(info->ps, "ps"), Dx12CaptureHex(info->rasterizer, sizeof(D3D12_RASTERIZER_DESC)), Dx12CaptureHex(info->depthStencil, sizeof(D3D12_DEPTH_STENCIL_DESC)),
					Dx12CaptureHex(info->blend, sizeof(D3D12_BLEND_DESC)), info->rtvCount, formats, info->dsvFormat, info->sampleCount, info->sampleQuality, info->sampleMask,
					info->topologyType, inputs));
			}
			for (const auto& error : errors) failures.push_back(Dx12CaptureText(error));
			std::string times;
			for (const double ms : pass.samples) times += std::format("{}{:.6f}", times.empty() ? "" : ", ", ms);
			DXGI_ADAPTER_DESC3 adapter{};
			std::string adapterName;
			if (dev.adapter && SUCCEEDED(dev.adapter->GetDesc3(&adapter)))
				for (const wchar_t* c = adapter.Description; *c; ++c) adapterName += *c < 128 ? static_cast<char>(*c) : '?';
			return std::format(
				"{{\n  \"version\": 2,\n  \"pass\": {},\n  \"adapter\": {},\n  \"queue\": \"{}\",\n  \"game\": {{\"captureMs\": {:.6f}, \"frameMs\": [{}]}},\n"
				"  \"heaps\": {{\"resourceSlots\": {}, \"samplerSlots\": {}, \"resourceIncrement\": {}}},\n  \"errors\": [{}],\n  \"unscanned\": [{}],\n"
				"  \"commands\": [{}],\n  \"pipelines\": [{}],\n  \"layouts\": [{}],\n  \"signatures\": [{}],\n  \"views\": [{}],\n  \"samplers\": [{}],\n  \"resources\": [{}]\n}}\n",
				Dx12CaptureText(pass.name), Dx12CaptureText(adapterName), type == D3D12_COMMAND_LIST_TYPE_COMPUTE ? "compute" : "graphics", captureMs, times, capacity,
				samplerCapacity, dev.pNativeDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV), Join(failures), Join(unscanned), Join(pass.commands),
				Join(pipelines), Join(layouts), Join(signatures), Join(views), Join(samplers), Join(resources));
		}

		// The buffers packed into a shared one, by the ranges the dump holds.
		std::string Parts(ID3D12Resource* a_buffer, const BufferState& a_state) {
			std::string parts;
			std::shared_lock lock(dev.resources.mutex);
			for (const auto& slot : dev.resources.slots) {
				if (!slot.alive || !slot.obj.packed || slot.obj.res.Get() != a_buffer) continue;
				const uint64_t start = slot.obj.buf.offset, end = start + slot.obj.buf.size;
				if (std::ranges::none_of(a_state.ranges, [&](const auto& r) { return r.first < end && r.second.end > start; })) continue;
				parts += std::format("{}{{\"name\": {}, \"offset\": {}, \"bytes\": {}}}", parts.empty() ? "" : ", ", Dx12CaptureText(slot.obj.name), start, end - start);
			}
			return parts;
		}

		void AddLayout(ID3D12RootSignature* a_root, const Dx12PipelineLayout* a_layout, std::vector<std::string>& a_out) {
			if (!a_root || !layoutsWritten.insert(a_root).second) return;
			std::string blob;
			{
				std::lock_guard lock(dev.capture.mutex);
				const auto found = dev.capture.rootSignatures.find(a_root);
				if (found == dev.capture.rootSignatures.end()) {
					errors.push_back("a root signature was not recorded");
					return;
				}
				blob = Dx12CaptureHex(found->second.data(), found->second.size());
			}
			std::string params, tables;
			if (a_layout) {
				for (const auto& p : a_layout->rcParams)
					params += std::format("{}{{\"root\": {}, \"set\": {}, \"binding\": {}, \"words\": {}, \"buffer\": {}}}", params.empty() ? "" : ", ", p.rootIndex, p.set, p.binding,
						p.num32, p.type != PushConstantRangeType::RootConstants32);
				for (const auto& t : a_layout->pushIndexTables)
					tables += std::format("{}{{\"root\": {}, \"pushRoot\": {}, \"word\": {}, \"slotOffset\": {}, \"count\": {}}}", tables.empty() ? "" : ", ", t.rootIndex,
						t.pushRootIndex, t.dword, t.slotOffset, t.count);
			}
			a_out.push_back(std::format("{{\"id\": {}, \"params\": [{}], \"tables\": [{}], \"blob\": {}}}", Dx12CaptureId(a_root), params, tables, blob));
		}

		Dx12Device& dev;
		ID3D12CommandQueue* queue;
		Dx12PassRecorder& pass;
		std::vector<std::string> errors;  // the recording's and this dump's
		rhi::dx12::PassCaptureRequest request;
		std::filesystem::path folder;
		D3D12_COMMAND_LIST_TYPE type{};
		bool ok = false, failed = false;
		Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
		Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList10> list;
		Microsoft::WRL::ComPtr<ID3D12Fence> fence;
		uint64_t fenceValue = 0;
		Microsoft::WRL::ComPtr<ID3D12Resource> readback;
		uint64_t readbackBytes = 0, taken = 0;
		std::chrono::steady_clock::time_point started;
		double captureMs = 0.0;
		std::map<ID3D12Resource*, BufferState> buffers;
		std::map<ID3D12Resource*, TextureState> textures;
		std::vector<std::pair<uint64_t, uint64_t>> addresses;  // of indirect arguments
		std::vector<std::string> views, samplers, unscanned;
		std::map<std::string, std::vector<uint8_t>> shaders;
		std::unordered_set<ID3D12RootSignature*> layoutsWritten;
		UINT capacity = 0, samplerCapacity = 0;
	};

	// ---- Submission ----

	/** @brief The layouts the barriers of a list's piece leave its textures in. */
	static void Dx12ApplyLayouts(Dx12Device& a_device, const Dx12ListPieces& a_pieces, uint32_t a_piece) {
		std::lock_guard lock(a_device.capture.mutex);
		for (const auto& note : a_pieces.layouts) {
			if (note.piece != a_piece) continue;
			auto found = a_device.capture.textures.find(note.resource);
			if (found == a_device.capture.textures.end()) continue;
			auto& layouts = found->second.layouts;
			const auto& range = note.range;
			if (range.NumMipLevels == 0) {
				if (range.IndexOrFirstMipLevel == UINT_MAX) std::ranges::fill(layouts, note.layout);
				else if (range.IndexOrFirstMipLevel < layouts.size()) layouts[range.IndexOrFirstMipLevel] = note.layout;
				continue;
			}
			const auto desc = note.resource->GetDesc();
			const UINT slices = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : desc.DepthOrArraySize;
			for (UINT plane = range.FirstPlane; plane < range.FirstPlane + range.NumPlanes; ++plane)
				for (UINT slice = range.FirstArraySlice; slice < range.FirstArraySlice + range.NumArraySlices; ++slice)
					for (UINT mip = range.IndexOrFirstMipLevel; mip < range.IndexOrFirstMipLevel + range.NumMipLevels; ++mip)
						if (const size_t index = mip + size_t(desc.MipLevels) * (slice + size_t(slices) * plane); index < layouts.size()) layouts[index] = note.layout;
		}
	}

	/** @brief Submits lists that hold captured passes, piece by piece, and dumps the armed ones. False when none does: the caller submits. */
	static bool Dx12SubmitPieces(Dx12Device* a_device, Dx12QueueState& a_queue, Span<CommandList> a_lists) noexcept {
		auto& tables = a_device->capture;
		if (!tables.enabled.load(std::memory_order_relaxed)) return false;
		const bool split = std::ranges::any_of(a_lists, [](const CommandList& l) {
			const auto* list = dx12_detail::CL(&l);
			return list->pieces && !list->pieces->pieces.empty();
		});
		if (!split) {
			for (const auto& l : a_lists)
				if (const auto* list = dx12_detail::CL(&l); list->pieces) Dx12ApplyLayouts(*a_device, *list->pieces, 0);
			return false;
		}
		const auto run = [&](ID3D12CommandList* a_list) { a_queue.pNativeQueue->ExecuteCommandLists(1, &a_list); };
		for (const auto& l : a_lists) {
			auto* list = dx12_detail::CL(&l);
			if (!list->pieces) {
				run(list->cl.Get());
				continue;
			}
			auto& pieces = list->pieces->pieces;
			for (uint32_t i = 0; i < pieces.size(); ++i) {
				std::optional<Dx12PassDump> dump;
				if (auto* pass = pieces[i].pass.get()) {
					// The time of its run before this one; the first one has none.
					if (UINT64 frequency = 0; pass->queries && SUCCEEDED(a_queue.pNativeQueue->GetTimestampFrequency(&frequency))) {
						const uint64_t* mapped = nullptr;
						if (SUCCEEDED(pass->times->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint64_t**>(&mapped))))) {
							if (mapped[1] > mapped[0]) pass->samples.push_back(double(mapped[1] - mapped[0]) * 1000.0 / double(frequency));
							if (pass->samples.size() > 128) pass->samples.erase(pass->samples.begin(), pass->samples.begin() + 64);
							pass->times->Unmap(0, nullptr);
						}
					}
					if (tables.armed.load(std::memory_order_acquire)) {
						bool asked = false;
						{
							std::lock_guard lock(tables.mutex);
							asked = Dx12PassAsked(tables.request.passes, pass->name) && std::ranges::find(tables.done, pass->name) == tables.done.end();
						}
						if (asked) {
							dump.emplace(*a_device, a_queue, *pass);
							if (!dump->Before()) {
								if (dump->Failed()) tables.armed.store(false, std::memory_order_release);
								dump.reset();
							}
						}
					}
				}
				run(pieces[i].cl.Get());
				Dx12ApplyLayouts(*a_device, *list->pieces, i);
				if (dump) {
					dump->After();
					std::lock_guard lock(tables.mutex);
					tables.done.push_back(pieces[i].pass->name);
				}
			}
			run(list->cl.Get());
			Dx12ApplyLayouts(*a_device, *list->pieces, static_cast<uint32_t>(pieces.size()));
		}
		return true;
	}

#else

	static void Dx12CaptureRootSignature(Dx12Device*, ID3D12RootSignature*, ID3DBlob*) noexcept {}
	static void Dx12CaptureCommandSignature(Dx12Device*, ID3D12CommandSignature*, const std::vector<D3D12_INDIRECT_ARGUMENT_DESC>&) noexcept {}
	static void Dx12CaptureTexture(Dx12Device*, ID3D12Resource*, D3D12_BARRIER_LAYOUT, const std::vector<DXGI_FORMAT>&) noexcept {}
	static void Dx12CaptureHeaps(Dx12CommandList*, ID3D12DescriptorHeap* const (&)[2], DescriptorHeapHandle, const std::optional<DescriptorHeapHandle>&) noexcept {}
	static void Dx12CaptureBarriers(Dx12CommandList*, const std::vector<D3D12_TEXTURE_BARRIER>&, const std::vector<D3D12_TEXTURE_BARRIER>&,
		const std::vector<D3D12_BUFFER_BARRIER>&, const std::vector<D3D12_GLOBAL_BARRIER>&) noexcept {}
	static void Dx12DropPieces(Dx12CommandList&) noexcept {}
	static bool Dx12SubmitPieces(Dx12Device*, Dx12QueueState&, Span<CommandList>) noexcept { return false; }

#endif
