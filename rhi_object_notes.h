#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <new>
#include <type_traits>

#include "rhi.h"

// What each object was made with, by its handle, for a tool that finds the handle in a log: descriptor slots, resources, pipelines,
// command signatures, timelines and acceleration structures. Kept from the calls that make them, on every backend, and the same on each.
//
// A write takes no lock and never waits. A reader on any thread gets one whole value or none. The tables are the process's: with two devices,
// the one that made an object last has its handle. rhi.h includes this header.
namespace rhi::notes {
	// Values by index, in chunks made on the first write. An entry has one writer at a time: the thread that makes or names the object.
	template <class T, uint32_t ChunkBits = 10, uint32_t ChunkCount = 4096>
	class Table {
		static_assert(std::is_trivially_copyable_v<T> && sizeof(T) % 4 == 0 && alignof(T) <= 8);
		static constexpr uint32_t kWords = sizeof(T) / 4;
		struct Entry {
			std::atomic<uint32_t> version{ 0 };  // odd while it is written, 0 before the first write
			uint32_t words[kWords]{};
		};
		struct Chunk {
			Entry entries[1u << ChunkBits];
		};

	public:
		constexpr Table() noexcept = default;
		~Table() {
			for (auto& chunk : m_chunks) delete chunk.load(std::memory_order_relaxed);
		}
		Table(const Table&) = delete;
		Table& operator=(const Table&) = delete;

		// Changes the entry's value: a_change gets the last one, zeroes before the first.
		template <class F>
		void Write(uint32_t a_index, F&& a_change) noexcept {
			Entry* const entry = Make(a_index);
			if (!entry) return;
			uint32_t version = entry->version.load(std::memory_order_relaxed);
			// Written by another thread at this moment: two makers of one handle, which only a second device has.
			if ((version & 1) || !entry->version.compare_exchange_strong(version, version + 1, std::memory_order_acquire)) return;
			std::atomic_thread_fence(std::memory_order_release);
			T value{};
			if (version) std::memcpy(static_cast<void*>(&value), entry->words, sizeof(T));
			a_change(value);
			uint32_t words[kWords];
			std::memcpy(words, static_cast<const void*>(&value), sizeof(T));
			for (uint32_t i = 0; i < kWords; ++i) std::atomic_ref(entry->words[i]).store(words[i], std::memory_order_relaxed);
			entry->version.store(version + 2, std::memory_order_release);
		}
		// False when nothing was written there, or it is being written now.
		bool Read(uint32_t a_index, T& a_out) const noexcept {
			const uint32_t chunk = a_index >> ChunkBits;
			if (chunk >= ChunkCount) return false;
			const Chunk* const entries = m_chunks[chunk].load(std::memory_order_acquire);
			if (!entries) return false;
			const Entry& entry = entries->entries[a_index & ((1u << ChunkBits) - 1)];
			for (int attempt = 0; attempt < 8; ++attempt) {
				const uint32_t version = entry.version.load(std::memory_order_acquire);
				if (!version) return false;
				if (version & 1) continue;
				uint32_t words[kWords];
				for (uint32_t i = 0; i < kWords; ++i) words[i] = std::atomic_ref(const_cast<uint32_t&>(entry.words[i])).load(std::memory_order_relaxed);
				std::atomic_thread_fence(std::memory_order_acquire);
				if (entry.version.load(std::memory_order_relaxed) != version) continue;
				std::memcpy(static_cast<void*>(&a_out), words, sizeof(T));
				return true;
			}
			return false;
		}
		// Every entry written so far.
		template <class F>
		void Visit(F&& a_visit) const {
			for (uint32_t chunk = 0; chunk < ChunkCount; ++chunk) {
				if (!m_chunks[chunk].load(std::memory_order_acquire)) continue;
				for (uint32_t i = 0; i < (1u << ChunkBits); ++i) {
					T value;
					const uint32_t index = (chunk << ChunkBits) | i;
					if (Read(index, value)) a_visit(index, value);
				}
			}
		}
		uint64_t Bytes() const noexcept {
			uint64_t bytes = 0;
			for (const auto& chunk : m_chunks) bytes += chunk.load(std::memory_order_relaxed) ? sizeof(Chunk) : 0;
			return bytes;
		}

	private:
		Entry* Make(uint32_t a_index) noexcept {
			const uint32_t index = a_index >> ChunkBits;
			if (index >= ChunkCount) return nullptr;
			Chunk* chunk = m_chunks[index].load(std::memory_order_acquire);
			if (!chunk) {
				auto* const made = new (std::nothrow) Chunk();
				if (!made) return nullptr;
				if (m_chunks[index].compare_exchange_strong(chunk, made, std::memory_order_acq_rel, std::memory_order_acquire)) chunk = made;
				else delete made;
			}
			return &chunk->entries[a_index & ((1u << ChunkBits) - 1)];
		}
		std::array<std::atomic<Chunk*>, ChunkCount> m_chunks{};
	};

	enum class ViewType : uint8_t { None, Srv, Uav, Cbv, Sampler, Rtv, Dsv };
	inline const char* ViewTypeName(ViewType a_type) noexcept {
		constexpr const char* kNames[]{ "none", "srv", "uav", "cbv", "sampler", "rtv", "dsv" };
		return kNames[static_cast<size_t>(a_type)];
	}

	// A descriptor slot's last view.
	struct ViewNote {
		uint32_t heapGeneration = 0;
		uint32_t serial = 0;  // the write's number (Serial), which orders it against a moment
		ViewType type = ViewType::None;
		uint8_t dimension = 0;  // SrvDim, UavDim, RtvDim or DsvDim
		uint8_t bufferKind = 0;  // BufferViewKind, for a buffer's view
		uint8_t plane = 0;
		uint32_t format = 0;  // Format; 0: the resource's
		uint32_t resourceIndex = 0xFFFFFFFFu, resourceGeneration = 0;
		// A texture's view: first mip, mips, first layer (or slice), layers; 0 mips or layers: all from the first. A buffer's: the first element
		// (low and high word; a byte offset for a constant buffer), the elements (or bytes) and the structure's stride.
		uint32_t a = 0, b = 0, c = 0, d = 0;
		ResourceHandle Resource() const noexcept { return { resourceIndex, resourceGeneration }; }
		uint64_t First() const noexcept { return a | (uint64_t{ b } << 32); }
	};

	struct ResourceNote {
		uint32_t generation = 0;
		uint8_t type = 0;  // ResourceType
		uint8_t heapType = 0;  // HeapType
		uint8_t lifetime = 0;  // ContentLifetime
		uint8_t gone = 0;  // destroyed
		uint32_t format = 0, width = 0, height = 0;
		uint16_t depthOrLayers = 1, mips = 1;
		uint32_t samples = 1;
		uint32_t heapIndex = 0xFFFFFFFFu, heapGeneration = 0;  // a placed resource's heap
		uint32_t bytesLow = 0, bytesHigh = 0;  // a buffer's
		uint32_t offsetLow = 0, offsetHigh = 0;  // in the heap
		uint32_t imported = 0;  // another API made it, or a swapchain
		char name[76]{};
		uint64_t Bytes() const noexcept { return bytesLow | (uint64_t{ bytesHigh } << 32); }
		uint64_t Offset() const noexcept { return offsetLow | (uint64_t{ offsetHigh } << 32); }
	};

	struct PipelineNote {
		static constexpr uint32_t kStages = 5;
		struct Stage {
			uint32_t stage = 0;  // ShaderStage
			uint32_t bytes = 0;
			uint32_t hashLow = 0, hashHigh = 0;  // ModuleHash of its bytecode
			uint64_t Hash() const noexcept { return hashLow | (uint64_t{ hashHigh } << 32); }
		};
		uint32_t generation = 0;
		uint32_t layoutIndex = 0xFFFFFFFFu, layoutGeneration = 0;
		uint32_t flags = 0;
		uint32_t stageCount = 0;
		Stage stages[kStages]{};
		uint32_t states = 0;  // a bit per PsoSubobj it was given
		RasterState raster{};
		DepthStencilState depth{};
		BlendState blend{};
		RenderTargets targets{};
		uint32_t depthFormat = 0;
		uint32_t samples = 1;
		uint32_t topology = 0;
		char name[84]{};
	};

	struct SignatureNote {
		uint32_t generation = 0;
		uint32_t stride = 0;
		uint32_t count = 0;
		uint8_t kinds[12]{};  // IndirectArgKind
	};
	struct TimelineNote {
		uint32_t generation = 0;
		char name[44]{};
	};
	struct AccelerationStructureNote {
		uint32_t generation = 0;
		uint32_t type = 0;
		uint32_t storageIndex = 0xFFFFFFFFu, storageGeneration = 0;
		uint32_t offsetLow = 0, offsetHigh = 0, bytesLow = 0, bytesHigh = 0;
	};

	// FNV-1a of a shader's bytecode.
	inline uint64_t ModuleHash(const void* a_data, size_t a_bytes) noexcept {
		uint64_t hash = 14695981039346656037ull;
		const auto* const bytes = static_cast<const uint8_t*>(a_data);
		for (size_t i = 0; i < a_bytes; ++i) {
			hash ^= bytes[i];
			hash *= 1099511628211ull;
		}
		return hash;
	}

	struct Objects {
		static constexpr uint32_t kHeaps = 64;
		std::array<Table<ViewNote, 10, 1024>, kHeaps> views;  // by descriptor heap, then slot
		Table<ResourceNote> resources;
		Table<PipelineNote, 6> pipelines;
		Table<SignatureNote, 5, 1024> signatures;
		Table<TimelineNote, 5, 1024> timelines;
		Table<AccelerationStructureNote> accelerationStructures;
		std::atomic<uint32_t> viewSerial{ 0 };
	};
	// Never destroyed: threads may make and drop objects past static destruction.
	inline Objects& All() noexcept {
		static auto* const objects = new Objects();
		return *objects;
	}
	// The number of the last view written. A view with a larger number was written after this call.
	inline uint32_t ViewSerial() noexcept { return All().viewSerial.load(std::memory_order_acquire); }

	namespace detail {
		template <size_t N>
		void Name(char (&a_to)[N], const char* a_from) noexcept {
			std::memset(a_to, 0, N);
			if (a_from) std::memcpy(a_to, a_from, (std::min)(std::strlen(a_from), N - 1));
		}
		inline void View(DescriptorSlot a_slot, ViewNote a_view) noexcept {
			auto& all = All();
			if (a_slot.heap.index >= Objects::kHeaps) return;
			a_view.heapGeneration = a_slot.heap.generation;
			a_view.serial = all.viewSerial.fetch_add(1, std::memory_order_acq_rel) + 1;
			all.views[a_slot.heap.index].Write(a_slot.index, [&](ViewNote& a_note) { a_note = a_view; });
		}
		inline ViewNote Typed(ViewType a_type, uint32_t a_dimension, Format a_format, ResourceHandle a_resource) noexcept {
			ViewNote view;
			view.type = a_type;
			view.dimension = static_cast<uint8_t>(a_dimension);
			view.format = static_cast<uint32_t>(a_format);
			view.resourceIndex = a_resource.index;
			view.resourceGeneration = a_resource.generation;
			return view;
		}
		template <class B>
		void Buffer(ViewNote& a_view, const B& a_buffer) noexcept {
			a_view.bufferKind = static_cast<uint8_t>(a_buffer.kind);
			a_view.a = static_cast<uint32_t>(a_buffer.firstElement);
			a_view.b = static_cast<uint32_t>(a_buffer.firstElement >> 32);
			a_view.c = a_buffer.numElements;
			a_view.d = a_buffer.structureByteStride;
		}
		inline void Range(ViewNote& a_view, const TextureSubresourceRange& a_range) noexcept {
			a_view.a = a_range.baseMip;
			a_view.b = a_range.mipCount;
			a_view.c = a_range.baseLayer;
			a_view.d = a_range.layerCount;
			a_view.plane = static_cast<uint8_t>(a_range.basePlane);
		}
	}

	inline void NoteView(DescriptorSlot a_slot, ResourceHandle a_resource, const SrvDesc& a_desc) noexcept {
		auto view = detail::Typed(ViewType::Srv, static_cast<uint32_t>(a_desc.dimension), a_desc.formatOverride, a_resource);
		const auto set = [&](uint32_t a_mip, uint32_t a_mips, uint32_t a_layer, uint32_t a_layers, uint32_t a_plane = 0) {
			view.a = a_mip;
			view.b = a_mips;
			view.c = a_layer;
			view.d = a_layers;
			view.plane = static_cast<uint8_t>(a_plane);
		};
		switch (a_desc.dimension) {
		case SrvDim::Buffer: detail::Buffer(view, a_desc.buffer); break;
		case SrvDim::Texture1D: set(a_desc.tex1D.mostDetailedMip, a_desc.tex1D.mipLevels, 0, 1); break;
		case SrvDim::Texture1DArray:
			set(a_desc.tex1DArray.mostDetailedMip, a_desc.tex1DArray.mipLevels, a_desc.tex1DArray.firstArraySlice, a_desc.tex1DArray.arraySize);
			break;
		case SrvDim::Texture2D: set(a_desc.tex2D.mostDetailedMip, a_desc.tex2D.mipLevels, 0, 1, a_desc.tex2D.planeSlice); break;
		case SrvDim::Texture2DArray:
			set(a_desc.tex2DArray.mostDetailedMip, a_desc.tex2DArray.mipLevels, a_desc.tex2DArray.firstArraySlice, a_desc.tex2DArray.arraySize, a_desc.tex2DArray.planeSlice);
			break;
		case SrvDim::Texture2DMSArray: set(0, 1, a_desc.tex2DMSArray.firstArraySlice, a_desc.tex2DMSArray.arraySize); break;
		case SrvDim::Texture3D: set(a_desc.tex3D.mostDetailedMip, a_desc.tex3D.mipLevels, 0, 0); break;
		case SrvDim::TextureCube: set(a_desc.cube.mostDetailedMip, a_desc.cube.mipLevels, 0, 6); break;
		case SrvDim::TextureCubeArray:
			set(a_desc.cubeArray.mostDetailedMip, a_desc.cubeArray.mipLevels, a_desc.cubeArray.first2DArrayFace, a_desc.cubeArray.numCubes * 6);
			break;
		default: break;
		}
		detail::View(a_slot, view);
	}
	inline void NoteView(DescriptorSlot a_slot, ResourceHandle a_resource, const UavDesc& a_desc) noexcept {
		auto view = detail::Typed(ViewType::Uav, static_cast<uint32_t>(a_desc.dimension), a_desc.formatOverride, a_resource);
		const auto set = [&](uint32_t a_mip, uint32_t a_layer, uint32_t a_layers, uint32_t a_plane = 0) {
			view.a = a_mip;
			view.b = 1;
			view.c = a_layer;
			view.d = a_layers;
			view.plane = static_cast<uint8_t>(a_plane);
		};
		switch (a_desc.dimension) {
		case UavDim::Buffer: detail::Buffer(view, a_desc.buffer); break;
		case UavDim::Texture1D: set(a_desc.texture1D.mipSlice, 0, 1); break;
		case UavDim::Texture1DArray: set(a_desc.texture1DArray.mipSlice, a_desc.texture1DArray.firstArraySlice, a_desc.texture1DArray.arraySize); break;
		case UavDim::Texture2D: set(a_desc.texture2D.mipSlice, 0, 1, a_desc.texture2D.planeSlice); break;
		case UavDim::Texture2DArray:
			set(a_desc.texture2DArray.mipSlice, a_desc.texture2DArray.firstArraySlice, a_desc.texture2DArray.arraySize, a_desc.texture2DArray.planeSlice);
			break;
		case UavDim::Texture2DMSArray: set(0, a_desc.texture2DMSArray.firstArraySlice, a_desc.texture2DMSArray.arraySize); break;
		case UavDim::Texture3D: set(a_desc.texture3D.mipSlice, a_desc.texture3D.firstWSlice, a_desc.texture3D.wSize); break;
		default: break;
		}
		detail::View(a_slot, view);
	}
	inline void NoteView(DescriptorSlot a_slot, ResourceHandle a_resource, const CbvDesc& a_desc) noexcept {
		auto view = detail::Typed(ViewType::Cbv, 0, Format::Unknown, a_resource);
		view.a = static_cast<uint32_t>(a_desc.byteOffset);
		view.b = static_cast<uint32_t>(a_desc.byteOffset >> 32);
		view.c = a_desc.byteSize;
		detail::View(a_slot, view);
	}
	inline void NoteView(DescriptorSlot a_slot, ResourceHandle a_resource, const RtvDesc& a_desc) noexcept {
		auto view = detail::Typed(ViewType::Rtv, static_cast<uint32_t>(a_desc.dimension), a_desc.formatOverride, a_resource);
		detail::Range(view, a_desc.range);
		detail::View(a_slot, view);
	}
	inline void NoteView(DescriptorSlot a_slot, ResourceHandle a_resource, const DsvDesc& a_desc) noexcept {
		auto view = detail::Typed(ViewType::Dsv, static_cast<uint32_t>(a_desc.dimension), a_desc.formatOverride, a_resource);
		detail::Range(view, a_desc.range);
		detail::View(a_slot, view);
	}
	inline void NoteSampler(DescriptorSlot a_slot) noexcept { detail::View(a_slot, detail::Typed(ViewType::Sampler, 0, Format::Unknown, {})); }
	// A buffer's view ref pair (rhi_shader_abi.h): raw views of the whole buffer at a_slot and the slot after it. The backends tell it.
	inline void NoteBufferViewRef(DescriptorSlot a_slot, ResourceHandle a_buffer) noexcept {
		ViewNote view = detail::Typed(ViewType::Srv, static_cast<uint32_t>(SrvDim::Buffer), Format::Unknown, a_buffer);
		detail::View(a_slot, view);
		view.type = ViewType::Uav;
		view.dimension = static_cast<uint8_t>(UavDim::Buffer);
		++a_slot.index;
		detail::View(a_slot, view);
	}

	inline void NoteResource(ResourceHandle a_handle, const ResourceDesc& a_desc, HeapHandle a_heap = {}, uint64_t a_offset = 0) noexcept {
		All().resources.Write(a_handle.index, [&](ResourceNote& a_note) {
			a_note = {};
			a_note.generation = a_handle.generation;
			a_note.type = static_cast<uint8_t>(a_desc.type);
			a_note.heapType = static_cast<uint8_t>(a_desc.heapType);
			a_note.lifetime = static_cast<uint8_t>(a_desc.contentLifetime);
			if (a_desc.type == ResourceType::Buffer) {
				a_note.bytesLow = static_cast<uint32_t>(a_desc.buffer.sizeBytes);
				a_note.bytesHigh = static_cast<uint32_t>(a_desc.buffer.sizeBytes >> 32);
			} else {
				a_note.format = static_cast<uint32_t>(a_desc.texture.format);
				a_note.width = a_desc.texture.width;
				a_note.height = a_desc.texture.height;
				a_note.depthOrLayers = a_desc.texture.depthOrLayers;
				a_note.mips = a_desc.texture.mipLevels;
				a_note.samples = a_desc.texture.sampleCount;
			}
			if (a_heap.valid()) {
				a_note.heapIndex = a_heap.index;
				a_note.heapGeneration = a_heap.generation;
				a_note.offsetLow = static_cast<uint32_t>(a_offset);
				a_note.offsetHigh = static_cast<uint32_t>(a_offset >> 32);
			}
			detail::Name(a_note.name, a_desc.debugName);
		});
	}
	// A texture or buffer the backend took over: a swapchain's image, or one another API made.
	inline void NoteImported(ResourceHandle a_handle, ResourceType a_type, Format a_format, uint32_t a_width, uint32_t a_height, uint32_t a_depthOrLayers,
		uint32_t a_mips, uint64_t a_bytes, const char* a_name) noexcept {
		All().resources.Write(a_handle.index, [&](ResourceNote& a_note) {
			a_note = {};
			a_note.generation = a_handle.generation;
			a_note.type = static_cast<uint8_t>(a_type);
			a_note.format = static_cast<uint32_t>(a_format);
			a_note.width = a_width;
			a_note.height = a_height;
			a_note.depthOrLayers = static_cast<uint16_t>(a_depthOrLayers);
			a_note.mips = static_cast<uint16_t>(a_mips);
			a_note.bytesLow = static_cast<uint32_t>(a_bytes);
			a_note.bytesHigh = static_cast<uint32_t>(a_bytes >> 32);
			a_note.imported = 1;
			detail::Name(a_note.name, a_name);
		});
	}
	inline void NoteName(ResourceHandle a_handle, const char* a_name) noexcept {
		if (!a_handle.valid()) return;
		All().resources.Write(a_handle.index, [&](ResourceNote& a_note) {
			if (a_note.generation == a_handle.generation) detail::Name(a_note.name, a_name);
		});
	}
	inline void NoteGone(ResourceHandle a_handle) noexcept {
		if (!a_handle.valid()) return;
		All().resources.Write(a_handle.index, [&](ResourceNote& a_note) {
			if (a_note.generation == a_handle.generation) a_note.gone = 1;
		});
	}

	inline void NotePipeline(PipelineHandle a_handle, const PipelineStreamItem* a_items, uint32_t a_count) noexcept {
		if (!a_handle.valid()) return;
		All().pipelines.Write(a_handle.index, [&](PipelineNote& a_note) {
			a_note = {};
			a_note.generation = a_handle.generation;
			for (uint32_t i = 0; i < a_count; ++i) {
				const void* const data = a_items[i].data;
				if (!data) continue;
				a_note.states |= 1u << static_cast<uint32_t>(a_items[i].type);
				switch (a_items[i].type) {
				case PsoSubobj::Layout: {
					const auto layout = static_cast<const SubobjLayout*>(data)->layout;
					a_note.layoutIndex = layout.index;
					a_note.layoutGeneration = layout.generation;
					break;
				}
				case PsoSubobj::Shader: {
					const auto& shader = *static_cast<const SubobjShader*>(data);
					if (a_note.stageCount == PipelineNote::kStages || !shader.bytecode.data) break;
					auto& stage = a_note.stages[a_note.stageCount++];
					const uint64_t hash = ModuleHash(shader.bytecode.data, shader.bytecode.size);
					stage = { static_cast<uint32_t>(shader.stage), shader.bytecode.size, static_cast<uint32_t>(hash), static_cast<uint32_t>(hash >> 32) };
					break;
				}
				case PsoSubobj::Rasterizer: a_note.raster = static_cast<const SubobjRaster*>(data)->rs; break;
				case PsoSubobj::Blend: a_note.blend = static_cast<const SubobjBlend*>(data)->bs; break;
				case PsoSubobj::DepthStencil: a_note.depth = static_cast<const SubobjDepth*>(data)->ds; break;
				case PsoSubobj::RTVFormats: a_note.targets = static_cast<const SubobjRTVs*>(data)->rt; break;
				case PsoSubobj::DSVFormat: a_note.depthFormat = static_cast<uint32_t>(static_cast<const SubobjDSV*>(data)->dsv); break;
				case PsoSubobj::Sample: a_note.samples = static_cast<const SubobjSample*>(data)->sd.count; break;
				case PsoSubobj::Flags: a_note.flags = static_cast<uint32_t>(static_cast<const SubobjFlags*>(data)->flags); break;
				case PsoSubobj::PrimitiveTopology: a_note.topology = static_cast<uint32_t>(static_cast<const SubobjPrimitiveTopology*>(data)->pt); break;
				default: break;
				}
			}
		});
	}
	inline void NoteName(PipelineHandle a_handle, const char* a_name) noexcept {
		if (!a_handle.valid()) return;
		All().pipelines.Write(a_handle.index, [&](PipelineNote& a_note) {
			if (a_note.generation == a_handle.generation) detail::Name(a_note.name, a_name);
		});
	}
	inline void NoteSignature(CommandSignatureHandle a_handle, const CommandSignatureDesc& a_desc) noexcept {
		if (!a_handle.valid()) return;
		All().signatures.Write(a_handle.index, [&](SignatureNote& a_note) {
			a_note = {};
			a_note.generation = a_handle.generation;
			a_note.stride = a_desc.byteStride;
			a_note.count = a_desc.args.size;
			for (uint32_t i = 0; i < a_desc.args.size && i < std::size(a_note.kinds); ++i) a_note.kinds[i] = static_cast<uint8_t>(a_desc.args.data[i].kind);
		});
	}
	inline void NoteTimeline(TimelineHandle a_handle, const char* a_name) noexcept {
		if (!a_handle.valid()) return;
		All().timelines.Write(a_handle.index, [&](TimelineNote& a_note) {
			a_note.generation = a_handle.generation;
			detail::Name(a_note.name, a_name);
		});
	}
	inline void NoteAccelerationStructure(AccelerationStructureHandle a_handle, const AccelerationStructureDesc& a_desc) noexcept {
		if (!a_handle.valid()) return;
		All().accelerationStructures.Write(a_handle.index, [&](AccelerationStructureNote& a_note) {
			a_note = { a_handle.generation, static_cast<uint32_t>(a_desc.type), a_desc.storage.index, a_desc.storage.generation, static_cast<uint32_t>(a_desc.storageOffset),
				static_cast<uint32_t>(a_desc.storageOffset >> 32), static_cast<uint32_t>(a_desc.sizeBytes), static_cast<uint32_t>(a_desc.sizeBytes >> 32) };
		});
	}

	// Any thread. False when the handle's object was not seen being made, or its index has another object now.
	template <class T, class H, uint32_t B, uint32_t C>
	bool Find(const Table<T, B, C>& a_table, H a_handle, T& a_out) noexcept {
		return a_handle.valid() && a_table.Read(a_handle.index, a_out) && a_out.generation == a_handle.generation;
	}
	inline bool Find(ResourceHandle a_handle, ResourceNote& a_out) noexcept { return Find(All().resources, a_handle, a_out); }
	inline bool Find(PipelineHandle a_handle, PipelineNote& a_out) noexcept { return Find(All().pipelines, a_handle, a_out); }
	inline bool Find(CommandSignatureHandle a_handle, SignatureNote& a_out) noexcept { return Find(All().signatures, a_handle, a_out); }
	inline bool Find(TimelineHandle a_handle, TimelineNote& a_out) noexcept { return Find(All().timelines, a_handle, a_out); }
	inline bool Find(AccelerationStructureHandle a_handle, AccelerationStructureNote& a_out) noexcept { return Find(All().accelerationStructures, a_handle, a_out); }
	inline bool Find(DescriptorSlot a_slot, ViewNote& a_out) noexcept {
		return a_slot.heap.valid() && a_slot.heap.index < Objects::kHeaps && All().views[a_slot.heap.index].Read(a_slot.index, a_out) &&
			a_out.heapGeneration == a_slot.heap.generation;
	}
}
