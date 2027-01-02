#pragma once
#include "rhi.h"
#include "rhi_pipeline_cache.h"
#include "rhi_pipeline_cache_files.h"
#include "rhi_deferred_free.h"
#include "rhi_reshape_shared.h"
#include "rhi_dx12_headers.h"

#ifdef _WIN32
#include <Windows.h>
#include <chrono>
#include <string>
#include <string_view>
#include <wrl.h>
#include <vector>
#include <mutex>
#include <shared_mutex>
#include <cassert>
#include <spdlog/spdlog.h>
#include <optional>
#include <deque>
#include <array>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <cstddef>  // offsetof
#include <type_traits>
#include <cstdint>
#include <memory>
#include <atomic>

#include "rhi_interop_dx12.h"
#include "rhi_conversions_dx12.h"

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")

#ifndef SAFE_RELEASE
#define SAFE_RELEASE(p) if(p){ (p)->Release(); (p)=nullptr; }
#endif

inline std::wstring s2ws(const std::string& s) {
	int buffSize = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), NULL, 0);
	std::wstring ws(buffSize, 0);
	MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), ws.data(), buffSize);
	return ws;
}

namespace rhi {
	/**
	 * @brief The live ledger LiveMemoryFeatureInfo reports. An owned allocation keeps the token, copies share it, and the last
	 * release takes its bytes off. Site and kind are LiveMemorySite's and LiveMemoryKind's values. Any thread.
	 */
	std::shared_ptr<void> Dx12TrackLive(uint32_t site, uint32_t kind, uint64_t bytes);
	/** @brief The LiveMemoryKind of memory with these heap properties. */
	uint32_t Dx12LiveKind(const D3D12_HEAP_PROPERTIES& props) noexcept;

	using Microsoft::WRL::ComPtr;
	struct Dx12Device;
	struct Dx12HeapSpan;

	enum class Dx12ResourceKind : uint8_t { Buffer, Texture };

	struct Dx12Resource {
		// Texture constructor
		Dx12Resource() {}
		explicit Dx12Resource(ComPtr<ID3D12Resource> r, DXGI_FORMAT f, uint32_t width, uint32_t height, uint16_t mips, uint16_t arraySize, D3D12_RESOURCE_DIMENSION dim, uint16_t depth, Dx12Device* d)
			: res(r), kind(Dx12ResourceKind::Texture), fmt(f), tex({ width, height, mips, arraySize, depth }), dim(dim), dev(d) {
		}
		// Buffer constructor
		explicit Dx12Resource(ComPtr<ID3D12Resource> r, uint64_t size, Dx12Device* d)
			: res(r), kind(Dx12ResourceKind::Buffer), buf({ size }), dim(D3D12_RESOURCE_DIMENSION_BUFFER), dev(d) {
		}
		Microsoft::WRL::ComPtr<ID3D12Resource> res;
		Dx12ResourceKind kind;

		DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
		//uint32_t w = 0, h = 0;
		//uint16_t mips = 1, arraySize = 1, depth = 1;
		struct Buffer { // for buffers
			uint64_t size = 0;
			uint64_t offset = 0;  // a packed buffer's start in res; 0 otherwise
		};
		struct Texture { // for textures
			uint32_t w = 0, h = 0;
			uint16_t mips = 1;
			uint16_t arraySize = 1; // for 1D/2D/cube (cube arrays should already multiply by 6)
			uint16_t depth = 1;
		};
		union
		{
			Buffer buf;
			Texture tex;
		};

		D3D12_RESOURCE_DIMENSION dim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
		Dx12Device* dev = nullptr;
		bool reserved = false;  // a reserved buffer: it has no heap, so its heap properties cannot be asked for
		std::shared_ptr<void> live;  // the live ledger's token, for a committed resource (it owns its memory)
		uint64_t committedBytes = 0;  // a committed resource's memory, for the release zone
		std::string committedName;    // a committed resource's debug name, for the release zone
		std::vector<DXGI_FORMAT> castableFormats;  // those a texture was created with: its size cannot be asked for without them

		// A packed buffer is a byte range of its heap's shared buffer (Dx12HeapSpan), not a resource of its own. res is the shared
		// buffer, buf.offset the range's start. Its heap's memory is counted once, by the heap.
		bool packed = false;
		D3D12_RESOURCE_FLAGS packedFlags = D3D12_RESOURCE_FLAG_NONE;  // the flags it was asked for (the shared buffer may have more)
		std::shared_ptr<Dx12HeapSpan> span;  // the heap's shared buffers, for a packed buffer
		std::string name;  // a packed buffer's name: the shared buffer cannot carry it
		// Where a placed or packed resource sits: its heap and byte range (null heap for a committed one). The kept list check
		// (BASICRHI_KEPT_LIST_CHECK) names it in its report.
		ID3D12Heap* placedHeap = nullptr;
		uint64_t placedOffset = 0, placedSize = 0;
#if BASICRHI_ENABLE_MEMORY_TAP
		bool tapped = false;  // the memory tap was told of its creation
#endif

		/** @brief Where the buffer starts in res. 0 for a texture or a buffer of its own. */
		uint64_t BufferOffset() const noexcept { return kind == Dx12ResourceKind::Buffer ? buf.offset : 0; }
		/** @brief The buffer's GPU virtual address. */
		D3D12_GPU_VIRTUAL_ADDRESS BufferAddress() const noexcept { return res->GetGPUVirtualAddress() + BufferOffset(); }
	};

	/**
	 * @brief A heap's shared buffers, for the packed buffers placed in it. Each covers the whole heap. The second one aliases the
	 * first and is made only when a copy runs between two packed buffers of the heap: D3D12 copies only between two resources.
	 */
	struct Dx12HeapSpan {
		std::mutex lock;
		Microsoft::WRL::ComPtr<ID3D12Heap> heap;
		Microsoft::WRL::ComPtr<ID3D12Resource> primary;
		Microsoft::WRL::ComPtr<ID3D12Resource> alias;
		D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE;
		uint64_t size = 0;
		uint8_t* mapped = nullptr;  // the primary's lasting mapping, for a host-visible heap
	};

	struct Dx12Sampler {
		Dx12Sampler() {}
		explicit Dx12Sampler(SamplerDesc d, Dx12Device* device) : desc(d), dev(device) {}
		SamplerDesc desc;
		Dx12Device* dev = nullptr;
	};
	struct Dx12Pipeline {
		Dx12Pipeline() {}
		explicit Dx12Pipeline(Microsoft::WRL::ComPtr<ID3D12PipelineState> p, bool isComp, Dx12Device* device) : pso(p), isCompute(isComp), dev(device) {}
		Dx12Pipeline(Microsoft::WRL::ComPtr<ID3D12StateObject> so, Microsoft::WRL::ComPtr<ID3D12StateObjectProperties> props, std::vector<std::wstring> groups, Dx12Device* device, bool isLibraryObject = false)
			: stateObject(std::move(so)), stateObjectProperties(std::move(props)), rayTracingGroupExportNames(std::move(groups)), isRayTracing(true), isRayTracingLibrary(isLibraryObject), dev(device) {}
		Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
		Microsoft::WRL::ComPtr<ID3D12StateObject> stateObject;
		Microsoft::WRL::ComPtr<ID3D12StateObjectProperties> stateObjectProperties;
		std::vector<std::wstring> rayTracingGroupExportNames;
		bool isCompute = false;
		bool isRayTracing = false;
		bool isRayTracingLibrary = false;
		PrimitiveTopology topology = PrimitiveTopology::Unknown;  // the created one, Unknown without an input assembler
		bool readsStencilRef = false;  // stencil test on: binding it sets the list's stencil reference if not yet set
		bool readsBlendFactor = false; // a blend reads the constant: binding it sets the list's blend factor if not yet set
		Dx12Device* dev = nullptr;
	};

	struct Dx12WorkGraph {
		Dx12WorkGraph() {}
		explicit Dx12WorkGraph(Microsoft::WRL::ComPtr<ID3D12StateObject> so,
			Microsoft::WRL::ComPtr<ID3D12StateObjectProperties1> props1,
			Microsoft::WRL::ComPtr<ID3D12WorkGraphProperties> wgProps,
			D3D12_PROGRAM_IDENTIFIER programId,
			UINT wgIndex,
			D3D12_WORK_GRAPH_MEMORY_REQUIREMENTS mem,
			Dx12Device* device)
			: stateObject(std::move(so))
			, stateObjectProps1(std::move(props1))
			, workGraphProps(std::move(wgProps))
			, programIdentifier(programId)
			, workGraphIndex(wgIndex)
			, memoryRequirements(mem)
			, dev(device)
		{
		}
		Microsoft::WRL::ComPtr<ID3D12StateObject> stateObject;
		Microsoft::WRL::ComPtr<ID3D12StateObjectProperties1> stateObjectProps1;
		Microsoft::WRL::ComPtr<ID3D12WorkGraphProperties> workGraphProps;
		D3D12_PROGRAM_IDENTIFIER programIdentifier{};
		UINT workGraphIndex{};
		D3D12_WORK_GRAPH_MEMORY_REQUIREMENTS memoryRequirements{};
		Dx12Device* dev = nullptr;
	};
	struct Dx12PipelineLayout {
		Dx12PipelineLayout() {}
		explicit Dx12PipelineLayout(const PipelineLayoutDesc& d, Dx12Device* device)
			: desc(d), dev(device) {
		}
		PipelineLayoutDesc desc;
		std::vector<PushConstantRangeDesc> pcs;
		std::vector<StaticSamplerDesc> staticSamplers;
		Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
		struct RootConstParam {
			uint32_t set;
			uint32_t binding;
			uint32_t num32;      // max 32-bit values in this range
			uint32_t rootIndex;  // root parameter index in this RS
			PushConstantRangeType type = PushConstantRangeType::RootConstants32;
			bool descriptorIndices = false;  // PushConstantRangeDesc::descriptorIndices
		};
		std::vector<RootConstParam> rcParams;
		// A LayoutRangeSource::PushIndex range: a root descriptor table after the root constants, set from a pushed heap slot.
		struct PushIndexTable {
			uint32_t rootIndex = 0;      // the table's root parameter
			uint32_t pushRootIndex = 0;  // the root constant parameter that holds the slot
			uint32_t dword = 0;          // the slot's dword in that parameter
			uint32_t slotOffset = 0;     // added to the pushed slot (LayoutBindingRange::recordOffset)
			uint32_t count = 0;          // descriptors in the table
			bool shaderResources = false;  // shader resource views, else constant buffers
		};
		std::vector<PushIndexTable> pushIndexTables;
		// A buffer of a LayoutRangeSource::PushAddress range: a root constant buffer view after the tables, set from a pushed address.
		struct PushAddressBuffer {
			uint32_t set = 0;            // its register space
			uint32_t binding = 0;        // its register
			uint32_t rootIndex = 0;      // its root parameter
			uint32_t pushRootIndex = 0;  // the root constant parameter that holds the address
			uint32_t dword = 0;          // the address's first dword in that parameter
		};
		std::vector<PushAddressBuffer> pushAddressBuffers;
		Dx12Device* dev = nullptr;
	};

	struct Dx12CommandSignature {
		Dx12CommandSignature() {}
		explicit Dx12CommandSignature(Microsoft::WRL::ComPtr<ID3D12CommandSignature> s, uint32_t str, Dx12Device* device) : sig(s), stride(str), dev(device) {}
		Microsoft::WRL::ComPtr<ID3D12CommandSignature> sig;
		uint32_t stride = 0;
		Dx12Device* dev = nullptr;
		// Its arguments set root constants: after an ExecuteIndirect with it, D3D12 leaves the root arguments undefined.
		bool setsRootConstants = false;
		// Its arguments set root constant buffer views, which are null after the call.
		bool setsConstantBuffers = false;
		// The bytes one command's arguments take, at most the stride.
		uint32_t commandBytes = 0;
	};

	struct Dx12Allocator {
		Dx12Allocator() {}
		explicit Dx12Allocator(
			Microsoft::WRL::ComPtr<ID3D12CommandAllocator> a,
			D3D12_COMMAND_LIST_TYPE t,
			Dx12Device* d,
			Microsoft::WRL::ComPtr<ID3D12CommandAllocator> proxy = {})
			: alloc(a), slProxyAlloc(proxy), type(t), dev(d) {}
		// Engine recording and submission always use the native interface.  Streamline's
		// proxy is retained so the object created through the hooked device remains alive.
		Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
		Microsoft::WRL::ComPtr<ID3D12CommandAllocator> slProxyAlloc;
		// The bundle allocator for the secondaries recorded from this allocator (Device::CreateSecondaryCommandList): made with
		// the first of them, reset with alloc.
		Microsoft::WRL::ComPtr<ID3D12CommandAllocator> bundleAlloc;
		D3D12_COMMAND_LIST_TYPE type{};
		Dx12Device* dev = nullptr;
		// The lists recorded from this allocator (made from it or last reset onto it). Its Reset closes any of them still
		// recording: the RHI lets a list be reset while it records, as Vulkan does, and D3D12 resets neither a list nor its
		// allocator then. A list reset onto another allocator leaves this one's lists.
		std::vector<CommandListHandle> lists;
	};
#if BASICRHI_ENABLE_PASS_CAPTURE
	struct Dx12PassRecorder;
	/** @brief A list's captured passes: the native lists it was split into, and the layouts its barriers leave. */
	struct Dx12ListPieces {
		struct Piece {
			Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList10> cl;
			std::shared_ptr<Dx12PassRecorder> pass;  // null between captured passes
		};
		struct Layout {
			ID3D12Resource* resource = nullptr;
			D3D12_BARRIER_SUBRESOURCE_RANGE range{};
			D3D12_BARRIER_LAYOUT layout{};
			uint32_t piece = 0;  // the piece whose barrier it was; pieces.size() is the one being recorded
		};
		std::vector<Piece> pieces;                // closed, in order; the list's own native list comes after them
		std::shared_ptr<Dx12PassRecorder> open;  // the pass being recorded
		std::vector<Layout> layouts;
		std::vector<Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList10>> spare;  // closed lists of earlier recordings, reset when needed
	};
#endif

	struct Dx12CommandList {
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

		struct RootCbvScratchPage {
			Microsoft::WRL::ComPtr<ID3D12Resource> resource;
			uint8_t* mapped = nullptr;
			D3D12_GPU_VIRTUAL_ADDRESS gpuBase = 0;
			size_t capacity = 0;
			size_t cursor = 0;
			std::shared_ptr<void> live;  // the live ledger's token
		};

		struct RootCbvShadowState {
			uint32_t set = 0;
			uint32_t binding = 0;
			uint32_t rootIndex = 0;
			std::vector<uint32_t> values;
		};

		Dx12CommandList() {}
		explicit Dx12CommandList(Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList10> c, Microsoft::WRL::ComPtr<ID3D12CommandAllocator> a, D3D12_COMMAND_LIST_TYPE t, Dx12Device* d)
			: cl(c), alloc(a), type(t), dev(d) {
		}
		Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList10> cl;
		Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> slProxyCl;
		Microsoft::WRL::ComPtr<ID3D12CommandListRaytracing2> clRaytracing2; // Null unless the device has ID3D12DeviceRaytracing2.
		Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
		// The allocator whose Dx12Allocator::lists holds the list: the one it was made from or last reset onto.
		CommandAllocatorHandle recordedFrom{};
		D3D12_COMMAND_LIST_TYPE type{};
		// A secondary, recorded as a bundle (D3D12_COMMAND_LIST_TYPE_BUNDLE) from its allocator's bundleAlloc.
		bool bundle = false;
		// Its crash marker slot pair (Dx12CrashMarkers), given at its first marker; UINT32_MAX until then.
		uint32_t crashMarkerSlot = UINT32_MAX;
		// Recording: made open, or reset and not yet closed.
		bool open = false;
		// Its last Close failed: it cannot be executed until it is reset.
		bool closeFailed = false;
		// BASICRHI_D3D12_RESET_TRACE=1: the stack of the reset that opened it.
		std::array<void*, 16> resetStack{};
		uint16_t resetDepth = 0;
		// A recycled bundle's allocator: Recycle leaves a bundle closed, and BeginSecondary resets it onto this one (D3D12's Reset
		// opens a list, where the RHI's Recycle leaves a secondary not recording).
		Microsoft::WRL::ComPtr<ID3D12CommandAllocator> pendingReset;
		// A command a bundle cannot hold was refused; End reports it.
		Result pendingError = Result::Ok;
		PipelineLayoutHandle boundLayout{};
		Dx12PipelineLayout* boundLayoutPtr = nullptr;
		// The 32-bit root constants pushed under the bound layout, per root parameter, so that an ExecuteIndirect whose signature
		// sets root constants (which leaves the root arguments undefined after it) can set them again. Cleared with the layout.
		struct RootConstantValues {
			uint32_t rootIndex = 0;
			bool graphics = false, compute = false;
			std::vector<uint32_t> values;
			uint64_t written = 0;  // bit d: dword d was pushed (a root constant parameter holds at most 64)
		};
		std::vector<RootConstantValues> rootConstantValues;
		// The shader-visible CBV/SRV/UAV heap set with SetDescriptorHeaps (gpuStart 0 until then), for PushIndex tables.
		D3D12_GPU_DESCRIPTOR_HANDLE csuHeapGpuStart{};
		UINT csuHeapIncrement = 0;
		Dx12Device* dev = nullptr;
#if BASICRHI_ENABLE_PASS_CAPTURE
		// With the capture tables on. Shared by the copies made while the list is created.
		std::shared_ptr<Dx12ListPieces> pieces;
		ID3D12DescriptorHeap* boundHeaps[2]{};
		DescriptorHeapHandle boundResourceHeap{}, boundSamplerHeap{};
#endif
		Dx12Pipeline* boundPipeline = nullptr; // For debug validation
		// The stencil reference set with SetStencilRef (0 until then). Applied: the list holds it. A list starts
		// without it, and executed bundles may change it, so the next pipeline that reads it sets it again.
		uint32_t stencilRef = 0;
		bool stencilRefApplied = false;
		// The topology the list has now. Unknown until one is set, and after a bundle.
		PrimitiveTopology topology = PrimitiveTopology::Unknown;
		// The same for the blend factor (SetBlendFactor; {1, 1, 1, 1} until then).
		float blendFactor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
		bool blendFactorApplied = false;
		std::string debugName;
		// Close diagnostics: the last commands recorded since the reset (Dx12NoteCommand), logged when Close fails.
		struct RecordedCommand {
			const char* kind = nullptr;   // a literal naming the command and what a, b and c hold
			uint32_t label = UINT32_MAX;  // index into labels of the innermost open debug label, UINT32_MAX for none
			uint64_t a = 0, b = 0, c = 0;
		};
		static constexpr uint32_t kRecordedCommands = 32;
		std::array<RecordedCommand, kRecordedCommands> recorded{};
		uint32_t recordedCount = 0;  // commands recorded since the reset
		// Debug labels begun since the reset (at most kMaxLabels kept), and the open ones' indices, innermost last
		// (UINT32_MAX for one past the cap).
		static constexpr uint32_t kMaxLabels = 1024;
		// The labels' text, each null-terminated, back to back in one buffer: a list recorded again reuses its storage, so a label
		// allocates nothing once the buffer has grown.
		struct LabelStore {
			std::string text;
			std::vector<uint32_t> starts;
			size_t size() const noexcept { return starts.size(); }
			bool empty() const noexcept { return starts.empty(); }
			const char* operator[](size_t a_index) const noexcept { return text.c_str() + starts[a_index]; }
			const char* front() const noexcept { return (*this)[0]; }
			const char* back() const noexcept { return (*this)[starts.size() - 1]; }
			void clear() noexcept {
				text.clear();
				starts.clear();
			}
			void push_back(std::string_view a_name) {
				starts.push_back(static_cast<uint32_t>(text.size()));
				text.append(a_name);
				text.push_back('\0');
			}
		};
		LabelStore labels;
		std::vector<uint32_t> openLabels;
#if BASICRHI_ENABLE_MEMORY_TAP
		// With the memory tap on: what the list touched since its reset, and the bound resource heap's constant buffers.
		MemoryRecordingRef tapRecording;
		const MemorySlotTable* tapSlots = nullptr;
#endif
		// With the submit log on (Dx12SubmitLogEnabled): the list's first indirect commands since the reset, for a stall report. The
		// argument buffer is held, so the report can read what a stuck command reads.
		struct IndirectRecord {
			Microsoft::WRL::ComPtr<ID3D12Resource> argument;
			uint64_t offset = 0;        // in argument
			uint32_t commandBytes = 0;  // one command's arguments
			uint32_t maxCount = 0;
			bool counted = false;       // with a count buffer
			std::string label;          // the innermost open debug label
			// For the stall report's GPU readback of buffers the CPU cannot read: the stride between commands and the count buffer.
			uint32_t stride = 0;
			Microsoft::WRL::ComPtr<ID3D12Resource> count;
			uint64_t countOffset = 0;
			// The first words of its arguments as the submission found them, when the buffer is CPU-visible (wordCount 0 otherwise).
			std::array<uint32_t, 8> words{};
			uint8_t wordCount = 0;
		};
		static constexpr uint32_t kIndirects = 64;
		std::vector<IndirectRecord> indirects;
		// BASICRHI_LIST_LIFETIME: the first fence its last submission signals, and that value (the queue's progress fence when
		// the submission signals nothing else).
		Microsoft::WRL::ComPtr<ID3D12Fence> lastSubmitFence;
		uint64_t lastSubmitValue = 0;
		int lastSubmitQueueKind = -1;
		uint64_t submitCount = 0;
		// What Dx12StartsNewCall compares: this recording's number, whether it was submitted already, and the number of the recording
		// it ran behind in its last ExecuteCommandLists call (0: it began the call).
		uint64_t recording = 0;
		bool executed = false;
		uint64_t ranBehind = 0;
		// BASICRHI_KEPT_LIST_CHECK: what the recording baked in, checked each time the list is submitted again without a reset.
		struct KeptResource {
			ResourceHandle handle{};
			ID3D12Resource* res = nullptr;  // what the handle named at record time
			ID3D12Heap* heap = nullptr;     // its placement then (null for a committed resource)
			uint64_t offset = 0, size = 0;
			const char* use = "";           // a literal: barrier, indirect arguments, ...
			uint32_t label = UINT32_MAX;
		};
		struct KeptSlot {
			SIZE_T cpu = 0;                 // the descriptor's CPU address
			ID3D12Resource* res = nullptr;  // what the slot described at record time
			uint32_t index = 0;             // the slot index (heap slot)
			const char* use = "";           // a literal: render target, depth, push table, root constant
			uint32_t label = UINT32_MAX;
		};
		std::vector<KeptResource> keptResources;
		std::vector<KeptSlot> keptSlots;
		D3D12_CPU_DESCRIPTOR_HANDLE csuHeapCpuStart{};  // the shader-visible CBV/SRV/UAV heap set, for its slots' CPU addresses
		uint32_t csuHeapCapacity = 0;
		uint64_t keptCloseSeq = 0;    // the check's event count when the list was closed
		uint64_t keptCheckedSeq = 0;  // ... when it was last checked
		uint32_t submitsSinceReset = 0;
		DWORD recordThread = 0;  // the thread that last reset it, for the check's noting threads
		uint32_t keptRootLookups = 0;  // root constant values looked up as slots since the reset
		std::string instrumentationPassName;
		std::string instrumentationTechniquePath;
		std::vector<RootCbvScratchPage> rootCbvScratchPages;
		std::vector<RootCbvShadowState> rootCbvShadowStates;
		size_t activeRootCbvShadowStateCount = 0;
		std::vector<TracyGpuOpenZone> tracyGpuZoneStack;
		std::vector<TracyGpuZoneEvent> tracyGpuZoneEvents;
		bool tracyGpuZoneEventsSubmitted = false;
	};

	// Build D3D12_RESOURCE_DESC1 for buffers
	static D3D12_RESOURCE_DESC1 MakeBufferDesc1(uint64_t bytes, D3D12_RESOURCE_FLAGS flags) {
		CD3DX12_RESOURCE_DESC1 d = CD3DX12_RESOURCE_DESC1::Buffer(bytes, flags);
		return d;
	}

	// Build D3D12_RESOURCE_DESC1 for textures
	static D3D12_RESOURCE_DESC1 MakeTexDesc1(const ResourceDesc& td) {
		D3D12_RESOURCE_DESC1 d{};
		d.Alignment = 0;
		d.MipLevels = td.texture.mipLevels;
		d.Format = ToDxgi(td.texture.format);
		d.SampleDesc = { td.texture.sampleCount, 0 };
		d.Flags = ToDX(td.resourceFlags);
		d.SamplerFeedbackMipRegion = {};

		switch (td.type) {
		case ResourceType::Texture3D:
			d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
			d.Width = td.texture.width;
			d.Height = td.texture.height;
			d.DepthOrArraySize = td.texture.depthOrLayers;
			d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
			break;
		case ResourceType::Texture2D:
			d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
			d.Width = td.texture.width;
			d.Height = td.texture.height;
			d.DepthOrArraySize = td.texture.depthOrLayers; // for Cube/CubeArray pass N*6 here
			d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
			break;
		case ResourceType::Texture1D:
			d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
			d.Width = td.texture.width;
			d.Height = 1;
			d.DepthOrArraySize = td.texture.depthOrLayers;
			d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
			break;
		default:
			break;
		}
		return d;
	}

	/**
	 * @brief CPU-only copies of a shader-visible heap's shader resource views, at the same slots, as sources for descriptor copies
	 * (Device::CopyShaderResourceViews). D3D12 cannot copy from a shader-visible heap. Memory is made a chunk of slots at a time.
	 * Thread-safe. A slot is copied from only after its view was made, as for every other use of it.
	 */
	class Dx12SrvCopies {
	public:
		Dx12SrvCopies(uint32_t capacity, UINT increment)
			: m_increment(increment), m_starts((capacity + kChunkSlots - 1) / kChunkSlots), m_heaps(m_starts.size()),
			  m_made((capacity + 63) / 64) {}

		// The slot's place, or null when no view was ever made in it.
		D3D12_CPU_DESCRIPTOR_HANDLE Find(uint32_t slot) const noexcept {
			if (slot / 64 >= m_made.size() || !((m_made[slot / 64].load(std::memory_order_acquire) >> (slot % 64)) & 1))
				return {};
			return Place(slot);
		}
		// The slot's place for a new view, making its chunk. Null when the driver has no memory for it. Find gives the slot after Made.
		D3D12_CPU_DESCRIPTOR_HANDLE Reserve(ID3D12Device* device, uint32_t slot) noexcept {
			const size_t chunk = slot / kChunkSlots;
			if (chunk < m_starts.size() && m_starts[chunk].load(std::memory_order_acquire) == 0) {
				std::lock_guard lock(m_mutex);
				if (m_starts[chunk].load(std::memory_order_relaxed) == 0) {
					const D3D12_DESCRIPTOR_HEAP_DESC desc{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kChunkSlots, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
					if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&m_heaps[chunk]))))
						return {};
					m_starts[chunk].store(m_heaps[chunk]->GetCPUDescriptorHandleForHeapStart().ptr, std::memory_order_release);
				}
			}
			return Place(slot);
		}
		// A view was written at the slot's place.
		void Made(uint32_t slot) noexcept {
			if (slot / 64 < m_made.size())
				m_made[slot / 64].fetch_or(1ull << (slot % 64), std::memory_order_acq_rel);
		}

	private:
		static constexpr uint32_t kChunkSlots = 4096;
		D3D12_CPU_DESCRIPTOR_HANDLE Place(uint32_t slot) const noexcept {
			const size_t chunk = slot / kChunkSlots;
			const SIZE_T start = chunk < m_starts.size() ? m_starts[chunk].load(std::memory_order_acquire) : 0;
			return { start ? start + SIZE_T(slot % kChunkSlots) * m_increment : 0 };
		}

		UINT m_increment = 0;
		std::vector<std::atomic<SIZE_T>> m_starts;  // by chunk: its first slot's address, 0 until it is made
		std::vector<Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>> m_heaps;
		std::vector<std::atomic<uint64_t>> m_made;  // a bit per slot that held a view
		std::mutex m_mutex;
	};

	// The array slices a render target view covers.
	struct Dx12RtvSlices {
		uint32_t first = 0, count = 1;
	};

	struct Dx12DescriptorHeap {
		Dx12DescriptorHeap() {}
		explicit Dx12DescriptorHeap(Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> h, D3D12_DESCRIPTOR_HEAP_TYPE t, UINT incrementSize, bool sv, Dx12Device* d)
			: heap(h), type(t), inc(incrementSize), shaderVisible(sv), dev(d) {
			cpuStart = heap->GetCPUDescriptorHandleForHeapStart();
			capacity = heap->GetDesc().NumDescriptors;
			if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV) {
				rtvSlices = std::make_shared<std::vector<Dx12RtvSlices>>(capacity);
			}
			if (shaderVisible) {
				gpuStart = heap->GetGPUDescriptorHandleForHeapStart();
			}
		}
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
		D3D12_DESCRIPTOR_HEAP_TYPE type{};
		UINT inc{ 0 };
		uint32_t capacity = 0;
		bool shaderVisible{ false };
		D3D12_CPU_DESCRIPTOR_HANDLE cpuStart{};
		D3D12_GPU_DESCRIPTOR_HANDLE gpuStart{};
		Dx12Device* dev = nullptr;
		std::shared_ptr<Dx12SrvCopies> srvCopies;  // a shader-visible CBV/SRV/UAV heap's
		std::shared_ptr<std::vector<Dx12RtvSlices>> rtvSlices;  // an RTV heap's, by slot: what LoadOp::DontCare discards
		std::shared_ptr<void> live;  // the live ledger's token
#if BASICRHI_ENABLE_MEMORY_TAP
		std::shared_ptr<MemorySlotTable> tapSlots;  // with the memory tap on: a shader-visible heap's constant buffers
#endif
	};

	/**
	 * @brief Buffer view refs (rhi_shader_abi.h). A buffer gets a raw SRV/UAV pair in two adjacent slots of the client's heap
	 * (Device::SetBufferViewRefSlots) the first time its ref is asked for, and gives the slots back to the client's allocator when it
	 * is destroyed.
	 */
	struct Dx12ViewRefPairs {
		std::shared_mutex lock;
		bool ready = false;
		DescriptorHeapHandle heap{};       // the client's heap, invalid until set
		D3D12_CPU_DESCRIPTOR_HANDLE heapStart{};
		uint32_t heapCapacity = 0;
		UINT increment = 0;
		BufferViewRefSlotSource source{};
		std::unordered_map<uint64_t, uint32_t> pairByResource;  // ResourceHandle index and generation -> the pair's first slot
		bool loggedFull = false;
	};

	struct Dx12Timeline {
		struct SignalRecord {
			uint64_t value = 0;
			uint64_t completedBefore = 0;
			uint64_t queueHandleIndex = 0;
			uint32_t queueHandleGeneration = 0;
			uint32_t queueKind = 0;
			uint32_t commandListCount = 0;
			char source[32]{};
		};

		struct WaitRecord {
			uint64_t value = 0;
			uint64_t completedBefore = 0;
			uint64_t queueHandleIndex = 0;
			uint32_t queueHandleGeneration = 0;
			uint32_t queueKind = 0;
			char source[32]{};
		};

		Dx12Timeline() {}
		explicit Dx12Timeline(Microsoft::WRL::ComPtr<ID3D12Fence> f, Dx12Device* d) : fence(f), dev(d) {}
		Microsoft::WRL::ComPtr<ID3D12Fence> fence;
		Dx12Device* dev = nullptr;
		// The highest value a queue was given to signal, or the host signalled. Read and raised from any thread, through the functions below.
		uint64_t lastSubmittedSignalValue = 0;
		std::string debugName;
		// The queues' last waits and signals. Queues used from different threads share a timeline, so both are under historyMutex, which
		// is held only to add an entry or to copy them.
		std::deque<SignalRecord> recentSignals;
		std::deque<WaitRecord> recentWaits;
		std::shared_ptr<std::mutex> historyMutex = std::make_shared<std::mutex>();

		uint64_t SubmittedSignal() const noexcept {
			return std::atomic_ref<uint64_t>(const_cast<uint64_t&>(lastSubmittedSignalValue)).load(std::memory_order_acquire);
		}
		void RaiseSubmittedSignal(uint64_t value) noexcept {
			std::atomic_ref<uint64_t> submitted(lastSubmittedSignalValue);
			uint64_t seen = submitted.load(std::memory_order_relaxed);
			while (seen < value && !submitted.compare_exchange_weak(seen, value, std::memory_order_release, std::memory_order_relaxed)) {}
		}
		// Queues that waited on or signalled it: the queue, its progress fence and the progress value after which that wait or
		// signal is behind it, the timeline value, and whether it was a wait. Checked when the timeline is destroyed.
		struct QueueRef {
			ID3D12CommandQueue* queue = nullptr;
			ID3D12Fence* progress = nullptr;
			uint64_t progressValue = 0;
			uint64_t value = 0;
			bool wait = false;
		};
		std::vector<QueueRef> queueRefs;
	};

	// A queue's last submissions, waits and signals, for a stall report (rhi::dx12::DumpTimelineHistories). Written under the
	// queue's progressMutex by q_submit, and by q_wait and q_signal. Always kept: a few stores a submission.
	// BASICRHI_DX12_SUBMIT_LOG=1 adds their indirect commands, and every list for the kept list check.
	inline bool Dx12SubmitLogEnabled() noexcept
	{
		static const bool enabled = [] {
			char* value = nullptr;
			size_t length = 0;
			const bool on = _dupenv_s(&value, &length, "BASICRHI_DX12_SUBMIT_LOG") == 0 && value && value[0] == '1';
			std::free(value);
			return on;
		}();
		return enabled;
	}

	struct Dx12SubmitLog {
		struct Entry {
			uint64_t seq = 0;
			uint32_t thread = 0;
			uint32_t lists = 0;
			const char* kind = "";
			uint8_t waitCount = 0, signalCount = 0;
			std::array<std::pair<uint32_t, uint64_t>, 6> waits{}, signals{};  // timeline index, value (the first six)
			uint64_t progress = 0;  // the queue's progress value this submission signals (0: none)
			// Its first lists, for the stall report to name the passes of a submission the GPU has not finished. Read only for such a
			// submission: its lists are still pending, and so alive.
			std::array<const Dx12CommandList*, 8> firstLists{};
			std::vector<Dx12CommandList::IndirectRecord> indirects;  // its lists' indirect commands, the first kIndirects
			// Its lists, for the kept list check's report (BASICRHI_KEPT_LIST_CHECK): read only for a submission the GPU has not
			// finished, whose lists are still pending and so alive.
			std::vector<Dx12CommandList*> commandLists;
		};
		static constexpr uint32_t kEntries = 64;
		static constexpr uint32_t kIndirects = 1024;
		std::array<Entry, kEntries> entries{};
		uint64_t count = 0;
		void Note(const char* a_kind, uint32_t a_lists, std::span<const TimelinePoint> a_waits, std::span<const TimelinePoint> a_signals,
			std::span<Dx12CommandList* const> a_commandLists = {}, uint64_t a_progress = 0) noexcept
		{
			auto& entry = entries[count % kEntries];
			entry.seq = count++;
			entry.thread = GetCurrentThreadId();
			entry.lists = a_lists;
			entry.kind = a_kind;
			entry.progress = a_progress;
			entry.waitCount = entry.signalCount = 0;
			entry.firstLists = {};
			for (size_t i = 0; i < a_commandLists.size() && i < entry.firstLists.size(); ++i)
				entry.firstLists[i] = a_commandLists[i];
			entry.indirects.clear();
			entry.commandLists.clear();
			if (Dx12SubmitLogEnabled()) {
				try {
					for (auto* list : a_commandLists)
						for (const auto& record : list->indirects)
							if (entry.indirects.size() < kIndirects) entry.indirects.push_back(record);
					entry.commandLists.assign(a_commandLists.begin(), a_commandLists.end());
				} catch (...) {
				}
			}
			for (const auto& w : a_waits)
				if (entry.waitCount < entry.waits.size()) entry.waits[entry.waitCount++] = { w.t.index, w.value };
			for (const auto& s : a_signals)
				if (entry.signalCount < entry.signals.size()) entry.signals[entry.signalCount++] = { s.t.index, s.value };
		}
	};

	struct Dx12QueueState {
		Dx12QueueState() {}
		Microsoft::WRL::ComPtr<ID3D12CommandQueue> pNativeQueue;
		Microsoft::WRL::ComPtr<ID3D12CommandQueue> pSLProxyQueue;
		Microsoft::WRL::ComPtr<ID3D12Fence> fence;
		// The last value an idle wait signalled on fence. Under progressMutex with its signal, so the fence never goes back.
		std::shared_ptr<UINT64> value = std::make_shared<UINT64>(0);
		Dx12Device* dev = nullptr;
		void* tracyGpuContext = nullptr;
		// A timeline every submission signals, made at the first; the last value submitted. Under progressMutex,
		// which also orders the queue's submissions (shared by the state's copies).
		TimelineHandle progress{};
		bool hasProgress = false;
		uint64_t progressSubmitted = 0;
		std::shared_ptr<std::mutex> progressMutex = std::make_shared<std::mutex>();
		// What Queue::Progress reads, without progressMutex: a submission holds that through the driver's call. A submission under way
		// counts from before it reaches the driver, so a reader can't miss work that may be running.
		struct ProgressSeen {
			std::atomic<bool> made{ false };  // `progress` is set, and stays
			std::atomic<uint64_t> submitted{ 0 };
		};
		std::shared_ptr<ProgressSeen> progressSeen = std::make_shared<ProgressSeen>();
		std::shared_ptr<Dx12SubmitLog> submitLog = std::make_shared<Dx12SubmitLog>();
	};

	struct Dx12Swapchain {
		Dx12Swapchain() {}
		explicit Dx12Swapchain(ComPtr<IDXGISwapChain3> pNativeSC, ComPtr<IDXGISwapChain3> pSlProxySC, DXGI_FORMAT f, UINT width, UINT height, UINT c,
			UINT swapchainFlags,
			std::vector<ComPtr<ID3D12Resource>> images,
			std::vector<ResourceHandle> imageHandles,
			Dx12Device* d)
			: pNativeSC(pNativeSC), pSlProxySC(pSlProxySC), fmt(f), w(width), h(height), count(c), flags(swapchainFlags), images(images), imageHandles(imageHandles), dev(d) {
		}
		ComPtr<IDXGISwapChain3> pNativeSC;
		ComPtr<IDXGISwapChain3> pSlProxySC;
		DXGI_FORMAT fmt{};
		UINT w{}, h{}, count{};
		UINT flags{};
		UINT current{};
		std::vector<ComPtr<ID3D12Resource>> images;
		std::vector<ResourceHandle> imageHandles;
		Dx12Device* dev = nullptr;
		// The format given at creation or resize, which SrgbNonlinear presents in.
		Format sdrFormat = Format::Unknown;
		SwapchainColorSpace colorSpace = SwapchainColorSpace::SrgbNonlinear;
		bool hasHdrMetadata = false;
		HdrMetadata hdrMetadata{};
		// DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT's object. The swapchain owns it; it is closed with the swapchain.
		HANDLE frameLatencyWaitable = nullptr;
		uint64_t presentCount = 0;
		// SwapchainDesc::presentationLayer: the images come from the proxy swapchain, and are read again with the waitable
		// object after every create and resize.
		bool presentationLayer = false;
	};

	struct Dx12Heap {
		Dx12Heap() {}
		explicit Dx12Heap(Microsoft::WRL::ComPtr<ID3D12Heap> h, uint64_t s, Dx12Device* d) : heap(h), size(s), dev(d) {}
		Microsoft::WRL::ComPtr<ID3D12Heap> heap;
		uint64_t size{};
		Dx12Device* dev = nullptr;
		std::shared_ptr<void> live;  // the live ledger's token
		std::string name;  // its debug name, for the release zone
		std::shared_ptr<Dx12HeapSpan> span = std::make_shared<Dx12HeapSpan>();  // made empty; filled by the first packed buffer
	};

	struct Dx12QueryPool {
		Dx12QueryPool() {}
		explicit Dx12QueryPool(Microsoft::WRL::ComPtr<ID3D12QueryHeap> h, D3D12_QUERY_HEAP_TYPE t, uint32_t c, Dx12Device* d) : heap(h), type(t), count(c), dev(d) {}
		Microsoft::WRL::ComPtr<ID3D12QueryHeap> heap;
		D3D12_QUERY_HEAP_TYPE type{};
		uint32_t count = 0;

		// For pipeline stats, remember if we used *_STATISTICS1 (mesh/task) or legacy
		bool usePSO1 = false;
		Dx12Device* dev = nullptr;
	};

	struct Dx12AccelerationStructure {
		Dx12AccelerationStructure() {}
		Dx12AccelerationStructure(RayTracingAccelerationStructureType t, ResourceHandle s, uint64_t o, uint64_t bytes, Dx12Device* d)
			: type(t), storage(s), storageOffset(o), sizeBytes(bytes), dev(d) {}
		RayTracingAccelerationStructureType type = RayTracingAccelerationStructureType::BottomLevel;
		ResourceHandle storage{};
		uint64_t storageOffset = 0;
		uint64_t sizeBytes = 0;
		Dx12Device* dev = nullptr;
	};

	using Dx12PendingInstrumentationPipelineIssue = ReShapePendingInstrumentationPipelineIssue;
	using Dx12PendingInstrumentationShaderIssue = ReShapePendingInstrumentationShaderIssue;
	using Dx12InstrumentationExecutionKind = ReShapeInstrumentationExecutionKind;
	using Dx12InstrumentationTracebackDetail = ReShapeInstrumentationTracebackDetail;
	using Dx12InstrumentationDescriptorMismatchDetail = ReShapeInstrumentationDescriptorMismatchDetail;
	using Dx12InstrumentationResourceBoundsDetail = ReShapeInstrumentationResourceBoundsDetail;
	using Dx12InstrumentationExecutionDetail = ReShapeInstrumentationExecutionDetail;

	struct Dx12LocalShaderBlobKey {
		uint64_t hash = 0;
		uint32_t bytecodeLength = 0;

		bool operator==(const Dx12LocalShaderBlobKey& rhs) const noexcept {
			return hash == rhs.hash && bytecodeLength == rhs.bytecodeLength;
		}
	};

	struct Dx12LocalShaderBlobKeyHasher {
		std::size_t operator()(const Dx12LocalShaderBlobKey& key) const noexcept {
			uint64_t mixed = key.hash ^ (static_cast<uint64_t>(key.bytecodeLength) << 32u);
			mixed ^= mixed >> 33u;
			mixed *= 0xff51afd7ed558ccdull;
			mixed ^= mixed >> 33u;
			mixed *= 0xc4ceb9fe1a85ec53ull;
			mixed ^= mixed >> 33u;
			return static_cast<std::size_t>(mixed);
		}
	};

	struct Dx12LocalShaderEntryPointMetadata {
		ShaderStage stage = ShaderStage::All;
		std::string entryPoint;
	};

	struct Dx12ShaderIssueMetadata {
		bool requested = false;
		bool resolved = false;
		bool nativeBinary = false;
		bool hasDebugFiles = false;
		std::string entryPoint;
		std::vector<std::string> filePaths;
		std::vector<uint32_t> fileUids;
		std::unordered_map<uint32_t, std::string> filePathsByUid;
		std::unordered_map<uint32_t, std::string> fileContentsByUid;
	};

	struct Dx12ShaderSourceMappingMetadata {
		bool requested = false;
		bool resolved = false;
		uint64_t shaderGuid = 0;
		uint32_t fileUid = 0xFFFFu;
		uint32_t line = 0;
		uint32_t column = 0;
		uint32_t basicBlockId = 0;
		uint32_t instructionIndex = 0;
		uint32_t requestAttempts = 0;
		std::string sourceLine;
	};

	using Dx12InstrumentationPipelineMetadata = ReShapeInstrumentationPipelineMetadata;
	using Dx12InstrumentationPipelineUsage = ReShapeInstrumentationPipelineUsage;

	struct Dx12DebugInstrumentationSession : ReShapeDebugInstrumentationSessionCore {
		std::unordered_map<uint64_t, Dx12ShaderIssueMetadata> shaderMetadata;
		std::unordered_map<Dx12LocalShaderBlobKey, Dx12LocalShaderEntryPointMetadata, Dx12LocalShaderBlobKeyHasher> localShaderMetadataByBlobKey;
		std::vector<Dx12LocalShaderBlobKey> localShaderDiscoveryOrder;
		std::vector<uint64_t> shaderOrder;
		std::unordered_map<uint64_t, Dx12LocalShaderBlobKey> localShaderBlobKeyByShaderUid;
		std::unordered_map<uint64_t, Dx12ShaderSourceMappingMetadata> shaderSourceMappings;
	};

	// tiny handle registry
	template<class Obj> struct HandleFor;  // no default

	template<> struct HandleFor<Dx12Resource> { using type = ResourceHandle; };
	template<> struct HandleFor<Dx12Sampler> { using type = SamplerHandle; };
	template<> struct HandleFor<Dx12PipelineLayout> { using type = PipelineLayoutHandle; };
	template<> struct HandleFor<Dx12Pipeline> { using type = PipelineHandle; };
	template<> struct HandleFor<Dx12WorkGraph> { using type = WorkGraphHandle; };
	template<> struct HandleFor<Dx12CommandSignature> { using type = CommandSignatureHandle; };
	template<> struct HandleFor<Dx12DescriptorHeap> { using type = DescriptorHeapHandle; };
	template<> struct HandleFor<Dx12Timeline> { using type = TimelineHandle; };
	template<> struct HandleFor<Dx12Allocator> { using type = CommandAllocatorHandle; };
	template<> struct HandleFor<Dx12CommandList> { using type = CommandListHandle; };
	template<> struct HandleFor<Dx12Heap> { using type = HeapHandle; };
	template<> struct HandleFor<Dx12QueryPool> { using type = QueryPoolHandle; };
	template<> struct HandleFor<Dx12AccelerationStructure> { using type = AccelerationStructureHandle; };
	template<> struct HandleFor<Dx12Swapchain> { using type = SwapChainHandle; };
	template<> struct HandleFor<Dx12QueueState> { using type = QueueHandle; };

	template<typename T>
	struct Slot { T obj{}; uint32_t generation{ 1 }; bool alive{ false }; };

	// Generic registry, automatically picks the correct handle for T via HandleFor<T>.
	template<typename T>
	struct Registry {
		using HandleT = typename HandleFor<T>::type;

		std::deque<Slot<T>> slots;
		std::vector<uint32_t> freelist;
		// Destruction is performed after releasing this lock. Use a parking lock so
		// a preempted writer cannot make all recording workers spin and starve it.
		std::shared_mutex mutex;

		Registry() = default;
		Registry(const Registry&) = delete;
		Registry& operator=(const Registry&) = delete;
		~Registry() { FreeIndex(); }

		HandleT alloc(const T& v) {
			std::lock_guard lock(mutex);
			if (!freelist.empty()) {
				const uint32_t i = freelist.back(); freelist.pop_back();
				auto& s = slots[i]; s.obj = v;
				// The generation before alive: a reader that sees the slot alive sees its new generation (get).
				std::atomic_ref(s.generation).store(s.generation + 1, std::memory_order_relaxed);
				std::atomic_ref(s.alive).store(true, std::memory_order_release);
				return HandleT{ i, s.generation };
			}
			const uint32_t i = (uint32_t)slots.size();
			slots.push_back({ v, 1u, true });
			Publish(i, &slots.back());
			return HandleT{ i, 1u };
		}

		void free(HandleT h) {
			T retired{};
			{
				std::lock_guard lock(mutex);
				uint32_t i = h.index;
				if (i >= slots.size()) return;
				auto& s = slots[i];
				if (!s.alive || s.generation != h.generation) return;
				std::atomic_ref(s.alive).store(false, std::memory_order_relaxed);
				using std::swap;
				swap(retired, s.obj);
				freelist.push_back(i);
			}
			// COM Release and backend-object teardown can enter the driver. Do it after
			// releasing the registry so unrelated recording reads never wait on it.
		}

		// Lock-free for every slot the index holds: the recording threads look handles up per command, and a shared lock's
		// atomic word moved between their cores on every call. Slots past the index's capacity take the lock.
		T* get(HandleT h) {
			Slot<T>* s = Find(h.index);
			if (!s) return nullptr;
			if (!std::atomic_ref(s->alive).load(std::memory_order_acquire) ||
				std::atomic_ref(s->generation).load(std::memory_order_relaxed) != h.generation)
				return nullptr;
			return &s->obj;
		}

		void clear() {
			std::lock_guard lock(mutex);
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
		std::array<std::atomic<Slot<T>**>, kChunks> chunks{};
		std::atomic<uint32_t> published{ 0 };

		void Publish(uint32_t i, Slot<T>* s) {
			const uint32_t chunk = i >> kChunkBits;
			if (chunk >= kChunks) return;  // past the index: get() takes the lock for it
			Slot<T>** pointers = chunks[chunk].load(std::memory_order_relaxed);
			if (!pointers) {
				pointers = new Slot<T>*[kChunkSize]{};
				chunks[chunk].store(pointers, std::memory_order_release);
			}
			pointers[i & (kChunkSize - 1)] = s;
			published.store(i + 1, std::memory_order_release);
		}

		Slot<T>* Find(uint32_t i) {
			if (i < published.load(std::memory_order_acquire))
				return chunks[i >> kChunkBits].load(std::memory_order_acquire)[i & (kChunkSize - 1)];
			if ((i >> kChunkBits) < kChunks) return nullptr;  // never allocated
			std::shared_lock lock(mutex);
			return i < slots.size() ? &slots[i] : nullptr;
		}

		void FreeIndex() {
			published.store(0, std::memory_order_release);
			for (auto& chunk : chunks) delete[] chunk.exchange(nullptr, std::memory_order_acq_rel);
		}
	};

	/**
	 * @brief The capture tables (rhi_interop.h, EnableCaptureTables). Off by default, so a write costs one relaxed load. Slots are keyed by
	 * CPU descriptor handle, which covers every heap and the buffer view refs' staging heap.
	 */
	struct Dx12CaptureTables {
		struct Slot {
			rhi::dx12::DescriptorSlotKind kind = rhi::dx12::DescriptorSlotKind::None;
			Microsoft::WRL::ComPtr<ID3D12Resource> resource;  // held, so a captured slot's resource stays readable
			alignas(8) uint8_t desc[64]{};
		};
		std::atomic<bool> enabled{ false };
		std::mutex mutex;
		std::unordered_map<SIZE_T, Slot> slots;
		std::unordered_map<uint64_t, std::shared_ptr<const rhi::dx12::PipelineCaptureInfo>> pipelines;  // by handle index and generation
#if BASICRHI_ENABLE_PASS_CAPTURE
		// Each texture's layout per subresource, as of the last submission, and its castable formats. A texture made at the address
		// of a freed one replaces its entry.
		struct Texture {
			std::vector<D3D12_BARRIER_LAYOUT> layouts;
			std::vector<DXGI_FORMAT> castable;
		};
		std::unordered_map<ID3D12Resource*, Texture> textures;
		std::unordered_map<ID3D12RootSignature*, std::vector<uint8_t>> rootSignatures;  // serialized
		std::unordered_map<ID3D12CommandSignature*, std::vector<D3D12_INDIRECT_ARGUMENT_DESC>> commandSignatures;
		// The armed request. Changed under mutex; armed is read alone at each submission.
		std::atomic<bool> armed{ false };
		rhi::dx12::PassCaptureRequest request;
		std::vector<std::string> done;
		std::atomic<uint32_t> writing{ 0 };
#endif
	};

	/**
	 * @brief AMD's D3D12 driver extension (amdxc64.dll) as RGP reads markers from it: the factory AmdExtD3DCreateInterface returns,
	 * and the device interface whose PushMarker, PopMarker and SetMarker name a command list's work. Declared from the ABI of AMD's
	 * AmdExtD3D.h and AmdExtD3DDeviceApi.h; the interface IDs are AMD's.
	 */
	MIDL_INTERFACE("014937EC-9288-446F-A9AC-D75A8E3A984F")
	Dx12AmdExtFactory : public IUnknown {
	public:
		virtual HRESULT CreateInterface(IUnknown* outer, REFIID riid, void** object) = 0;
	};
	MIDL_INTERFACE("4BBCAF68-EAF7-4FA4-B653-CB458C334A4E")
	Dx12AmdExtDevice1 : public IUnknown {
	public:
		// IAmdExtD3DDevice's one method, kept for the vtable's layout.
		virtual HRESULT CreateGraphicsPipelineState(const void* amdCreateInfo, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** pipeline) = 0;
		virtual void PushMarker(ID3D12GraphicsCommandList* list, const char* marker) = 0;
		virtual void PopMarker(ID3D12GraphicsCommandList* list) = 0;
		virtual void SetMarker(ID3D12GraphicsCommandList* list, const char* marker) = 0;
	};

	/**
	 * @brief GPU copies a stall report gave up waiting for. What they use stays alive until their fence passes: the queue may still run
	 * them.
	 */
	class Dx12LateCopies {
	public:
		/** @brief Keeps a_objects until a_fence reaches 1, and lets go of the copies that are done. */
		void Keep(Microsoft::WRL::ComPtr<ID3D12Fence> a_fence, std::vector<Microsoft::WRL::ComPtr<IUnknown>> a_objects) noexcept {
			try {
				const std::lock_guard lock(m_mutex);
				std::erase_if(m_copies, [](const Copy& copy) { return copy.fence->GetCompletedValue() >= 1; });
				m_copies.reserve(m_copies.size() + 1);
				m_copies.push_back({ std::move(a_fence), std::move(a_objects) });
			} catch (...) {
				// Out of memory: leaked, since releasing them is not safe.
				(void)a_fence.Detach();
				for (auto& object : a_objects) (void)object.Detach();
			}
		}
		/** @brief For a device whose queues are idle. */
		void Clear() noexcept {
			const std::lock_guard lock(m_mutex);
			m_copies.clear();
		}

	private:
		struct Copy {
			Microsoft::WRL::ComPtr<ID3D12Fence> fence;
			std::vector<Microsoft::WRL::ComPtr<IUnknown>> objects;
		};
		std::mutex m_mutex;
		std::vector<Copy> m_copies;
	};

	// DeviceCreateInfo::enableCrashMarkers: each recording of a list gets a slot pair of a system-memory buffer, and writes into it
	// with WriteBufferImmediate the id of the marker the GPU began (top of pipe) and the last it finished (bottom of pipe), at its
	// begin and end and at every debug label. A submission stamps the slots of the recordings it carries. The buffer stays
	// readable after a removal, so the report names, per queue, the first submitted recording that did not finish and the label it
	// stopped after, when DRED gives nothing (AMD's driver reports no breadcrumbs). A slot is per recording, not per list, because
	// a list may be reset while its last submission still runs. A slot stays its recording's while the list may still submit it
	// (kept lists are submitted again for many frames); the list's next reset or its destruction frees it, and freed slots are
	// taken oldest first. Each device has its own, as in the Vulkan backend: the lists write to the buffer by its GPU address.
	struct Dx12CrashMarkers {
		static constexpr uint32_t kSlots = 16384;       // recordings remembered at once
		static constexpr uint32_t kSlotMarkers = 4096;  // the markers a recording remembers
		struct Slot {
			const char* name = nullptr;
			std::vector<std::pair<uint32_t, const char*>> markers;
			uint32_t endId = 0;       // its "command list end" marker; 0 while it records
			uint64_t submitSeq = 0;   // the last submission that carried it; 0 if none did
			uint32_t submits = 0;     // how many submissions carried it
			uint32_t call = 0;        // the ExecuteCommandLists call of that submission it was in, and its place in the call
			uint32_t place = 0;
			uint32_t lastCall = 0;    // the same for the submission before
			uint32_t lastPlace = 0;
			std::chrono::steady_clock::time_point submitted{};  // when it was last submitted
			std::chrono::steady_clock::time_point recorded{};   // when it began recording
			int queueKind = -1;
			ID3D12CommandQueue* queue = nullptr;
			bool live = false;        // its list may still submit it
			D3D12_COMMAND_LIST_TYPE type{};
		};
		bool enabled = false;  // set before the device is handed out
		std::once_flag created;
		Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
		D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
		volatile uint32_t* mapped = nullptr;  // kSlots pairs of { begun, finished }
		std::mutex mutex;  // guards everything below
		std::deque<uint32_t> freeSlots;  // oldest freed first
		uint64_t recordings = 0;
		uint64_t forcedReuse = 0;  // slots taken from a live recording because none was free
		uint64_t nextSubmit = 1;
		uint32_t nextId = 1;
		std::unordered_set<std::string> names;  // interned, so the pointers below stay valid
		std::vector<Slot> slots;
	};

	struct Dx12Device {
		~Dx12Device() = default;
		void Shutdown() noexcept;

		Device self{};
		ComPtr<IDXGIFactory7> pNativeFactory;
		// The host's Agility SDK device factory (DeviceCreateInfo::d3d12DeviceFactory), kept while the device lives.
		ComPtr<ID3D12DeviceFactory> deviceFactory;
		Microsoft::WRL::ComPtr<IDXGIFactory7>  pSLProxyFactory;   // upgraded proxy
		ComPtr<ID3D12Device10> pNativeDevice;
		Microsoft::WRL::ComPtr<ID3D12Device>   pSLProxyDevice;// upgraded base iface
		// Set when the preview features were accepted and the native device exposes them.
		ComPtr<ID3D12DeviceRaytracing2> pNativeDeviceRaytracing2;
		bool previewRayTracingEnabled = false;
		// Small placed buffers share their heap's buffer (Dx12Packs) unless the debug layer is on: it tracks writes per resource,
		// so packed buffers written on two queues read as one resource in flight on both, and a real hazard on one buffer
		// could not be told from its neighbours' (BF-14). With it on, each buffer keeps a resource of its own.
		bool packSmallBuffers = true;
		// Whether queues split their ExecuteCommandLists calls (Dx12StartsNewCall). On NVIDIA's driver only.
		bool splitMovedLists = false;
		ComPtr<IDXGIAdapter4>  adapter;
		// DeviceCreateInfo::enableDebugLabels on an AMD driver: debug labels also go here, where RGP reads them.
		ComPtr<Dx12AmdExtDevice1> amdMarkers;

		Registry<Dx12Resource> resources;
		Dx12ViewRefPairs viewRefs;
		Dx12CaptureTables capture;
		Registry<Dx12Sampler> samplers;
		Registry<Dx12PipelineLayout> pipelineLayouts;
		Registry<Dx12Pipeline> pipelines;
		Registry<Dx12WorkGraph> workGraphs;
		Registry<Dx12CommandSignature> commandSignatures;
		Registry<Dx12DescriptorHeap> descHeaps;
		Registry<Dx12Allocator> allocators;
		Registry<Dx12CommandList> commandLists;
		Registry<Dx12Timeline> timelines;
		Registry<Dx12Heap> heaps;
		// Heap and committed resource releases waiting for the client (Device::SetDeferredFrees). Entries hold one reference.
		detail::DeferredFreeQueue deferredFrees;
		Registry<Dx12QueryPool> queryPools;
		Registry<Dx12AccelerationStructure> accelerationStructures;
		Registry<Dx12Swapchain> swapchains; // For uniformity, not really part of device
		// Made at the first indirect ray dispatch, on whichever recording thread that is.
		std::once_flag dispatchRaysIndirectOnce;
		ComPtr<ID3D12CommandSignature> dispatchRaysIndirectSignature;
		Dx12LateCopies lateCopies;
		Dx12CrashMarkers crashMarkers;

		Registry<Dx12QueueState> queues;
		QueueHandle gfxHandle, compHandle, copyHandle;

		bool steamlineInitialized = false;
		bool streamlineHostOwned = false;  // DeviceCreateInfo::streamlineHost: the host owns slInit and slShutdown
		Dx12DebugInstrumentationSession debugInstrumentation;

		// The on-disk pipeline cache (Device::OpenPipelineCache): an ID3D12PipelineLibrary that keys each pipeline by a hash
		// of its description. Creation reads `library` under a shared lock, so threads create pipelines in parallel. Opening,
		// closing and a save's serialization take it exclusively: Serialize must not race StorePipeline. The save writes the
		// file after dropping it.
		struct PipelineCacheState {
			mutable std::shared_mutex mutex;
			std::mutex saveMutex; // one save, open or close at a time; taken before `mutex`
			ComPtr<ID3D12PipelineLibrary1> library;
			// The file's payload: the stored keys, then the serialized library. The library reads its part in place, so the
			// view lives as long as the library.
			detail::PipelineCacheFileView blob;
			// The views of libraries closed while the device lives: D3D12 does not say that pipelines loaded from one never read them.
			std::vector<detail::PipelineCacheFileView> closedBlobs;
			std::string path;
			detail::PipelineCacheUse use;  // other processes leave the file alone while it is open
			// The file was over its size cap and not read: the next save replaces it, even with nothing added.
			bool rewritePending = false;
			detail::PipelineCacheIdentity identity{};
			// The keys in the library. A pipeline not stored is not looked up: the debug layer warns about every failed load.
			std::mutex keysMutex;
			std::unordered_set<uint64_t> keys;
			// Two threads must not load the same pipeline at once; a key's stripe serializes that.
			std::array<std::mutex, 32> keyStripes;
			detail::PipelineCacheCounters counters;
		} pipelineCache;

#if BASICRHI_ENABLE_MEMORY_TAP
		// The memory tap: the first queue of each kind, whose progress the tap reports; the heap tier; the submission numbers used
		// when the crash markers number none (bit 62 set).
		struct TapState {
			std::array<std::atomic<ID3D12CommandQueue*>, 3> primary{};
			uint32_t heapTier = 0;
			std::atomic<uint64_t> submissions{ 0 };
		} tap;
#endif

		// lifetime anchor
		std::weak_ptr<Dx12Device> selfWeak;
	};

	// ---------------- VTables forward ----------------
	extern const DeviceVTable g_devvt;
	extern const QueueVTable g_qvt;
	extern const CommandListVTable g_clvt;
	extern const SwapchainVTable g_scvt;
	extern const CommandAllocatorVTable g_calvt;
	extern const ResourceVTable g_buf_rvt;
	extern const ResourceVTable g_tex_rvt;
	extern const AccelerationStructureVTable g_asvt;
	extern const QueryPoolVTable g_qpvt;
	extern const PipelineVTable g_psovt;
	extern const WorkGraphVTable g_wgvt;
	extern const PipelineLayoutVTable g_plvt;
	extern const CommandSignatureVTable g_csvt;
	extern const DescriptorHeapVTable g_dhvt;
	extern const SamplerVTable g_svt;
	extern const TimelineVTable g_tlvt;
	extern const HeapVTable g_hevt;
	extern const WorkGraphVTable g_wgvt;

	// ---------------- Device vtable funcs ----------------

	static uint8_t getWriteMask(ColorWriteEnable e) {
		return static_cast<uint8_t>(e);
	}

	template<typename T, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE KType>
	struct alignas(void*) PsoSubobject
	{
		D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type = KType; // Must be first
		T Value; // Payload
	};

	using SO_RootSignature = PsoSubobject<ID3D12RootSignature*, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE>;
	using SO_VS = PsoSubobject<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS>;
	using SO_PS = PsoSubobject<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS>;
	using SO_AS = PsoSubobject<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS>;
	using SO_MS = PsoSubobject<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS>;
	using SO_CS = PsoSubobject<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS>;
	using SO_Rasterizer = PsoSubobject<D3D12_RASTERIZER_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER>;
	using SO_Blend = PsoSubobject<D3D12_BLEND_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND>;
	using SO_DepthStencil = PsoSubobject<D3D12_DEPTH_STENCIL_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL>;
	using SO_RtvFormats = PsoSubobject<D3D12_RT_FORMAT_ARRAY, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS>;
	using SO_DsvFormat = PsoSubobject<DXGI_FORMAT, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT>;
	using SO_SampleDesc = PsoSubobject<DXGI_SAMPLE_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC>;
	using SO_SampleMask = PsoSubobject<UINT, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK>;
	using SO_PrimTopology = PsoSubobject<D3D12_PRIMITIVE_TOPOLOGY_TYPE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY>;
	using SO_Flags = PsoSubobject<D3D12_PIPELINE_STATE_FLAGS, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS>;
	using SO_NodeMask = PsoSubobject<UINT, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK>;
	using SO_InputLayout = PsoSubobject<D3D12_INPUT_LAYOUT_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT>;

	struct PsoStreamBuilder
	{
		std::vector<std::byte> buf;

		template<class SO>
		void push(const SO& so)
		{
			static_assert(std::is_trivially_copyable_v<SO>, "SO must be trivially copyable");
			static_assert(std::is_standard_layout_v<SO>, "SO must be standard-layout");

			constexpr size_t off = offsetof(SO, Type);
			static_assert(off == 0, "Type must be the first member");

			static_assert(alignof(SO) == alignof(void*), "SO alignment must equal alignof(void*)");
			static_assert((sizeof(SO) % alignof(void*)) == 0, "SO size must be multiple of alignof(void*)");

			// Align write cursor to pointer alignment
			constexpr size_t kAlign = alignof(void*);
			size_t aligned = (buf.size() + (kAlign - 1)) & ~(kAlign - 1);
			if (aligned != buf.size()) buf.resize(aligned);

			// Append bytes
			size_t offBytes = buf.size();
			buf.resize(offBytes + sizeof(SO));
			std::memcpy(buf.data() + offBytes, &so, sizeof(SO));
		}

		D3D12_PIPELINE_STATE_STREAM_DESC desc()
		{
			D3D12_PIPELINE_STATE_STREAM_DESC d{};
			d.SizeInBytes = buf.size();
			d.pPipelineStateSubobjectStream = buf.data();
			return d;
		}
	};

} // namespace rhi

#endif // _WIN32
